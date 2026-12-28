#include "ehb_parser.hpp"
#include "spi_tlv.hpp"
#include "../logging.h"
#include <algorithm>
#include <map>
#include <utility>

namespace dvbdab {

namespace {

// Tags of ETSI TS 102 371
constexpr uint8_t TAG_CDATA = 0x01;
constexpr uint8_t TAG_EPG = 0x02;
constexpr uint8_t TAG_TOKEN_TABLE = 0x04;
constexpr uint8_t TAG_DEFAULT_LANGUAGE = 0x06;
constexpr uint8_t TAG_SHORT_NAME = 0x10;
constexpr uint8_t TAG_MEDIUM_NAME = 0x11;
constexpr uint8_t TAG_LONG_NAME = 0x12;
constexpr uint8_t TAG_MEDIA_DESCRIPTION = 0x13;
constexpr uint8_t TAG_LOCATION = 0x19;
constexpr uint8_t TAG_SHORT_DESCRIPTION = 0x1A;
constexpr uint8_t TAG_LONG_DESCRIPTION = 0x1B;
constexpr uint8_t TAG_PROGRAMME = 0x1C;
constexpr uint8_t TAG_SCHEDULE = 0x21;
constexpr uint8_t TAG_SCOPE = 0x24;
constexpr uint8_t TAG_SERVICE_SCOPE = 0x25;
constexpr uint8_t TAG_TIME = 0x2C;
constexpr uint8_t TAG_LOCATION_BEARER = 0x2D;

constexpr uint8_t ATTR_LANGUAGE = 0x80;        // of a name or a description
constexpr uint8_t ATTR_SCOPE_START = 0x80;
constexpr uint8_t ATTR_SCOPE_STOP = 0x81;
constexpr uint8_t ATTR_ID = 0x80;              // of a serviceScope and a bearer
constexpr uint8_t ATTR_SHORT_ID = 0x81;        // of a programme
constexpr uint8_t ATTR_TIME = 0x80;            // of a time
constexpr uint8_t ATTR_DURATION = 0x81;

// Parameters of the MOT header that belong to the programme guide (clause 6.4)
constexpr uint8_t CONTENT_TYPE_GUIDE = 7;
constexpr uint8_t PARAM_SCOPE_START = 0x25;
constexpr uint8_t PARAM_SCOPE_END = 0x26;
constexpr uint8_t PARAM_SCOPE_ID = 0x27;

// Limits, because tokens can make a small file very large
constexpr size_t MAX_FILE = 1024 * 1024;
constexpr size_t MAX_TEXT = 8192;                  // one text
constexpr size_t MAX_TEXTS = 4 * 1024 * 1024;      // all texts of a file
constexpr size_t MAX_EVENTS = 4096;
constexpr size_t MAX_SERVICES = 64;                // an ensemble has no more than that

constexpr uint32_t DURATION_NOT_SAID = 3600;
constexpr uint32_t DURATION_LONGEST = 65520;       // the field ends at 65535, which encoders use for whole days

// These bytes stand for the strings of the token table
bool isToken(uint8_t b) {
    return (b >= 0x01 && b <= 0x08) || b == 0x0B || b == 0x0C || (b >= 0x0E && b <= 0x13);
}

// A point in time (clause 4.7.4): a reserved bit, the date as Modified Julian
// Date (17 bits), a reserved bit, one flag for a local time offset and one for
// seconds behind it, hours (5) and minutes (6). The time is UTC; the offset
// only tells what the clocks of the listeners show. Returns 0 if it is not a
// valid time.
time_t timePoint(const uint8_t* data, size_t len) {
    if (len < 4) return 0;
    const uint32_t v = static_cast<uint32_t>(data[0]) << 24 | static_cast<uint32_t>(data[1]) << 16 |
                       static_cast<uint32_t>(data[2]) << 8 | data[3];
    const uint32_t mjd = v >> 14 & 0x1FFFF, hours = v >> 6 & 0x1F, minutes = v & 0x3F;
    constexpr uint32_t MJD_1970 = 40587;
    if (mjd < MJD_1970 || hours > 23 || minutes > 59) return 0;
    const uint32_t seconds = (v & 0x800) && len >= 6 ? data[4] >> 2 : 0;
    return static_cast<time_t>(mjd - MJD_1970) * 86400 + hours * 3600 + minutes * 60 + (seconds < 60 ? seconds : 0);
}

// Adds the service that this name means here, if it has a service id of 16 bits
void addService(std::vector<uint16_t>& services, const SpiEnsemble& ensemble, const SpiBearer& bearer) {
    if (bearer.sid > 0xFFFF || !ensemble.means(bearer) || services.size() >= MAX_SERVICES) return;
    const uint16_t sid = static_cast<uint16_t>(bearer.sid);
    if (std::find(services.begin(), services.end(), sid) == services.end()) services.push_back(sid);
}

struct Programme {
    EpgEvent event;
    std::vector<uint16_t> services;   // it is only for these services of the schedule; empty: for all
};

struct Schedule {
    bool names_services{false};       // whether it says which services it is for
    std::vector<uint16_t> services;   // those of them that this ensemble has
    time_t from{0}, until{0};
    std::vector<Programme> programmes;
};

// Reads the elements of a file. An element that is cut off is read as far as it goes.
class FileReader {
public:
    explicit FileReader(const SpiEnsemble& ensemble) : ensemble_(ensemble) {}

