// Tests for what the FIC says about an ensemble and for its changes while a
// stream runs: bitrates and labels, services that must not keep the others
// waiting, and a reconfiguration - at the FIC parser, and through a streamer
// of the C API into the PAT and SDT that go out. Synthetic FIGs, no capture.

#include "dab_tables.hpp"
#include <dvbdab/dvbdab_c.h>
#include "../src/dab_parser.h"
#include "../src/ensemble_manager.hpp"
#include "../src/logging.h"
#include "../src/utils/crc_utils.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace dvbdab;

static int failures = 0;

static void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

using Bytes = std::vector<uint8_t>;

// ---- FIGs ----

static Bytes fig0(int ext, const Bytes& body, bool next_config = false) {
    Bytes f = {static_cast<uint8_t>(body.size() + 1), static_cast<uint8_t>((next_config ? 0x80 : 0) | ext)};
    f.insert(f.end(), body.begin(), body.end());
    return f;
}

static Bytes ensemble_info(uint16_t eid) { return fig0(0, {static_cast<uint8_t>(eid >> 8), static_cast<uint8_t>(eid), 0, 0}); }

// FIG 0/1, long form: EEP, set A or B, protection level 1-4, size in capacity units
static Bytes subch_eep(int subch, int size, int level, bool set_b = false) {
    return {static_cast<uint8_t>(subch << 2), 0,
            static_cast<uint8_t>(0x80 | (set_b ? 0x10 : 0) | ((level - 1) << 2) | (size >> 8)), static_cast<uint8_t>(size)};
}
// FIG 0/1, short form: UEP by table index
static Bytes subch_uep(int subch, int index) { return {static_cast<uint8_t>(subch << 2), 0, static_cast<uint8_t>(index)}; }

// FIG 0/2: a programme service with one audio component (DAB+ or DAB), or with a data component
static Bytes service(uint16_t sid, int subch, bool dabplus, bool data = false) {
    return {static_cast<uint8_t>(sid >> 8), static_cast<uint8_t>(sid), 0x01,
            static_cast<uint8_t>(data ? 0x40 | 5 : (dabplus ? 63 : 0)), static_cast<uint8_t>(subch << 2 | 0x02)};
}

static Bytes label(int ext, uint16_t id, const std::string& text, int charset = 0) {
    Bytes f = {static_cast<uint8_t>(0x20 | 21), static_cast<uint8_t>(charset << 4 | ext), static_cast<uint8_t>(id >> 8),
               static_cast<uint8_t>(id)};
    std::string t = text;
    t.resize(16, ' ');
    f.insert(f.end(), t.begin(), t.end());
    f.push_back(0xFF);
    f.push_back(0x00);
    return f;
}

static Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

static Bytes fib(const Bytes& figs) {
    Bytes b = figs;
    if (b.size() > 30) {
        std::printf("FAIL: the test put %zu bytes of FIGs into a FIB of 30\n", b.size());
        failures++;
        b.resize(30);
    }
    if (b.size() < 30) b.push_back(0xFF);
    b.resize(30, 0);
    uint16_t c = crc16_ccitt_xor(b.data(), 30);
    b.push_back(c >> 8);
    b.push_back(c & 0xFF);
    return b;
}

// A FIC of three FIBs: two of the configuration (the second may be empty),
// and one of the labels by turns
struct Fic {
    Bytes config, config2;
    std::vector<Bytes> labels;
    Bytes at(int frame) const {
        Bytes f = fib(config);
        Bytes b = fib(config2);
        f.insert(f.end(), b.begin(), b.end());
        b = fib(labels.empty() ? Bytes{} : labels[static_cast<size_t>(frame) % labels.size()]);
        f.insert(f.end(), b.begin(), b.end());
        return f;
    }
};

// an ETI frame with this FIC and no streams, its two CRCs right
static Bytes eti_frame(int n, const Bytes& fic) {
    Bytes f(6144, 0x55);
    f[0] = 0xFF;
    f[1] = 0x07;
    f[2] = 0x3A;
    f[3] = 0xB6;
    f[4] = static_cast<uint8_t>(n % 250);
    f[5] = 0x80;  // FICF, no streams
    f[6] = 0x08;  // mode I
    f[7] = 25;    // frame length in words: EOH and the FIC
    f[8] = f[9] = 0;  // MNSC
    uint16_t c = crc16_ccitt_xor(&f[4], 6);
    f[10] = c >> 8;
    f[11] = c & 0xFF;
    std::memcpy(&f[12], fic.data(), fic.size());
    c = crc16_ccitt_xor(&f[12], 96);
    f[108] = c >> 8;
    f[109] = c & 0xFF;
    return f;
}

static int feed(DABParser& p, const Fic& fic, int frames, int& n) {
    for (int i = 0; i < frames; i++, n++) {
        Bytes f = eti_frame(n, fic.at(n));
        p.process_eti_frame(f.data(), f.size());
    }
    return n;
}

static const DABService* find(const DABEnsemble& e, uint32_t sid) {
    for (const auto& s : e.services)
        if (s.sid == sid) return &s;
    return nullptr;
}

// ---- through the C API: EDI packets in, the PAT and SDT that come out ----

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

// a superframe of a 24 kbit/s DAB+ subchannel (5 frames of 72 bytes, 3 AUs)
static Bytes superframe(uint8_t fill) {
    const size_t fs = 72, audio = fs * 5 - 3 * 10;
    Bytes sf(fs * 5, 0);
    sf[2] = 0x60;
    const size_t start[4] = {6, 114, 222, audio};
    sf[3] = start[1] >> 4;
    sf[4] = static_cast<uint8_t>((start[1] & 0x0F) << 4 | (start[2] >> 8));
    sf[5] = start[2] & 0xFF;
    for (int i = 0; i < 3; i++) {
        size_t len = start[i + 1] - start[i];
        for (size_t k = 0; k + 2 < len; k++) sf[start[i] + k] = fill;
        uint16_t c = crc16_ccitt_xor(sf.data() + start[i], len - 2);
        sf[start[i] + len - 2] = c >> 8;
        sf[start[i] + len - 1] = c & 0xFF;
    }
    uint16_t crc = 0;
    for (int i = 0; i < 9; i++) crc = static_cast<uint16_t>((crc << 8) ^ firecode_table[((crc >> 8) ^ sf[2 + i]) & 0xFF]);
    sf[0] = crc >> 8;
    sf[1] = crc & 0xFF;
    return sf;
}

