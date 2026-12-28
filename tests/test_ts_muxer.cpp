// Tests for the multiplexer on its own: how the programme guide changes, the clock by
// which the tables go out when the services are on different time lines, services that
// share a subchannel and with it their streams, and the limits of a transport stream.
// Synthetic data, no capture needed.

#include "../src/output/rds_uecp.hpp"
#include "../src/output/ts_muxer.hpp"
#include "support/eit_reader.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace dvbdab;
using namespace dvbdab::test;

static int failures = 0;

static void check(bool ok, const std::string& what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) failures++;
}

using Bytes = std::vector<uint8_t>;
constexpr int64_t SECOND = 90000;
constexpr time_t HOUR = 3600;

static TsService service(uint16_t sid, uint8_t subchannel) {
    TsService s{};
    s.sid = sid;
    s.pmt_pid = static_cast<uint16_t>(0x100 + subchannel);
    s.audio_pid = static_cast<uint16_t>(0x1000 + subchannel);
    s.rds_pid = static_cast<uint16_t>(0x1100 + subchannel);
    s.name = "Service " + std::to_string(sid);
    s.subchannel_id = subchannel;
    s.bitrate = 64;
    return s;
}

struct Mux {
    TsMuxer ts;
    EitReader eit;
    int64_t now{0};                                    // the time of the receiver
    std::map<uint16_t, std::vector<int64_t>> sent;     // by PID: when a section or PES began
    std::map<uint16_t, int> version;                   // of the last PAT, PMT or SDT on a PID
    std::map<uint16_t, size_t> programs;               // and how many services the PAT had
    std::map<uint16_t, Bytes> data;                    // all that came on the RDS PIDs

    Mux() {
        ts.setOutput([this](const uint8_t* d, size_t len) {
            eit.feed(d, len);
            for (size_t at = 0; at + 188 <= len; at += 188) packet(d + at);
        });
        ts.setEnsemble(0x1234, "Test Ensemble");
    }
    void audio(uint16_t sid, int64_t pts) {
        const Bytes frame(48, 0x21);
        ts.feedAudioFrame(sid, frame.data(), frame.size(), pts);
    }
    // Time goes on without audio
    void run(int64_t duration) {
        for (const int64_t end = now + duration; now < end; now += 2160) ts.tick(now);
    }
    // The longest time without a section on a PID since then
    int64_t pause(uint16_t pid, int64_t since) const {
        int64_t last = since, longest = 0;
        const auto times = sent.find(pid);
        if (times == sent.end()) return now - since;
        for (int64_t t : times->second) {
            if (t < since) continue;
            longest = std::max(longest, t - last);
            last = t;
        }
        return std::max(longest, now - last);
    }
    size_t count(uint16_t pid, int64_t since) const {
        const auto times = sent.find(pid);
        return times == sent.end() ? 0 : static_cast<size_t>(std::count_if(times->second.begin(), times->second.end(), [&](int64_t t) { return t >= since; }));
    }
    bool has(uint16_t pid, const Bytes& what) {
        const Bytes& in = data[pid];
        return std::search(in.begin(), in.end(), what.begin(), what.end()) != in.end();
    }
    bool has(uint16_t pid, const std::string& what) { return has(pid, Bytes(what.begin(), what.end())); }

private:
    void packet(const uint8_t* p) {
        const uint16_t pid = static_cast<uint16_t>((p[1] & 0x1F) << 8 | p[2]);
        const size_t payload = p[3] & 0x20 ? 5u + p[4] : 4u;
        if (p[1] & 0x40) sent[pid].push_back(now);
        if (pid >= 0x1100 && pid < 0x1200 && payload < 188) data[pid].insert(data[pid].end(), p + payload, p + 188);
        if (!(p[1] & 0x40) || pid == 0x12 || pid == 0x14 || pid >= 0x1000) return;
        const uint8_t* section = p + payload + 1 + p[payload];
        version[pid] = section[5] >> 1 & 0x1F;
        if (pid == 0) programs[pid] = static_cast<size_t>(((section[1] & 0x0F) << 8 | section[2]) - 9) / 4;
    }
};