    std::string language;
    std::vector<Schedule> schedules;

    bool read(const uint8_t* data, size_t len) {
        SpiItem epg, e;
        if (!SpiItems(data, len).next(epg) || epg.tag != TAG_EPG) return false;
        for (SpiItems items(epg); items.next(e);) {
            if (e.tag == TAG_TOKEN_TABLE) tokenTable(e);
            else if (e.tag == TAG_DEFAULT_LANGUAGE) defaultLanguage(e);
            else if (e.tag == TAG_SCHEDULE && schedules.size() < MAX_SERVICES) schedule(e);
        }
        return true;
    }

private:
    // A tag, a length - always one byte here - and the string
    void tokenTable(const SpiItem& table) {
        for (size_t pos = 0; pos + 2 <= table.len;) {
            const uint8_t token = table.data[pos];
            const size_t size = table.data[pos + 1];
            pos += 2;
            if (size > table.len - pos) break;
            tokens_[token].assign(reinterpret_cast<const char*>(table.data + pos), size);
            pos += size;
        }
    }

    void defaultLanguage(const SpiItem& e) {
        std::string code(reinterpret_cast<const char*>(e.data), e.len);
        if (code.size() != 2 && code.size() != 3) return;
        for (char& c : code) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c < 'a' || c > 'z') return;
        }
        language = code;
    }

    void schedule(const SpiItem& element) {
        Schedule s;
        SpiItem e;
        for (SpiItems items(element); items.next(e);) {
            if (e.tag == TAG_SCOPE) scope(e, s);
            else if (e.tag == TAG_PROGRAMME) programme(e, s);
        }
        schedules.push_back(std::move(s));
    }

    void scope(const SpiItem& element, Schedule& s) {
        SpiItem e, id;
        for (SpiItems items(element); items.next(e);) {
            if (e.tag == ATTR_SCOPE_START) s.from = timePoint(e.data, e.len);
            else if (e.tag == ATTR_SCOPE_STOP) s.until = timePoint(e.data, e.len);
            else if (e.tag == TAG_SERVICE_SCOPE) {
                SpiBearer bearer;
                for (SpiItems ids(e); ids.next(id);) {
                    if (id.tag != ATTR_ID || !readSpiBearer(id.data, id.len, bearer)) continue;
                    s.names_services = true;
                    addService(s.services, ensemble_, bearer);
                }
            }
        }
    }

    void programme(const SpiItem& element, Schedule& s) {
        // The longest name and the longest description there are; of several
        // of the same kind (in other languages) the first one
        EpgEvent event;
        uint8_t name = 0, description = 0;
        SpiItem e, f;
        std::vector<Programme> times;
        for (SpiItems items(element); items.next(e);) {
            if (e.tag == TAG_SHORT_NAME || e.tag == TAG_MEDIUM_NAME || e.tag == TAG_LONG_NAME) {
                take(e, event.title, name);
            } else if (e.tag == TAG_MEDIA_DESCRIPTION) {
                for (SpiItems parts(e); parts.next(f);) {
                    if (f.tag == TAG_SHORT_DESCRIPTION || f.tag == TAG_LONG_DESCRIPTION) take(f, event.description, description);
                }
            } else if (e.tag == TAG_LOCATION) {
                location(e, times);
            } else if (e.tag == ATTR_SHORT_ID && e.len >= 3) {
                event.event_id = static_cast<uint32_t>(e.data[0]) << 16 | static_cast<uint32_t>(e.data[1]) << 8 | e.data[2];
            }
        }
        for (Programme& p : times) {
            if (events_ >= MAX_EVENTS) return;
            // (the texts of a repeat count like those of any other programme)
            texts_ += event.title.size() + event.description.size();
            if (texts_ > MAX_TEXTS) return;
            events_++;
            p.event.title = event.title;
            p.event.description = event.description;
            p.event.event_id = event.event_id;
            s.programmes.push_back(std::move(p));
        }
    }

