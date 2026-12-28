// Tests for the input that turns the TS packets of one PID into ETI frames, for
// ETI-NA and TS NI: every layout a stream may have is recognized, a lost or damaged
// packet costs no more than the frames it is part of, and data that is neither of the
// two formats brings no frames.

#include "eti_input.hpp"
#include "ensemble_manager.hpp"
#include "logging.h"
#include "support/eti_streams.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace dvbdab;
using namespace dvbdab::test;

static int failures = 0;

static void check(bool ok, const std::string& what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) failures++;
}

// Frames of an ensemble whose size leaves a part of every frame unused, as most of them do
static std::vector<Bytes> makeFrames(std::mt19937& rng, int count, int kbps = 1000) {
    const Ensemble ensemble{0x1234, "Test Ensemble", {{0xD001, "First", 1, kbps, true}, {0xD002, "Second", 2, 192, false}}};
    std::vector<Bytes> frames;
    for (int n = 0; n < count; n++) {
        frames.push_back(etiFrame(ensemble, n, [&](const Service& s) {
            Bytes data(static_cast<size_t>(s.kbps) * 3);
            for (auto& b : data) b = rng() % 4 ? static_cast<uint8_t>(rng()) : 0xFF;   // with many bytes of ones
            return data;
        }));
    }
    return frames;
}

// Reads the packets and compares every frame with the one that was sent
struct Reader {
    const std::vector<Bytes>& sent;
    EtiInput input;
    int right{0};              // identical to the frame sent
    int damaged{0};            // the header is right, the data is not
    int bad_header{0};
    int wrong{0};              // the CRCs are right, but no such frame was sent
    int first{-1};             // number of the first frame that was right
    std::map<int, int> times;  // how often each frame came out right

    Reader(EtiInput::Format format, const std::vector<Bytes>& frames)
        : sent(frames), input(format, [this](const uint8_t* eti, size_t len) { onFrame(eti, len); }) {}
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    void feed(const std::vector<Bytes>& packets) {
        for (const auto& p : packets) input.feed(p.data());
    }

    void onFrame(const uint8_t* eti, size_t len) {
        const int result = EnsembleManager::checkEtiFrame(eti, len);
        if (result == 1) bad_header++;
        if (result == 2) damaged++;
        if (result != 0) return;
        // the CRCs cover the frame up to here; damage behind it is of no importance
        const size_t used = 8 + 4 * static_cast<size_t>((eti[6] & 0x07) << 8 | eti[7]) + 2;
        const auto it = std::find_if(sent.begin(), sent.end(), [&](const Bytes& f) {
            return std::equal(eti, eti + used, f.begin());
        });
        if (it == sent.end()) {
            wrong++;
            return;
        }
        const int n = static_cast<int>(it - sent.begin());
        if (first < 0) first = n;
        right++;
        times[n]++;
    }

    bool once() const {
        return std::all_of(times.begin(), times.end(), [](const auto& t) { return t.second == 1; });
    }
};

struct Layout {
    size_t padding{12};
    int bit_offset{0};
    bool inverted{false};
    bool variant_5376{false};
    bool fas_first{true};
};

static std::vector<Bytes> etinaPackets(const std::vector<Bytes>& frames, const Layout& layout = {}) {
    EtinaPacker packer;
    packer.padding = layout.padding;
    packer.bit_offset = layout.bit_offset;
    packer.inverted = layout.inverted;
    std::vector<Bytes> packets;
    for (const auto& f : frames)
        for (auto& p : packer.pack(multiframe(f, layout.variant_5376, layout.fas_first))) packets.push_back(std::move(p));
    return packets;
}

static std::vector<Bytes> tsniPackets(const std::vector<Bytes>& frames, size_t length = 6140) {
    TsniPacker packer;
    packer.length = length;
    std::vector<Bytes> packets;
    for (const auto& f : frames)
        for (auto& p : packer.pack(f)) packets.push_back(std::move(p));
    return packets;
}