struct TsOut {
    std::map<uint16_t, Bytes> sec;
    std::map<uint16_t, Bytes> rds;           // the payload of the RDS PIDs (0x1100 + subchannel)
    std::set<uint16_t> programs;             // of the last PAT
    std::map<uint16_t, std::string> names;   // of the last SDT sections
    std::map<uint16_t, Bytes> pmt;           // per service: the streams of its last PMT
    std::map<uint16_t, int> cc;
    int cc_errors = 0;
    int pat_version = -1, pat_changes = 0;
    uint64_t packets = 0;
    void section(uint16_t pid, const uint8_t* s, size_t n) {
        if (pid == 0 && s[0] == 0x00) {
            int v = (s[5] >> 1) & 0x1F;
            if (v != pat_version) {
                pat_version = v;
                pat_changes++;
            }
            programs.clear();
            for (size_t p = 8; p + 4 <= n - 4; p += 4) programs.insert(static_cast<uint16_t>(s[p] << 8 | s[p + 1]));
        }
        if (s[0] == 0x02) pmt[static_cast<uint16_t>(s[3] << 8 | s[4])] = Bytes(s + 8, s + n - 4);
        if (pid == 0x11 && s[0] == 0x42) {
            if (s[6] == 0) names.clear();
            for (size_t p = 11; p + 5 <= n - 4;) {
                uint16_t sid = static_cast<uint16_t>(s[p] << 8 | s[p + 1]);
                size_t dl = static_cast<size_t>((s[p + 3] & 0x0F) << 8 | s[p + 4]);
                // service descriptor: tag, length, type, provider (length, text), name (length, text)
                if (dl >= 5 && s[p + 5] == 0x48) {
                    size_t pl = s[p + 8], nl = s[p + 9 + pl];
                    names[sid] = std::string(s + p + 10 + pl, s + p + 10 + pl + nl);
                }
                p += 5 + dl;
            }
        }
    }
    void feed(const uint8_t* d, size_t len) {
        packets += len / 188;
        for (size_t o = 0; o + 188 <= len; o += 188) {
            const uint8_t* k = d + o;
            uint16_t pid = static_cast<uint16_t>((k[1] & 0x1F) << 8 | k[2]);
            if (k[3] & 0x10) {
                auto last = cc.find(pid);
                if (last != cc.end() && ((last->second + 1) & 15) != (k[3] & 15)) cc_errors++;
                cc[pid] = k[3] & 15;
            }
            size_t pl = 4;
            if (k[3] & 0x20) pl = 5 + k[4];
            if (pl >= 188) continue;
            if (pid >= 0x1100 && pid < 0x1140) rds[pid].insert(rds[pid].end(), k + pl, k + 188);
            if (pid != 0 && pid != 0x11 && (pid < 0x100 || pid >= 0x140)) continue;
            Bytes& b = sec[pid];
            if (k[1] & 0x40) {
                size_t ptr = k[pl];
                b.assign(k + pl + 1 + ptr, k + 188);
            } else {
                b.insert(b.end(), k + pl, k + 188);
            }
            while (b.size() >= 3 && b[0] != 0xFF) {
                size_t n = 3 + static_cast<size_t>((b[1] & 0x0F) << 8 | b[2]);
                if (b.size() < n) break;
                section(pid, b.data(), n);
                b.erase(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(n));
            }
        }
    }
};

struct Stream {
    dvbdab_streamer_t* s;
    TsOut out;
    int frame = 0;
    std::vector<Bytes> sf;
    Stream() {
        dvbdab_streamer_config_t c;
        std::memset(&c, 0, sizeof(c));
        c.format = DVBDAB_FORMAT_IPV4;
        c.filter_ip = 0xEF010101;
        c.filter_port = 5000;
        s = dvbdab_streamer_create(&c);
        dvbdab_streamer_set_output(s, [](void* o, const uint8_t* d, size_t n) { static_cast<TsOut*>(o)->feed(d, n); }, &out);
        dvbdab_streamer_start_all(s);
        for (int i = 0; i < 8; i++) sf.push_back(superframe(static_cast<uint8_t>(0x40 + i)));
    }
    ~Stream() { dvbdab_streamer_destroy(s); }
    // `frames` frames of the ensemble with this FIC; the subchannels in `subchs` carry DAB+ audio
    void run(const Fic& fic, const std::vector<int>& subchs, int frames) {
        for (int i = 0; i < frames; i++, frame++) {
            Bytes deti = {static_cast<uint8_t>(0x40 | (frame % 5000) / 250), static_cast<uint8_t>(frame % 250)};
            be32(deti, 1u << 22);
            Bytes f = fic.at(frame);
            deti.insert(deti.end(), f.begin(), f.end());
            Bytes tags;
            tag(tags, "*ptr", {'D', 'E', 'T', 'I', 0, 0, 0, 0});
            tag(tags, "deti", deti);
            for (size_t k = 0; k < subchs.size(); k++) {
                Bytes est = {static_cast<uint8_t>(subchs[k] << 2), 0, 0};
                const Bytes& sfr = sf[(frame / 5) % sf.size()];
                est.insert(est.end(), sfr.begin() + (frame % 5) * 72, sfr.begin() + (frame % 5) * 72 + 72);
                tag(tags, (std::string("est") + static_cast<char>(k + 1)).c_str(), est);
            }
            Bytes af = {'A', 'F'};
            be32(af, static_cast<uint32_t>(tags.size()));
            af.push_back(0);
            af.push_back(0);
            af.push_back(0x90);
            af.push_back('T');
            af.insert(af.end(), tags.begin(), tags.end());
            uint16_t c = crc16_ccitt_xor(af.data(), af.size());
            af.push_back(c >> 8);
            af.push_back(c & 0xFF);
            Bytes p(28 + af.size());
            size_t total = p.size(), ul = 8 + af.size();
            p[0] = 0x45;
            p[2] = total >> 8;
            p[3] = total & 0xFF;
            p[8] = 64;
            p[9] = 17;
            p[16] = 0xEF;
            p[17] = p[18] = p[19] = 1;
            uint32_t sum = 0;
            for (size_t k = 0; k < 20; k += 2) sum += (static_cast<uint32_t>(p[k]) << 8) | p[k + 1];
            while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
            uint16_t ck = static_cast<uint16_t>(~sum);
            p[10] = ck >> 8;
            p[11] = ck & 0xFF;
            p[22] = 5000 >> 8;
            p[23] = 5000 & 0xFF;
            p[24] = ul >> 8;
            p[25] = ul & 0xFF;
            std::memcpy(&p[28], af.data(), af.size());
            dvbdab_streamer_feed(s, p.data(), p.size());
            dvbdab_streamer_start_all(s);
        }
    }
};

// An ensemble of two services, tuned to and complete
struct Tuned {
    DABParser p;
    Fic fic;
    int n = 0;
    uint32_t revision = 0;   // as of the last run()

