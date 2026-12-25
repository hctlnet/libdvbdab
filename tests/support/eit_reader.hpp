// Gets the programme guide back out of a transport stream: the events of the EIT
// schedule of each service

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace dvbdab::test {

class EitReader {
public:
    struct Event {
        int duration;        // in seconds
        std::string title, description;
    };
    using Events = std::map<time_t, Event>;   // by their start

    // The schedule of each service as it was sent the last time
    std::map<uint16_t, Events> schedules;
    std::set<uint16_t> services;              // in the SDT
    size_t largest_section{0}, wrong{0};      // sections that are too large or do not come in order

    void feed(const uint8_t* ts, size_t len) {
        for (size_t at = 0; at + 188 <= len; at += 188) packet(ts + at);
    }

    // The version of the table of a service
    int version(uint16_t sid) const {
        const auto table = tables_.find(sid);
        return table == tables_.end() ? -1 : table->second.version;
    }

    // "20:00 News, 21:00 Concert": what the schedule of a service has
    std::string text(uint16_t sid) const {
        const auto schedule = schedules.find(sid);
        std::string out;
        if (schedule == schedules.end()) return out;
        for (const auto& [start, event] : schedule->second) {
            char clock[16];
            struct tm tm;
            gmtime_r(&start, &tm);
            std::strftime(clock, sizeof(clock), "%H:%M", &tm);
            out += (out.empty() ? "" : ", ") + std::string(clock) + " " + event.title;
        }
        return out;
    }

private:
    static int bcd(uint8_t b) { return (b >> 4) * 10 + (b & 0x0F); }

    void packet(const uint8_t* p) {
        const uint16_t pid = static_cast<uint16_t>((p[1] & 0x1F) << 8 | p[2]);
        if (pid != 0x11 && pid != 0x12) return;
        size_t at = p[3] & 0x20 ? 5u + p[4] : 4u;
        std::vector<uint8_t>& collected = sections_[pid];
        if (p[1] & 0x40) {   // a section begins in this packet
            const size_t begin = at + 1 + p[at];
            collected.insert(collected.end(), p + at + 1, p + begin);
            take(pid, collected);
            collected.assign(p + begin, p + 188);
        } else {
            collected.insert(collected.end(), p + at, p + 188);
        }
        take(pid, collected);
    }

    void take(uint16_t pid, std::vector<uint8_t>& collected) {
        while (collected.size() >= 3 && collected[0] != 0xFF) {
            const size_t size = 3 + static_cast<size_t>((collected[1] & 0x0F) << 8 | collected[2]);
            if (collected.size() < size) return;
            section(pid, collected.data(), size);
            collected.erase(collected.begin(), collected.begin() + static_cast<std::ptrdiff_t>(size));
        }
        if (!collected.empty() && collected[0] == 0xFF) collected.clear();
    }

    void section(uint16_t pid, const uint8_t* s, size_t size) {
        if (pid == 0x11 && s[0] == 0x42) {
            for (size_t at = 11; at + 5 <= size - 4; at += 5u + static_cast<size_t>((s[at + 3] & 0x0F) << 8 | s[at + 4])) {
                services.insert(static_cast<uint16_t>(s[at] << 8 | s[at + 1]));
            }
        }
        if (pid != 0x12 || s[0] != 0x50) return;
        const uint16_t sid = static_cast<uint16_t>(s[3] << 8 | s[4]);
        largest_section = std::max(largest_section, size);
        if (size > 4096) wrong++;
        Table& table = tables_[sid];
        const int version = s[5] >> 1 & 0x1F;
        if (s[6] == 0) table = Table{version, 0, {}};
        if (s[6] != table.next || version != table.version) {
            wrong++;
            return;
        }
        table.next++;
        for (size_t at = 14; at + 12 <= size - 4;) {
            const size_t descriptors = static_cast<size_t>((s[at + 10] & 0x0F) << 8 | s[at + 11]);
            const time_t start = (static_cast<time_t>(s[at + 2] << 8 | s[at + 3]) - 40587) * 86400 + bcd(s[at + 4]) * 3600 +
                                 bcd(s[at + 5]) * 60 + bcd(s[at + 6]);
            Event event{bcd(s[at + 7]) * 3600 + bcd(s[at + 8]) * 60 + bcd(s[at + 9]), {}, {}};
            const uint8_t* d = s + at + 12;
            if (descriptors > 7 && d[0] == 0x4D) {   // the short_event_descriptor: a language and two texts in UTF-8
                const size_t title = d[5], description = d[6 + title];
                if (title) event.title.assign(reinterpret_cast<const char*>(d + 7), title - 1);
                if (description) event.description.assign(reinterpret_cast<const char*>(d + 8 + title), description - 1);
            }
            table.events[start] = event;
            at += 12 + descriptors;
        }
        if (s[6] == s[7]) schedules[sid] = table.events;
    }

    struct Table {
        int version{-1};
        int next{0};          // the number of the section that has to come
        Events events;
    };
    std::map<uint16_t, std::vector<uint8_t>> sections_;   // what has been collected on a PID
    std::map<uint16_t, Table> tables_;                    // by service: the one that is coming
};

} // namespace dvbdab::test