// Splits a packet in two, each with an adaptation field; for ETI-NA each half has the
// padding of its own. The continuity counter of the second half is one higher.
static std::vector<Bytes> split(const Bytes& packet, bool na, size_t first, bool discontinuity) {
    const uint16_t pid = static_cast<uint16_t>((packet[1] & 0x1F) << 8 | packet[2]);
    const size_t padding = na ? 12 : 0;
    Bytes a(packet.begin() + 4, packet.begin() + 4 + static_cast<std::ptrdiff_t>(padding + first));
    Bytes b(padding, 0xFF);
    b.insert(b.end(), packet.begin() + 4 + static_cast<std::ptrdiff_t>(padding + first), packet.end());
    Bytes p = tsPacket(pid, packet[1] & 0x40, packet[3], a);
    if (discontinuity) p[5] |= 0x80;
    return {p, tsPacket(pid, false, packet[3] + 1, b)};
}

static void damage(Bytes& packet, std::mt19937& rng, bool header) {
    packet[1] |= 0x80;
    for (int i = 0; i < 20; i++) packet[4 + rng() % 184] = static_cast<uint8_t>(rng());
    if (header) {
        packet[1] ^= 0x40;
        packet[3] ^= 0x2F;
    }
}

// ---------------------------------------------------------------------------

static void testLayouts(std::mt19937& rng) {
    const auto frames = makeFrames(rng, 12);
    int total = 0, found = 0;
    const auto run = [&](const Layout& layout, int configured) {
        Reader reader(EtiInput::Format::ETI_NA, frames);
        if (configured) reader.input.setPadding(configured);
        reader.feed(etinaPackets(frames, layout));
        const EtinaLayout& l = reader.input.layout();
        // the last frame has no data behind it that would complete its last packet
        const bool ok = reader.first == 0 && reader.right >= 11 && reader.once() && !reader.damaged && !reader.bad_header &&
                        !reader.wrong && !reader.input.resyncs() && l.padding == static_cast<int>(layout.padding) &&
                        l.bit_offset == layout.bit_offset && l.inverted == layout.inverted;
        total++;
        if (ok) found++;
        else std::printf("  padding %zu (configured %d), bit offset %d, inverted %d, 5376 %d, FAS first %d: "
                         "%d right from frame %d on, %d damaged, %d bad headers; found padding %d, bit offset %d, inverted %d\n",
                         layout.padding, configured, layout.bit_offset, layout.inverted, layout.variant_5376, layout.fas_first,
                         reader.right, reader.first, reader.damaged, reader.bad_header, l.padding, l.bit_offset, l.inverted);
    };
    for (size_t padding : {0u, 1u, 12u, 40u})
        for (int bit_offset = 0; bit_offset < 8; bit_offset++)
            for (bool inverted : {false, true}) run({padding, bit_offset, inverted, false, true}, 0);
    for (bool variant : {false, true})
        for (bool fas_first : {false, true}) run({12, 3, true, variant, fas_first}, 0);
    run({}, 12);
    check(found == total, "ETI-NA: every frame comes out for " + std::to_string(found) + " of " + std::to_string(total) + " layouts");

    Reader reader(EtiInput::Format::ETI_NA, frames);
    reader.input.setPadding(20);
    reader.feed(etinaPackets(frames));
    check(reader.input.layout().padding == 12 && reader.right >= 6, "ETI-NA: a wrong padding given by the caller is corrected");
}

