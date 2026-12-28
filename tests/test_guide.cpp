// Tests for the programme guide: the programme information files of ETSI TS 102
// 371 - which services they are for, their times and texts -, and the whole way
// from the packets of a data subchannel or the X-PAD of an audio service to the
// EIT. Synthetic data, no capture needed.

#include <dvbdab/dvbdab_c.h>
#include "../src/output/dab_stream_processor.hpp"
#include "../src/parsers/ehb_parser.hpp"
#include "support/eit_reader.hpp"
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

// ---------------------------------------------------------------------------
// From the ensemble to the EIT
// ---------------------------------------------------------------------------

// An image with four letters by which it is found again
static Bytes png(const std::string& mark) {
    Bytes b = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 128, 0, 0, 0, 128, 8, 2, 0, 0, 0};
    b.resize(200, 0x33);
    std::copy(mark.begin(), mark.end(), b.begin() + 60);
    return b;
}

// An ensemble as TS NI, and the streamer that reads it
class Broadcast {
public:
    Ensemble ensemble{EID, "Test Ensemble", {}, {{0x04, 0x09, 0x00, ECC, 0x01}}};   // (with its country)
    PacketSender data;                  // what its data subchannel sends
    EitReader eit;
    std::vector<std::pair<uint16_t, std::string>> logos;   // the service and the mark of the image

    static constexpr int DATA = 40;     // the data subchannel

    Broadcast() {
        dvbdab_streamer_config_t config{};
        config.format = DVBDAB_FORMAT_TSNI;
        config.pid = packer_.pid;
        streamer_ = dvbdab_streamer_create(&config);
        dvbdab_streamer_set_output(streamer_, [](void* self, const uint8_t* ts, size_t len) { static_cast<Broadcast*>(self)->output(ts, len); }, this);
        dvbdab_streamer_set_logo_callback(streamer_, [](void* self, const dvbdab_logo_t* l) {
            static_cast<Broadcast*>(self)->logos.emplace_back(l->sid, std::string(reinterpret_cast<const char*>(l->data) + 60, 4));
        }, this);
        dvbdab_streamer_start_all(streamer_);
    }
    ~Broadcast() { dvbdab_streamer_destroy(streamer_); }
    Broadcast(const Broadcast&) = delete;
    Broadcast& operator=(const Broadcast&) = delete;

    void addAudio(uint16_t sid, int subchannel) {
        ensemble.services.push_back({sid, "Service " + std::to_string(subchannel), subchannel, 32, false});
    }
    void addData(int subchannel = DATA) { ensemble.services.push_back({0, "", subchannel, 48, false, true}); }

    // (what is sent in the first second is lost: the services are not known yet)
    void run(double seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 1000 / 24); i++) {
            const Bytes frame = etiFrame(ensemble, frame_++, [this](const Service& s) {
                const size_t size = static_cast<size_t>(s.kbps) * 3;
                if (s.packets) return s.subchannel == DATA ? data.frame(size) : packetsOfNobody(size);
                return mpegFrame(size, s.subchannel);
            });
            for (const auto& p : packer_.pack(frame)) dvbdab_streamer_feed(streamer_, p.data(), p.size());
        }
    }

    // Puts data groups into the X-PAD of an audio subchannel, with this application type
    // (and the next one for their continuation)
    void sendXpad(int subchannel, uint8_t type, const std::vector<Bytes>& groups) {
        for (const auto& g : groups) {
            for (size_t at = 0; at < g.size(); at += 48) {
                Bytes field;
                if (at == 0) {
                    field = {0x01, static_cast<uint8_t>(7 << 5 | type), 0x00};   // the length indicator, 48 bytes of the group, the end of the list
                    Bytes length;
                    appendNumber(length, g.size(), 2);
                    appendCrc(length, 0);
                    append(field, length);
                } else {
                    field = {static_cast<uint8_t>(7 << 5 | (type + 1)), 0x00};
                }
                const size_t list = field.size(), end = std::min(at + 48, g.size());
                field.insert(field.end(), g.begin() + static_cast<std::ptrdiff_t>(at), g.begin() + static_cast<std::ptrdiff_t>(end));
                field.resize(list + 48, 0);
                xpad_[subchannel].push_back(field);
            }
        }
    }

    // Whether this image was a slide of a service: they go out in its RDS
    bool showed(const std::string& mark) const { return std::search(rds_.begin(), rds_.end(), mark.begin(), mark.end()) != rds_.end(); }

