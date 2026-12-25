// Tests for the programme guide: the programme information files of ETSI TS 102
// 371 - which services they are for, their times and texts. Synthetic data, no
// capture needed.

#include "../src/output/dab_stream_processor.hpp"
#include "../src/parsers/ehb_parser.hpp"
#include "support/guide_files.hpp"
#include "support/mot_streams.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <deque>
#include <map>
#include <random>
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

constexpr uint8_t ECC = 0xE0;
constexpr uint16_t EID = 0x1234;
constexpr time_t HOUR = 3600;
constexpr time_t EVENING = 1766685600;   // 2025-12-25 18:00 UTC

static Bytes id(uint16_t sid) { return serviceId(ECC, EID, sid); }

// ---------------------------------------------------------------------------
// The files
// ---------------------------------------------------------------------------

// Reads files the way the stream processor does
struct Reader {
    EhbParser parser;
    std::vector<ServiceSchedule> got;

    explicit Reader(uint8_t ecc = ECC, uint16_t eid = EID) {
        parser.setEnsemble(ecc, eid);
        parser.setScheduleCallback([this](const ServiceSchedule& s) { got.push_back(s); });
    }
    bool read(const Bytes& file, const Bytes& parameters = {}, const std::string& name = "4F2A") {
        got.clear();
        const Bytes header = motHeader({1, 7, 1, name, file, parameters});
        MOTHeaderInfo info;
        size_t size = 0;
        return parseMotHeader(header.data(), header.size(), info, size) && parser.parse(info, file.data(), file.size());
    }
    // The services in the order in which they were reported, for example "1001 1002"
    std::string services() const {
        std::string out;
        for (const auto& s : got) {
            char hex[8];
            std::snprintf(hex, sizeof(hex), "%04X", s.service_id);
            out += (out.empty() ? "" : " ") + std::string(hex);
        }
        return out;
    }
    // The titles of all programmes of a service
    std::string titles(uint16_t sid) const {
        std::string out;
        for (const auto& s : got) {
            if (s.service_id != sid) continue;
            for (const auto& e : s.events) out += (out.empty() ? "" : ", ") + e.title;
        }
        return out;
    }
};

static void testStandard() {
    // The example of the standard (annex C.2), byte by byte
    const Bytes file = {0x02, 0x35, 0x21, 0x33, 0x24, 0x16, 0x80, 0x04, 0x33, 0xBF, 0xC4, 0x40, 0x81, 0x04, 0x33, 0xBF, 0xC4, 0x80, 0x25,
                        0x08, 0x80, 0x06, 0x40, 0xE1, 0xCE, 0x15, 0xC2, 0x24, 0x1C, 0x19, 0x81, 0x03, 0xFA, 0xE4, 0x51, 0x11, 0x04, 0x01,
                        0x02, 0x50, 0x4D, 0x19, 0x0C, 0x2C, 0x0A, 0x80, 0x04, 0x33, 0xBF, 0xC4, 0x40, 0x81, 0x02, 0x0E, 0x10};
    constexpr time_t START = 1071766800;   // 2003-12-18 17:00 UTC
    Reader r(0xE1, 0xCE15);
    check(r.read(file) && r.services() == "C224" && r.titles(0xC224) == "PM" && r.got[0].scope_start == START && r.got[0].scope_end == START + HOUR &&
              r.got[0].events[0].start_time == START && r.got[0].events[0].duration_seconds == 3600 && r.got[0].events[0].event_id == 0xFAE451,
          "the example of the standard");
}