    // Takes the text of the element if it is of a better kind than the one that
    // is there. (The tags are in the order of their length.)
    void take(const SpiItem& element, std::string& out, uint8_t& kind) {
        if (element.tag <= kind) return;
        std::string s = text(element);
        if (s.empty()) return;
        out = std::move(s);
        kind = element.tag;
    }

    // The times of a location. It can name services; then it is only for them.
    void location(const SpiItem& element, std::vector<Programme>& times) {
        bool limited = false;
        std::vector<uint16_t> services;
        std::vector<EpgEvent> events;
        SpiItem e, a;
        for (SpiItems items(element); items.next(e);) {
            if (e.tag == TAG_TIME) {
                EpgEvent event;
                for (SpiItems attributes(e); attributes.next(a);) {
                    if (a.tag == ATTR_TIME) event.start_time = timePoint(a.data, a.len);
                    else if (a.tag == ATTR_DURATION && a.len >= 2) event.duration_seconds = static_cast<uint32_t>(a.data[0] << 8 | a.data[1]);
                }
                if (event.duration_seconds == 0) event.duration_seconds = DURATION_NOT_SAID;
                else if (event.duration_seconds >= DURATION_LONGEST) event.duration_seconds = EpgEvent::OPEN_END;
                if (event.start_time > 0 && events.size() < MAX_EVENTS) events.push_back(event);
            } else if (e.tag == TAG_LOCATION_BEARER) {
                SpiBearer bearer;
                for (SpiItems attributes(e); attributes.next(a);) {
                    if (a.tag != ATTR_ID || !readSpiBearer(a.data, a.len, bearer)) continue;
                    limited = true;
                    addService(services, ensemble_, bearer);
                }
            }
        }
        if (limited && services.empty()) return;
        for (EpgEvent& event : events) {
            if (times.size() < MAX_EVENTS) times.push_back({std::move(event), services});
        }
    }

    // The text of a name or a description: its language may come first, and
    // the text itself is a CDATA section
    std::string text(const SpiItem& element) {
        const uint8_t* data = element.data;
        size_t len = element.len;
        SpiItem e;
        if (len && data[0] == ATTR_LANGUAGE) {
            if (!SpiItems(data, len).next(e)) return {};
            len -= static_cast<size_t>(e.data - data) + e.len;
            data = e.data + e.len;
        }
        if (len && data[0] == TAG_CDATA) {
            if (!SpiItems(data, len).next(e)) return {};
            data = e.data;
            len = e.len;
        }
        std::string out;
        for (size_t i = 0; i < len && data[i] && out.size() < MAX_TEXT; i++) {
            if (!isToken(data[i])) {
                out += static_cast<char>(data[i]);
                continue;
            }
            const auto token = tokens_.find(data[i]);
            if (token != tokens_.end()) out += token->second;
        }
        return out;
    }

    const SpiEnsemble ensemble_;
    std::map<uint8_t, std::string> tokens_;
    size_t events_{0};
    size_t texts_{0};
};

