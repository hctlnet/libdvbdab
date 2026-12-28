// Tests for the TS the library puts out: ETI frames with DAB (MPEG Layer II)
// services through the stream processor, and the result through a small TS
// checker - sync bytes, continuity counters, the CRC-32 and size of every
// section, PTS in order - and the programme guide: its period, what is
// dropped from it. Synthetic frames, no capture needed.

#include "../src/output/dab_stream_processor.hpp"
#include "../src/output/aac_transcoder.hpp"
#include "../src/dab_tables.hpp"
#include "../src/utils/crc_utils.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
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

// ---- a small TS checker ----

struct Checker {
    size_t packets = 0, bad_sync = 0, cc_errors = 0, bad_crc = 0, sections = 0, pts_back = 0;
    std::map<uint16_t, int> cc;
    std::map<uint16_t, std::vector<uint8_t>> sec;     // per PSI PID: the bytes of sections being collected
    std::map<uint16_t, size_t> max_section;           // per PID
    std::map<uint16_t, int64_t> last_pts;
    std::map<uint16_t, size_t> pes;
    // per audio PID: PES without a PCR, the smallest PTS - PCR, the longest time between two PCRs
    std::map<uint16_t, size_t> pes_without_pcr;
    std::map<uint16_t, int64_t> last_pcr, min_lead, max_pcr_gap;
    std::map<uint16_t, std::set<uint16_t>> event_ids;      // per service
    std::map<uint16_t, std::set<std::string>> event_texts; // per service: the descriptors of its events
    std::set<uint16_t> sdt_services;
    size_t sdt_sections = 0;
    // EIT: per service the events seen (start time bytes), and how often its section 0 came
    std::map<uint16_t, std::set<std::vector<uint8_t>>> events;
    std::map<uint16_t, size_t> eit_passes;
    // EIT present/following: per service and section (0 present, 1 following) the event id (-1: none)
    // and running status of the last one seen, the versions seen; SDT: the two EIT flags of a service
    std::map<uint16_t, std::map<int, int>> pf_event, pf_running;
    std::map<uint16_t, std::set<int>> pf_versions;
    std::map<uint16_t, int> sdt_eit_flags;

    static bool psi(uint16_t pid) { return pid < 0x20 || (pid >= 0x100 && pid < 0x200); }

    void section(uint16_t pid, const uint8_t* s, size_t n) {
        sections++;
        if (n > max_section[pid]) max_section[pid] = n;
        uint32_t crc = 0xFFFFFFFF;
        for (size_t i = 0; i < n; i++) crc = (crc << 8) ^ dvb_crc32_table[((crc >> 24) ^ s[i]) & 0xFF];
        if (crc != 0 && pid != 0x14) bad_crc++;   // (a TDT has no CRC)
        if (pid == 0x12 && n >= 18 && s[0] == 0x4E) {
            uint16_t sid = static_cast<uint16_t>(s[3] << 8 | s[4]);
            pf_versions[sid].insert((s[5] >> 1) & 0x1F);
            bool event = 14 + 12 <= n - 4;
            pf_event[sid][s[6]] = event ? (s[14] << 8 | s[15]) : -1;
            pf_running[sid][s[6]] = event ? s[14 + 10] >> 5 : -1;
        }
        if (pid == 0x12 && n >= 18 && s[0] == 0x50) {
            uint16_t sid = static_cast<uint16_t>(s[3] << 8 | s[4]);
            if (s[6] == 0) eit_passes[sid]++;
            for (size_t p = 14; p + 12 <= n - 4;) {
                size_t dl = static_cast<size_t>((s[p + 10] & 0x0F) << 8 | s[p + 11]);
                events[sid].insert(std::vector<uint8_t>(s + p + 2, s + p + 7));
                event_ids[sid].insert(static_cast<uint16_t>(s[p] << 8 | s[p + 1]));
                if (p + 12 + dl <= n - 4) event_texts[sid].insert(std::string(s + p + 12, s + p + 12 + dl));
                p += 12 + dl;
            }
        }
        if (pid == 0x11 && n >= 15 && s[0] == 0x42) {
            if (s[6] == 0) sdt_sections = static_cast<size_t>(s[7]) + 1;
            for (size_t p = 11; p + 5 <= n - 4;) {
                sdt_services.insert(static_cast<uint16_t>(s[p] << 8 | s[p + 1]));
                sdt_eit_flags[static_cast<uint16_t>(s[p] << 8 | s[p + 1])] = s[p + 2] & 0x03;
                p += 5 + static_cast<size_t>((s[p + 3] & 0x0F) << 8 | s[p + 4]);
            }
        }
    }

    void drain(uint16_t pid) {
        auto& b = sec[pid];
        while (b.size() >= 3 && b[0] != 0xFF) {
            size_t n = 3 + static_cast<size_t>((b[1] & 0x0F) << 8 | b[2]);
            if (b.size() < n) return;
            section(pid, b.data(), n);
            b.erase(b.begin(), b.begin() + n);
        }
        if (!b.empty() && b[0] == 0xFF) b.clear();
    }

    void feed(const uint8_t* d, size_t len) {
        if (len % 188) bad_sync++;
        for (size_t o = 0; o + 188 <= len; o += 188) {
            const uint8_t* k = d + o;
            packets++;
            if (k[0] != 0x47) {
                bad_sync++;
                continue;
            }
            uint16_t pid = static_cast<uint16_t>((k[1] & 0x1F) << 8 | k[2]);
            bool pusi = (k[1] & 0x40) != 0;
            int afc = (k[3] >> 4) & 3;
            size_t pl = 4;
            int64_t pcr = -1;
            if (afc & 2) {
                if (k[4] >= 7 && (k[5] & 0x10))
                    pcr = (static_cast<int64_t>(k[6]) << 25) | (k[7] << 17) | (k[8] << 9) | (k[9] << 1) | (k[10] >> 7);
                pl = 5 + k[4];
            }
            if (!(afc & 1) || pl >= 188) continue;
            int c = k[3] & 0x0F;
            auto it = cc.find(pid);
            if (it != cc.end() && ((it->second + 1) & 0x0F) != c) cc_errors++;
            cc[pid] = c;
            if (psi(pid)) {
                auto& b = sec[pid];
                if (pusi) {
                    size_t ptr = k[pl];
                    if (pl + 1 + ptr > 188) {
                        bad_crc++;
                        continue;
                    }
                    b.insert(b.end(), k + pl + 1, k + pl + 1 + ptr);
                    drain(pid);
                    b.assign(k + pl + 1 + ptr, k + 188);
                } else {
                    b.insert(b.end(), k + pl, k + 188);
                }
                drain(pid);
            } else if (pusi && pl + 14 <= 188 && k[pl] == 0 && k[pl + 1] == 0 && k[pl + 2] == 1 && (k[pl + 7] & 0x80)) {
                const uint8_t* q = k + pl + 9;
                int64_t pts = (static_cast<int64_t>(q[0] & 0x0E) << 29) | (q[1] << 22) | ((q[2] & 0xFE) << 14) |
                              (q[3] << 7) | (q[4] >> 1);
                auto lp = last_pts.find(pid);
                if (lp != last_pts.end() && pts < lp->second) pts_back++;
                last_pts[pid] = pts;
                pes[pid]++;
                if (pid >= 0x1000 && pid < 0x1100) {
                    if (pcr < 0) {
                        pes_without_pcr[pid]++;
                    } else {
                        if (!min_lead.count(pid) || pts - pcr < min_lead[pid]) min_lead[pid] = pts - pcr;
                        if (last_pcr.count(pid) && pcr - last_pcr[pid] > max_pcr_gap[pid]) max_pcr_gap[pid] = pcr - last_pcr[pid];
                        last_pcr[pid] = pcr;
                    }
                }
            }
        }
    }
};