// Which services a file is for
static void testServices() {
    const Bytes news = programme(1, "News", EVENING, HOUR), concert = programme(2, "Concert", EVENING + HOUR, HOUR);
    const auto file = [&](std::initializer_list<Bytes> service_ids) {
        return guideFile({schedule(scope(EVENING, EVENING + 2 * HOUR, service_ids), {news, concert})});
    };
    const auto scope_id = [](const Bytes& ids) { return motParameter(0x27, ids); };
    const std::string old_name = "w20251225d1003c0.EHB";

    Reader r;
    check(r.read(file({id(0x1001)}), scope_id(id(0x1002)), old_name) && r.services() == "1001" && r.titles(0x1001) == "News, Concert",
          "the service the schedule names, whatever header and name say");
    check(r.read(file({}), scope_id(id(0x1002)), old_name) && r.services() == "1002", "else the one of the header");
    check(r.read(file({}), {}, old_name) && r.services() == "1003" && r.got[0].base_date == 1766620800, "else the one in an old file name");
    check(!r.read(file({}), {}, "4F2A") && r.got.empty(), "and none if nothing says it");
    check(!r.read(file({}), {}, "path/W20251225D1003.EHB") && r.read(file({}), {}, "path/w20251225dabcd.x") && r.services() == "ABCD",
          "what counts as such a name");

    check(r.read(file({id(0x1001), id(0x1002), id(0x1001)})) && r.services() == "1001 1002" && r.titles(0x1002) == "News, Concert",
          "a schedule for two services");
    check(r.read(file({}), scope_id(cat({id(0x1001), id(0x1004), id(0x1002)}))) && r.services() == "1001 1004 1002",
          "several services in the header, one after the other");
    check(r.read(file({}), scope_id(cat({serviceId(0x1001), serviceId(0x1002)}))) && r.services() == "1001 1002" &&
              r.read(file({serviceId(0x1005)})) && r.services() == "1005",
          "services without their ensemble, as in the first version of the standard");
    {
        // The flag for an X-PAD application type: one more byte
        Bytes xpad = id(0x1001);
        xpad[0] |= 0x20;
        xpad.push_back(0x0C);
        check(r.read(file({}), scope_id(cat({xpad, id(0x1002)}))) && r.services() == "1001 1002", "and with an X-PAD application type");
    }

    // Files are also sent about services of other ensembles
    const Bytes neighbour = serviceId(ECC, 0x4321, 0x1001), abroad = serviceId(0xE4, 0x4321, 0x1001);
    check(r.read(file({neighbour})) && r.services() == "1001", "the same service in another ensemble of the country");
    check(!r.read(file({abroad})) && r.got.empty(), "the same id in another country is another service");
    check(r.read(file({abroad, id(0x1002)})) && r.services() == "1002", "which leaves the others of the schedule");
    check(!r.read(file({}), scope_id(abroad), old_name) && r.got.empty(), "and the header names it as well");
    check(!r.read(file({serviceId(ECC, EID, 0xE0D01234, true)})) && r.got.empty(), "a data service has no programmes here");
    Reader unknown(0, EID), nothing(0, 0);
    check(unknown.read(file({abroad})) && nothing.read(file({abroad})), "as long as the country is not known, every service may be meant");

    // Several schedules in a file
    const Bytes one = schedule(scope(EVENING, EVENING + HOUR, {id(0x1001)}), {news}), two = schedule(scope(EVENING, EVENING + HOUR, {id(0x1002)}), {concert});
    check(r.read(guideFile({one, two})) && r.services() == "1001 1002" && r.titles(0x1001) == "News" && r.titles(0x1002) == "Concert",
          "a schedule for each service");
    const Bytes more = schedule(scope(EVENING, EVENING + HOUR, {id(0x1001)}), {concert});
    check(r.read(guideFile({one, two, more})) && r.services() == "1001 1002" && r.titles(0x1001) == "News, Concert",
          "two schedules for the same period of a service become one");
    const Bytes nameless = schedule(scope(EVENING, EVENING + HOUR, {}), {news}), nameless2 = schedule(scope(EVENING, EVENING + HOUR, {}), {concert});
    check(!r.read(guideFile({nameless, nameless2}), scope_id(cat({id(0x1001), id(0x1002)}))) && r.got.empty(),
          "two schedules and two services in the header, and nothing says which is whose: none");
    check(r.read(guideFile({nameless, nameless2}), scope_id(id(0x1001))) && r.services() == "1001" && r.titles(0x1001) == "News, Concert",
          "but with one service in the header they are both for it");
}