// ---------------------------------------------------------------------------
// The programme guide
// ---------------------------------------------------------------------------

struct Entry {
    int minute;         // from the hour the test begins with
    int minutes;        // 0: only known to be long
    const char* title;
};

static void testSchedule() {
    const time_t base = time(nullptr) / HOUR * HOUR;
    const auto schedule = [&](const std::vector<Entry>& entries, int from = 0, int until = 0) {
        EpgSchedule s;
        if (until) {
            s.scope_start = base + from * 60;
            s.scope_end = base + until * 60;
        }
        for (const auto& e : entries) {
            EpgProgramme p;
            p.name = e.title;
            p.start_time = base + e.minute * 60;
            p.duration_seconds = e.minutes ? e.minutes * 60 : 86400;
            p.open_end = !e.minutes;
            s.programmes.push_back(p);
        }
        return s;
    };
    // What the EIT has now: "0+60 News, 60+30 Concert" - the minute, how long, the title
    const auto now_on = [&](Mux& m, uint16_t sid = 1) {
        m.eit.schedules.clear();
        m.run(11 * SECOND);
        std::string out;
        for (const auto& [start, e] : m.eit.schedules[sid]) {
            out += (out.empty() ? "" : ", ") + std::to_string((start - base) / 60) + "+" + std::to_string(e.duration / 60) + " " + e.title;
        }
        return out;
    };
    const std::vector<Entry> evening = {{0, 60, "News"}, {60, 60, "Concert"}, {120, 60, "Play"}, {180, 60, "Night"}};
    const std::string evening_text = "0+60 News, 60+60 Concert, 120+60 Play, 180+60 Night";

    Mux m;
    m.ts.addService(service(1, 1));
    m.ts.addService(service(2, 2));
    m.ts.updateSchedule(1, schedule(evening));
    check(now_on(m) == evening_text, "a schedule in the EIT");

    m.ts.updateSchedule(1, schedule({{60, 90, "Long concert"}, {150, 30, "Short play"}}, 60, 180));
    check(now_on(m) == "0+60 News, 60+90 Long concert, 150+30 Short play, 180+60 Night", "one for a part of that time replaces what begins in it");
    m.ts.updateSchedule(1, schedule({{60, 60, "Concert"}, {120, 60, "Play"}}));
    check(now_on(m) == evening_text, "without a time of its own, that is from its first programme to the end of the last one");
    m.ts.updateSchedule(1, schedule({{120, 30, "Half a play"}}, 60, 180));
    check(now_on(m) == "0+60 News, 120+30 Half a play, 180+60 Night", "there may be nothing in between");
    m.ts.updateSchedule(1, schedule({}, 60, 180));
    check(now_on(m) == "0+60 News, 180+60 Night", "a schedule without programmes cancels those of its time");
    m.ts.updateSchedule(1, schedule({}));
    check(now_on(m) == "0+60 News, 180+60 Night", "and one without a time says nothing");
    {
        EpgSchedule open = schedule({{60, 60, "Concert"}});   // (only the beginning is said)
        open.scope_start = base;
        m.ts.updateSchedule(1, open);
        check(now_on(m) == "60+60 Concert, 180+60 Night", "with only a beginning it is about the time until the end of its last programme");
    }
    {
        // Two versions of the table are only different when they say something else
        m.ts.updateSchedule(1, schedule(evening, 0, 240));
        now_on(m);
        const int sdt = m.version[0x11], before = m.eit.version(1);
        for (int i = 0; i < 5; i++) m.ts.updateSchedule(1, schedule(evening, 0, 240));
        now_on(m);
        const bool same = m.eit.version(1) == before && m.version[0x11] == sdt;
        m.ts.updateSchedule(1, schedule({{180, 61, "Night"}}, 180, 240));
        check(same && now_on(m) == "0+60 News, 60+60 Concert, 120+60 Play, 180+61 Night" && m.eit.version(1) == ((before + 1) & 0x1F),
              "the same schedule again is no new version, one with a longer programme is");
    }
    {
        // What the guide only says to be very long
        m.ts.updateSchedule(1, schedule({{0, 60, "News"}, {60, 0, "Night"}}, 0, 24 * 60));
        const bool a_day = now_on(m) == "0+60 News, 60+1440 Night";
        m.ts.updateSchedule(1, schedule({{8 * 60, 60, "Morning"}}, 8 * 60, 10 * 60));
        const bool shorter = now_on(m) == "0+60 News, 60+420 Night, 480+60 Morning";
        m.ts.updateSchedule(1, schedule({}, 8 * 60, 10 * 60));
        check(a_day && shorter && now_on(m) == "0+60 News, 60+1440 Night", "a programme with an open end lasts until the next one, a day at most");
    }
    {
        // What makes no sense
        EpgSchedule odd = schedule({{0, 60, "News"}, {0, 30, "Twice"}, {60, 60, "Concert"}, {120, -1, "Backwards"}, {180, 60000, "For ever"}, {240, 60, "Never"}}, 0, 24 * 60);
        odd.programmes.back().start_time = 0;
        m.ts.updateSchedule(1, odd);
        check(now_on(m) == "0+30 Twice, 60+60 Concert, 120+0 Backwards, 180+5999 For ever", "odd times do no harm");
    }
    {
        // All gone: the SDT says that there is no guide
        const int sdt = m.version[0x11];
        m.ts.updateSchedule(1, schedule({}, 0, 24 * 60));
        const bool empty = now_on(m).empty();
        const int without = m.version[0x11];
        m.ts.updateSchedule(1, schedule(evening));
        check(empty && without == ((sdt + 1) & 0x1F) && now_on(m) == evening_text && m.version[0x11] == ((without + 1) & 0x1F),
              "a guide that becomes empty is not sent, and the SDT says so");
    }
    {
        // Services come and go
        m.ts.updateSchedule(3, schedule(evening));
        m.ts.addService(service(3, 3));
        const bool none = now_on(m, 3).empty();
        m.ts.updateSchedule(3, schedule(evening));
        const bool there = now_on(m, 3) == evening_text;
        m.ts.removeService(3);
        const bool gone = now_on(m, 3).empty();
        m.ts.addService(service(3, 4));
        check(none && there && gone && now_on(m, 3).empty() && now_on(m) == evening_text, "a service does not get the guide that was sent before it was there");
    }
    {
        // Much of it, in long texts
        EpgSchedule large;
        for (int i = 0; i < 1500; i++) {
            EpgProgramme p;
            for (int k = 0; k < 60; k++) p.name += "\xE2\x82\xAC";   // (a character of three bytes)
            p.description = "x" + p.name;
            p.start_time = base + i * 60;
            p.duration_seconds = 60;
            large.programmes.push_back(p);
        }
        m.ts.updateSchedule(2, large);
        now_on(m, 2);
        const auto& got = m.eit.schedules[2];
        bool right = got.size() == 1024;
        for (const auto& [start, e] : got) right = right && e.title.size() == 120 && e.description.size() == 118;
        check(right && m.eit.largest_section <= 4096 && m.eit.largest_section > 3800 && m.eit.wrong == 0,
              "1024 programmes with the longest texts, in sections of 4096 bytes at most");
    }
}