private:
    void output(const uint8_t* ts, size_t len) {
        eit.feed(ts, len);
        for (size_t at = 0; at + 188 <= len; at += 188) {
            const uint8_t* p = ts + at;
            const size_t payload = p[3] & 0x20 ? 5u + p[4] : 4u;
            if ((p[1] & 0x1F) == 0x11 && payload < 188) rds_.insert(rds_.end(), p + payload, p + 188);
        }
    }

    static Bytes packetsOfNobody(size_t size) {
        Bytes b;
        while (b.size() < size) append(b, packet(0, 0, true, true, {}));
        return b;
    }

    // A frame of MPEG-1 Layer II with 32 kbit/s (48 kHz, mono): the X-PAD is written from
    // back to front, in front of a checksum of two bytes and the two bytes of the F-PAD
    Bytes mpegFrame(size_t size, int subchannel) {
        Bytes f(size, 0x11);
        f[0] = 0xFF;
        f[1] = 0xFD;
        f[2] = 0x14;
        f[3] = 0xC0;
        f[size - 2] = f[size - 1] = 0x00;
        auto& queue = xpad_[subchannel];
        if (queue.empty()) return f;
        std::copy(queue.front().rbegin(), queue.front().rend(), f.end() - 4 - static_cast<std::ptrdiff_t>(queue.front().size()));
        f[size - 2] = 0x20;   // an X-PAD of variable size
        f[size - 1] = 0x02;   // with a list of its contents
        queue.pop_front();
        return f;
    }

    dvbdab_streamer_t* streamer_;
    TsniPacker packer_;
    int frame_{0};
    std::map<int, std::deque<Bytes>> xpad_;
    Bytes rds_;
};