static void testTimes() {
    Reader r;
    const auto read = [&](const Bytes& programmes, const Bytes& header = {}, const Bytes& what = scope(EVENING, EVENING + 24 * HOUR, {id(0x1001)})) {
        return r.read(guideFile({schedule(what, {programmes})}), header) && r.got.size() == 1;
    };
    // Repeats: several times in a location, and several locations
    check(read(programme(1, name(0x11, "Short news"), {cat({when(EVENING, 300), when(EVENING + 2 * HOUR, 600)}), when(EVENING + 4 * HOUR, 900)})) &&
              r.got[0].events.size() == 3 && r.got[0].events[0].start_time == EVENING && r.got[0].events[0].duration_seconds == 300 &&
              r.got[0].events[1].start_time == EVENING + 2 * HOUR && r.got[0].events[1].duration_seconds == 600 &&
              r.got[0].events[2].start_time == EVENING + 4 * HOUR && r.got[0].events[2].duration_seconds == 900 &&
              r.titles(0x1001) == "Short news, Short news, Short news",
          "a programme that is broadcast three times");
    // A location that is only for some of the services
    const Bytes regional = programme(1, name(0x11, "Regional"), {cat({when(EVENING, HOUR), item(0x2D, item(0x80, id(0x1002)))}),
                                                                cat({when(EVENING + HOUR, HOUR), item(0x2D, item(0x80, serviceId(0xE4, 0x4321, 0x1001)))})});
    const Bytes both = scope(EVENING, EVENING + 24 * HOUR, {id(0x1001), id(0x1002)});
    check(r.read(guideFile({schedule(both, {programme(2, "For all", EVENING + 2 * HOUR, HOUR), regional})})) && r.services() == "1001 1002" &&
              r.titles(0x1001) == "For all" && r.titles(0x1002) == "For all, Regional",
          "a time that is only for one of the services");

    // The forms of a point in time
    const auto at = [](const Bytes& time) { return programme(1, name(0x11, "x"), {item(0x2C, cat({item(0x80, time), item(0x81, {0x0E, 0x10})}))}); };
    bool right = true;
    for (int offset : {0, 2, -7}) {
        for (bool seconds : {false, true}) {
            const time_t start = EVENING + 17 * 60 + (seconds ? 42 : 0);
            right = right && read(at(timePoint(start, offset, seconds))) && r.got[0].events.size() == 1 && r.got[0].events[0].start_time == start;
        }
    }
    check(right, "with seconds, and with the local time offset, which does not change the time");
    right = true;
    for (const Bytes& bad : {Bytes{}, Bytes{0x33, 0xBF, 0xC4}, Bytes{0x00, 0x00, 0x00, 0x00}, Bytes{0x3B, 0xDF, 0xC7, 0xC0}, Bytes{0x3B, 0xDF, 0xC4, 0x7F}}) {
        right = right && read(at(bad)) && r.got[0].events.empty();
    }
    check(right, "an invalid time gives no programme");

    // Durations
    const auto lasts = [&](unsigned duration) { return read(programme(1, "x", EVENING, duration)) ? r.got[0].events[0].duration_seconds : 0; };
    check(lasts(90 * 60) == 5400 && lasts(65519) == 65519 && lasts(65520) == EpgEvent::OPEN_END && lasts(65535) == EpgEvent::OPEN_END && lasts(0) == 3600,
          "durations: too long for the field means an open end, none at all means an hour");

    // The period the file is for
    check(read(programme(1, "x", EVENING, HOUR)) && r.got[0].scope_start == EVENING && r.got[0].scope_end == EVENING + 24 * HOUR, "the period a file is for");
    const Bytes header = cat({motParameter(0x25, timePoint(EVENING - HOUR, 2)), motParameter(0x26, timePoint(EVENING + 5 * HOUR, 2))});
    check(read(programme(1, "x", EVENING, HOUR), header, scope(0, 0, {id(0x1001)})) && r.got[0].scope_start == EVENING - HOUR && r.got[0].scope_end == EVENING + 5 * HOUR &&
              read(programme(1, "x", EVENING, HOUR), {}, scope(0, 0, {id(0x1001)})) && r.got[0].scope_start == 0 && r.got[0].scope_end == 0,
          "it may be given in the header only, or not at all");
    check(r.read(guideFile({schedule(scope(EVENING, EVENING + HOUR, {id(0x1001)}), {})})) && r.services() == "1001" && r.got[0].events.empty() &&
              r.got[0].scope_start == EVENING && r.got[0].scope_end == EVENING + HOUR &&
              !r.read(guideFile({schedule(scope(0, 0, {id(0x1001)}), {})})) && r.got.empty(),
          "a file without programmes cancels those of its period, if it names one");
}