// ---------------------------------------------------------------------------
// The clock
// ---------------------------------------------------------------------------

static void testClock() {
    // Two services: in ADTS a DAB+ frame counts 1024 samples instead of its 960, so its
    // time stamps run faster than time
    struct Line {
        uint16_t sid;
        int64_t pts;
        double speed;
    };
    const auto run = [](Mux& m, std::vector<Line>& lines, int64_t duration) {
        for (const int64_t end = m.now + duration; m.now < end; m.now += 2160) {
            for (auto& l : lines) {
                m.audio(l.sid, l.pts);
                l.pts += static_cast<int64_t>(2160 * l.speed);
            }
        }
    };
    constexpr uint16_t PAT = 0, SDT = 0x11;
    size_t alone = 0;
    for (const double second : {0.0, 1.0, 1024.0 / 960}) {
        Mux m;
        std::vector<Line> lines = {{1, 0, 1.0}};
        m.ts.addService(service(1, 1));
        if (second > 0) {
            m.ts.addService(service(2, 2));
            lines.push_back({2, 5000 * SECOND, second});   // (they do not begin with the same time either)
        }
        run(m, lines, 120 * SECOND);
        const size_t tables = m.count(PAT, 0);
        if (second == 0.0) alone = tables;
        // (a clock that follows the faster one is 7 % faster: a table is due after 9 frames instead of 10)
        check(tables >= alone && tables * 100 <= alone * 112 && m.pause(PAT, 0) <= SECOND / 2 && m.pause(SDT, 0) <= 2 * SECOND,
              second == 0.0 ? "the tables of one service, " + std::to_string(tables) + " times in two minutes"
              : second == 1.0 ? "as often with another one that is on another time"
                              : "and with one whose time runs faster: " + std::to_string(tables) + " times");
        if (second <= 1.0) continue;

        // It leaves. The others are eight seconds behind it by now.
        m.ts.removeService(2);
        lines.pop_back();
        const int64_t then = m.now;
        run(m, lines, 60 * SECOND);
        check(m.pause(PAT, then) <= SECOND * 3 / 2, "when the faster one leaves the tables go on");
    }
    // Many services, each with the AUs of a whole superframe at once: in the same frame
    // or spread over the frames, all with audio that is put out, or none of them
    for (const bool same_frame : {true, false}) {
        for (const bool wanted : {true, false}) {
            Mux m;
            for (int i = 0; i < 40; i++) m.ts.addService(service(static_cast<uint16_t>(1 + i), static_cast<uint8_t>(i)));
            m.ts.setUtc(int64_t{1700000000} * 1000);
            for (int frame = 0; m.now < 60 * SECOND; frame++, m.now += 2160) {
                for (int i = 0; i < 40; i++) {
                    if ((frame + (same_frame ? 0 : i)) % 5) continue;
                    for (int au = 0; au < 3; au++) {
                        const int64_t pts = (frame / 5 * 3 + au) * int64_t{3600};
                        if (wanted) m.audio(static_cast<uint16_t>(1 + i), pts);
                        else m.ts.tick(static_cast<uint16_t>(1 + i), pts);
                    }
                }
            }
            const size_t tables = m.count(PAT, 0), times = m.count(0x14, 0);
            check(tables >= 180 && tables <= 270 && times >= 11 && times <= 13 && m.pause(PAT, 0) <= SECOND / 2,
                  "forty services " + std::string(wanted ? "with audio" : "without audio that is put out") +
                      (same_frame ? ", all in the same frame: " : ", spread over the frames: ") + std::to_string(tables) + " times in a minute");
        }
    }
    {
        // The time of a service starts anew, or makes a leap
        Mux m;
        m.ts.addService(service(1, 1));
        std::vector<Line> lines = {{1, 3600 * SECOND, 1.0}};
        run(m, lines, 20 * SECOND);
        lines[0].pts = 0;
        int64_t then = m.now;
        run(m, lines, 20 * SECOND);
        const bool back = m.pause(PAT, then) <= SECOND / 2 && m.count(PAT, then) < 100;
        lines[0].pts += 1000 * SECOND;
        then = m.now;
        run(m, lines, 20 * SECOND);
        check(back && m.pause(PAT, then) <= SECOND / 2 && m.count(PAT, then) < 100, "a service whose time starts anew or makes a leap has its tables on time");
    }
    {
        // What is not taken only says that time goes on
        Mux m;
        m.ts.addService(service(1, 1));
        m.run(20 * SECOND);
        std::vector<Line> lines = {{1, 77 * SECOND, 1.0}};
        run(m, lines, 20 * SECOND);
        m.run(20 * SECOND);
        check(m.pause(PAT, 0) <= SECOND / 2 && m.count(PAT, 0) < 300, "with audio and without");
    }
}

