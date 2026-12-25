// Tests for the ways from TS packets to an ensemble through the C API: a streamer
// for ETI-NA and one for TS NI, and the scanner that finds such ensembles by itself.
// Lost and damaged packets must neither hide an ensemble nor silence it, and other
// data must not be taken for one.

#include <dvbdab/dvbdab_c.h>
#include "support/eti_streams.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <random>
#include <string>
#include <vector>

using namespace dvbdab::test;

static int failures = 0;

static void check(bool ok, const std::string& what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) failures++;
}

// The largest single request for memory: a buffer that only ever grows shows up here
static size_t g_largest = 0;
void* operator new(std::size_t n) {
    if (n > g_largest) g_largest = n;
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
// (GCC warns about the free() of memory from operator new, but here the two belong together)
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

// The packets of an ensemble on one PID, frame by frame
class Station {
public:
    Station(bool etina, uint16_t pid, int first = 0) : etina_(etina), n_(first) {
        na_.pid = ni_.pid = pid;
        for (int i = 0; i < 6; i++) ensemble_.services.push_back({0xD001u + static_cast<unsigned>(i), "Service " + std::to_string(i + 1), i + 1, 64, false});
    }

    std::vector<Bytes> next() {
        const Bytes f = etiFrame(ensemble_, n_++, [&](const Service& s) {
            // a frame of MPEG Layer II: 64 kbit/s, 48 kHz
            Bytes data(static_cast<size_t>(s.kbps) * 3, 0x11);
            data[0] = 0xFF;
            data[1] = 0xFD;
            data[2] = 0x44;
            data[3] = 0x00;
            data[data.size() - 2] = data[data.size() - 1] = 0;   // no PAD
            return data;
        });
        return etina_ ? na_.pack(multiframe(f)) : ni_.pack(f);
    }

    const std::string& label() const { return ensemble_.label; }

private:
    bool etina_;
    int n_;
    EtinaPacker na_;
    TsniPacker ni_;
    Ensemble ensemble_{0x1234, "Test Ensemble", {}};
};

// ---------------------------------------------------------------------------
// The scanner
// ---------------------------------------------------------------------------

struct Scan {
    dvbdab_scanner_t* scanner{dvbdab_scanner_create()};
    dvbdab_results_t* results{nullptr};
    bool done{false};

    Scan() { dvbdab_scanner_set_timeout(scanner, 0); }   // without a clock
    ~Scan() {
        if (results) dvbdab_results_free(results);
        dvbdab_scanner_destroy(scanner);
    }
    void feed(const Bytes& packet) { done = done || dvbdab_scanner_feed(scanner, packet.data(), packet.size()); }
    const dvbdab_results_t& read() {
        if (results) dvbdab_results_free(results);
        results = dvbdab_scanner_get_results(scanner);
        return *results;
    }
};

// Scans until the ensemble has been found. `change` sees every packet with its number
// and returns false for one that gets lost. Returns the number of frames it took.
template <typename Change>
static int scan(Station station, Change&& change, int frames = 200) {
    Scan s;
    int number = 0;
    for (int i = 0; i < frames; i++) {
        for (auto& p : station.next())
            if (change(number++, p)) s.feed(p);
        if (!s.done) continue;
        const dvbdab_results_t& r = s.read();
        const bool right = r.ensemble_count == 1 && r.ensembles[0].service_count == 6 && station.label() == r.ensembles[0].label;
        return right ? i + 1 : -1;
    }
    return -1;
}

static void testScanner(std::mt19937& rng) {
    const auto all = [](int, Bytes&) { return true; };
    int slowest = 0;
    bool found = true;
    const auto note = [&](int frames) {
        found = found && frames > 0;
        slowest = std::max(slowest, frames);
    };
    for (bool etina : {true, false}) {
        const std::string name = etina ? "ETI-NA: " : "TS NI: ";
        found = true;
        slowest = 0;
        for (int first : {0, 10, 61, 62, 63, 249}) note(scan(Station(etina, 500, first), all));
        check(found, name + "the scanner finds the ensemble, whichever frame it starts with (after " + std::to_string(slowest) + " frames)");

        found = true;
        slowest = 0;
        for (int lost = 0; lost < 500; lost += 7) note(scan(Station(etina, 500), [&](int i, Bytes&) { return i != lost; }));
        check(found && slowest <= 24, name + "it finds it with a packet lost (after at most " + std::to_string(slowest) + " frames)");

        found = true;
        slowest = 0;
        for (int damaged = 0; damaged < 500; damaged += 7)
            note(scan(Station(etina, 500), [&](int i, Bytes& p) {
                if (i == damaged) {
                    p[1] |= 0x80;
                    for (int k = 0; k < 8; k++) p[3 + rng() % 185] = static_cast<uint8_t>(rng());
                }
                return true;
            }));
        check(found && slowest <= 24, name + "it finds it with a damaged packet (after at most " + std::to_string(slowest) + " frames)");

        found = true;
        slowest = 0;
        for (int run = 0; run < 40; run++) note(scan(Station(etina, 500), [&](int, Bytes&) { return rng() % 100 != 0; }));
        check(found, name + "it finds it with 1 % of the packets lost (after at most " + std::to_string(slowest) + " frames)");
    }
}

static void testScannerPids(std::mt19937& rng) {
    // Two ensembles side by side, and what an ordinary transponder has besides
    Station na(true, 1062), ni(false, 7031);
    Scan s;
    int counters[4] = {};
    const auto other = [&](int kind) {
        Bytes payload(184);
        for (auto& b : payload) b = static_cast<uint8_t>(rng());
        bool start = rng() % 8 == 0;
        if (kind == 1) {   // tables whose table_id goes up by one every time, like those of a schedule
            start = true;
            payload[0] = 0;
            payload[1] = static_cast<uint8_t>(0x50 + counters[kind] % 16);
        } else if (kind == 2) {   // datagram sections of MPE
            start = true;
            payload[0] = 0;
            payload[1] = 0x3E;
        } else if (kind == 3) {   // a stream without any start, as BBFrames in a TS are
            start = false;
            if (rng() % 10 == 0) payload[0] = 0xB8;
        }
        return tsPacket(static_cast<uint16_t>(100 + kind), start, counters[kind]++, payload);
    };
    for (int frame = 0; frame < 40 && !s.done; frame++) {
        for (auto* station : {&na, &ni}) {
            for (auto& p : station->next()) {
                s.feed(p);
                for (int kind = 0; kind < 4; kind++) s.feed(other(kind));
            }
        }
    }
    const dvbdab_results_t& r = s.read();
    check(s.done && r.ensemble_count == 2, "the scanner finds two ensembles between other PIDs");
    check(r.etina_count == 1 && r.etina_streams[0].pid == 1062 && r.etina_streams[0].padding_bytes == 12 &&
              r.etina_streams[0].sync_bit_offset == 0 && !r.etina_streams[0].inverted,
          "it tells how the ETI-NA stream lies in its packets, and takes no other PID for one");

    // Only the other PIDs, and one that looked like TS NI for a while
    Scan none;
    g_largest = 0;
    for (int i = 0; i < 6; i++)
        for (auto& p : TsniPacker().pack(Bytes(6144, static_cast<uint8_t>(i)))) none.feed(p);
    for (int i = 0; i < 20000; i++) {
        for (int kind = 0; kind < 4; kind++) none.feed(other(kind));
        none.feed(tsPacket(1000, false, i, Bytes(184, 0xAA)));
    }
    const dvbdab_results_t& n = none.read();
    check(!none.done && n.ensemble_count == 0 && n.etina_count == 0, "without an ensemble it finds nothing");
    check(g_largest < 64 * 1024, "and it does not collect their data (largest buffer " + std::to_string(g_largest) + " bytes)");
}

// ---------------------------------------------------------------------------
// The streamer
// ---------------------------------------------------------------------------

struct Stream {
    dvbdab_streamer_t* streamer;
    size_t packets{0};

    explicit Stream(bool etina, uint8_t padding = 0) {
        dvbdab_streamer_config_t config{};
        config.format = etina ? DVBDAB_FORMAT_ETI_NA : DVBDAB_FORMAT_TSNI;
        config.pid = 500;
        config.eti_padding = padding;
        streamer = dvbdab_streamer_create(&config);
        dvbdab_streamer_set_output(streamer, [](void* self, const uint8_t*, size_t len) {
            static_cast<Stream*>(self)->packets += len / 188;
        }, this);
        dvbdab_streamer_start_all(streamer);
    }
    ~Stream() { dvbdab_streamer_destroy(streamer); }
    void feed(const Bytes& p) { dvbdab_streamer_feed(streamer, p.data(), p.size()); }
    dvbdab_stats_t stats() const {
        dvbdab_stats_t s{};
        dvbdab_streamer_get_stats(streamer, &s, sizeof(s));
        return s;
    }
};

static void testStreamer(std::mt19937& rng) {
    for (bool etina : {true, false}) {
        const std::string name = etina ? "ETI-NA: " : "TS NI: ";
        const int frames = 200;

        // The start of the padding of the first packet is damaged, and it is configured wrongly
        for (uint8_t padding : {0, 12, 20}) {
            if (!etina && padding) continue;
            Station station(etina, 500);
            Stream s(etina, padding);
            bool first = true;
            for (int i = 0; i < frames; i++) {
                for (auto& p : station.next()) {
                    if (etina && first) p[4] = 0xFE;
                    first = false;
                    s.feed(p);
                }
            }
            const dvbdab_stats_t st = s.stats();
            check(st.eti_frames >= frames - 12 && !st.eti_bad_frames && !st.eti_bad_data && !st.ts_packets_missing && s.packets > 0,
                  name + "the streamer reads the ensemble" + (etina ? " with padding " + std::to_string(padding) + " configured" : ""));
        }

        // Half a second of bad reception at different times after the start, then ten seconds without a loss
        int silent = 0;
        for (int run = 0; run < 30; run++) {
            Station station(etina, 500);
            Stream s(etina);
            const int begin = run % 6 * 4;
            const unsigned rate = run % 3 == 0 ? 1 : run % 3 == 1 ? 10 : 30;
            uint64_t before = 0, lost = 0;
            for (int i = 0; i < begin + 21 + 60; i++) {
                if (i == begin + 21 + 15) before = s.stats().eti_frames;
                for (auto& p : station.next()) {
                    if (i >= begin && i < begin + 21 && rng() % 100 < rate) lost++;
                    else s.feed(p);
                }
            }
            const dvbdab_stats_t st = s.stats();
            if (st.eti_frames - before < 44 || (lost && begin >= 4 && !st.ts_packets_missing)) silent++;
        }
        check(!silent, name + "it goes on after bad reception, in " + std::to_string(30 - silent) + " of 30 runs");
    }
}

int main() {
    std::mt19937 rng(20261225);
    dvbdab_set_log_level(DVBDAB_LOG_ERROR);
    testScanner(rng);
    testScannerPids(rng);
    testStreamer(rng);
    return failures ? 1 : 0;
}
