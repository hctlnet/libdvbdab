// Synthetic files of the DAB programme guide in their binary form (ETSI TS 102
// 371): the service information, which names the logos, and the programme
// information

#pragma once

#include "eti_streams.hpp"
#include <cstdint>
#include <ctime>
#include <initializer_list>
#include <string>
#include <vector>

namespace dvbdab::test {

// An element or an attribute: the tag, the length (one byte, or 0xFE and two) and the contents
inline Bytes item(uint8_t tag, const Bytes& contents) {
    Bytes b{tag};
    if (contents.size() < 0xFE) {
        b.push_back(static_cast<uint8_t>(contents.size()));
    } else {
        b.push_back(0xFE);
        b.push_back(static_cast<uint8_t>(contents.size() >> 8));
        b.push_back(static_cast<uint8_t>(contents.size()));
    }
    append(b, contents);
    return b;
}

inline Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes b;
    for (const auto& p : parts) append(b, p);
    return b;
}

inline Bytes text(const std::string& s) { return Bytes(s.begin(), s.end()); }

// A name or a description: its text is a CDATA section
inline Bytes name(uint8_t tag, const std::string& s) { return item(tag, item(0x01, text(s))); }

// A service: with its ensemble, or - as in the files of the first years - without
// it for one of the same ensemble; its id has 16 or 32 bits
inline Bytes serviceId(uint8_t ecc, uint16_t eid, uint32_t sid, bool long_sid = false) {
    Bytes id{static_cast<uint8_t>(long_sid ? 0x50 : 0x40), ecc, static_cast<uint8_t>(eid >> 8), static_cast<uint8_t>(eid)};
    for (int shift = long_sid ? 24 : 8; shift >= 0; shift -= 8) id.push_back(static_cast<uint8_t>(sid >> shift));
    return id;
}
inline Bytes serviceId(uint16_t sid) { return {0x00, static_cast<uint8_t>(sid >> 8), static_cast<uint8_t>(sid)}; }

// ---- service information ----

inline Bytes bearer(const Bytes& service_id) { return item(0x29, item(0x80, service_id)); }

// A mediaDescription with an image (type 2 = an image of the given size, 4 = 32x32, 6 = 112x32)
inline Bytes logo(const std::string& url, int type, int width, int height) {
    const auto number = [](int v) { return Bytes{static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)}; };
    Bytes image = item(0x82, text(url));
    if (type) append(image, item(0x83, {static_cast<uint8_t>(type)}));
    if (width) append(image, item(0x84, number(width)));
    if (height) append(image, item(0x85, number(height)));
    return item(0x13, item(0x2B, image));
}

// ---- programme information ----

// A point in time in its short form, or with the local time offset in half hours that
// receivers may show, or with seconds as well
inline Bytes timePoint(time_t t, int offset = 0, bool with_seconds = false) {
    const uint32_t v = static_cast<uint32_t>(40587 + t / 86400) << 14 | (offset ? 0x1000u : 0u) | (with_seconds ? 0x800u : 0u) |
                       static_cast<uint32_t>(t % 86400 / 3600) << 6 | static_cast<uint32_t>(t % 3600 / 60);
    Bytes b{static_cast<uint8_t>(v >> 24), static_cast<uint8_t>(v >> 16), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)};
    if (with_seconds) append(b, {static_cast<uint8_t>(t % 60 << 2), 0x00});
    if (offset) b.push_back(static_cast<uint8_t>(offset < 0 ? 0x20 | -offset : offset));
    return b;
}

// A time of a programme. The duration is in seconds.
inline Bytes when(time_t start, unsigned duration) {
    return item(0x2C, cat({item(0x80, timePoint(start)),
                           item(0x81, {static_cast<uint8_t>(duration >> 8), static_cast<uint8_t>(duration)})}));
}

// A programme with its names and descriptions, and with its locations (its times and, if
// it is not for all services of the schedule, their bearers)
inline Bytes programme(uint32_t id, const Bytes& texts, std::initializer_list<Bytes> locations) {
    Bytes b = item(0x81, {static_cast<uint8_t>(id >> 16), static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id)});
    append(b, texts);
    for (const auto& l : locations) append(b, item(0x19, l));
    return item(0x1C, b);
}

// The usual one: a title and a time
inline Bytes programme(uint32_t id, const std::string& title, time_t start, unsigned duration) {
    return programme(id, name(0x11, title), {when(start, duration)});
}

// The scope of a schedule: from when (0 = not given) until when, and for which services
inline Bytes scope(time_t from, time_t until, std::initializer_list<Bytes> service_ids) {
    Bytes b;
    if (from) append(b, item(0x80, timePoint(from)));
    if (until) append(b, item(0x81, timePoint(until)));
    for (const auto& id : service_ids) append(b, item(0x25, item(0x80, id)));
    return item(0x24, b);
}

inline Bytes schedule(const Bytes& scope, std::initializer_list<Bytes> programmes) {
    Bytes b = scope;
    for (const auto& p : programmes) append(b, p);
    return item(0x21, b);
}

inline Bytes guideFile(std::initializer_list<Bytes> elements) {
    Bytes b;
    for (const auto& e : elements) append(b, e);
    return item(0x02, b);
}

} // namespace dvbdab::test