// Encoders of the first years named the service only in the name of the file:
// "w20251220ddf95c0.EHB" is what service DF95 broadcasts on 20 December 2025
bool readFilename(const std::string& name, time_t& day, uint16_t& sid) {
    const size_t slash = name.rfind('/');
    const std::string file = slash == std::string::npos ? name : name.substr(slash + 1);
    if (file.size() < 14 || file[0] != 'w' || file[9] != 'd') return false;
    int digits[8];
    for (size_t i = 0; i < 8; i++) {
        if (file[1 + i] < '0' || file[1 + i] > '9') return false;
        digits[i] = file[1 + i] - '0';
    }
    unsigned id = 0;
    for (size_t i = 10; i < 14; i++) {
        const char c = file[i];
        unsigned v = 0;
        if (c >= '0' && c <= '9') v = static_cast<unsigned>(c - '0');
        else if (c >= 'a' && c <= 'f') v = static_cast<unsigned>(c - 'a') + 10;
        else if (c >= 'A' && c <= 'F') v = static_cast<unsigned>(c - 'A') + 10;
        else return false;
        id = id << 4 | v;
    }
    struct tm tm = {};
    tm.tm_year = digits[0] * 1000 + digits[1] * 100 + digits[2] * 10 + digits[3] - 1900;
    tm.tm_mon = digits[4] * 10 + digits[5] - 1;
    tm.tm_mday = digits[6] * 10 + digits[7];
    day = timegm(&tm);
    sid = static_cast<uint16_t>(id);
    return true;
}

} // namespace

bool EhbParser::parse(const std::string& filename, const uint8_t* data, size_t len) {
    MOTHeaderInfo header;
    header.content_name = filename;
    return parse(header, data, len);
}

bool EhbParser::parse(const MOTHeaderInfo& header, const uint8_t* data, size_t len) {
    const SpiEnsemble ensemble{ecc_, eid_};
    FileReader file(ensemble);
    if (!data || len > MAX_FILE || !file.read(data, len)) return false;

    // What the header says about the file as a whole
    bool names_services = false;
    std::vector<uint16_t> services;
    time_t from = 0, until = 0;
    if (header.content_type == CONTENT_TYPE_GUIDE) {
        for (const auto& [id, value] : header.parameters) {
            if (id == PARAM_SCOPE_START) from = timePoint(value.data(), value.size());
            else if (id == PARAM_SCOPE_END) until = timePoint(value.data(), value.size());
            else if (id == PARAM_SCOPE_ID) {
                // One service, or several in a row
                SpiBearer bearer;
                for (size_t pos = 0; const size_t n = readSpiBearer(value.data() + pos, value.size() - pos, bearer); pos += n) {
                    names_services = true;
                    addService(services, ensemble, bearer);
                }
            }
        }
    }
    time_t day = 0;
    uint16_t sid = 0;
    if (readFilename(header.content_name, day, sid) && !names_services) {
        names_services = true;
        services.push_back(sid);
    }

    // A schedule that names no services is for those of the header - unless
    // there are several of both and nothing tells which belongs to which
    std::vector<Schedule> found;
    for (Schedule& s : file.schedules) {
        if (!s.names_services && (file.schedules.size() == 1 || services.size() == 1)) {
            s.names_services = names_services;
            s.services = services;
        }
        if (!s.names_services) {
            LOG_DEBUG(EPG, "\"" << header.content_name << "\" does not say which service it is about");
            continue;
        }
        if (s.services.empty()) continue;   // they are all in other ensembles
        if (!s.from) s.from = from;
        if (!s.until) s.until = until;
        // A service may have its programmes in several schedules
        const auto same = std::find_if(found.begin(), found.end(), [&](const Schedule& f) {
            return f.services == s.services && f.from == s.from && f.until == s.until;
        });
        if (same == found.end()) {
            found.push_back(std::move(s));
        } else {
            same->programmes.insert(same->programmes.end(), std::make_move_iterator(s.programmes.begin()),
                                    std::make_move_iterator(s.programmes.end()));
        }
    }

    bool any = false;
    for (const Schedule& s : found) {
        // A schedule without programmes cancels what was there, provided that it names a period
        if (s.programmes.empty() && (!s.from || s.until <= s.from)) continue;
        for (const uint16_t service : s.services) {
            last_schedule_ = ServiceSchedule{};
            last_schedule_.service_id = service;
            last_schedule_.base_date = day;
            last_schedule_.language = file.language;
            last_schedule_.scope_start = s.from;
            last_schedule_.scope_end = s.until;
            for (const Programme& p : s.programmes) {
                if (p.services.empty() || std::find(p.services.begin(), p.services.end(), service) != p.services.end()) {
                    last_schedule_.events.push_back(p.event);
                }
            }
            if (schedule_callback_) schedule_callback_(last_schedule_);
            any = true;
        }
    }
    return any;
}

} // namespace dvbdab
