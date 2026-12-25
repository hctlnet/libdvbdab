#include "packet_decoder.hpp"
#include "../utils/crc_utils.hpp"
#include <exception>

namespace dvbdab {

namespace {

// Packets have 24, 48, 72 or 96 bytes. A frame has a whole number of them, so
// each one begins at a multiple of 24 bytes.
constexpr size_t PACKET_STEP = 24;

constexpr uint16_t ADDRESS_PADDING = 0;
// The error protection for packet mode (EN 300 401, clause 5.3.5) uses this
// address. Its packets have no checksum, and receivers without it pass them over.
constexpr uint16_t ADDRESS_FEC = 1022;

uint16_t packetAddress(const uint8_t* p) { return static_cast<uint16_t>((p[0] & 0x03) << 8 | p[1]); }

// The size of the packet that begins here, or 0 if there is none
size_t packetSize(const uint8_t* p, size_t left) {
    if (left < PACKET_STEP) return 0;
    const size_t size = PACKET_STEP * (static_cast<size_t>(p[0] >> 6) + 1);
    if (size > left || (p[2] & 0x7Fu) > size - 5) return 0;   // three bytes in front of the data and the checksum behind it
    if (CHECKSUMS_CHECKED && crc16_ccitt_xor(p, size - 2) != static_cast<uint16_t>(p[size - 2] << 8 | p[size - 1])) return 0;
    return size;
}

// Returns where the data field begins, or 0 if there is no whole header
size_t readHeader(const uint8_t* data, size_t len, DataGroupHeader& h) {
    if (len < 2) return 0;
    h.crc_flag = data[0] & 0x40;
    h.segment_flag = data[0] & 0x20;
    h.user_access_flag = data[0] & 0x10;
    h.type = data[0] & 0x0F;
    size_t pos = data[0] & 0x80 ? 4 : 2;   // with or without the extension field
    if (h.segment_flag) {
        if (len < pos + 2) return 0;
        h.last_segment = data[pos] & 0x80;
        h.segment_number = static_cast<uint16_t>((data[pos] & 0x7F) << 8 | data[pos + 1]);
        pos += 2;
    }
    if (h.user_access_flag) {
        // The length counts the transport id and the address of the end user
        if (len < pos + 1) return 0;
        h.transport_id_flag = data[pos] & 0x10;
        size_t size = data[pos] & 0x0F;
        pos++;
        if (h.transport_id_flag) {
            if (len < pos + 2) return 0;
            h.transport_id = static_cast<uint16_t>(data[pos] << 8 | data[pos + 1]);
            if (size < 2) size = 2;
        }
        pos += size;
    }
    return pos <= len ? pos : 0;
}

} // namespace

void PacketDecoder::reset() {
    mot_.reset();
    groups_.clear();
    packets_ = groups_seen_ = crc_errors_ = 0;
}

void PacketDecoder::feedSubchannelData(const uint8_t* data, size_t len) {
    bool in_step = true;
    for (size_t pos = 0; pos + PACKET_STEP <= len;) {
        const uint8_t* p = data + pos;
        const size_t size = packetSize(p, len - pos);
        if (!size) {
            // Something is wrong with this packet, perhaps also its length
            const bool expected = packetAddress(p) == ADDRESS_FEC;
            if (in_step && !expected) crc_errors_++;
            in_step = expected;
            pos += PACKET_STEP;
            continue;
        }
        in_step = true;
        pos += size;
        if (packetAddress(p) == ADDRESS_PADDING) continue;
        try {
            packet(p);
        } catch (const std::exception&) {
            // Only this data group is lost. The packets after it and the
            // subchannels after this one have to go on.
            groups_.erase(packetAddress(p));
        }
    }
}

void PacketDecoder::packet(const uint8_t* p) {
    const uint16_t address = packetAddress(p);
    const uint8_t index = (p[0] >> 4) & 0x03;
    const bool first = p[0] & 0x08, last = p[0] & 0x04, command = p[2] & 0x80;
    const size_t size = p[2] & 0x7F;
    packets_++;

    if (groups_.size() >= MAX_ADDRESSES && !groups_.count(address)) {
        auto oldest = groups_.begin();
        for (auto it = groups_.begin(); it != groups_.end(); ++it) {
            if (it->second.touched < oldest->second.touched) oldest = it;
        }
        groups_.erase(oldest);
    }
    Group& group = groups_[address];
    group.touched = packets_;

    // The index counts all packets of the address, also those without data and
    // the commands of a conditional access system
    if (index != group.next_index) group.collecting = false;
    group.next_index = (index + 1) & 0x03;
    if (command) return;
    if (first) {
        group.data.clear();
        group.collecting = true;
    }
    if (!group.collecting) return;
    if (group.data.size() + size > MAX_DATA_GROUP) {
        group.collecting = false;
        return;
    }
    group.data.insert(group.data.end(), p + 3, p + 3 + size);
    if (last) {
        group.collecting = false;
        dataGroup(address, group.data.data(), group.data.size());
    }
}

void PacketDecoder::dataGroup(uint16_t address, const uint8_t* data, size_t len) {
    DataGroupHeader header;
    const size_t start = readHeader(data, len, header);
    if (!start) return;
    if (header.crc_flag) {
        if (len < start + 2) return;
        len -= 2;
        if (CHECKSUMS_CHECKED && crc16_ccitt_xor(data, len) != static_cast<uint16_t>(data[len] << 8 | data[len + 1])) {
            crc_errors_++;
            return;
        }
    }
    groups_seen_++;
    const uint8_t* field = data + start;
    const size_t size = len - start;
    if (group_callback_) group_callback_(address, header, field, size);

    // A data group with a MOT segment always has a checksum, a segment number
    // and a transport id (EN 301 234, clause 5.1). The segment begins with a
    // header of two bytes: how often it will be repeated, and its size.
    if (!header.crc_flag || !header.segment_flag || !header.transport_id_flag || size < 2) return;
    const auto part = static_cast<MotDecoder::Part>(header.type);
    if (part == MotDecoder::Part::HEADER || part == MotDecoder::Part::BODY || part == MotDecoder::Part::DIRECTORY) {
        mot_.addSegment(address, part, header.transport_id, header.segment_number, header.last_segment, field + 2, size - 2);
    }
}

} // namespace dvbdab