static void testEit() {
    // Full hours around now: the EIT leaves out what was over long ago
    const time_t now = time(nullptr) / HOUR * HOUR;
    const auto clock = [&](int hours) {
        char s[16];
        const time_t t = now + hours * HOUR;
        struct tm tm;
        gmtime_r(&t, &tm);
        std::strftime(s, sizeof(s), "%H:%M", &tm);
        return std::string(s);
    };
    struct Entry {
        int start, hours;
        const char* title;
    };
    // A file for one service about the hours from ... until
    const auto day = [&](uint16_t tid, uint16_t sid, int from, int until, const std::vector<Entry>& entries) {
        Bytes programmes;
        for (const auto& e : entries) append(programmes, programme(1, e.title, now + e.start * HOUR, static_cast<unsigned>(e.hours * HOUR)));
        return MotFile{tid, 7, 1, "f" + std::to_string(tid), guideFile({schedule(scope(now + from * HOUR, now + until * HOUR, {id(sid)}), {programmes})}), {}};
    };
    const auto say = [&](const std::vector<Entry>& entries) {
        std::string out;
        for (const auto& e : entries) out += (out.empty() ? "" : ", ") + clock(e.start) + " " + e.title;
        return out;
    };

    {
        const std::vector<Entry> one = {{0, 1, "News"}, {1, 1, "Concert"}, {2, 1, "Play"}, {3, 1, "Night"}}, tomorrow = {{4, 2, "Morning"}, {6, 1, "Noon"}},
                                 two = {{0, 4, "Music"}};
        Broadcast b;
        b.addAudio(0x1001, 1);
        b.addAudio(0x1002, 2);
        b.addData();
        b.run(2);
        b.data.carousel(3, 1, {day(1, 0x1001, 0, 4, one), day(2, 0x1001, 4, 8, tomorrow), day(3, 0x1002, 0, 4, two)});
        b.run(14);
        std::vector<Entry> all = one;
        all.insert(all.end(), tomorrow.begin(), tomorrow.end());
        check(b.eit.text(0x1001) == say(all) && b.eit.text(0x1002) == say(two) && b.eit.wrong == 0, "the programme guide of a data subchannel is in the EIT");

        // The concert begins an hour later, and the play is cancelled
        const std::vector<Entry> moved = {{0, 2, "News"}, {2, 1, "Concert"}, {3, 1, "Night"}};
        b.data.carousel(3, 2, {day(4, 0x1001, 0, 4, moved), day(2, 0x1001, 4, 8, tomorrow), day(3, 0x1002, 0, 4, two)});
        b.run(14);
        all = moved;
        all.insert(all.end(), tomorrow.begin(), tomorrow.end());
        check(b.eit.text(0x1001) == say(all) && b.eit.text(0x1002) == say(two), "a programme that is moved is there once, a cancelled one is gone, the next day stays");
        const auto& news = b.eit.schedules[0x1001];
        check(!news.empty() && news.begin()->second.duration == 2 * HOUR, "with its new duration");

        // Nothing is on tomorrow
        b.data.carousel(3, 3, {day(4, 0x1001, 0, 4, moved), day(5, 0x1001, 4, 8, {}), day(3, 0x1002, 0, 4, two)});
        b.run(14);
        check(b.eit.text(0x1001) == say(moved), "a day without programmes empties that day");
    }

    // Services that come later than their guide: with the next round it is there, also
    // when their subchannels were read as data until then
    for (int late : {1, 5, 12}) {
        const std::vector<Entry> one = {{0, 1, "News"}, {1, 1, "Concert"}};
        Broadcast b;
        b.addAudio(0x1001, 1);
        b.addAudio(0x1002, 2);
        for (int i = 0; i < late; i++) b.addData(10 + i);
        b.addData();
        const uint16_t last = static_cast<uint16_t>(0x1100 + late - 1);
        const std::vector<MotFile> files = {day(1, 0x1001, 0, 4, one), day(2, last, 0, 4, one)};
        b.run(2);
        b.data.carousel(3, 1, files);
        b.run(4);
        for (auto& s : b.ensemble.services) {
            if (s.packets && s.subchannel != Broadcast::DATA) {
                s = {static_cast<unsigned>(0x1100 + s.subchannel - 10), "Late " + std::to_string(s.subchannel), s.subchannel, 48, false};
            }
        }
        b.run(4);
        b.data.carousel(3, 1, files);
        b.run(14);
        check(b.eit.services.size() == static_cast<size_t>(2 + late) && b.eit.text(0x1001) == say(one) && b.eit.text(last) == say(one),
              std::to_string(late) + " service(s) that come later than the guide");
    }

    {
        // The same file for a service id of another country: this ensemble's own one is not touched
        const std::vector<Entry> one = {{0, 1, "News"}};
        const Bytes foreign = guideFile({schedule(scope(now, now + 4 * HOUR, {serviceId(0xE4, 0x4321, 0x1001)}), {programme(1, "Foreign", now, 3600)})});
        Broadcast b;
        b.addAudio(0x1001, 1);
        b.addData();
        b.run(2);
        b.data.carousel(3, 1, {day(1, 0x1001, 0, 4, one), {2, 7, 1, "foreign", foreign, {}}});
        b.run(14);
        check(b.eit.text(0x1001) == say(one), "the guide of a service with the same id in another country is left out");
    }

    // A guide in the X-PAD of an audio service: FIG 0/13 names the application type. With
    // 12, the type for MOT, nothing else in the FIC tells it from a slideshow.
    for (uint8_t type : {8, 12}) {
        const std::vector<Entry> one = {{0, 1, "News"}, {1, 1, "Concert"}};
        const Bytes information = item(0x03, item(0x26, cat({item(0x80, {ECC, EID >> 8, EID & 0xFF}),
                                                             item(0x28, cat({bearer(id(0x1001)), logo("logo.png", 2, 128, 128)}))})));
        const std::vector<MotFile> files = {day(1, 0x1001, 0, 4, one), {2, 7, 0, "si", information, {}}, {3, 2, 3, "logo.png", png("LOGO"), {}}};
        const auto groups = [&] {
            std::vector<Bytes> g = motSegments(MOT_DIRECTORY, 1, motDirectory(files));
            for (const auto& f : files) {
                for (auto& s : motSegments(MOT_BODY, f.id, f.body)) g.push_back(std::move(s));
            }
            return g;
        }();
        Broadcast b;
        b.addAudio(0x1001, 1);
        b.ensemble.figs.push_back({0x08, 0x0D, 0x10, 0x01, 0x01, 0x00, 0xE2, type, 0x3C});
        b.run(2);
        b.sendXpad(1, type, groups);
        b.run(14);
        check(b.eit.text(0x1001) == say(one) && b.logos == std::vector<std::pair<uint16_t, std::string>>{{0x1001, "LOGO"}} && !b.showed("LOGO"),
              "the guide and the logo in the X-PAD of a service, application type " + std::to_string(type));

        // The service stops that. On type 12 the slideshow comes back.
        b.ensemble.figs.back() = {0x08, 0x0D, 0x10, 0x01, 0x01, 0x00, 0x42, 12, 0x3C};
        b.run(2);
        const MotFile slide{9, 2, 3, "slide.png", png("SHOW"), {}};
        b.sendXpad(1, 12, motSegments(MOT_HEADER, slide.id, motHeader(slide)));
        b.sendXpad(1, 12, motSegments(MOT_BODY, slide.id, slide.body));
        b.run(2);
        check(b.showed("SHOW") && b.logos.size() == 1, "and a slideshow after it is one");
    }
}

int main() {
    dvbdab_set_log_level(DVBDAB_LOG_ERROR);
    testStandard();
    testServices();
    testTimes();
    testTexts();
    testDamaged();
    testObjects();
    testEit();
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
