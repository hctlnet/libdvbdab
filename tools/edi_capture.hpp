/**
 * What edi_info and edi_extract have in common: the EDI packets of an MPE
 * capture and the TAG items in them.
 */
#pragma once

#include "../tests/support/mpe_ip_source.hpp"
#include "parsers/pf_reassembler.hpp"
#include "parsers/udp_extractor.hpp"
#include "utils/byte_utils.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <vector>

struct EdiHandlers {
    std::function<void(uint32_t ip, uint16_t port)> udp;                       // every UDP packet
    std::function<void()> af;                                                 // every AF packet
    std::function<void(uint32_t id, const uint8_t* value, size_t len)> tag;   // its TAG items
};

// The TAG items of an AF packet (ETSI TS 102 821). A capture may be damaged,
// so the lengths in the packet only count as far as there is data.
inline void readAfPacket(const uint8_t* af, size_t len, const EdiHandlers& on) {
    constexpr size_t HEADER = 10;
    if (len < HEADER || af[0] != 'A' || af[1] != 'F') return;
    on.af();
    const uint8_t* tags = af + HEADER;
    const size_t size = std::min<size_t>(dvbdab::read_be32(af + 2), len - HEADER);
    for (size_t i = 0; i + 8 <= size;) {
        const uint32_t bits = dvbdab::read_be32(tags + i + 4);
        const size_t n = bits / 8;
        if (bits % 8 || n > size - i - 8) break;
        on.tag(dvbdab::read_be32(tags + i), tags + i + 8, n);
        i += 8 + n;
    }
}

// Reads the capture to its end; false if it cannot be opened
inline bool readCapture(const char* filename, uint16_t pid, const EdiHandlers& on) {
    std::ifstream file(filename, std::ios::binary);
    if (!file) return false;

    dvbdab::PF_Reassembler fragments;
    dvbdab::AF_Packet af;
    dvbdab::UdpExtractor udp([&](uint32_t ip, uint16_t port, const uint8_t* payload, size_t len) {
        if (on.udp) on.udp(ip, port);
        dvbdab::PF_Header hdr;
        if (!fragments.parse_pf_header(payload, len, hdr)) {
            readAfPacket(payload, len, on);   // not fragmented, or no EDI
            return;
        }
        fragments.add_fragment(hdr, payload, len);
        while (fragments.take(af))
            if (af.complete) readAfPacket(af.data.data(), af.data.size(), on);
    });
    dvbdab::test::MpeIpSource source(pid);
    source.setIpCallback([&](const uint8_t* ip, size_t len) { udp.process(ip, len); });

    std::vector<uint8_t> buffer(65536);
    while (file.read(reinterpret_cast<char*>(buffer.data()), buffer.size()) || file.gcount()) {
        source.feed(buffer.data(), file.gcount());
    }
    return true;
}

// An est TAG (a subchannel's data in a frame): its number, else 0
inline int estNumber(uint32_t tag, size_t len) {
    return (tag & 0xFFFFFF00) == 0x65737400 && len >= 3 ? static_cast<int>(tag & 0xFF) : 0;
}

// Check for MP2 (MPEG-1 Layer II) sync
inline bool looksLikeMp2(const uint8_t* data, size_t len) {
    for (size_t i = 0; i + 4 <= len && i < 32; i++) {
        if (data[i] == 0xFF && (data[i + 1] & 0xF0) == 0xF0 && ((data[i + 1] >> 1) & 0x03) == 2) return true;
    }
    return false;
}