// An ensemble that uses little of its frames: most of the stream consists of ones
static void testEmptyEnsemble(std::mt19937& rng) {
    auto frames = makeFrames(rng, 30, 64);
    for (auto& f : frames) std::replace(f.begin() + 900, f.end(), uint8_t(0x55), uint8_t(0xFF));
    int found = 0;
    for (int bit_offset = 0; bit_offset < 8; bit_offset++) {
        Layout layout;
        layout.bit_offset = bit_offset;
        const auto packets = etinaPackets(frames, layout);
        for (size_t skip = 0; skip < 36; skip++) {   // wherever in a frame the reception starts
            Reader reader(EtiInput::Format::ETI_NA, frames);
            reader.feed({packets.begin() + static_cast<std::ptrdiff_t>(skip), packets.end()});
            found += reader.input.layout().padding == 12 && reader.right >= 24;
        }
    }
    check(found == 8 * 36, "ETI-NA: the padding is found in a stream that is mostly ones (" + std::to_string(found) + " of 288)");
}

static void testEtinaLoss(std::mt19937& rng) {
    const auto frames = makeFrames(rng, 100);
    const auto packets = etinaPackets(frames);

    // One packet is lost, at any place of the first ten frames
    int worst = 100, resyncs = 0, bad = 0;
    for (size_t lost = 0; lost < 360; lost++) {
        auto p = packets;
        p.erase(p.begin() + static_cast<std::ptrdiff_t>(lost));
        Reader reader(EtiInput::Format::ETI_NA, frames);
        reader.feed(p);
        if (lost > 60) {   // in step
            worst = std::min(worst, reader.right);
            resyncs += static_cast<int>(reader.input.resyncs());
            bad += (reader.right + reader.damaged + reader.bad_header != 99) + (reader.input.packetsMissing() != 1);
        } else {
            worst = std::min(worst, reader.right + 3);   // the frames before may be lost as well
        }
        if (reader.wrong || !reader.once()) bad++;
    }
    check(worst >= 97 && !resyncs, "ETI-NA: a lost packet costs at most two frames (at least " + std::to_string(worst) + " of 99 right)");
    check(!bad, "ETI-NA: these frames are still delivered, and the packet is counted");

    // As many packets at once as the continuity counter cannot show, or almost as many
    for (size_t lost : {15u, 16u, 17u, 40u, 160u}) {
        auto p = packets;
        p.erase(p.begin() + 1000, p.begin() + 1000 + static_cast<std::ptrdiff_t>(lost));
        Reader reader(EtiInput::Format::ETI_NA, frames);
        reader.feed(p);
        const int gone = static_cast<int>(lost * 172 / 6144) + 2;   // the frames the lost packets belong to
        check(reader.right >= 99 - gone - 1 && !reader.wrong && reader.once(),
              "ETI-NA: " + std::to_string(lost) + " packets lost at once, " + std::to_string(99 - reader.right) + " frames gone");
    }

    // Losses all over the stream, the start included. Whatever happens, the frames of
    // the undisturbed second half must all come out.
    int silent = 0;
    for (int run = 0; run < 300; run++) {
        std::vector<Bytes> p;
        const unsigned rate = 10u << run % 6;   // from 1 % to 32 %
        for (size_t i = 0; i < packets.size(); i++)
            if (i > packets.size() / 2 || rng() % 1000 >= rate) p.push_back(packets[i]);
        Reader reader(EtiInput::Format::ETI_NA, frames);
        reader.feed(p);
        int late = 0;
        for (int n = 55; n < 99; n++) late += reader.times.count(n) ? 1 : 0;
        if (late != 44 || reader.wrong) silent++;
    }
    check(!silent, "ETI-NA: after a disturbance every frame comes out again (" + std::to_string(silent) + " of 300 runs wrong)");
}