// ---- ETI frames with DAB services ----

// an ETI frame with these subchannels (no FIC), frame counter fct
static std::vector<uint8_t> eti(int fct, const std::vector<std::vector<uint8_t>>& subs) {
    std::vector<uint8_t> f(6144, 0x55);
    f[0] = 0xFF;
    f[1] = 0x07;
    f[2] = 0x3A;
    f[3] = 0xB6;
    f[4] = static_cast<uint8_t>(fct);
    f[5] = static_cast<uint8_t>(subs.size());
    f[6] = 0x08;
    f[7] = 0;
    size_t off = 8 + subs.size() * 4 + 4;
    for (size_t i = 0; i < subs.size(); i++) {
        size_t stl = subs[i].size() / 8;
        f[8 + i * 4] = static_cast<uint8_t>(i << 2);
        f[8 + i * 4 + 1] = 0;
        f[8 + i * 4 + 2] = (stl >> 8) & 3;
        f[8 + i * 4 + 3] = stl & 0xFF;
        std::memcpy(&f[off], subs[i].data(), subs[i].size());
        off += subs[i].size();
    }
    return f;
}

// a superframe of a 24 kbit/s DAB+ subchannel at 48 kHz with SBR (5 frames
// of 72 bytes, 3 AUs); flags: the byte with dac_rate, sbr_flag,
// aac_channel_mode and ps_flag; pad: the PAD of the first AU, in a data
// stream element at its start
static std::vector<uint8_t> superframe(uint8_t fill, uint8_t flags, const std::vector<uint8_t>& pad = {}) {
    const size_t fs = 72, audio = fs * 5 - 3 * 10;
    std::vector<uint8_t> sf(fs * 5, 0);
    sf[2] = flags;
    const size_t start[4] = {6, 114, 222, audio};
    sf[3] = start[1] >> 4;
    sf[4] = static_cast<uint8_t>((start[1] & 0x0F) << 4 | (start[2] >> 8));
    sf[5] = start[2] & 0xFF;
    for (int i = 0; i < 3; i++) {
        size_t len = start[i + 1] - start[i];
        for (size_t k = 0; k + 2 < len; k++) sf[start[i] + k] = fill;
        if (i == 0 && !pad.empty()) {
            sf[start[0]] = 0x80;
            sf[start[0] + 1] = static_cast<uint8_t>(pad.size());
            std::copy(pad.begin(), pad.end(), sf.begin() + static_cast<long>(start[0]) + 2);
        }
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

// a dynamic label of up to 16 characters as the PAD of one AU: X-PAD with a
// contents indicator list (type 2, 24 bytes), written back to front, and F-PAD
static std::vector<uint8_t> label_pad(const std::string& text) {
    std::vector<uint8_t> group = {static_cast<uint8_t>(0x60 | (text.size() - 1)), 0x00};   // the one segment, EBU Latin
    group.insert(group.end(), text.begin(), text.end());
    const uint16_t c = crc16_ccitt_xor(group.data(), group.size());
    group.push_back(c >> 8);
    group.push_back(c & 0xFF);
    std::vector<uint8_t> field = {5 << 5 | 2, 0x00};
    field.insert(field.end(), group.begin(), group.end());
    field.resize(26, 0);
    std::vector<uint8_t> pad(field.rbegin(), field.rend());
    pad.push_back(0x20);   // variable X-PAD
    pad.push_back(0x02);   // with a contents indicator list
    return pad;
}

static void add_services(DabStreamProcessor& p, int n) {
    p.setEnsemble(0x1234, "Test Ensemble", "Test Ensemble");
    for (int i = 0; i < n; i++) {
        TsService s{};
        s.sid = static_cast<uint16_t>(0x1000 + i);
        s.pmt_pid = static_cast<uint16_t>(0x100 + i);
        s.audio_pid = static_cast<uint16_t>(0x1000 + i);
        s.rds_pid = static_cast<uint16_t>(0x1100 + i);
        s.name = "Service " + std::to_string(i);
        s.provider = "Test Ensemble";
        s.dabplus = false;
        s.subchannel_id = static_cast<uint8_t>(i);
        s.bitrate = 64;
        p.addService(s);
    }
    p.startAllServices();
}

// `seconds` of DAB audio (MPEG-2 Layer II, 24 kHz, 64 kbit/s: a frame of 384
// bytes over two ETI frames) for n services; every 51st ETI frame is lost
// (with_audio: the first so many services have audio, the others 24 bytes of
// nothing - an ETI frame does not hold 60 times 192 bytes)
static void run(DabStreamProcessor& p, int n, int seconds, bool losses = true, int with_audio = 64) {
    std::vector<uint8_t> mp2(384, 0x11);
    mp2[0] = 0xFF;
    mp2[1] = 0xF5;
    mp2[2] = 0x84;
    mp2[3] = 0x00;
    mp2[382] = 0;
    mp2[383] = 0;
    int frames = seconds * 1000 / 24;
    for (int i = 0; i < frames; i++) {
        if (losses && i > 100 && i % 51 == 0) continue;
        std::vector<std::vector<uint8_t>> subs;
        for (int s = 0; s < n; s++) {
            if (s < with_audio) subs.emplace_back(mp2.begin() + (i % 2) * 192, mp2.begin() + (i % 2) * 192 + 192);
            else subs.emplace_back(24, 0x00);
        }
        auto f = eti(i % 250, subs);
        p.feedEtiFrame(f.data(), f.size());
    }
}

static EpgSchedule schedule(uint16_t sid, time_t first, int count, int seconds_each) {
    EpgSchedule sch;
    sch.service_id = sid;
    for (int e = 0; e < count; e++) {
        EpgProgramme pr;
        pr.name = "Programme " + std::to_string(e);
        pr.description = "A description of the programme, some sixty characters long.";
        pr.start_time = first + static_cast<time_t>(e) * seconds_each;
        pr.duration_seconds = seconds_each;
        sch.programmes.push_back(pr);
    }
    return sch;
}

int main() {
    const time_t now = time(nullptr);

    for (int n : {1, 16}) {
        DabStreamProcessor p;
        Checker c;
        p.setOutput([&](const uint8_t* d, size_t len) { c.feed(d, len); });
        add_services(p, n);
        for (int i = 0; i < n; i++)
            p.getMuxer().updateSchedule(static_cast<uint16_t>(0x1000 + i), schedule(static_cast<uint16_t>(0x1000 + i), now, 40, 1800));
        run(p, n, 60);
        std::printf("-- %d service(s): %zu packets, %zu sections, EIT passes %zu\n", n, c.packets, c.sections,
                    c.eit_passes[0x1000]);
        check(c.packets > 0 && c.bad_sync == 0, "every packet has 188 bytes and its sync byte");
        check(c.cc_errors == 0, "the continuity counters of all PIDs go on by one");
        check(c.sections > 0 && c.bad_crc == 0, "every section has a right CRC-32");
        check(c.max_section[0] <= 1024 && c.max_section[0x11] <= 1024 && c.max_section[0x100] <= 1024 &&
                  c.max_section[0x12] <= 4096,
              "PAT, PMT and SDT sections within 1024 bytes, EIT within 4096");
        check(c.pes[0x1000] > 100 && c.pts_back == 0, "audio PES with PTS that never go back");
        check(c.events[0x1000].size() == 40, "the 40 programmes of a service are in the EIT");
        check(c.eit_passes[0x1000] >= 5 && c.eit_passes[0x1000] <= 8,
              "the EIT of a service goes out every 10 s, whatever the number of services");
        check(c.event_ids[0x1000].size() == 40, "every programme has an event id of its own");
        // 60 s of frames of 48 ms with 28 lost frames of 24 ms: the last PTS is where the time is
        int64_t expect = 90000 + static_cast<int64_t>(60 * 1000 / 24) * 2160;
        check(c.last_pts[0x1000] > expect - 2 * 9000 && c.last_pts[0x1000] <= expect,
              "lost frames do not make the PTS of DAB audio fall behind");
        check(c.pes_without_pcr[0x1000] == 0 && c.min_lead[0x1000] >= 27000,
              "every audio PES has a PCR, at least 300 ms before its PTS");
    }
    {
        // without losses: the PCR comes often enough
        DabStreamProcessor p;
        Checker c;
        p.setOutput([&](const uint8_t* d, size_t len) { c.feed(d, len); });
        add_services(p, 2);
        run(p, 2, 20, false);
        check(c.max_pcr_gap[0x1000] > 0 && c.max_pcr_gap[0x1000] <= 9000, "a PCR at least every 100 ms");
    }
    {
        // more services than one SDT section holds
        DabStreamProcessor p;
        Checker c;
        p.setOutput([&](const uint8_t* d, size_t len) { c.feed(d, len); });
        add_services(p, 60);
        run(p, 60, 5, true, 1);
        std::printf("-- 60 services: SDT in %zu sections, largest %zu bytes\n", c.sdt_sections, c.max_section[0x11]);
        check(c.sdt_sections >= 2 && c.max_section[0x11] <= 1024 && c.sdt_services.size() == 60,
              "the SDT of 60 services is in several sections of 1024 bytes at most");
        check(c.bad_crc == 0 && c.cc_errors == 0, "and the TS is in order");
    }
    {
        // a long title is cut between two characters, not inside one
        DabStreamProcessor p;
        Checker c;
        p.setOutput([&](const uint8_t* d, size_t len) { c.feed(d, len); });
        add_services(p, 1);
        EpgSchedule sch = schedule(0x1000, now, 1, 1800);
        sch.programmes[0].name = std::string(99, 'a');
        for (int i = 0; i < 30; i++) sch.programmes[0].name += "\xC3\xA4";   // byte 120 is the second of an umlaut
        sch.programmes[0].description = sch.programmes[0].name;
        p.getMuxer().updateSchedule(0x1000, sch);
        run(p, 1, 15);
        bool whole = !c.event_texts[0x1000].empty();
        for (const auto& t : c.event_texts[0x1000]) {
            // short_event_descriptor: tag, length, language (3), then two texts of [length][0x15][UTF-8]
            size_t at = 5;
            for (int text = 0; text < 2 && at < t.size(); text++) {
                size_t len = static_cast<uint8_t>(t[at]);
                std::string body = t.substr(at + 2, len - 1);
                if (body.size() != 119 || (static_cast<uint8_t>(body.back()) & 0xC0) != 0x80 ||
                    static_cast<uint8_t>(body[body.size() - 2]) != 0xC3) whole = false;
                at += 1 + len;
            }
        }
        check(whole, "a title and a description of 159 bytes are cut to 119, after a whole character");
    }
    {
        // a programme with another title at the same start time replaces the old one
        DabStreamProcessor p;
        Checker c;
        p.setOutput([&](const uint8_t* d, size_t len) { c.feed(d, len); });
        add_services(p, 1);
        p.getMuxer().updateSchedule(0x1000, schedule(0x1000, now, 5, 1800));
        run(p, 1, 15);
        EpgSchedule changed = schedule(0x1000, now, 5, 1800);
        changed.programmes[2].name = "A corrected title";
        p.getMuxer().updateSchedule(0x1000, changed);
        c.event_texts.clear();
        run(p, 1, 15);
        bool has_new = false, has_old = false;
        for (const auto& t : c.event_texts[0x1000]) {
            if (t.find("A corrected title") != std::string::npos) has_new = true;
            if (t.find("Programme 2") != std::string::npos) has_old = true;
        }
        check(has_new && !has_old && c.events[0x1000].size() == 5, "a corrected programme replaces the old one in the EIT");
    }
    {
        DabStreamProcessor p;
        Checker c;
        p.setOutput([&](const uint8_t* d, size_t len) { c.feed(d, len); });
        add_services(p, 2);
        // service 0: 10 programmes of yesterday, 10 from now on; service 1: far too many;
        // and a service this TS does not have
        p.getMuxer().updateSchedule(0x1000, schedule(0x1000, now - 86400, 10, 1800));
        p.getMuxer().updateSchedule(0x1000, schedule(0x1000, now, 10, 1800));
        p.getMuxer().updateSchedule(0x1001, schedule(0x1001, now, 3000, 600));
        p.getMuxer().updateSchedule(0x7777, schedule(0x7777, now, 10, 1800));
        run(p, 2, 30);
        check(c.events[0x1000].size() == 10, "programmes that ended long ago are dropped from the guide");
        check(c.events[0x1001].size() == 1024, "a service keeps 1024 programmes at most");
        check(c.events.count(0x7777) == 0, "no EIT for a service the TS does not have");
        check(c.bad_crc == 0 && c.cc_errors == 0, "and the TS is still in order");
    }
    {
        // a recording of long ago: its guide is not judged by the clock of today
        DabStreamProcessor p;
        Checker c;
        p.setOutput([&](const uint8_t* d, size_t len) { c.feed(d, len); });
        add_services(p, 1);
        p.getMuxer().updateSchedule(0x1000, schedule(0x1000, 1500000000, 20, 1800));
        run(p, 1, 30);
        check(c.events[0x1000].size() == 20, "the guide of an old recording stays");
    }

    {
        // what the ensemble says about a service, in the sections
        auto has = [](const std::vector<uint8_t>& in, std::initializer_list<uint8_t> what) {
            return std::search(in.begin(), in.end(), what.begin(), what.end()) != in.end();
        };
        TsService svc{};
        svc.sid = 0x1000;
        svc.pmt_pid = 0x100;
        svc.audio_pid = 0x1000;
        svc.dabplus = true;
        svc.pmt_version = 3;
        std::vector<uint8_t> plain = buildPmtSection(svc);
        svc.language = "nor";
        std::vector<uint8_t> with = buildPmtSection(svc);
        check(with.size() == plain.size() + 6 && has(with, {0xF0, 0x06, 0x0A, 0x04, 'n', 'o', 'r', 0x00}) &&
                  !has(plain, {0x0A, 0x04}) && dvb_crc32(with.data(), with.size()) == 0 &&
                  (((with[1] & 0x0F) << 8) | with[2]) == static_cast<int>(with.size()) - 3,
              "the PMT has the language of the audio when the ensemble says it, and only then");

        // the AAC_descriptor: profile and level, and the AAC type when it is said
        svc.aac_profile = 0x30;
        svc.aac_type = 0x43;
        std::vector<uint8_t> aac = buildPmtSection(svc);
        svc.aac_type = 0;
        std::vector<uint8_t> lc = buildPmtSection(svc);
        svc.dabplus = false;
        std::vector<uint8_t> mp2 = buildPmtSection(svc);
        svc.dabplus = true;
        svc.aac_profile = 0;
        check(aac.size() == with.size() + 5 &&
                  has(aac, {0xF0, 0x0B, 0x0A, 0x04, 'n', 'o', 'r', 0x00, 0x7C, 0x03, 0x30, 0x80, 0x43}) &&
                  lc.size() == with.size() + 3 && has(lc, {0xF0, 0x09, 0x0A, 0x04, 'n', 'o', 'r', 0x00, 0x7C, 0x01, 0x30}) &&
                  !has(mp2, {0x7C}) && !has(with, {0x7C}) && dvb_crc32(aac.data(), aac.size()) == 0 &&
                  dvb_crc32(lc.data(), lc.size()) == 0 && ((aac[5] >> 1) & 0x1F) == 3,
              "the PMT has an AAC_descriptor for AAC audio whose profile is known, and only then");
        {
            // the AUs as they came in LATM, as a second audio stream after the first
            TsService two = svc;
            two.aac_profile = 0x29;
            two.latm_pid = 0x1203;
            std::vector<uint8_t> both = buildPmtSection(two);
            std::vector<uint8_t> one = buildPmtSection(svc);
            two.dabplus = false;
            std::vector<uint8_t> no_aac = buildPmtSection(two);
            auto at = [](const std::vector<uint8_t>& in, std::initializer_list<uint8_t> what) {
                return std::search(in.begin(), in.end(), what.begin(), what.end()) - in.begin();
            };
            check(has(both, {0x11, 0xF2, 0x03, 0xF0, 0x06, 0x0A, 0x04, 'n', 'o', 'r', 0x00}) &&
                      at(both, {0x0F, 0xF0, 0x00}) < at(both, {0x11, 0xF2, 0x03}) && !has(one, {0x11, 0xF2}) &&
                      !has(no_aac, {0x11, 0xF2}) && dvb_crc32(both.data(), both.size()) == 0 &&
                      (((both[1] & 0x0F) << 8) | both[2]) == static_cast<int>(both.size()) - 3,
                  "with a latm_pid the PMT has the AUs in LATM (with the language) after the audio, and only for DAB+");
        }
        AacSignalling a_lc = dabPlusAacSignalling(false, false, true), a_lc_ps = dabPlusAacSignalling(false, true, false),
                      a_he = dabPlusAacSignalling(true, false, false), a_he2 = dabPlusAacSignalling(true, false, true),
                      a_v2 = dabPlusAacSignalling(true, true, false);
        check(a_lc.profile == 0x29 && a_lc.type == 0x03 && a_lc_ps.profile == 0x29 && a_lc_ps.type == 0x01 &&
                  a_he.profile == 0x2C && a_he.type == 0x01 && a_he2.profile == 0x2C && a_he2.type == 0x03 &&
                  a_v2.profile == 0x30 && a_v2.type == 0x43,
              "DAB+ audio as AAC, HE AAC or HE AAC v2 profile of level 2, mono or stereo");

        EpgSchedule sch = schedule(0x1000, 1795000000, 3, 1800);
        auto und = buildEitScheduleSections(0x1000, 1, 1, 0, sch.programmes);
        auto nor = buildEitScheduleSections(0x1000, 1, 1, 0, sch.programmes, "nor", 0x62);
        check(und.size() == 1 && nor.size() == 1 && has(und[0], {0x4D}) && has(und[0], {'u', 'n', 'd'}) &&
                  !has(und[0], {0x54, 0x02}) && has(nor[0], {'n', 'o', 'r'}) && !has(nor[0], {'u', 'n', 'd'}) &&
                  has(nor[0], {0x54, 0x02, 0x62, 0x00}) && nor[0].size() == und[0].size() + 3 * 4 &&
                  dvb_crc32(nor[0].data(), nor[0].size()) == 0,
              "EIT events are in the language of the service and have its content; 'und' and none without");

        // the language a programme guide says for itself comes before the one of the audio
        {
            DabStreamProcessor p;
            std::vector<uint8_t> ts;
            p.setOutput([&](const uint8_t* d, size_t len) { ts.insert(ts.end(), d, d + len); });
            add_services(p, 1);
            EpgSchedule de = schedule(0x1000, now, 3, 1800);
            de.language = "de";
            p.getMuxer().updateSchedule(0x1000, de);
            p.updateServiceInfo(0x1000, "ita", 0);
            run(p, 1, 12);
            const uint8_t g2[] = {'g', 'e', 'r'}, i2[] = {'i', 't', 'a'};
            // (the PMT has "ita" in its language descriptor: look for the short_event_descriptor's)
            size_t n_ger = 0, n_ita_event = 0;
            for (size_t i = 0; i + 5 < ts.size(); i++) {
                if (ts[i] == 0x4D && std::equal(g2, g2 + 3, ts.begin() + static_cast<std::ptrdiff_t>(i) + 2)) n_ger++;
                if (ts[i] == 0x4D && std::equal(i2, i2 + 3, ts.begin() + static_cast<std::ptrdiff_t>(i) + 2)) n_ita_event++;
            }
            check(n_ger >= 3 && n_ita_event == 0, "EIT events are in the language the programme guide says (de -> ger)");
            check(iso639ForDvb("de") == "ger" && iso639ForDvb("nb") == "nob" && iso639ForDvb("eng") == "eng" &&
                      iso639ForDvb("xx").empty() && iso639ForDvb("").empty(),
                  "ISO 639-1 codes as the ISO 639-2 codes of DVB");
        }

        // 2026-11-18 11:06:40 UTC is MJD 61362 (0xEFB2)
        check(buildTdtSection(1795000000) == std::vector<uint8_t>({0x70, 0x70, 0x05, 0xEF, 0xB2, 0x11, 0x06, 0x40}),
              "the TDT of a time");
    }
    {
        // a TDT only when the ensemble sends a time; language and content that come later get into PMT and EIT
        for (bool with_time : {false, true}) {
            DabStreamProcessor p;
            std::vector<uint8_t> ts;
            p.setOutput([&](const uint8_t* d, size_t len) { ts.insert(ts.end(), d, d + len); });
            add_services(p, 1);
            p.getMuxer().updateSchedule(0x1000, schedule(0x1000, now, 5, 1800));
            if (with_time) p.setUtc(1795000000123);
            run(p, 1, 12);
            size_t tdt = 0, cut = ts.size();
            for (size_t i = 0; i + 188 <= ts.size(); i += 188)
                if ((((ts[i + 1] & 0x1F) << 8) | ts[i + 2]) == 0x14) tdt++;
            check(with_time ? tdt >= 2 && tdt <= 4 : tdt == 0,
                  with_time ? "a TDT every 5 s with the time of the ensemble" : "no TDT without a time from the ensemble");
            if (!with_time) continue;
            p.updateServiceInfo(0x1000, "ger", 0x61);
            run(p, 1, 12);
            const uint8_t lang[] = {0x0A, 0x04, 'g', 'e', 'r'}, content[] = {0x54, 0x02, 0x61, 0x00};
            bool before = std::search(ts.begin(), ts.begin() + static_cast<std::ptrdiff_t>(cut), lang, lang + 5) !=
                          ts.begin() + static_cast<std::ptrdiff_t>(cut);
            bool pmt = std::search(ts.begin() + static_cast<std::ptrdiff_t>(cut), ts.end(), lang, lang + 5) != ts.end();
            bool eit = std::search(ts.begin() + static_cast<std::ptrdiff_t>(cut), ts.end(), content, content + 4) != ts.end();
            check(!before && pmt && eit, "language and content that come while the stream runs are in PMT and EIT");
        }
    }

    {
        // DAB+ audio: once its superframes are read, the PMT says what it is,
        // in a new version; the PMT of another service keeps its version
        struct Case { uint8_t flags; int mode; std::vector<uint8_t> desc; const char* what; };
        const Case cases[] = {
            {0x60, 0, {0x7C, 0x03, 0x2C, 0x80, 0x01}, "HE AAC mono (ADTS): the AAC_descriptor says so"},
            {0x70, 1, {0x7C, 0x03, 0x2C, 0x80, 0x03}, "HE AAC stereo (LATM): the AAC_descriptor says so"},
            {0x68, 0, {0x7C, 0x03, 0x30, 0x80, 0x43}, "HE AAC v2 (ADTS): the AAC_descriptor says so"},
        };
        for (const Case& k : cases) {
            DabStreamProcessor p;
            p.setAacOutput(k.mode);
            std::map<uint16_t, std::vector<std::vector<uint8_t>>> pmts;   // per PID: the different PMTs, in order
            p.setOutput([&](const uint8_t* d, size_t len) {
                for (size_t i = 0; i + 188 <= len; i += 188) {
                    const uint8_t* t = d + i;
                    uint16_t pid = static_cast<uint16_t>(((t[1] & 0x1F) << 8) | t[2]);
                    if (pid < 0x100 || pid >= 0x200 || !(t[1] & 0x40)) continue;
                    size_t n = 3 + (((t[6] & 0x0F) << 8) | t[7]);
                    std::vector<uint8_t> sec(t + 5, t + 5 + n);
                    if (pmts[pid].empty() || pmts[pid].back() != sec) pmts[pid].push_back(sec);
                }
            });
            p.setEnsemble(0x1234, "Test Ensemble", "Test Ensemble");
            for (int i = 0; i < 2; i++) {
                TsService s{};
                s.sid = static_cast<uint16_t>(0x1000 + i);
                s.pmt_pid = static_cast<uint16_t>(0x100 + i);
                s.audio_pid = static_cast<uint16_t>(0x1000 + i);
                s.name = "Service " + std::to_string(i);
                s.dabplus = i == 0;
                s.subchannel_id = static_cast<uint8_t>(i);
                s.bitrate = i == 0 ? 24 : 64;
                p.addService(s);
            }
            p.startAllServices();
            std::vector<uint8_t> mp2(384, 0x11);
            mp2[0] = 0xFF; mp2[1] = 0xF5; mp2[2] = 0x84; mp2[3] = 0x00; mp2[382] = 0; mp2[383] = 0;
            // 2 s without audio of the DAB+ service, then 4 s with it
            for (int i = 0; i < 250; i++) {
                std::vector<uint8_t> sf = superframe(static_cast<uint8_t>(0x40 + i / 5), k.flags);
                std::vector<std::vector<uint8_t>> subs;
                if (i < 85) subs.emplace_back(72, 0x00);
                else subs.emplace_back(sf.begin() + (i % 5) * 72, sf.begin() + (i % 5) * 72 + 72);
                subs.emplace_back(mp2.begin() + (i % 2) * 192, mp2.begin() + (i % 2) * 192 + 192);
                auto f = eti(i, subs);
                p.feedEtiFrame(f.data(), f.size());
            }
            auto has = [](const std::vector<uint8_t>& in, const std::vector<uint8_t>& what) {
                return std::search(in.begin(), in.end(), what.begin(), what.end()) != in.end();
            };
            const auto& a = pmts[0x100];
            check(a.size() == 2 && !has(a[0], {0x7C}) && has(a[1], k.desc) && ((a[0][5] >> 1) & 0x1F) == 0 &&
                      ((a[1][5] >> 1) & 0x1F) == 1 && a[1][12] == (k.mode == 1 ? 0x11 : 0x0F) &&
                      pmts[0x101].size() == 1 && !has(pmts[0x101][0], {0x7C}),
                  k.what);
        }
    }

    {
        // a short PES (after a gap in the audio) in the one packet that has the
        // PCR: the payload ends where the PES ends, the rest is stuffing in the
        // adaptation field
        TsMuxer m;
        std::vector<std::vector<uint8_t>> pkts;
        m.setOutput([&](const uint8_t* d, size_t len) {
            for (size_t i = 0; i + 188 <= len; i += 188) pkts.emplace_back(d + i, d + i + 188);
        });
        TsService sv{};
        sv.sid = 0x1000; sv.pmt_pid = 0x100; sv.audio_pid = 0x1000; sv.dabplus = true; sv.subchannel_id = 0;
        m.addService(sv);
        std::vector<uint8_t> frame(40, 0x21);
        frame[0] = 0xFF; frame[1] = 0xF1;
        m.feedAudioFrame(static_cast<uint16_t>(0x1000), frame.data(), frame.size(), 90000);
        m.feedAudioFrame(static_cast<uint16_t>(0x1000), frame.data(), frame.size(), 90000 + 90000);   // a gap: the first PES goes out alone
        size_t checked = 0;
        bool exact = true;
        for (const auto& k : pkts) {
            uint16_t pid = static_cast<uint16_t>(((k[1] & 0x1F) << 8) | k[2]);
            if (pid != 0x1000 || !(k[1] & 0x40) || !(k[3] & 0x20)) continue;
            size_t pl = 5 + k[4];
            size_t pes_len = 6 + static_cast<size_t>((k[pl + 4] << 8) | k[pl + 5]);
            exact = exact && (k[5] & 0x10) && 188 - pl == pes_len;
            checked++;
        }
        check(checked == 1 && exact, "a short PES with the PCR: its packet ends with the PES, stuffed in the adaptation field");
    }

    {
        // DAB+ in both forms (DVBDAB_AAC_LC_AND_LATM): the audio as with
        // transcoding (ADTS where the library has no transcoder) and the AUs
        // as they came in LATM on the latm_pid, a second audio stream
        DabStreamProcessor p;
        p.setAacOutput(3);
        Checker c;
        std::map<uint16_t, std::vector<std::vector<uint8_t>>> pmts;
        size_t latm_pes = 0, latm_loas = 0, latm_pcr = 0, latm_c1 = 0;
        p.setOutput([&](const uint8_t* d, size_t len) {
            c.feed(d, len);
            for (size_t i = 0; i + 188 <= len; i += 188) {
                const uint8_t* t = d + i;
                uint16_t pid = static_cast<uint16_t>(((t[1] & 0x1F) << 8) | t[2]);
                if (pid >= 0x100 && pid < 0x200 && (t[1] & 0x40)) {
                    size_t n = 3 + (((t[6] & 0x0F) << 8) | t[7]);
                    std::vector<uint8_t> sec(t + 5, t + 5 + n);
                    if (pmts[pid].empty() || pmts[pid].back() != sec) pmts[pid].push_back(sec);
                }
                if (pid == 0x1200 && (t[1] & 0x40)) {
                    size_t pl = (t[3] & 0x20) ? 5u + t[4] : 4u;
                    if ((t[3] & 0x20) && t[4] >= 7 && (t[5] & 0x10)) latm_pcr++;
                    latm_pes++;
                    if (pl + 16 <= 188 && t[pl + 3] == 0xC1) latm_c1++;
                    if (pl + 16 <= 188 && t[pl + 14] == 0x56 && (t[pl + 15] & 0xE0) == 0xE0) latm_loas++;
                }
            }
        });
        p.setEnsemble(0x1234, "Test Ensemble", "Test Ensemble");
        for (int i = 0; i < 2; i++) {
            TsService sv{};
            sv.sid = static_cast<uint16_t>(0x1000 + i);
            sv.pmt_pid = static_cast<uint16_t>(0x100 + i);
            sv.audio_pid = static_cast<uint16_t>(0x1000 + i);
            sv.latm_pid = static_cast<uint16_t>(0x1200 + i);
            sv.name = "Service " + std::to_string(i);
            sv.dabplus = i == 0;
            sv.subchannel_id = static_cast<uint8_t>(i);
            sv.bitrate = i == 0 ? 24 : 64;
            p.addService(sv);
        }
        p.startAllServices();
        std::vector<uint8_t> mp2(384, 0x11);
        mp2[0] = 0xFF; mp2[1] = 0xF5; mp2[2] = 0x84; mp2[3] = 0x00; mp2[382] = 0; mp2[383] = 0;
        for (int i = 0; i < 250; i++) {
            std::vector<uint8_t> sf = superframe(static_cast<uint8_t>(0x40 + i / 5), 0x70);
            std::vector<std::vector<uint8_t>> subs;
            subs.emplace_back(sf.begin() + (i % 5) * 72, sf.begin() + (i % 5) * 72 + 72);
            subs.emplace_back(mp2.begin() + (i % 2) * 192, mp2.begin() + (i % 2) * 192 + 192);
            auto f = eti(i, subs);
            p.feedEtiFrame(f.data(), f.size());
        }
        auto has = [](const std::vector<uint8_t>& in, const std::vector<uint8_t>& what) {
            return std::search(in.begin(), in.end(), what.begin(), what.end()) != in.end();
        };
        bool pmt_dabplus = !pmts[0x100].empty() && has(pmts[0x100].back(), {0x11, 0xF2, 0x00});
        bool pmt_mp2 = !pmts[0x101].empty() && !has(pmts[0x101].back(), {0x11, 0xF2, 0x01});
        DabStreamProcessor::ServiceStats st0, st1;
        p.getServiceStats(0, st0);
        p.getServiceStats(1, st1);
        check(pmt_dabplus && pmt_mp2 && c.pes[0x1000] > 0 && c.pes[0x1001] > 0 && !c.pes.count(0x1201),
              "both forms: the PMT of the DAB+ service has its AUs in LATM as a second audio stream, MP2 has none");
        check(latm_pes > 0 && latm_pes == latm_loas && latm_pes == latm_c1 && latm_pcr == 0 && c.cc_errors == 0 &&
                  c.pts_back == 0 && c.bad_crc == 0,
              "the LATM stream: PES of stream 0xC1 with LOAS frames, no PCR, in order");
        check(st0.output == (AacTranscoder::available() ? 4 : 5) && st1.output == 0,
              "the statistics say both forms for the DAB+ service");
    }

    {
        // a service nobody takes for a while: its slide of before does not
        // come back with it, the next one of the station does
        DabStreamProcessor p;
        std::vector<uint8_t> rds;
        p.setOutput([&](const uint8_t* d, size_t n) {
            for (size_t o = 0; o + 188 <= n; o += 188) {
                const uint8_t* t = d + o;
                size_t pl = (t[3] & 0x20) ? 5 + t[4] : 4;
                if (((t[1] & 0x1F) << 8 | t[2]) == 0x1100 && pl < 188) rds.insert(rds.end(), t + pl, t + 188);
            }
        });
        add_services(p, 1);
        auto slide = [&](const std::string& mark) {
            std::vector<uint8_t> image(400, 0x20);
            std::copy(mark.begin(), mark.end(), image.begin() + 60);
            p.getMuxer().setSlide(0x1000, image.data(), image.size());
        };
        auto times = [&](const std::string& mark) {
            int n = 0;
            for (auto it = rds.begin(); (it = std::search(it, rds.end(), mark.begin(), mark.end())) != rds.end(); ++it) n++;
            return n;
        };
        const uint16_t taken[] = {0x100, 0x1000, 0x1100};
        p.setWantedPids(taken, 3);
        run(p, 1, 2);
        slide("COVER-ONE");
        run(p, 1, 2);
        const int shown = times("COVER-ONE");
        rds.clear();
        p.setWantedPids(nullptr, 0);
        run(p, 1, 60);
        const int alone = times("COVER-ONE");
        p.setWantedPids(taken, 3);
        run(p, 1, 60);
        check(shown > 0 && alone == 0 && times("COVER-ONE") == 0,
              "a service that is taken again does not show the slide of the time before");
        slide("COVER-ONE");
        run(p, 1, 2);
        check(times("COVER-ONE") > 0, "the same slide, sent again by the station, is shown");
        slide("COVER-TWO");
        p.setWantedPids(nullptr, -1);
        run(p, 1, 2);
        check(times("COVER-TWO") > 0, "from taken to all taken the slide stays");
    }

    {
        // Frames that come twice, in the wrong order or not at all: the time line is
        // that of the frame counter. (A late frame is lost, the audio has gone on.)
        DabStreamProcessor p;
        Checker c;
        p.setOutput([&](const uint8_t* d, size_t n) { c.feed(d, n); });
        add_services(p, 1);
        const int frames = 5000;   // two minutes
        size_t lost = 0;
        std::vector<int> order;
        for (int i = 0; i < frames; i++) {
            if (i % 100 == 40) order.push_back(i);                                          // twice
            if (i % 100 == 60) { order.push_back(i + 1); order.push_back(i++); lost++; }     // two in the wrong order
            else if (i % 100 == 80) lost++;                                                  // lost
            else order.push_back(i);
        }
        for (int i : order) {
            std::vector<uint8_t> mp2(192, 0x11);
            if (i % 2 == 0) { mp2[0] = 0xFF; mp2[1] = 0xF5; mp2[2] = 0x84; mp2[3] = 0x00; }
            else mp2[190] = mp2[191] = 0;
            const auto f = eti(i % 250, {mp2});
            p.feedEtiFrame(f.data(), f.size());
        }
        // (the first PTS is a second, a frame of 24 ms 2160 ticks)
        const int64_t length = c.last_pts[0x1000] - 90000;
        check(p.getEtiFramesLost() == lost && c.pts_back == 0 && length > (frames - 10) * 2160LL && length < frames * 2160LL,
              "frames that come twice, late or not at all do not move the time line");
    }

    {
        // two services on one subchannel share the RDS as they share the audio:
        // it says what the first of them is, and goes on when that one leaves
        DabStreamProcessor p;
        Checker c;
        std::vector<uint8_t> rds;
        p.setOutput([&](const uint8_t* d, size_t n) {
            c.feed(d, n);
            for (size_t o = 0; o + 188 <= n; o += 188) {
                const uint8_t* t = d + o;
                size_t pl = (t[3] & 0x20) ? 5 + t[4] : 4;
                if (((t[1] & 0x1F) << 8 | t[2]) == 0x1107 && pl < 188) rds.insert(rds.end(), t + pl, t + 188);
            }
        });
        p.setEnsemble(0x1234, "Test Ensemble", "Test Ensemble");
        for (int i = 0; i < 2; i++) {
            TsService sv{};
            sv.sid = static_cast<uint16_t>(0x1000 + i);
            sv.pmt_pid = 0x107;
            sv.audio_pid = 0x1007;
            sv.rds_pid = 0x1107;
            sv.name = "Service " + std::to_string(i);
            sv.dabplus = true;
            sv.subchannel_id = 0;
            sv.bitrate = 24;
            sv.rds_pty = i ? 10 : 1;
            sv.announcement_support = i ? 0x0002 : 0x0004;   // the second one: road traffic
            p.addService(sv);
        }
        p.startAllServices();
        int fct = 0;
        size_t audio = 0;
        // (the station repeats its label, a slide came once)
        auto play = [&](int seconds) {
            rds.clear();
            const size_t before = c.pes[0x1007];
            for (int i = 0; i < seconds * 1000 / 120; i++) {
                const auto sf = superframe(static_cast<uint8_t>(0x40 + i % 16), 0x70, label_pad("On air: Music"));
                for (int k = 0; k < 5; k++) {
                    const auto f = eti(fct++ % 250, {std::vector<uint8_t>(sf.begin() + k * 72, sf.begin() + k * 72 + 72)});
                    p.feedEtiFrame(f.data(), f.size());
                }
            }
            audio = c.pes[0x1007] - before;
        };
        auto times = [&](const std::vector<uint8_t>& what) {
            int n = 0;
            for (auto it = rds.begin(); (it = std::search(it, rds.end(), what.begin(), what.end())) != rds.end(); ++it) n++;
            return n;
        };
        const std::string text = "On air: Music", mark = "COVER";
        const std::vector<uint8_t> label(text.begin(), text.end()), cover(mark.begin(), mark.end());
        // UECP: programme type (element 0x07), TA/TP (element 0x03: TP is bit 1)
        const std::vector<uint8_t> type_0 = {0x04, 0x07, 0x00, 0x00, 1}, type_1 = {0x04, 0x07, 0x00, 0x00, 10},
                                   tp = {0x04, 0x03, 0x00, 0x00, 0x02};
        play(2);
        std::vector<uint8_t> image(400, 0x20);
        std::copy(mark.begin(), mark.end(), image.begin() + 60);
        p.getMuxer().setSlide(0x1000, image.data(), image.size());
        play(60);
        check(times(label) > 0 && times(cover) > 0 && times(type_0) > 0 && !times(type_1) && !times(tp),
              "two services on one subchannel: one RDS, with programme type and TP of the first");
        p.removeService(0x1000);
        play(60);
        check(times(label) > 0 && times(cover) > 0 && !times(type_0) && times(type_1) > 0 && times(tp) > 0,
              "the first one leaves: label and slide go on, programme type and TP are those of the second");
        // (1500 AUs in a minute, two in a PES)
        check(audio >= 749 && c.bad_crc == 0 && c.cc_errors == 0 && c.pts_back == 0, "and so does the audio, without a gap in the TS");
    }

    if (AacTranscoder::available()) {
        // AUs the decoder gives no sound for (an END element alone):
        // silence of their length, what follows keeps its time
        auto unit = [](const std::string& bits) {
            std::vector<uint8_t> b(7, 0);
            b[0] = 0xFF;
            b[1] = 0xF1;
            for (size_t i = 0; i < bits.size(); i += 8) {
                uint8_t v = 0;
                for (size_t k = 0; k < 8; k++) v = static_cast<uint8_t>(v << 1 | (i + k < bits.size() && bits[i + k] == '1'));
                b.push_back(v);
            }
            return b;
        };
        // a single channel element without spectral data, END; and END alone
        const auto sound = unit("000" "0000" "01100100" "0" "00" "0" "000000" "0" "000" "111");
        const auto empty = unit("11100000" "00000000");
        int64_t last = 0;
        AacTranscoder t(64, [&](const uint8_t*, size_t, int64_t pts) { last = pts; });
        DabPlusParams params{};
        params.dac_rate = 1;
        for (int i = 0; i < 1000; i++) {
            const auto& au = i % 20 == 5 ? empty : sound;
            t.feed(au.data(), au.size(), i, params);
        }
        // 1000 AUs of 20 ms (without the 50 it would be a second less), of which the encoder
        // holds some; to faad2 an AU without a channel is an error, which is silence as well
        check(last > 90000 * 208 / 10 && last <= 90000 * 21 && t.getSilentAus() + t.getDecodeErrors() == 50,
              "AUs without sound are silence of their length: the audio after them keeps its time");

        // A run of AUs the decoder refuses, as a subchannel that is not AAC has them. (A decoder
        // that is behind by an AU must not give more samples than there were AUs.)
        for (const bool sbr : {false, true}) {
            int64_t end = 0, slot = 0, jumps = 0;
            AacTranscoder r(64, [&](const uint8_t*, size_t, int64_t pts) {
                if (end && std::abs(pts - end) > 1) jumps++;
                end = pts + 1920;   // 1024 samples at 48 kHz
            });
            DabPlusParams pr{};
            pr.dac_rate = 1;
            pr.sbr_flag = sbr;
            uint32_t x = 1;
            auto feed = [&](int count, bool good) {
                for (int i = 0; i < count; i++) {
                    std::vector<uint8_t> au = sound;
                    if (!good) {
                        au.resize(200);
                        for (size_t k = 7; k < au.size(); k++) au[k] = static_cast<uint8_t>((x = x * 1103515245 + 12345) >> 16);
                        au[7] = 0x9F;
                    }
                    r.feed(au.data(), au.size(), slot++, pr);
                }
            };
            const auto behind = [&] { return 90000 + slot * (sbr ? 3600 : 1800) - end; };   // of the AUs that came
            feed(200, true);
            const int64_t at_first = behind();
            feed(1500, false);
            const int64_t after_run = behind();
            const size_t refused = r.getDecodeErrors();
            feed(200, true);
            check(refused > 100 && at_first >= 0 && at_first < 18000 && after_run >= 0 && after_run < 18000 && behind() >= 0 &&
                      behind() < 18000 && !jumps && r.getDecodeErrors() == refused,
                  sbr ? "a long run of AUs that do not decode takes as long as the AUs (with SBR)"
                      : "a long run of AUs that do not decode takes as long as the AUs");
        }
    }

    {
        // EIT present/following by the time of the ensemble; the SDT says which service has which EIT
        const time_t t0 = 1795000000;
        auto id = [](time_t start) { return static_cast<int>((start / 60) & 0xFFFF); };
        DabStreamProcessor p;
        Checker c;
        p.setOutput([&](const uint8_t* d, size_t len) { c.feed(d, len); });
        add_services(p, 2);
        p.getMuxer().updateSchedule(0x1000, schedule(0x1000, t0, 5, 1800));   // service 1 has none
        run(p, 2, 6);
        check(c.pf_event.empty() && c.sdt_eit_flags[0x1000] == 0x02 && c.sdt_eit_flags[0x1001] == 0x00,
              "without a time from the ensemble no EIT present/following; the SDT says a schedule for the service that has one");
        p.setUtc((t0 + 2000) * 1000LL);   // in the second programme
        run(p, 2, 6);
        check(c.pf_event[0x1000][0] == id(t0 + 1800) && c.pf_running[0x1000][0] == 4 &&
                  c.pf_event[0x1000][1] == id(t0 + 3600) && c.pf_running[0x1000][1] == 1 && !c.pf_event.count(0x1001),
              "EIT present/following: the programme that is on (running) and the next one");
        check(c.sdt_eit_flags[0x1000] == 0x03 && c.sdt_eit_flags[0x1001] == 0x00 && c.event_ids[0x1000].count(
                  static_cast<uint16_t>(id(t0 + 1800))),
              "the SDT says both EITs for it, and the events have the ids of the schedule");
        size_t versions = c.pf_versions[0x1000].size();
        p.setUtc((t0 + 3700) * 1000LL);   // the third programme began
        run(p, 2, 6);
        check(c.pf_event[0x1000][0] == id(t0 + 3600) && c.pf_event[0x1000][1] == id(t0 + 5400) &&
                  c.pf_versions[0x1000].size() == versions + 1,
              "when the next programme begins it is the present one, in a new version");
        p.setUtc((t0 + 5 * 1800 + 10) * 1000LL);   // after the last programme
        run(p, 2, 6);
        check(c.pf_event[0x1000][0] == -1 && c.pf_event[0x1000][1] == -1,
              "after the last programme of the schedule both sections are without an event");
        check(c.bad_crc == 0 && c.cc_errors == 0, "and the TS is in order");
    }

    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
