// Synthetic input for the tests: ETI(NI) frames with a FIC and streams, the
// multiframes of ETI(NA, G.704) made of them (ETS 300 799 clause 8), and the TS
// packets that carry either of them. No capture is needed.

#pragma once

#include "utils/crc_utils.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace dvbdab::test {

using Bytes = std::vector<uint8_t>;

inline void append(Bytes& to, const Bytes& what) { to.insert(to.end(), what.begin(), what.end()); }

inline void appendCrc(Bytes& to, size_t from) {
    const uint16_t crc = crc16_ccitt_xor(to.data() + from, to.size() - from);
    to.push_back(static_cast<uint8_t>(crc >> 8));
    to.push_back(static_cast<uint8_t>(crc));
}

// ---- ETI(NI) ----

struct Service {
    unsigned sid;
    std::string label;
    int subchannel;
    int kbps;          // a multiple of 8, protected with EEP 3-A
    bool dabplus;
    bool packets = false;   // no service but a data subchannel: the FIC only says where it is
};

struct Ensemble {
    unsigned eid;
    std::string label;
    std::vector<Service> services;
    std::vector<Bytes> figs{};   // more FIGs for the FIC
};

inline Bytes fib(Bytes figs) {
    if (figs.size() > 30) std::abort();
    if (figs.size() < 30) figs.push_back(0xFF);
    figs.resize(30, 0);
    appendCrc(figs, 0);
    return figs;
}

// The three FIBs of frame n: the configuration in the first two, the labels in
// turn in the third
inline Bytes fic(const Ensemble& e, int n) {
    const auto hi = [](unsigned v) { return static_cast<uint8_t>(v >> 8); };
    const auto lo = [](unsigned v) { return static_cast<uint8_t>(v); };
    const auto label = [&](int extension, unsigned id, std::string text) {
        text.resize(16, ' ');
        Bytes f = {0x35, static_cast<uint8_t>(extension), hi(id), lo(id)};
        f.insert(f.end(), text.begin(), text.end());
        f.push_back(0xFF);
        f.push_back(0x00);
        return f;
    };

    std::vector<Bytes> config = {{0x05, 0x00, hi(e.eid), lo(e.eid), 0x00, 0x00}};
    std::vector<Bytes> labels = {label(0, e.eid, e.label)};
    unsigned address = 0;
    const auto add = [&](const Bytes& fig) {
        if (config.back().size() + fig.size() > 30) config.emplace_back();
        append(config.back(), fig);
    };
    for (const auto& s : e.services) {
        const unsigned size = static_cast<unsigned>(s.kbps) / 8 * 6;
        const uint8_t id = static_cast<uint8_t>(s.subchannel << 2);
        add({0x05, 0x01, static_cast<uint8_t>(id | address >> 8), lo(address), static_cast<uint8_t>(0x88 | size >> 8), lo(size)});
        address += size;
        if (s.packets) continue;
        add({0x06, 0x02, hi(s.sid), lo(s.sid), 0x01, static_cast<uint8_t>(s.dabplus ? 0x3F : 0x00), static_cast<uint8_t>(id | 0x02)});
        labels.push_back(label(1, s.sid, s.label));
    }
    for (const auto& f : e.figs) add(f);

    const size_t turn = static_cast<size_t>(n);
    Bytes out = fib(config[2 * turn % config.size()]);
    append(out, fib(config[(2 * turn + 1) % config.size()]));
    append(out, fib(labels[turn % labels.size()]));
    return out;
}

// Frame n with this FIC and one stream for every service. `data` returns the bytes
// of a stream (3 for each kbit/s). Both CRCs of the frame are right; what the frame
// leaves unused is 0x55 behind a time stamp of ones.
template <typename Data>
Bytes etiFrame(const Ensemble& e, int n, Data&& data) {
    const int fct = n % 250;
    Bytes f = fct % 2 ? Bytes{0xFF, 0xF8, 0xC5, 0x49} : Bytes{0xFF, 0x07, 0x3A, 0xB6};
    std::vector<Bytes> streams;
    size_t words = e.services.size() + 1 + 96 / 4;
    for (const auto& s : e.services) {
        streams.push_back(data(s));
        words += streams.back().size() / 4;
    }
    f.push_back(static_cast<uint8_t>(fct));
    f.push_back(static_cast<uint8_t>(0x80 | e.services.size()));
    f.push_back(static_cast<uint8_t>(n % 8 << 5 | 1 << 3 | words >> 8));   // frame phase, mode I, length
    f.push_back(static_cast<uint8_t>(words));
    unsigned address = 0;
    for (size_t i = 0; i < e.services.size(); i++) {
        const size_t length = streams[i].size() / 8;
        f.push_back(static_cast<uint8_t>(static_cast<unsigned>(e.services[i].subchannel) << 2 | address >> 8));
        f.push_back(static_cast<uint8_t>(address));
        f.push_back(static_cast<uint8_t>(0x22 << 2 | length >> 8));
        f.push_back(static_cast<uint8_t>(length));
        address += static_cast<unsigned>(e.services[i].kbps) / 8 * 6;
    }
    f.push_back(0xFF);
    f.push_back(0xFF);
    appendCrc(f, 4);
    const size_t main_stream = f.size();
    append(f, fic(e, n));
    for (const auto& s : streams) append(f, s);
    appendCrc(f, main_stream);
    f.insert(f.end(), 6, 0xFF);
    if (f.size() > 6144) std::abort();
    f.resize(6144, 0x55);
    return f;
}