static void testDamagedPackets(std::mt19937& rng, EtiInput::Format format) {
    const bool na = format == EtiInput::Format::ETI_NA;
    const std::string name = na ? "ETI-NA: " : "TS NI: ";
    const auto frames = makeFrames(rng, 60);
    const auto packets = na ? etinaPackets(frames) : tsniPackets(frames);

    // The error indicator is set, but only some bytes are wrong
    int worst = 60, bad = 0;
    for (int run = 0; run < 100; run++) {
        auto p = packets;
        const size_t at = 200 + rng() % 1500;
        const bool header = run % 2;
        damage(p[at], rng, header);
        Reader reader(format, frames);
        reader.feed(p);
        worst = std::min(worst, reader.right);
        bad += reader.wrong || !reader.once() || reader.input.packetsMissing() || reader.input.resyncs();
    }
    check(worst >= 57 && !bad, name + "a packet with the error indicator costs only its own frames (at least " +
                                   std::to_string(worst) + " of 59 right)");

    // Damaged packets of other PIDs that look like ours. They do not belong here,
    // and the continuity counter shows it.
    auto p = packets;
    for (size_t at = 1500; at > 100; at -= 50) {
        Bytes other(188);
        for (auto& b : other) b = static_cast<uint8_t>(rng());
        other[0] = 0x47;
        other[1] = static_cast<uint8_t>(0x80 | (other[1] & 0x40) | 1000 >> 8);
        other[2] = static_cast<uint8_t>(1000 & 0xFF);
        p.insert(p.begin() + static_cast<std::ptrdiff_t>(at), other);
    }
    Reader reader(format, frames);
    reader.feed(p);
    check(reader.right >= 59 && !reader.damaged && !reader.bad_header, name + "damaged packets of other PIDs are left out");
}

static void testCounter(std::mt19937& rng, EtiInput::Format format) {
    const bool na = format == EtiInput::Format::ETI_NA;
    const std::string name = na ? "ETI-NA: " : "TS NI: ";
    const auto frames = makeFrames(rng, 40);
    const auto packets = na ? etinaPackets(frames) : tsniPackets(frames);

    std::vector<Bytes> p;
    for (const auto& packet : packets) {
        p.push_back(packet);
        if (rng() % 3 == 0) p.push_back(packet);
    }
    // The first packets count as they come, since the counter has to prove itself
    // first. That is 16 packets, less than half a frame.
    Reader repeated(format, frames);
    repeated.feed(p);
    check(repeated.right >= 38 && !repeated.wrong && repeated.once(), name + "packets sent twice are taken once");

    for (int kind = 0; kind < 3; kind++) {
        static const char* const NAMES[] = {"always 0", "random", "counting backwards"};
        p = packets;
        for (size_t i = 0; i < p.size(); i++) {
            const unsigned value = kind == 0 ? 0 : kind == 1 ? rng() : static_cast<unsigned>(1000000 - i);
            p[i][3] = static_cast<uint8_t>((p[i][3] & 0xF0) | (value & 0x0F));
        }
        Reader reader(format, frames);
        reader.feed(p);
        check(reader.right >= 39 && !reader.damaged && !reader.input.packetsMissing(),
              name + "a sender whose continuity counter is " + NAMES[kind] + " does no harm");
    }

    // Packets with adaptation fields come in between. In some of them the counter jumps,
    // which the sender announces with the discontinuity indicator.
    p.clear();
    unsigned counter = 0;
    for (size_t i = 0; i < packets.size(); i++) {
        const bool jump = i % 200 == 150;
        if (jump) counter += 5;
        for (auto& packet : i % 50 ? std::vector<Bytes>{packets[i]} : split(packets[i], na, 60, jump)) {
            p.push_back(packet);
            p.back()[3] = static_cast<uint8_t>((packet[3] & 0xF0) | (counter++ & 0x0F));
        }
    }
    Reader restarted(format, frames);
    restarted.feed(p);
    check(restarted.right >= 39 && !restarted.damaged && !restarted.bad_header && !restarted.input.packetsMissing(),
          name + "packets with adaptation fields, and jumps of the counter that they announce");
}

static void testDamagedPadding(std::mt19937& rng) {
    const auto frames = makeFrames(rng, 30);
    int found = 0;
    for (size_t at = 0; at < 60; at++) {
        auto p = etinaPackets(frames);
        p[at][4] ^= 0x10;    // the first padding byte, without an error indicator
        Reader reader(EtiInput::Format::ETI_NA, frames);
        reader.feed(p);
        found += reader.right >= 27 && reader.input.layout().padding == 12;
    }
    check(found == 60, "ETI-NA: a damaged padding byte does not mislead the search (" + std::to_string(found) + " of 60)");
}