// ---------------------------------------------------------------------------
// Services on one subchannel
// ---------------------------------------------------------------------------

static void testShared() {
    // The two halves of a station that go their own ways in the evening share a subchannel for the day
    const auto pty = [](uint8_t type) { return uecpPtyFrame(type); };
    const auto traffic = [](bool tp, bool ta) { return uecpTrafficFrame(tp, ta); };
    Bytes image(400, 0x20);
    const std::string mark = "COVER-ONE";
    std::copy(mark.begin(), mark.end(), image.begin() + 60);

    Mux m;
    m.ts.addService(service(1, 5));
    m.ts.addService(service(2, 5));
    m.ts.setProgrammeType(1, 10);
    m.ts.setProgrammeType(2, 20);
    m.ts.setTraffic(1, true, false);
    m.ts.setTraffic(2, false, true);
    m.ts.setRadioText(1, "What is on");
    m.ts.setSlide(1, image.data(), image.size());
    int64_t pts = 0;
    const auto run = [&](int seconds) {
        for (const int64_t end = m.now + seconds * SECOND; m.now < end; m.now += 2160, pts += 2160) m.audio(1 + (m.ts.hasService(1) ? 0 : 1), pts);
    };
    run(5);
    check(m.has(0x1105, pty(10)) && !m.has(0x1105, pty(20)) && m.has(0x1105, traffic(true, false)) && !m.has(0x1105, traffic(false, true)) &&
              m.has(0x1105, "What is on") && m.has(0x1105, mark),
          "two services on one subchannel: the RDS stream says what the first one is");

    const size_t audio = m.count(0x1005, 0);
    m.ts.removeService(1);
    m.data.clear();
    m.ts.setProgrammeType(2, 20);
    m.ts.setTraffic(2, false, true);
    const int64_t then = m.now;
    run(25);
    check(m.has(0x1105, pty(20)) && !m.has(0x1105, pty(10)) && m.has(0x1105, traffic(false, true)), "when it leaves, what the other one is");
    check(m.has(0x1105, "What is on") && m.has(0x1105, mark), "the label and the slide of the subchannel stay");
    check(audio > 50 && m.count(0x1005, then) > 300 && m.pause(0x1005, then) < SECOND / 5, "and its audio goes on");

    m.ts.removeService(2);
    m.ts.addService(service(3, 5));
    m.data.clear();
    pts = 0;
    for (const int64_t end = m.now + 25 * SECOND; m.now < end; m.now += 2160, pts += 2160) m.audio(3, pts);
    check(!m.has(0x1105, "What is on") && !m.has(0x1105, mark) && m.count(0x1105, m.now - 24 * SECOND) == 0,
          "with the last one they go: another service there begins without them");
}

static void testLimits() {
    // A PAT is one section: it has room for 253 services
    Mux m;
    for (int i = 0; i < 300; i++) {
        TsService s = service(static_cast<uint16_t>(1 + i), static_cast<uint8_t>(i));
        s.pmt_pid = static_cast<uint16_t>(0x100 + i);
        m.ts.addService(s);
    }
    m.run(3 * SECOND);
    check(m.programs[0] == 253 && m.eit.services.size() == 300, "a PAT with 253 services of 300");
}

int main() {
    testSchedule();
    testClock();
    testShared();
    testLimits();
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