// ---- ETI(NA, G.704) ----

// The E1 frames of one multiframe. The variant 5376 has fewer bytes for data, so the
// frame must leave its last 768 bytes unused. The Reed-Solomon parity is left at
// zero, as nothing here reads it. fas_first: the first E1 frame of the multiframe has
// the frame alignment signal, else the second one (the standard allows for both).
inline Bytes multiframe(const Bytes& eti, bool variant_5376 = false, bool fas_first = true) {
    constexpr size_t COLUMNS = 240;
    const size_t data_columns = variant_5376 ? 226 : 235;
    Bytes out;
    size_t in = 4;
    for (unsigned superblock = 0; superblock < 3; superblock++) {
        Bytes rows(8 * COLUMNS, 0);
        for (size_t row = 0; row < 8; row++) {
            for (size_t column = 0; column < data_columns; column++) {
                uint8_t& b = rows[row * COLUMNS + column];
                if (row < 2 && column % 30 == 0) {
                    // the management byte of the block (row 0) or its supervision byte (row 1)
                    const unsigned block = static_cast<unsigned>(column / 30);
                    if (row == 0) b = static_cast<uint8_t>(block << 5 | superblock << 3);
                    if (row == 0 && superblock == 0 && block == 1 && variant_5376) b |= 0x02;
                } else {
                    b = eti[in++];
                }
            }
        }
        for (size_t i = 0, next = 0; i < 2048; i++) {
            if (i % 32 == 0) {
                const bool fas = (i / 32 % 2 == 0) == fas_first;
                out.push_back(fas ? 0x9B : 0xDF);
            } else if (i % 32 == 16) {
                out.push_back(0x00);
            } else {
                out.push_back(rows[next % 8 * COLUMNS + next / 8]);
                next++;
            }
        }
    }
    return out;
}

// ---- TS packets ----

inline Bytes tsPacket(uint16_t pid, bool start, int counter, const Bytes& payload) {
    if (payload.empty() || payload.size() > 184) std::abort();
    Bytes ts = {0x47, static_cast<uint8_t>((start ? 0x40 : 0) | pid >> 8), static_cast<uint8_t>(pid),
                static_cast<uint8_t>((payload.size() < 184 ? 0x30 : 0x10) | (counter & 0x0F))};
    if (payload.size() < 184) {
        const size_t stuffing = 183 - payload.size();   // an adaptation field fills the packet
        ts.push_back(static_cast<uint8_t>(stuffing));
        if (stuffing) ts.push_back(0x00);
        if (stuffing > 1) ts.insert(ts.end(), stuffing - 1, 0xFF);
    }
    append(ts, payload);
    return ts;
}

// Packs an E1 stream into TS packets, with everything that differs between senders
class EtinaPacker {
public:
    uint16_t pid{1000};
    size_t padding{12};
    int bit_offset{0};
    bool inverted{false};

    // The packets these bytes fill; what is left goes into the next ones
    std::vector<Bytes> pack(const Bytes& e1) {
        for (uint8_t b : e1) {
            const unsigned both = static_cast<unsigned>(last_ << 8 | b) >> bit_offset;
            last_ = b;
            rest_.push_back(static_cast<uint8_t>(both ^ (inverted ? 0xFF : 0)));
        }
        std::vector<Bytes> packets;
        const size_t len = 184 - padding;
        size_t at = 0;
        for (; rest_.size() - at >= len; at += len) {
            Bytes payload(padding, 0xFF);
            payload.insert(payload.end(), rest_.begin() + static_cast<std::ptrdiff_t>(at),
                           rest_.begin() + static_cast<std::ptrdiff_t>(at + len));
            packets.push_back(tsPacket(pid, false, counter_++, payload));
        }
        rest_.erase(rest_.begin(), rest_.begin() + static_cast<std::ptrdiff_t>(at));
        return packets;
    }

private:
    Bytes rest_;
    uint8_t last_{0};
    int counter_{0};
};

// Packs ETI(NI) frames into TS NI packets. `length` is the number of bytes sent of
// every frame, counted without its sync word.
class TsniPacker {
public:
    uint16_t pid{1000};
    size_t length{6140};

    std::vector<Bytes> pack(const Bytes& eti) {
        std::vector<Bytes> packets;
        for (size_t at = 0; at < length;) {
            Bytes payload;
            if (at == 0) payload.push_back(0x00);   // pointer field
            const size_t len = std::min(184 - payload.size(), length - at);
            payload.insert(payload.end(), eti.begin() + static_cast<std::ptrdiff_t>(4 + at),
                           eti.begin() + static_cast<std::ptrdiff_t>(4 + at + len));
            payload.resize(184, 0xFF);
            packets.push_back(tsPacket(pid, at == 0, counter_++, payload));
            at += len;
        }
        return packets;
    }

private:
    int counter_{0};
};

} // namespace dvbdab::test