static void testTsni(std::mt19937& rng) {
    const auto frames = makeFrames(rng, 60);
    const auto packets = tsniPackets(frames);

    Reader all(EtiInput::Format::TS_NI, frames);
    all.feed(packets);
    check(all.right == 60 && all.first == 0 && all.once() && !all.damaged && !all.bad_header, "TS NI: every frame comes out");

    // Frames that end before their unused part: such a frame is complete when the next one starts
    Reader shorter(EtiInput::Format::TS_NI, frames);
    shorter.feed(tsniPackets(frames, 5400));
    check(shorter.right == 59 && !shorter.damaged && !shorter.bad_header, "TS NI: short frames come out");

    // One packet of a frame is lost: its first one, one from the middle, the last one
    const std::ptrdiff_t frame = static_cast<std::ptrdiff_t>(packets.size() / 60);
    for (std::ptrdiff_t lost : {std::ptrdiff_t(0), std::ptrdiff_t(10), frame - 1}) {
        auto p = packets;
        p.erase(p.begin() + 20 * frame + lost);
        Reader reader(EtiInput::Format::TS_NI, frames);
        reader.feed(p);
        check(reader.right >= 59 && reader.input.packetsMissing() == 1 && (lost != 10 || reader.damaged == 1),
              "TS NI: packet " + std::to_string(lost) + " of a frame is lost, " + std::to_string(60 - reader.right) + " frame gone");
    }

    // No frame starts any more, but data keeps coming
    auto p = packets;
    p.resize(static_cast<size_t>(20 * frame));
    for (int i = 0; i < 20000; i++) p.push_back(tsPacket(1000, false, p.back()[3] + 1, Bytes(184, 0x11)));
    Reader reader(EtiInput::Format::TS_NI, frames);
    reader.feed(p);
    check(reader.right == 20 && !reader.damaged && !reader.bad_header && reader.input.packetsSinceFrame() == 20000,
          "TS NI: data without the start of a frame is left out");
}

static void testOtherData(std::mt19937& rng) {
    const std::vector<Bytes> no_frames;
    for (int kind = 0; kind < 3; kind++) {
        static const char* const NAMES[] = {"random data", "packets of ones", "E1 frames without ETI"};
        Reader reader(EtiInput::Format::ETI_NA, no_frames);
        for (int i = 0; i < 20000; i++) {
            Bytes payload(184);
            for (size_t k = 0; k < payload.size(); k++) {
                payload[k] = kind == 1 ? 0xFF : static_cast<uint8_t>(rng());
                if (kind == 2 && k < 12) payload[k] = 0xFF;
                if (kind == 2 && k >= 12 && (static_cast<size_t>(i) * 172 + k - 12) % 64 == 0) payload[k] = 0x1B;
            }
            reader.input.feed(tsPacket(1000, false, i, payload).data());
        }
        const bool none = !reader.right && !reader.damaged && !reader.bad_header && !reader.wrong;
        check(none && reader.input.packetsSinceFrame() == 20000, std::string("ETI-NA: no frames from ") + NAMES[kind]);
    }
}

int main() {
    std::mt19937 rng(20261225);
    dvbdab::set_log_level(dvbdab::LogLevel::ERROR);
    testLayouts(rng);
    testEmptyEnsemble(rng);
    testDamagedPadding(rng);
    testEtinaLoss(rng);
    testTsni(rng);
    for (auto format : {EtiInput::Format::ETI_NA, EtiInput::Format::TS_NI}) {
        testDamagedPackets(rng, format);
        testCounter(rng, format);
    }
    testOtherData(rng);
    return failures ? 1 : 0;
}
