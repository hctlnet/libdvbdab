// Tests for the EDI input (AF and PF packets as the payload of UDP datagrams):
// what a well-formed packet gives, and that a damaged or crafted one is
// dropped - none may write or read behind a buffer or ask for much memory.
// Synthetic packets, no capture needed.

#include "../src/ensemble_manager.hpp"
#include "../src/logging.h"
#include "../src/utils/crc_utils.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <new>
#include <random>
#include <string>
#include <vector>

using namespace dvbdab;

static int failures = 0;

static void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

// The largest single request for memory: a field of a packet must not set it
static size_t g_largest = 0;
void* operator new(std::size_t n) {
    if (n > g_largest) g_largest = n;
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
// (GCC sees the free() of what its own operator new gave and warns: this pair is the match)
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 11
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#define DVBDAB_TEST_DIAGNOSTIC_POP
#endif
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#ifdef DVBDAB_TEST_DIAGNOSTIC_POP
#pragma GCC diagnostic pop
#endif

using Bytes = std::vector<uint8_t>;

static void be32(Bytes& v, uint32_t x) {
    v.push_back(x >> 24);
    v.push_back(x >> 16);
    v.push_back(x >> 8);
    v.push_back(x);
}

static void tag(Bytes& v, const char* id, const Bytes& val) {
    v.insert(v.end(), id, id + 4);
    be32(v, static_cast<uint32_t>(val.size() * 8));
    v.insert(v.end(), val.begin(), val.end());
}

static Bytes starptr() { return {'D', 'E', 'T', 'I', 0, 0, 0, 0}; }

// a deti TAG with a FIC of mode I (96 bytes of zeros)
static Bytes deti(uint16_t dflc) {
    Bytes v;
    uint16_t h = 0x4000 | ((dflc / 250) << 8) | (dflc % 250);  // FICF
    v.push_back(h >> 8);
    v.push_back(h & 0xFF);
    be32(v, 1u << 22);  // MID 1
    v.insert(v.end(), 96, 0);
    return v;
}

// an est TAG: subchannel id, start address, TPL; then the stream data
static Bytes est(uint8_t scid, size_t bytes, uint8_t fill = 0xAA) {
    Bytes v = {static_cast<uint8_t>(scid << 2), 0, 0};
    v.insert(v.end(), bytes, fill);
    return v;
}

static Bytes af(const Bytes& tags, bool crc = true) {
    Bytes v = {'A', 'F'};
    be32(v, static_cast<uint32_t>(tags.size()));
    v.push_back(0);
    v.push_back(0);
    v.push_back(crc ? 0x90 : 0x10);
    v.push_back('T');
    v.insert(v.end(), tags.begin(), tags.end());
    if (crc) {
        uint16_t c = crc16_ccitt_xor(v.data(), v.size());
        v.push_back(c >> 8);
        v.push_back(c & 0xFF);
    }
    return v;
}

static Bytes pf(uint16_t pseq, uint32_t findex, uint32_t fcount, const uint8_t* d, size_t n, bool good_crc = true) {
    Bytes v = {'P', 'F', static_cast<uint8_t>(pseq >> 8), static_cast<uint8_t>(pseq),
               static_cast<uint8_t>(findex >> 16), static_cast<uint8_t>(findex >> 8), static_cast<uint8_t>(findex),
               static_cast<uint8_t>(fcount >> 16), static_cast<uint8_t>(fcount >> 8), static_cast<uint8_t>(fcount),
               static_cast<uint8_t>((n >> 8) & 0x3F), static_cast<uint8_t>(n)};
    uint16_t c = crc16_ccitt_xor(v.data(), v.size());
    if (!good_crc) c ^= 0x0100;
    v.push_back(c >> 8);
    v.push_back(c & 0xFF);
    v.insert(v.end(), d, d + n);
    return v;
}

// a frame as AF packet: one DAB+ stream of 72 bytes
static Bytes frame_af(uint16_t dflc) {
    Bytes tags;
    tag(tags, "*ptr", starptr());
    tag(tags, "deti", deti(dflc));
    tag(tags, "est\x01", est(1, 72));
    return af(tags);
}

struct Rig {
    EnsembleManager m;
    int frames = 0;
    size_t last_len = 0;
    Rig() {
        m.setEtiCallback([this](const StreamKey&, const uint8_t*, size_t len, uint16_t) {
            frames++;
            last_len = len;
        });
    }
    // from a heap block of exactly the size, so that a sanitizer sees a read behind it
    void feed(const Bytes& p, uint32_t ip = 0xEF010101, uint16_t port = 1234) {
        uint8_t* b = static_cast<uint8_t*>(std::malloc(p.size() ? p.size() : 1));
        std::memcpy(b, p.data(), p.size());
        m.processUdp(ip, port, b, p.size());
        std::free(b);
    }
};

// ---------------------------------------------------------------------------
// AF packets in fragments: lost ones, and ones out of their order
// ---------------------------------------------------------------------------

// The subchannels 1..12, with 3 bytes per frame and kbit/s; every byte tells the frame
// and the subchannel it belongs to
static constexpr int SUBCHANNELS = 12;
static constexpr size_t STREAM_BYTES = 288;

static uint8_t content(int frame, int scid) { return static_cast<uint8_t>(frame * 13 + scid); }

struct Fragmented {
    Bytes af;
    std::vector<Bytes> packets;
    // the subchannels that lie, at least in part, in a fragment
    std::vector<uint64_t> touches;
};

static Fragmented fragmented(int n, size_t plen) {
    Fragmented f;
    Bytes tags;
    tag(tags, "*ptr", starptr());
    tag(tags, "deti", deti(static_cast<uint16_t>(n % 5000)));
    std::map<int, std::pair<size_t, size_t>> where;
    for (int i = 1; i <= SUBCHANNELS; i++) {
        const size_t begin = 10 + tags.size() + 8;
        tag(tags, (std::string("est") + static_cast<char>(i)).c_str(), est(static_cast<uint8_t>(i), STREAM_BYTES, content(n, i)));
        where[i] = {begin, 10 + tags.size()};
    }
    f.af = af(tags);
    const uint32_t count = static_cast<uint32_t>((f.af.size() + plen - 1) / plen);
    for (uint32_t k = 0; k < count; k++) {
        const size_t begin = k * plen, end = std::min(begin + plen, f.af.size());
        f.packets.push_back(pf(static_cast<uint16_t>(n), k, count, f.af.data() + begin, end - begin));
        uint64_t mask = 0;
        for (const auto& [scid, w] : where)
            if (w.first < end && w.second > begin) mask |= uint64_t(1) << scid;
        f.touches.push_back(mask);
    }
    return f;
}

// What comes out, and whether it is right: every frame once and in order, and in it the
// data of the subchannels that are not marked as lost
struct FrameRig {
    EnsembleManager m;
    std::map<int, uint64_t> frames;   // number of the frame -> subchannels marked as lost
    int last = -1;
    bool in_order = true, right = true;

    FrameRig() {
        m.setEtiExCallback([this](const StreamKey&, const uint8_t* eti, size_t, uint16_t dflc, uint64_t lost) {
            in_order = in_order && dflc > last;
            last = dflc;
            frames[dflc] = lost;
            const int nst = eti[5] & 0x7F;
            right = right && nst == SUBCHANNELS;
            for (int i = 0; i < nst; i++) {
                const int scid = eti[8 + 4 * i] >> 2;
                if ((lost >> scid) & 1) continue;
                const uint8_t* data = eti + 8 + 4 * nst + 4 + 96 + i * STREAM_BYTES;
                for (size_t k = 0; k < STREAM_BYTES; k++) right = right && data[k] == content(dflc, scid);
            }
        });
    }
    FrameRig(const FrameRig&) = delete;
    FrameRig& operator=(const FrameRig&) = delete;
    void feed(const Bytes& p) { m.processUdp(0xEF010101, 1234, p.data(), p.size()); }
    int whole() const {
        int n = 0;
        for (const auto& f : frames) n += f.second == 0;
        return n;
    }
};

static void testFragments() {
    // Every fragment of a packet lost once: only the subchannels in it are lost
    bool ok = true, all = true;
    for (size_t plen : {1400u, 1000u, 700u, 300u}) {
        const size_t count = fragmented(0, plen).packets.size();
        for (size_t lost = 0; lost < count; lost++) {
            FrameRig r;
            uint64_t truth = 0;
            for (int n = 100; n < 110; n++) {
                const Fragmented f = fragmented(n, plen);
                for (size_t k = 0; k < count; k++) {
                    if (n == 104 && k == lost) truth = f.touches[k];
                    else r.feed(f.packets[k]);
                }
            }
            ok = ok && r.in_order && r.right && r.frames.count(104) && r.frames[104] == truth;
            all = all && r.frames.size() == 10 && r.whole() == (truth ? 9 : 10);
        }
    }
    check(ok, "a lost fragment only costs the subchannels that lie in it, also where they cross into the next fragment");
    check(all, "and no other frame");

    // The fragments of several packets interleaved, nothing lost
    for (int depth : {2, 3, 4, 10, 24}) {
        FrameRig r;
        for (int n = 0; n < 4 * depth; n += depth) {
            std::vector<Fragmented> block;
            for (int i = 0; i < depth; i++) block.push_back(fragmented(n + i, 700));
            for (size_t k = 0; k < block[0].packets.size(); k++)
                for (const auto& f : block) r.feed(f.packets[k]);
        }
        check(r.whole() == 4 * depth && r.in_order && r.right,
              ("the fragments of " + std::to_string(depth) + " AF packets may be interleaved").c_str());
    }
    {
        // interleaved, and one fragment is lost
        FrameRig r;
        uint64_t truth = 0;
        for (int n = 0; n < 16; n += 4) {
            std::vector<Fragmented> block;
            for (int i = 0; i < 4; i++) block.push_back(fragmented(n + i, 700));
            for (size_t k = 0; k < block[0].packets.size(); k++)
                for (int i = 0; i < 4; i++) {
                    if (n + i == 5 && k == 2) truth = block[i].touches[k];
                    else r.feed(block[i].packets[k]);
                }
        }
        check(truth && r.frames.size() == 16 && r.whole() == 15 && r.frames[5] == truth && r.in_order && r.right,
              "a fragment lost between interleaved ones only costs the subchannels in it");
    }

    // Packets swapped, nothing lost: neighbours where one AF packet ends and the next begins ...
    {
        FrameRig r;
        std::vector<Bytes> all_packets;
        std::vector<size_t> begins;
        for (int n = 0; n < 40; n++) {
            begins.push_back(all_packets.size());
            for (const auto& p : fragmented(n, 1400).packets) all_packets.push_back(p);
        }
        for (size_t i = 1; i < begins.size(); i++) std::swap(all_packets[begins[i] - 1], all_packets[begins[i]]);
        for (const auto& p : all_packets) r.feed(p);
        check(r.whole() == 40 && r.in_order && r.right, "two packets may be swapped across the border of two AF packets");
    }
    {
        // ... and AF packets of a single fragment
        FrameRig r;
        for (int n = 0; n < 42; n += 2) {
            const Bytes first = fragmented(n, 8000).packets[0], second = fragmented(n + 1, 8000).packets[0];
            r.feed(n ? second : first);
            r.feed(n ? first : second);
        }
        check(r.whole() == 42 && r.in_order && r.right, "whole AF packets may be swapped");
    }
}

static void testRandomLoss() {
    // Any loss, and packets that come a few places late: everything that came whole goes out
    // whole, what is marked as lost was lost, and nothing goes out twice or out of its order
    std::mt19937 rng(20261225);
    bool order = true, right = true, whole = true, marks = true, partial = true, goes_on = true;
    for (int run = 0; run < 300; run++) {
        const unsigned loss = run % 5 * 6;           // 0 .. 24 %
        const unsigned late = run % 4;               // how many places a packet may come late
        const size_t plen = 400 + rng() % 1200;
        FrameRig r;
        constexpr int N = 60;
        std::map<int, uint64_t> truth;               // the subchannels that really are lost
        std::map<int, bool> complete;
        std::multimap<size_t, Bytes> packets;        // by the place they come at
        size_t place = 0;
        for (int n = 0; n < N; n++) {
            const Fragmented f = fragmented(n, plen);
            // (the first and the last ones come undisturbed: a start, and an end that shows the rest)
            const bool calm = n < 3 || n >= N - 4;
            complete[n] = true;
            for (size_t k = 0; k < f.packets.size(); k++, place++) {
                if (!calm && rng() % 100 < loss) {
                    truth[n] |= f.touches[k];
                    complete[n] = false;
                    continue;
                }
                packets.emplace(place + (calm ? 0 : rng() % (late + 1)), f.packets[k]);
            }
        }
        for (const auto& p : packets) r.feed(p.second);
        order = order && r.in_order;
        right = right && r.right;
        for (int n = 0; n < N; n++) {
            if (complete[n]) whole = whole && r.frames.count(n) && r.frames[n] == 0;
            else if (r.frames.count(n)) marks = marks && r.frames[n] == truth[n];
        }
        size_t came = r.frames.size();
        partial = partial && came >= N * 9 / 10;     // (an AF packet of which nothing came is no frame)
        goes_on = goes_on && r.frames.count(N - 1);
    }
    check(order && right, "with random loss and packets out of order no frame goes out twice, late or with wrong data");
    check(whole, "every AF packet of which all fragments came goes out whole");
    check(marks, "in the others exactly the subchannels that were lost are marked");
    check(partial && goes_on, "and frames keep going out");
}

int main() {
    // the packets here have no FIC worth the name: its warnings are not the point
    set_log_callback([](LogLevel, const char*, const char*) {});

    testFragments();
    testRandomLoss();

    {
        Rig r;
        r.feed(frame_af(1));
        check(r.frames == 1 && r.last_len == 6144, "an AF packet with *ptr, deti and est1 is one ETI frame");
    }
    {
        Rig r;
        Bytes a = frame_af(1);
        size_t h = a.size() / 2;
        r.feed(pf(10, 0, 2, a.data(), h));
        check(r.frames == 0, "the first of two PF fragments is no frame yet");
        r.feed(pf(10, 1, 2, a.data() + h, a.size() - h));
        check(r.frames == 1, "both PF fragments are the frame");
    }
    {
        Rig r;
        Bytes a = frame_af(1);
        size_t h = a.size() / 2;
        r.feed(pf(10, 0, 2, a.data(), h, false));
        r.feed(pf(10, 1, 2, a.data() + h, a.size() - h));
        check(r.frames == 0, "a PF fragment with a wrong header CRC is not taken");
    }
    {
        // an AF of which the middle fragment is lost, between complete ones (the
        // one after it waits until it is certain that the fragment will not come)
        Rig r;
        for (int i = 0; i < 6; i++) {
            Bytes a = frame_af(static_cast<uint16_t>(1 + i));
            size_t t = a.size() / 3;
            r.feed(pf(static_cast<uint16_t>(20 + i), 0, 3, a.data(), t));
            if (i != 2) r.feed(pf(static_cast<uint16_t>(20 + i), 1, 3, a.data() + t, t));
            r.feed(pf(static_cast<uint16_t>(20 + i), 2, 3, a.data() + 2 * t, a.size() - 2 * t));
        }
        check(r.frames == 5, "an AF with a lost fragment costs its frame, not the ones around it");
    }
    {
        // the sender starts anew: its sequence numbers go on far behind the last
        Rig r;
        auto send = [&](uint16_t pseq, uint16_t dflc) {
            Bytes a = frame_af(dflc);
            size_t h = a.size() / 2;
            r.feed(pf(pseq, 0, 2, a.data(), h));
            r.feed(pf(pseq, 1, 2, a.data() + h, a.size() - h));
        };
        for (int i = 0; i < 100; i++) send(static_cast<uint16_t>(40000 + i), static_cast<uint16_t>(i));
        int before = r.frames;
        for (int i = 0; i < 100; i++) send(static_cast<uint16_t>(36000 + i), static_cast<uint16_t>(100 + i));
        check(before == 100 && r.frames >= before + 90, "after a jump back of the PF sequence number frames go on at once");
    }
    {
        Rig r;
        Bytes tags;
        tag(tags, "*ptr", starptr());
        tag(tags, "deti", deti(1));
        tag(tags, "est\x01", est(1, 20000));
        r.feed(af(tags));
        check(r.frames == 0, "an est TAG larger than an ETI frame is no frame");
    }
    {
        Rig r;
        Bytes tags;
        tag(tags, "*ptr", starptr());
        tag(tags, "deti", deti(1));
        for (int i = 0; i < 4; i++) tag(tags, (std::string("est") + static_cast<char>(i + 1)).c_str(), est(i + 1, 2000));
        r.feed(af(tags));
        check(r.frames == 0, "est TAGs that together do not fit into an ETI frame are no frame");
    }
    {
        Rig r;
        Bytes tags;
        tag(tags, "*ptr", starptr());
        tag(tags, "deti", deti(1));
        for (int i = 0; i < 70; i++) tag(tags, "est\x01", est(1, 8));
        r.feed(af(tags));
        check(r.frames == 0, "the same est TAG 70 times is no frame");
    }
    {
        Rig r;
        Bytes tags;
        tag(tags, "*ptr", starptr());
        tag(tags, "deti", deti(1));
        tag(tags, "est\x01", est(1, 72));
        tag(tags, "est\x03", est(3, 72));
        r.feed(af(tags));
        check(r.frames == 0, "est1 and est3 without est2 are no frame");
    }
    {
        Rig r;
        Bytes tags;
        tag(tags, "*ptr", starptr());
        tag(tags, "deti", Bytes{0xC0, 0x01});  // says time stamp and FIC, has 2 bytes
        r.feed(af(tags, false));
        check(r.frames == 0, "a deti TAG shorter than its flags say is no frame");
    }
    {
        Rig r;
        r.feed(frame_af(1));
        Bytes tags;
        tag(tags, "*ptr", starptr());
        tag(tags, "*dmy", Bytes(20, 0));
        r.feed(af(tags));
        check(r.frames == 1, "an AF packet without a deti TAG is no frame (not the last one once more)");
    }
    {
        // lengths in the header of an AF packet that do not fit it
        Rig r;
        for (uint32_t n : {0xFFFFFFFFu, 0xFFFFFFFEu, 0xFFFFFFF6u, 0xFFFFFFF4u, 0x7FFFFFFFu, 300u}) {
            for (bool crc : {true, false}) {
                Bytes a = frame_af(1);
                for (int i = 0; i < 4; i++) a[2 + i] = static_cast<uint8_t>(n >> (24 - 8 * i));
                if (!crc) a[8] = 0x10;
                r.feed(a);
                r.feed(Bytes(a.begin(), a.begin() + 10));
                r.feed(Bytes(a.begin(), a.begin() + 11));
            }
        }
        check(r.frames == 0, "an AF packet longer than its datagram is no frame");
    }
    {
        Rig r;
        r.feed(frame_af(1));
        uint8_t d[100] = {0};
        g_largest = 0;
        r.feed(pf(10, 0, 0xFFFFFF, d, 100));
        r.feed(pf(11, 0, 2, d, 100));
        r.feed(pf(12, 0, 1000, d, 100));
        r.feed(pf(13, 0, 2, d, 100));
        check(g_largest < 256 * 1024, "the fragment count of a PF header does not set how much memory is taken");
        r.feed(frame_af(2));
        check(r.frames == 2, "and frames go on after it");
    }
    {
        // without a filter: every UDP destination of a transponder comes here
        Rig r;
        Bytes junk(200, 0x42);
        for (int i = 0; i < 500; i++) r.feed(junk, 0xEF020000 + i, 5000);
        check(r.m.getStreamCount() == 0, "a destination that does not send EDI gets no parser");
        for (int i = 0; i < 500; i++) r.feed(frame_af(1), 0xEF030000 + i, 5000);
        check(r.m.getStreamCount() > 0 && r.m.getStreamCount() <= 64, "and there are parsers for 64 EDI streams at most");
    }

    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