static void testTexts() {
    Reader r;
    const auto read = [&](const Bytes& texts, const Bytes& before = {}) {
        return r.read(guideFile({before, schedule(scope(EVENING, EVENING + HOUR, {id(0x1001)}), {programme(1, texts, {when(EVENING, HOUR)})})})) && r.got[0].events.size() == 1;
    };
    const auto event = [&]() -> const EpgEvent& { return r.got[0].events[0]; };
    const Bytes description = item(0x13, cat({name(0x1A, "in short"), name(0x1B, "at length")}));
    check(read(cat({name(0x12, "The long name"), name(0x11, "The name"), name(0x10, "Name"), description})) && event().title == "The long name" &&
              event().description == "at length" && read(cat({name(0x10, "Name"), name(0x11, "The name"), item(0x13, name(0x1A, "in short"))})) &&
              event().title == "The name" && event().description == "in short",
          "the longest name and the longest description");
    const Bytes german = item(0x11, cat({item(0x80, text("de")), item(0x01, text("Nachrichten"))})), english = item(0x11, cat({item(0x80, text("en")), item(0x01, text("News"))}));
    check(read(cat({german, english}), item(0x06, text("DE"))) && event().title == "Nachrichten" && r.got[0].language == "de" &&
              read(english) && event().title == "News" && r.got[0].language.empty() && read(english, item(0x06, text("english"))) && r.got[0].language.empty(),
          "names in several languages: the first one; the language of the file");
    // Tokens stand for strings that come often
    const Bytes tokens = item(0x04, {0x02, 6, 'R', 'a', 'd', 'i', 'o', ' ', 0x13, 0, 0x0B, 3, 0xC3, 0xBC, '!'});
    check(read(name(0x11, "\x02" "One\x13\x0B\x05"), tokens) && event().title == "Radio One\xC3\xBC!", "the strings of the token table");
    check(read(name(0x11, "a\tb\nc\rd")) && event().title == "a\tb\nc\rd", "and what is no token: tab and line ends");
    check(read(Bytes{}) && event().title.empty() && event().description.empty(), "a programme without a name has its time");
}

// Damaged and hostile files
static void testDamaged() {
    const Bytes file = guideFile({item(0x04, {0x02, 5, 'R', 'a', 'd', 'i', 'o'}), item(0x06, text("de")),
                                  schedule(scope(EVENING, EVENING + 3 * HOUR, {id(0x1001), id(0x1002)}),
                                           {programme(1, "\x02 one", EVENING, HOUR), programme(2, name(0x12, std::string(400, 'x')), {when(EVENING + HOUR, HOUR)}),
                                            programme(3, "three", EVENING + 2 * HOUR, HOUR)})});
    Reader r;
    check(r.read(file) && r.services() == "1001 1002" && r.got[0].events.size() == 3, "(a file with three programmes)");
    std::mt19937 rng(1);
    bool sane = true;
    for (size_t cut = 0; cut < file.size(); cut++) {
        // cut off as it is, and with the lengths of the outer elements made to fit
        Bytes part(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(cut));
        r.read(part);
        sane = sane && r.got.size() <= 2;
        if (cut > 4) {
            r.read(item(0x02, Bytes(file.begin() + 4, file.begin() + static_cast<std::ptrdiff_t>(cut))));
            sane = sane && r.got.size() <= 2 && (r.got.empty() || r.got[0].events.size() <= 3);
        }
    }
    for (int i = 0; i < 20000; i++) {
        Bytes wrong = file;
        for (unsigned k = rng() % 4 + 1; k > 0; k--) wrong[rng() % wrong.size()] = static_cast<uint8_t>(rng());
        r.read(wrong, motParameter(0x27, Bytes(rng() % 20, static_cast<uint8_t>(rng()))));
        sane = sane && r.got.size() <= 64;
    }
    check(sane, "cut and damaged files give no more than there is");

    // A short name made of tokens that stand for long strings
    Bytes tokens;
    for (uint8_t t : {0x01, 0x02, 0x03}) {
        tokens.push_back(t);
        tokens.push_back(255);
        tokens.insert(tokens.end(), 255, 'A');
    }
    Bytes many;
    for (unsigned i = 0; i < 6000; i++) append(many, programme(i, name(0x12, std::string(100, '\x02')), {when(EVENING + i, 1)}));
    // (this takes a length of three bytes, which the helper does not make)
    const auto large = [](uint8_t tag, const Bytes& contents) {
        Bytes b = {tag, 0xFF, static_cast<uint8_t>(contents.size() >> 16), static_cast<uint8_t>(contents.size() >> 8), static_cast<uint8_t>(contents.size())};
        append(b, contents);
        return b;
    };
    const Bytes bomb = large(0x02, cat({item(0x04, tokens), large(0x21, cat({scope(EVENING, EVENING + 3 * HOUR, {id(0x1001)}), many}))}));
    r.read(bomb);
    size_t texts = 0, longest = 0;
    for (const auto& s : r.got) {
        for (const auto& e : s.events) {
            texts += e.title.size();
            longest = std::max(longest, e.title.size());
        }
    }
    std::printf("-- a file of %zu KB: %zu programmes, %zu KB of titles, the longest %zu bytes\n", bomb.size() / 1024, r.got.empty() ? 0 : r.got[0].events.size(), texts / 1024, longest);
    check(r.got.size() == 1 && !r.got[0].events.empty() && texts <= 4 * 1024 * 1024 && longest < 10000, "a file whose tokens make it grow has its limits");
    check(!r.read(large(0x02, Bytes(1100 * 1024, 0))), "one of more than a megabyte is not read");
}