    Tuned() {
        fic.config = cat({ensemble_info(0x1234), fig0(1, cat({subch_eep(1, 18, 3), subch_eep(2, 18, 3)}))});
        fic.config2 = fig0(2, cat({service(0x1001, 1, true), service(0x1002, 2, true)}));
        fic.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One"), label(1, 0x1002, "Two")};
        run(60);
    }
    void run(int frames) {
        feed(p, fic, frames, n);
        changed = p.revision() - revision;
        revision = p.revision();
    }
    uint32_t changed = 0;    // how often the ensemble changed in the last run()
    DABService get(uint32_t sid) const {
        const DABService* s = find(p.get_ensemble(), sid);
        return s ? *s : DABService{};
    }
    // the time of the ensemble in seconds since 1970, -1 without one
    double time() const {
        int64_t ms = 0;
        return p.utc_now(ms) ? static_cast<double>(ms) / 1000 : -1;
    }
};

static Bytes other(Bytes fig0_) { fig0_[1] |= 0x40; return fig0_; }   // OE = 1 in a FIG 0

// FIG 0/10 of a time in seconds since 1970
static Bytes date_and_time(int64_t t, bool long_form) {
    const int mjd = 40587 + static_cast<int>(t / 86400), s = static_cast<int>(t % 86400), hh = s / 3600, mm = s / 60 % 60;
    Bytes b = {static_cast<uint8_t>(mjd >> 10), static_cast<uint8_t>(mjd >> 2),
               static_cast<uint8_t>((mjd & 3) << 6 | (long_form ? 0x08 : 0) | hh >> 2), static_cast<uint8_t>((hh & 3) << 6 | mm)};
    if (long_form) b.insert(b.end(), {static_cast<uint8_t>(s % 60 << 2), 0});
    return fig0(10, b);
}

// What does not concern this ensemble as it is now, and labels down to their last character
static void test_foreign_and_labels() {
    {
        Tuned t;
        const Bytes guide_12 = fig0(13, {0x10, 0x01, 0x01, 0x00, 0xE2, 0x0C, 0x3C});
        t.fic.labels.push_back(guide_12);
        t.run(20);
        check(t.get(0x1001).xpad_spi_type == 12, "a programme guide in the X-PAD on type 12");

        // Up to V1.4.1 of the standard: OE = 1 is for other ensembles and FM services
        Bytes ensemble = label(0, 0x4321, "Neighbour"), fm = label(1, 0x1001, "On FM");
        ensemble[1] |= 0x08;
        fm[1] |= 0x08;
        t.fic.labels.insert(t.fic.labels.end(), {ensemble, fm, other(fig0(13, {0x10, 0x01, 0x01, 0x00, 0xE2, 0x08, 0x3C})),
                                                 other(fig0(17, {0x10, 0x01, 0x00, 5}))});
        // the next configuration has no guide in the X-PAD of the service
        t.fic.labels.push_back(fig0(13, {0x10, 0x01, 0x01, 0x00, 0x42, 0x0C, 0x3C}, true));
        t.run(200);
        check(!t.changed && t.p.get_ensemble().eid == 0x1234 && t.p.get_ensemble().label == "Ensemble" &&
                  t.get(0x1001).label == "One" && !t.get(0x1001).pty && t.get(0x1001).xpad_spi_type == 12,
              "what is said about other ensembles and the next configuration does not count");
    }
    {
        // UCS-2: the second byte of U+0420 is that of a blank
        Tuned t;
        const auto ucs2 = [](const std::u16string& text) {
            std::string b;
            for (char16_t c : text) { b += static_cast<char>(c >> 8); b += static_cast<char>(c); }
            while (b.size() < 16) b += std::string("\0 ", 2);
            return b;
        };
        t.fic.labels = {label(0, 0x1234, std::string("Radio  Eins\0\0\0\0\0", 16)),
                        label(1, 0x1001, ucs2(u"\u0420\u0410\u0414\u0418\u041E \u0420"), 6), label(1, 0x1002, "")};
        t.run(20);
        check(t.get(0x1001).label == "\xD0\xA0\xD0\x90\xD0\x94\xD0\x98\xD0\x9E \xD0\xA0",
              "a label in UCS-2 is whole, whatever its last character is");
        check(t.p.get_ensemble().label == "Radio  Eins" && t.get(0x1002).label.empty(),
              "blanks and zero bytes after a label go, those in it stay");
    }
    {
        // the number of clusters had five bits up to V1.4.1
        Tuned t;
        t.fic.labels.push_back(fig0(18, {0x10, 0x01, 0x00, 0x02, 0x08, 1, 2, 3, 4, 5, 6, 7, 8, 0x10, 0x02, 0x00, 0x06, 0x01, 0x05}));
        t.run(20);
        check(t.get(0x1001).announcement_clusters.size() == 8 && t.get(0x1002).announcement_clusters == std::vector<uint8_t>{5} &&
                  t.get(0x1002).announcement_support == 0x0006,
              "announcement support in eight clusters, and the service after it");
    }
}

// The time of a sender that only gives hours and minutes
static void test_short_time() {
    Tuned t;
    const std::vector<Bytes> labels = t.fic.labels;
    const int64_t start = 1795046370;                       // 2026-11-18 23:59:30 UTC
    const int first = t.n;
    const auto now = [&] { return static_cast<double>(start) + (t.n - first) * 0.024; };
    double early = 0, wrong = 0;
    const auto seconds = [&](int count, bool long_form) {
        for (int i = 0; i < count; i++) {
            t.fic.labels = {date_and_time(static_cast<int64_t>(now() + 0.024), long_form)};
            t.run(1);
            t.fic.labels = labels;
            t.run(41);
            // (the FIG comes once a second: the minute is up to a second old when it changes)
            if (t.time() >= 0) wrong = std::max(wrong, std::abs(now() - t.time()));
            else early = now();
        }
    };
    seconds(27, false);
    check(t.time() < 0, "hours and minutes alone are no time yet");
    seconds(150, false);
    check(early > 0 && early < static_cast<double>(start) + 32 && wrong <= 1.02,
          "the time is known when the minute changes, and right from then on, also over midnight");
    // six minutes were lost: no guess at the second, the next change of the minute tells it
    const double before = t.time();
    t.fic.labels = {date_and_time(static_cast<int64_t>(before) + 360, false)};
    t.run(30);
    check(std::abs(t.time() - before - 0.72) < 0.01, "a minute that does not follow the last one does not tell when it began");
    t.fic.labels = {date_and_time(static_cast<int64_t>(before) + 420, false)};
    t.run(1);
    check(static_cast<int64_t>(t.time()) % 60 == 0 && t.time() > before + 300, "the one after it is");
    t.fic.labels = {date_and_time(start, true)};
    t.run(1);
    t.fic.labels = {date_and_time(start + 60, false), date_and_time(start + 120, false)};
    t.run(10);
    check(std::abs(t.time() - static_cast<double>(start) - 0.24) < 0.01, "the long form counts at once and takes precedence over the short one");
}

