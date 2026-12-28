// Synthetic input for the tests: files the way MOT sends them (ETSI EN 301 234),
// and the packets of a data subchannel that carry them (ETSI EN 300 401, clause
// 5.3). No capture is needed.

#pragma once

#include "eti_streams.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace dvbdab::test {

inline void appendNumber(Bytes& to, uint64_t value, int bytes) {
    for (int i = bytes - 1; i >= 0; i--) to.push_back(static_cast<uint8_t>(value >> (8 * i)));
}

// ---- files ----

// The types of the data groups with the segments of a header, a body and a directory
inline constexpr int MOT_HEADER = 3, MOT_BODY = 4, MOT_DIRECTORY = 6;

struct MotFile {
    uint16_t id;              // the transport id
    int type, subtype;        // of its content
    std::string name;
    Bytes body;
    Bytes parameters;         // more parameters for its header, made by motParameter()
};

inline Bytes motParameter(int id, const Bytes& value) {
    if (value.size() > 127) std::abort();
    Bytes parameter = {static_cast<uint8_t>(0xC0 | id), static_cast<uint8_t>(value.size())};
    append(parameter, value);
    return parameter;
}

inline Bytes motHeader(const MotFile& file) {
    Bytes parameters = file.parameters;
    if (!file.name.empty()) {
        Bytes name = {0xF0};   // the character set: UTF-8
        name.insert(name.end(), file.name.begin(), file.name.end());
        append(parameters, motParameter(12, name));
    }
    Bytes header;
    appendNumber(header, uint64_t{file.body.size()} << 28 | uint64_t{7 + parameters.size()} << 15 |
                         static_cast<uint64_t>(file.type) << 9 | static_cast<uint64_t>(file.subtype), 7);
    append(header, parameters);
    return header;
}

inline Bytes motDirectory(const std::vector<MotFile>& files) {
    Bytes entries;
    for (const auto& f : files) {
        appendNumber(entries, f.id, 2);
        append(entries, motHeader(f));
    }
    Bytes directory;
    appendNumber(directory, 13 + entries.size(), 4);
    appendNumber(directory, files.size(), 2);
    appendNumber(directory, 0, 7);   // the period of the carousel, the size of the segments, no extension
    append(directory, entries);
    return directory;
}

// The data group with one segment
inline Bytes motSegment(int part, size_t number, bool last, uint16_t id, const Bytes& data) {
    Bytes group = {static_cast<uint8_t>(0x70 | part), 0x00};   // with a checksum, a segment number and a transport id
    appendNumber(group, (last ? 0x8000u : 0u) | number, 2);
    group.push_back(0x12);
    appendNumber(group, id, 2);
    appendNumber(group, data.size(), 2);
    append(group, data);
    appendCrc(group, 0);
    return group;
}

// The data groups with all segments of a header, a body or a directory
inline std::vector<Bytes> motSegments(int part, uint16_t id, const Bytes& data, size_t segment = 200) {
    std::vector<Bytes> groups;
    for (size_t at = 0; at < data.size() || groups.empty(); at += segment) {
        const size_t end = std::min(at + segment, data.size());
        groups.push_back(motSegment(part, groups.size(), end == data.size(), id,
                                    Bytes(data.begin() + static_cast<std::ptrdiff_t>(at),
                                          data.begin() + static_cast<std::ptrdiff_t>(end))));
    }
    return groups;
}

// ---- packets ----

inline Bytes packet(unsigned address, int index, bool first, bool last, const Bytes& data, size_t size = 24,
                    bool command = false) {
    if (data.size() + 5 > size) std::abort();
    Bytes p = {static_cast<uint8_t>((size / 24 - 1) << 6 | static_cast<unsigned>(index & 3) << 4 | (first ? 0x08 : 0) |
                                    (last ? 0x04 : 0) | address >> 8),
               static_cast<uint8_t>(address), static_cast<uint8_t>((command ? 0x80 : 0) | data.size())};
    append(p, data);
    p.resize(size - 2, 0);
    appendCrc(p, 0);
    return p;
}

// One of the packets with the error protection of the packets before them. It has no checksum.
inline Bytes fecPacket(int counter) {
    Bytes p(24, 0xA5);
    p[0] = static_cast<uint8_t>(counter << 2 | 1022 >> 8);
    p[1] = 1022 & 0xFF;
    return p;
}

// Sends data groups in the packets of a data subchannel
class PacketSender {
public:
    size_t size{24};   // of the packets

    // What comes behind the first packet of a data group: the next one of the
    // group, one without data, or a command for a conditional access system
    enum class Between { NOTHING, EMPTY, COMMAND };

    // The packets of a data group
    std::vector<Bytes> packets(unsigned address, const Bytes& group, Between between = Between::NOTHING) {
        std::vector<Bytes> out;
        const size_t room = size - 5;
        for (size_t at = 0; at < group.size(); at += room) {
            const size_t end = std::min(at + room, group.size());
            out.push_back(packet(address, index_[address]++, at == 0, end == group.size(),
                                 Bytes(group.begin() + static_cast<std::ptrdiff_t>(at),
                                       group.begin() + static_cast<std::ptrdiff_t>(end)), size));
            if (at > 0 || between == Between::NOTHING) continue;
            const bool command = between == Between::COMMAND;
            out.push_back(packet(address, index_[address]++, false, false, command ? Bytes{1, 2, 3, 4} : Bytes{}, size, command));
        }
        return out;
    }

    // The same into the queue for frame()
    void send(unsigned address, const Bytes& group) {
        for (auto& p : packets(address, group)) queue_.push_back(std::move(p));
    }
    void send(unsigned address, const std::vector<Bytes>& groups) {
        for (const auto& g : groups) send(address, g);
    }
    // A round of a carousel: its directory and all of its files
    void carousel(unsigned address, uint16_t directory, const std::vector<MotFile>& files) {
        send(address, motSegments(MOT_DIRECTORY, directory, motDirectory(files)));
        for (const auto& f : files) send(address, motSegments(MOT_BODY, f.id, f.body));
    }

    // The next frame of the subchannel: packets of the queue, then padding
    Bytes frame(size_t bytes) {
        Bytes f;
        while (!queue_.empty() && f.size() + queue_.front().size() <= bytes) {
            append(f, queue_.front());
            queue_.pop_front();
        }
        while (f.size() + 24 <= bytes) append(f, packet(0, index_[0]++, true, true, {}));
        return f;
    }
    bool done() const { return queue_.empty(); }

private:
    std::map<unsigned, int> index_;   // the continuity index of each address
    std::deque<Bytes> queue_;
};

} // namespace dvbdab::test