// ---------------------------------------------------------------------------
// What the stream processor takes for a file of the guide
// ---------------------------------------------------------------------------

static void testObjects() {
    struct Processor {
        DabStreamProcessor p;
        std::vector<ServiceSchedule> got;
        Processor() {
            p.setScheduleCallback([this](const ServiceSchedule& s) { got.push_back(s); });
        }
        // How many schedules the file gives
        size_t object(uint16_t transport_id, int type, int subtype, const std::string& file_name, const Bytes& file, const Bytes& parameters = {}, uint32_t source = 1) {
            const Bytes header = motHeader({transport_id, type, subtype, file_name, file, parameters});
            MOTHeaderInfo info;
            size_t size = 0;
            parseMotHeader(header.data(), header.size(), info, size);
            const size_t before = got.size();
            p.onMotObject(source, transport_id, info, file.data(), file.size());
            return got.size() - before;
        }
    };
    const auto file = [](uint16_t sid, const std::string& title) {
        return guideFile({schedule(scope(EVENING, EVENING + HOUR, {id(sid)}), {programme(1, title, EVENING, HOUR)})});
    };
    const Bytes news = file(0x1001, "News");
    {
        Processor s;
        check(s.object(1, 7, 1, "4F2A", news) == 1 && s.object(2, 7, 1, "", news) == 1, "programme information is recognised by its type, whatever its name");
        check(s.object(3, 7, 0, "w20251225d1001c0.EHB", news) == 0 && s.object(4, 7, 2, "w20251225d1001c0.EHB", news) == 0 &&
                  s.object(5, 2, 1, "w20251225d1001c0.EHB", news) == 0,
              "service and group information and images are something else");
        check(s.object(6, 0, 0, "w20251225d1001c0.EHB", news) == 1 && s.object(7, 0, 0, "4F2A", news) == 0, "without that type the old names count");
        check(s.object(8, 7, 1, "a", news, motParameter(0x21, {2})) == 0 && s.object(9, 7, 1, "b", news, motParameter(0x21, {1, 2})) == 1,
              "what is only for the advanced profile is passed over");
    }
    {
        // The carousel goes round. Every file is read once, and again when it has changed.
        Processor s;
        size_t told = 0;
        for (int round = 0; round < 3; round++) {
            told += s.object(1, 7, 1, "a", news);
            told += s.object(2, 7, 1, "b", file(0x1002, "Concert"));
            told += s.object(1, 7, 1, "a", file(0x1003, "Radio play"), {}, 2);   // (another carousel with the same ids)
        }
        check(told == 3, "a file that comes round is read once");
        check(s.object(1, 7, 1, "a", file(0x1001, "Late news")) == 1 && s.got.back().events[0].title == "Late news", "and again when it has changed under its id");
        s.p.setEnsembleId(ECC, EID);
        check(s.object(1, 7, 1, "a", file(0x1001, "Late news")) == 1, "or when another ensemble is known, since it decides which services are meant");
    }
}

int main() {
    testStandard();
    testServices();
    testTimes();
    testTexts();
    testDamaged();
    testObjects();
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