// What the FIC used to say about a service and no longer does
static void test_said_no_more() {
    Tuned t;
    const std::vector<Bytes> labels = t.fic.labels;
    const Bytes language = fig0(5, {0x01, 0x09}), fixed_type = fig0(17, {0x10, 0x01, 0x00, 10}),
                type_now = fig0(17, {0x10, 0x01, 0x80, 1}), announcements = fig0(18, {0x10, 0x01, 0x00, 0x02, 0x01, 0x05}),
                guide = fig0(13, {0x10, 0x01, 0x01, 0x00, 0xE2, 0x08, 0x3C});
    const auto all = [](const DABService& s) {
        return s.language == 0x09 && s.pty == 10 && s.announcement_support == 0x0002 && s.xpad_spi_type == 8;
    };
    t.fic.labels.insert(t.fic.labels.end(), {language, fixed_type, announcements, guide});
    t.run(20);
    check(all(t.get(0x1001)), "language, programme type, announcement support and guide of a service");
    // each of them only every five seconds, much less often than the standard asks for
    for (int i = 0; i < 6; i++) {
        t.fic.labels = {cat({language, fixed_type}), cat({announcements, guide})};
        t.run(2);
        if (t.changed) break;
        t.fic.labels = labels;
        t.run(208);
        if (t.changed) break;
    }
    check(!t.changed && all(t.get(0x1001)), "they stay while they are repeated");

    t.fic.labels = labels;
    t.fic.labels.push_back(type_now);
    t.run(250);
    check(!t.changed && all(t.get(0x1001)), "and for some seconds after the last time");
    t.run(200);
    const DABService s = t.get(0x1001);
    check(s.pty == 1 && !s.language && !s.announcement_support && s.announcement_clusters.empty() && !s.xpad_spi_type && s.label == "One",
          "then only what is still sent counts: the dynamic programme type instead of the static one");
    check(t.changed && t.changed <= 4, "the ensemble reports that it has changed");

    // the subchannel goes to another service
    t.fic.labels.push_back(language);
    t.run(10);
    check(t.get(0x1001).language == 0x09, "a language again");
    t.fic.labels = {labels[0], label(1, 0x1003, "Three"), labels[2]};
    t.fic.config2 = fig0(2, cat({service(0x1003, 1, true), service(0x1002, 2, true)}));
    t.run(600);
    check(t.get(0x1003).label == "Three" && !t.get(0x1003).language && !find(t.p.get_ensemble(), 0x1001),
          "a service does not inherit the language of the one that had its subchannel before");
}

// Audio under access control is not for a receiver without it
static void test_access_control() {
    Bytes scrambled = service(0x1002, 2, true);
    scrambled.back() |= 0x01;   // CA flag of the component
    {
        DABParser p;
        Fic fic;
        fic.config = cat({ensemble_info(0x1234), fig0(1, cat({subch_eep(1, 18, 3), subch_eep(2, 18, 3)}))});
        fic.config2 = fig0(2, cat({service(0x1001, 1, true), scrambled}));
        fic.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One"), label(1, 0x1002, "Two")};
        int n = 0;
        feed(p, fic, 60, n);
        check(p.is_complete() && find(p.get_ensemble(), 0x1001) && !find(p.get_ensemble(), 0x1002),
              "a service with audio under access control is not listed, and nobody waits for it");
    }
    {
        Tuned t;
        t.fic.config2 = fig0(2, cat({service(0x1001, 1, true), scrambled}));
        t.run(600);
        check(t.p.get_ensemble().services.size() == 1 && find(t.p.get_ensemble(), 0x1001),
              "one that changes to access control goes");
        t.fic.config2 = fig0(2, cat({service(0x1001, 1, true), service(0x1002, 2, true)}));
        t.run(20);
        check(t.p.get_ensemble().services.size() == 2 && t.get(0x1002).label == "Two", "and is back when it is free again");
    }
}

int main() {
    set_log_callback([](LogLevel, const char*, const char*) {});

    test_foreign_and_labels();
    test_short_time();
    test_said_no_more();
    test_access_control();

    check(dvbdab_version() == (DVBDAB_VERSION_MAJOR << 16 | DVBDAB_VERSION_MINOR << 8 | DVBDAB_VERSION_PATCH) &&
              std::string(dvbdab_version_string()) == std::to_string(DVBDAB_VERSION_MAJOR) + "." +
                                                          std::to_string(DVBDAB_VERSION_MINOR) + "." +
                                                          std::to_string(DVBDAB_VERSION_PATCH),
          "the library says the version of its header");

    {
        // bitrates: UEP by table 8, EEP of both sets
        DABParser p;
        Fic fic;
        fic.config = cat({ensemble_info(0x1234),
                          fig0(1, cat({subch_uep(1, 35), subch_eep(2, 18, 3), subch_eep(3, 27, 1, true)}))});
        fic.config2 = fig0(2, cat({service(0x1001, 1, false), service(0x1002, 2, true), service(0x1003, 3, true)}));
        fic.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One"), label(1, 0x1002, "Two"),
                      label(1, 0x1003, "\x8F", 0)};
        int n = 0;
        feed(p, fic, 60, n);
        const DABEnsemble& e = p.get_ensemble();
        const DABService *a = find(e, 0x1001), *b = find(e, 0x1002), *c = find(e, 0x1003);
        check(p.is_complete() && a && b && c, "an ensemble of three services is complete");
        check(a && a->bitrate == 128 && !a->dabplus && a->subchannel_size == 96 && a->protection_level == 3,
              "UEP table index 35 is 128 kbit/s at level 3 in 96 capacity units");
        check(b && b->bitrate == 24 && b->dabplus, "EEP 3-A with 18 capacity units is 24 kbit/s");
        check(c && c->bitrate == 32, "EEP 1-B with 27 capacity units is 32 kbit/s");
        check(c && c->label == "\xC5\xB8", "a label in the DAB character set (0x8F is Y with diaeresis)");
    }
    {
        // announcements: who supports them (FIG 0/18) and which are on
        // (FIG 0/19); the programme guide in the X-PAD of a service (FIG 0/13)
        DABParser p;
        Fic fic;
        fic.config = cat({ensemble_info(0x1234), fig0(1, cat({subch_eep(1, 18, 3), subch_eep(2, 18, 3), subch_eep(3, 18, 3)}))});
        fic.config2 = fig0(2, cat({service(0x1001, 1, true), service(0x1002, 2, true), service(0x1003, 3, true)}));
        // 0x1001: road traffic, cluster 5; 0x1002: road traffic and news, clusters 5 and 7
        Bytes support = fig0(18, {0x10, 0x01, 0x00, 0x02, 0x01, 0x05, 0x10, 0x02, 0x00, 0x12, 0x02, 0x05, 0x07});
        // FIG 0/13: 0x1001 the slideshow (X-PAD type 12) and the programme guide in data groups on X-PAD
        // type 8 (DSCTy 60, MOT); 0x1003 a programme guide with conditional access (not taken)
        Bytes apps = fig0(13, {0x10, 0x01, 0x02, 0x00, 0x42, 0x0C, 0x3C, 0x00, 0xE2, 0x08, 0x3C,
                               0x10, 0x03, 0x01, 0x00, 0xE2, 0x88, 0x3C});
        auto switching = [](uint8_t cluster, uint16_t asw, int subch) {
            return fig0(19, {cluster, static_cast<uint8_t>(asw >> 8), static_cast<uint8_t>(asw),
                             static_cast<uint8_t>(0x80 | subch)});
        };
        fic.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One"), label(1, 0x1002, "Two"),
                      label(1, 0x1003, "Three"), support, apps};
        int n = 0;
        feed(p, fic, 70, n);
        const DABEnsemble& e = p.get_ensemble();
        const DABService *a = find(e, 0x1001), *b = find(e, 0x1002), *c = find(e, 0x1003);
        check(a && a->announcement_support == 0x0002 && a->announcement_clusters == Bytes{5} && b &&
                  b->announcement_support == 0x0012 && b->announcement_clusters == Bytes({5, 7}) && c &&
                  c->announcement_support == 0 && c->announcement_clusters.empty(),
              "FIG 0/18: the announcement types and clusters of each service");
        check(a && a->xpad_spi_type == 8 && c && c->xpad_spi_type == 0,
              "FIG 0/13: the X-PAD application type of the programme guide, none with conditional access");
        uint32_t r0 = p.announcement_revision();
        check(p.announcements().empty(), "no announcement before FIG 0/19");
        fic.labels.push_back(switching(5, 0x0002, 1));
        feed(p, fic, 30, n);
        auto on = p.announcements();
        check(on.size() == 1 && on[0].cluster == 5 && on[0].types == 0x0002 && on[0].subchannel_id == 1 &&
                  p.announcement_revision() != r0,
              "FIG 0/19: a traffic announcement on subchannel 1 for cluster 5");
        uint32_t r1 = p.announcement_revision();
        feed(p, fic, 30, n);
        check(p.announcement_revision() == r1, "repeated, it is no change");
        fic.labels.back() = switching(5, 0, 1);
        feed(p, fic, 10, n);
        check(p.announcements().empty() && p.announcement_revision() != r1, "ASw all zero ends it");
        fic.labels.back() = switching(5, 0x0002, 1);
        feed(p, fic, 10, n);
        fic.labels.pop_back();
        feed(p, fic, 200, n);
        check(p.announcements().size() == 1, "one that is not repeated is still on for 5 s");
        feed(p, fic, 20, n);
        check(p.announcements().empty(), "and over after that (its end may be lost)");
        // before V2.1.1 the bit after the New flag was the Region flag, a region byte after it
        fic.labels.push_back(fig0(19, {0x07, 0x00, 0x10, 0xC2, 0x11, 0x05, 0x00, 0x02, 0x81}));
        feed(p, fic, 10, n);
        on = p.announcements();
        check(on.size() == 2 && on[0].cluster == 5 && on[0].subchannel_id == 1 && on[1].cluster == 7 &&
                  on[1].types == 0x0010 && on[1].subchannel_id == 2,
              "an entry with the Region flag of the older versions: its region byte is skipped");
    }
    {
        // language, programme type, country and time of the FIC
        DABParser p;
        Fic fic;
        fic.config = cat({ensemble_info(0x1234), fig0(1, cat({subch_eep(1, 18, 3), subch_eep(2, 18, 3)})),
                          fig0(2, cat({service(0x1001, 1, true), service(0x1002, 2, true)}))});
        const int64_t t = 1795000000;                       // 2026-11-18 11:06:40 UTC
        const int mjd = 40587 + static_cast<int>(t / 86400), hh = 11, mm = 6, ss = 40, ms = 123;
        Bytes time_long = {static_cast<uint8_t>(mjd >> 10), static_cast<uint8_t>(mjd >> 2),
                           static_cast<uint8_t>((mjd & 3) << 6 | 0x08 | hh >> 2), static_cast<uint8_t>((hh & 3) << 6 | mm),
                           static_cast<uint8_t>(ss << 2 | ms >> 8), static_cast<uint8_t>(ms & 0xFF)};
        Bytes time_short = {time_long[0], time_long[1], static_cast<uint8_t>((mjd & 3) << 6 | 0 >> 2), 0};  // 00:00
        Bytes time_bad = time_long;
        time_bad[2] = static_cast<uint8_t>((mjd & 3) << 6 | 0x08 | 25 >> 2);                               // 25 h
        time_bad[3] = static_cast<uint8_t>((25 & 3) << 6 | mm);
        Bytes other_ensemble = {4, 0x40 | 17, 0x10, 0x01, 0x00, 5};   // FIG 0/17 with OE: of another ensemble
        fic.labels = {
            label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One"), label(1, 0x1002, "Two"),
            // FIG 0/5: a long form entry (skipped), subchannel 1 German, subchannel 2 Norwegian
            fig0(5, {0x80, 0x01, 0x09, 0x01, 0x08, 0x02, 0x1E}),
            // FIG 0/17: 0x1001 static Pop Music with language and coarse code, 0x1002 dynamic News
            cat({fig0(17, {0x10, 0x01, 0x30, 0x08, 10, 0x00, 0x10, 0x02, 0x80, 1}), other_ensemble}),
            // FIG 0/9: LTO +1 h, ECC 0xE0, international table 1
            fig0(9, {0x02, 0xE0, 0x01}),
            fig0(10, time_long),
        };
        int n = 0;
        int64_t ms_got = 0, frame = -1;
        check(!p.utc(ms_got, frame), "no time before the ensemble sent one");
        feed(p, fic, 70, n);
        const DABEnsemble& e = p.get_ensemble();
        const DABService *a = find(e, 0x1001), *b = find(e, 0x1002);
        check(a && a->language == 0x08 && std::string(dabLanguageIso639(a->language)) == "ger" &&
                  b && b->language == 0x1E && std::string(dabLanguageIso639(b->language)) == "nor",
              "FIG 0/5: the language of each service, the long form skipped");
        check(a && a->pty == 10 && b && b->pty == 1,
              "FIG 0/17: static and dynamic programme type, not the one of another ensemble");
        check(e.has_country && e.lto_half_hours == 2 && e.ecc == 0xE0 && e.international_table == 1,
              "FIG 0/9: LTO, ECC and international table");
        check(p.utc(ms_got, frame) && ms_got == t * 1000 + ms && frame > 0 && frame <= p.frames(),
              "FIG 0/10: date and time in the long form");
        fic.labels = {fig0(10, time_short), fig0(10, time_bad)};
        feed(p, fic, 10, n);
        check(p.utc(ms_got, frame) && ms_got == t * 1000 + ms, "a short form or an impossible time does not replace it");
        // a negative LTO
        fic.labels = {fig0(9, {0x2A, 0xE0, 0x01})};
        feed(p, fic, 10, n);
        check(p.get_ensemble().lto_half_hours == -10, "FIG 0/9: an LTO of minus five hours");

        check(std::string(dabLanguageIso639(0x7F)) == "amh" && std::string(dabLanguageIso639(0x45)) == "zul" &&
                  std::string(dabLanguageIso639(0x56)) == "rus" && std::string(dabLanguageIso639(0x2B)) == "wln" &&
                  !*dabLanguageIso639(0x00) && !*dabLanguageIso639(0x2C) && !*dabLanguageIso639(0x44) &&
                  !*dabLanguageIso639(0xFF),
              "language codes: both tables, nothing for codes without a meaning");
        check(dabPtyToDvbContent(4, 1) == 0x40 && dabPtyToDvbContent(14, 1) == 0x62 && dabPtyToDvbContent(4, 2) == 0 &&
                  dabPtyToDvbContent(0, 1) == 0 && dabPtyToDvbContent(31, 1) == 0,
              "programme types as DVB content, of the international table 1 only");
    }
    {
        // a data service and a service whose subchannel never comes do not keep the others waiting
        DABParser p;
        Fic fic;
        fic.config = cat({ensemble_info(0x1234), fig0(1, cat({subch_eep(1, 18, 3), subch_eep(2, 18, 3)}))});
        fic.config2 = fig0(2, cat({service(0x1001, 1, true), service(0x2000, 2, false, true), service(0x1009, 9, true)}));
        fic.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One")};
        int n = 0;
        feed(p, fic, 240, n);
        check(!p.is_basic_ready(), "a service without its subchannel is waited for at first");
        feed(p, fic, 60, n);
        const DABEnsemble& e = p.get_ensemble();
        check(p.is_basic_ready() && find(e, 0x1001) && !find(e, 0x2000) && !find(e, 0x1009),
              "then the ensemble is ready with the audio services that are whole");
    }
    {
        // a service without a label: complete after a while, the label can still come
        DABParser p;
        Fic fic;
        fic.config = cat({ensemble_info(0x1234), fig0(1, cat({subch_eep(1, 18, 3), subch_eep(2, 18, 3)})),
                          fig0(2, cat({service(0x1001, 1, true), service(0x1002, 2, true)}))});
        fic.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One")};
        int n = 0;
        feed(p, fic, 100, n);
        check(p.is_basic_ready() && !p.is_complete(), "without the label of a service the ensemble is not complete at once");
        feed(p, fic, 250, n);
        check(p.is_complete() && find(p.get_ensemble(), 0x1002) && find(p.get_ensemble(), 0x1002)->label.empty(),
              "but after a while it is, the service without a name");
        uint32_t rev = p.revision();
        fic.labels.push_back(label(1, 0x1002, "Two"));
        feed(p, fic, 20, n);
        check(p.revision() != rev && find(p.get_ensemble(), 0x1002)->label == "Two", "a label that comes late is a change");
    }
    {
        // a reconfiguration, seen at the parser
        DABParser p;
        Fic fic;
        fic.config = cat({ensemble_info(0x1234), fig0(1, cat({subch_eep(1, 18, 3)})), fig0(2, service(0x1001, 1, true))});
        fic.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One")};
        int n = 0;
        feed(p, fic, 60, n);
        uint32_t rev = p.revision();
        check(p.is_complete() && p.get_ensemble().services.size() == 1, "one service to begin with");

        // the next configuration is announced: nothing changes yet
        Fic announce = fic;
        announce.labels.push_back(cat({fig0(1, subch_eep(2, 18, 3), true), fig0(2, service(0x1002, 2, true), true)}));
        feed(p, announce, 100, n);
        check(p.revision() == rev && p.get_ensemble().services.size() == 1, "the next configuration (C/N = 1) is not the current one");

        // it is there: a second service, the first on another subchannel
        Fic next;
        next.config = cat({ensemble_info(0x1234), fig0(1, cat({subch_eep(3, 18, 3), subch_eep(2, 18, 3)})),
                           fig0(2, cat({service(0x1001, 3, true), service(0x1002, 2, true)}))});
        next.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One"), label(1, 0x1002, "Two")};
        feed(p, next, 30, n);
        const DABService* a = find(p.get_ensemble(), 0x1001);
        check(p.revision() != rev && p.get_ensemble().services.size() == 2 && a && a->subchannel_id == 3,
              "after the reconfiguration: the new service, the old one on its new subchannel");

        // a service leaves
        Fic less;
        less.config = cat({ensemble_info(0x1234), fig0(1, subch_eep(2, 18, 3)), fig0(2, service(0x1002, 2, true))});
        less.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1002, "Two")};
        feed(p, less, 300, n);
        check(find(p.get_ensemble(), 0x1001) != nullptr, "a service that is no longer sent stays for some seconds");
        feed(p, less, 260, n);
        check(!find(p.get_ensemble(), 0x1001) && find(p.get_ensemble(), 0x1002), "and is gone after 12 s");
    }
    {
        // ETI frames as ETI-NA and TS NI give them: judged by their CRCs
        EnsembleManager m;
        int frames = 0, lost = 0;
        m.setEtiExCallback([&](const StreamKey&, const uint8_t*, size_t, uint16_t, uint64_t invalid) {
            frames++;
            if (invalid == ~uint64_t(0)) lost++;
        });
        Fic fic;
        fic.config = cat({ensemble_info(0x1234), fig0(1, subch_eep(1, 18, 3)), fig0(2, service(0x1001, 1, true))});
        fic.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One")};
        bool all_taken = true;
        for (int n = 0; n < 60; n++) {
            Bytes f = eti_frame(n, fic.at(n));
            all_taken &= m.processEtiFrame(1000, f.data(), f.size()) == 0;
        }
        check(all_taken && frames == 60 && lost == 0, "ETI frames with right CRCs are taken");
        Bytes f = eti_frame(60, fic.at(60));
        f[5] ^= 0x01;
        check(m.processEtiFrame(1000, f.data(), f.size()) == 1 && frames == 60, "a frame with a damaged header is dropped");
        f = eti_frame(61, fic.at(61));
        f[40] ^= 0x10;
        check(m.processEtiFrame(1000, f.data(), f.size()) == 2 && frames == 61 && lost == 1,
              "a frame with damaged data goes on with its subchannels as lost");
        Bytes cut(f.begin(), f.begin() + 100);
        check(m.processEtiFrame(1000, cut.data(), cut.size()) == 1, "and a frame that ends before its data is dropped");
    }
    {
        // the same through a streamer: PAT and SDT follow
        Stream st;
        Fic fic;
        fic.config = cat({ensemble_info(0x1234), fig0(1, subch_eep(1, 18, 3)), fig0(2, service(0x1001, 1, true))});
        fic.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One")};
        st.run(fic, {1}, 150);
        check(st.out.programs == std::set<uint16_t>{0x1001} && st.out.names[0x1001] == "One",
              "a streamer: the PAT and SDT of an ensemble with one service");
        int v = st.out.pat_changes;

        Fic two;
        two.config = cat({ensemble_info(0x1234), fig0(1, cat({subch_eep(1, 18, 3), subch_eep(2, 18, 3)})),
                          fig0(2, cat({service(0x1001, 1, true), service(0x1002, 2, true)}))});
        two.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One again"), label(1, 0x1002, "Two")};
        st.run(two, {1, 2}, 150);
        {
            // the C structures: a label of 16 letters outside ASCII is whole
            Fic uml = two;
            uml.labels[1] = label(1, 0x1001, std::string(16, '\x91'));
            Stream s2;
            s2.run(uml, {1, 2}, 150);
            dvbdab_ensemble_t* e = dvbdab_streamer_get_ensemble(s2.s);
            std::string got;
            for (int i = 0; e && i < e->service_count; i++)
                if (e->services[i].sid == 0x1001) got = e->services[i].label;
            std::string want;
            for (int i = 0; i < 16; i++) want += "\xC3\xA4";
            check(got == want, "a label of 16 umlauts is whole in the C structure (32 bytes of UTF-8)");
            dvbdab_streamer_free_ensemble(e);
        }
        {
            // the C structures: language, programme type, country, and the time of the ensemble
            Fic info = two;
            const int64_t t = 1795000000;
            const int mjd = 40587 + static_cast<int>(t / 86400), hh = 11, mm = 6, ss = 40;
            info.labels.push_back(fig0(5, {0x01, 0x1E}));
            info.labels.push_back(fig0(17, {0x10, 0x01, 0x00, 14}));
            info.labels.push_back(fig0(9, {0x02, 0xE2, 0x01}));
            info.labels.push_back(fig0(10, {static_cast<uint8_t>(mjd >> 10), static_cast<uint8_t>(mjd >> 2),
                                            static_cast<uint8_t>((mjd & 3) << 6 | 0x08 | hh >> 2),
                                            static_cast<uint8_t>((hh & 3) << 6 | mm), static_cast<uint8_t>(ss << 2), 0}));
            Stream s3;
            int64_t ms = 0;
            check(dvbdab_streamer_get_time(s3.s, &ms) == 0, "a streamer has no time before its ensemble sent one");
            s3.run(info, {1, 2}, 200);
            dvbdab_ensemble_t* e = dvbdab_streamer_get_ensemble(s3.s);
            bool one = false, two_ok = false;
            for (int i = 0; e && i < e->service_count; i++) {
                const dvbdab_service_t& sv = e->services[i];
                if (sv.sid == 0x1001) one = std::string(sv.language) == "nor" && sv.pty == 14;
                if (sv.sid == 0x1002) two_ok = std::string(sv.language).empty() && sv.pty == 0;
            }
            check(one && two_ok, "the C structures have language and programme type of a service, nothing where none came");
            check(e && e->has_country && e->ecc == 0xE2 && e->lto_half_hours == 2 && e->international_table == 1,
                  "and country, LTO and international table of the ensemble");
            // 200 frames of 24 ms were fed; the time came with one of the last seven
            check(dvbdab_streamer_get_time(s3.s, &ms) == 1 && ms >= t * 1000 && ms < t * 1000 + 7 * 24,
                  "the time of the ensemble goes on with the frames");
            dvbdab_streamer_free_ensemble(e);

            // statistics: what came, what was lost
            dvbdab_stats_t st;
            dvbdab_service_stats_t sv;
            check(dvbdab_streamer_get_stats(s3.s, &st, sizeof(st)) == 0 && st.services == 2 && st.services_started == 2 &&
                      st.eti_frames > 100 && st.eti_frames <= 200 && st.eti_frames_lost == 0 && st.ts_packets > 0 &&
                      st.ts_packets == s3.out.packets && st.edi_partial_frames == 0,
                  "statistics of a streamer: frames, services, TS packets");
            check(dvbdab_streamer_get_service_stats(s3.s, 1, &sv, sizeof(sv)) == 0 && sv.dabplus == 1 && sv.started == 1 &&
                      sv.output == DVBDAB_OUT_ADTS && sv.transcoding == 0 && sv.frames > 100 && sv.audio_units > 0 &&
                      sv.crc_errors == 0,
                  "statistics of a service: frames and AUs of a DAB+ service");
            check(dvbdab_streamer_get_service_stats(s3.s, 9, &sv, sizeof(sv)) == -1 &&
                      dvbdab_streamer_get_service_stats(s3.s, 64, &sv, sizeof(sv)) == -1,
                  "no statistics for a subchannel no service has");
            uint64_t before = st.eti_frames;
            s3.frame += 3;   // three frames never come
            s3.run(info, {1, 2}, 50);
            check(dvbdab_streamer_get_stats(s3.s, &st, sizeof(st)) == 0 && st.eti_frames_lost == 3 &&
                      st.eti_frames == before + 50,
                  "three frames that never came are counted as lost");
            // a caller built with a shorter structure gets what fits
            uint64_t two[3] = {0, 0, 0x1122334455667788ull};
            check(dvbdab_streamer_get_stats(s3.s, reinterpret_cast<dvbdab_stats_t*>(two), 2 * sizeof(uint64_t)) == 0 &&
                      two[0] == st.eti_frames && two[1] == 3 && two[2] == 0x1122334455667788ull,
                  "a shorter structure of the caller is filled as far as it goes");
        }
        check(st.out.programs == (std::set<uint16_t>{0x1001, 0x1002}) && st.out.pat_changes > v,
              "a service that comes while the stream runs is in a new version of the PAT");
        check(st.out.names[0x1001] == "One again" && st.out.names[0x1002] == "Two", "and the SDT has its name and the changed one");

        Fic one;
        one.config = cat({ensemble_info(0x1234), fig0(1, subch_eep(2, 18, 3)), fig0(2, service(0x1002, 2, true))});
        one.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1002, "Two")};
        st.run(one, {2}, 700);
        check(st.out.programs == std::set<uint16_t>{0x1002}, "a service that left is no longer in the PAT");
    }
    {
        // traffic announcements through a streamer: TP and TA in the RDS of
        // the services (UECP MEC 0x03 in a frame: length 4, element, DSN, PSN, flags)
        Fic fic;
        fic.config = cat({ensemble_info(0x1234), fig0(1, cat({subch_eep(1, 18, 3), subch_eep(2, 18, 3)})),
                          fig0(2, cat({service(0x1001, 1, true), service(0x1002, 2, true)}))});
        // both in cluster 5 for road traffic
        fic.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One"), label(1, 0x1002, "Two"),
                      fig0(18, {0x10, 0x01, 0x00, 0x02, 0x01, 0x05, 0x10, 0x02, 0x00, 0x02, 0x01, 0x05})};
        Stream st;
        st.run(fic, {1, 2}, 300);
        auto has = [&](uint16_t pid, uint8_t flags, size_t from) {
            const Bytes want = {0x04, 0x03, 0x00, 0x00, flags};
            const Bytes& r = st.out.rds[pid];
            return from <= r.size() && std::search(r.begin() + static_cast<std::ptrdiff_t>(from), r.end(), want.begin(),
                                                   want.end()) != r.end();
        };
        check(has(0x1101, 0x02, 0) && has(0x1102, 0x02, 0) && !has(0x1101, 0x03, 0),
              "a streamer: TP in the RDS of the services that support traffic announcements");
        const Bytes group14b = {0x24, 0x1D};
        check(std::search(st.out.rds[0x1101].begin(), st.out.rds[0x1101].end(), group14b.begin(), group14b.end()) ==
                  st.out.rds[0x1101].end(),
              "no group 14B without an announcement");
        size_t m1 = st.out.rds[0x1101].size(), m2 = st.out.rds[0x1102].size();
        // a traffic announcement for cluster 5 in the audio of 0x1002 (subchannel 2)
        fic.labels.push_back(fig0(19, {0x05, 0x00, 0x02, 0x82}));
        st.run(fic, {1, 2}, 100);
        check(has(0x1102, 0x03, m2) && !has(0x1101, 0x03, m1),
              "TA in the RDS of the service whose audio carries the announcement, not in the other");
        m2 = st.out.rds[0x1102].size();
        fic.labels.back() = fig0(19, {0x05, 0x00, 0x00, 0x02});
        st.run(fic, {1, 2}, 100);
        check(has(0x1102, 0x02, m2), "and TP alone again at its end");

        // the other service of the cluster: group 14B (EON) with the PI of
        // the one that carries it and TA(ON) (free-format group, MEC 0x24:
        // type 14B, TP(ON) and TA(ON), PI of this one, PI(ON))
        auto eon = [&](uint16_t pid, bool ta_on, size_t from) {
            const Bytes want = {0x07, 0x24, 0x1D, static_cast<uint8_t>(ta_on ? 0x18 : 0x10), 0x10, 0x01, 0x10, 0x02};
            const Bytes& r = st.out.rds[pid];
            return from <= r.size() && std::search(r.begin() + static_cast<std::ptrdiff_t>(from), r.end(), want.begin(),
                                                   want.end()) != r.end();
        };
        m1 = st.out.rds[0x1101].size();
        m2 = st.out.rds[0x1102].size();
        fic.labels.back() = fig0(19, {0x05, 0x00, 0x02, 0x82});
        st.run(fic, {1, 2}, 100);
        check(eon(0x1101, true, m1) && !eon(0x1102, true, m2) && !has(0x1101, 0x03, m1),
              "an announcement carried by another service of the cluster: group 14B with its PI and TA(ON), no TA");
        m1 = st.out.rds[0x1101].size();
        fic.labels.back() = fig0(19, {0x05, 0x00, 0x00, 0x02});
        st.run(fic, {1, 2}, 100);
        size_t m1b = st.out.rds[0x1101].size();
        check(eon(0x1101, false, m1) && !eon(0x1101, true, m1), "at its end group 14B with TA(ON) off");
        st.run(fic, {1, 2}, 300);
        check(!eon(0x1101, false, m1b), "and that only once");
    }

    for (int first = 0; first < 2; first++) {
        // two services share a subchannel (variants of a station), one of them
        // moves to one of its own and comes back: the sound goes on for both
        const uint16_t stays = first ? 0x1002 : 0x1001, moves = first ? 0x1001 : 0x1002;
        const std::string who = first ? " (the first of them moves)" : " (the second of them moves)";
        Fic shared;
        shared.config = cat({ensemble_info(0x1234), fig0(1, cat({subch_eep(1, 18, 3), subch_eep(2, 18, 3)}))});
        shared.config2 = fig0(2, cat({service(0x1001, 1, true), service(0x1002, 1, true)}));
        shared.labels = {label(0, 0x1234, "Ensemble"), label(1, 0x1001, "One"), label(1, 0x1002, "Two")};
        Fic split = shared;
        split.config2 = fig0(2, cat({service(stays, 1, true), service(moves, 2, true)}));
        Stream st;
        auto units = [&](int subch) -> uint64_t {
            dvbdab_service_stats_t v;
            return dvbdab_streamer_get_service_stats(st.s, static_cast<uint8_t>(subch), &v, sizeof(v)) ? 0
                                                                                                       : v.audio_units;
        };
        st.run(shared, {1, 2}, 250);
        const uint64_t both = units(1);
        check(both > 100 && st.out.programs.size() == 2, ("two services on one subchannel" + who).c_str());
        st.run(split, {1, 2}, 250);
        const uint64_t one = units(1), two = units(2);
        st.run(split, {1, 2}, 250);
        check(units(1) >= one + 140 && units(2) >= two + 140, ("apart, each has its sound" + who).c_str());
        check(one > both, ("the decoder of the one that stays goes on" + who).c_str());
        check(st.out.cc_errors == 0, ("no continuity error when a service leaves the subchannel" + who).c_str());
        st.run(shared, {1, 2}, 250);
        const uint64_t again = units(1);
        st.run(shared, {1, 2}, 250);
        check(units(1) >= again + 140 && again > one, ("together again, the sound goes on" + who).c_str());
        check(st.out.cc_errors == 0, ("nor when one comes to it" + who).c_str());
        check(st.out.pmt[0x1001] == st.out.pmt[0x1002] && !st.out.pmt[0x1001].empty(),
              ("the PMT of both say the same of the audio they share" + who).c_str());
    }

    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
