// Fuzz harness: the data services. The first byte chooses what the rest is: the bytes of
// a data subchannel, which go through the decoder of packets and MOT files, or one file
// with its MOT header in front. The files go wherever the stream processor sends them: to
// the programme guide, the service information or the logos, and the guide goes on into
// the EIT.

#include "../src/logging.h"
#include "../src/output/dab_stream_processor.hpp"
#include "../src/parsers/packet_decoder.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>

using namespace dvbdab;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const bool quiet = (set_log_callback([](LogLevel, const char*, const char*) {}), true);
    (void)quiet;
    if (size < 1) return 0;
    const uint8_t mode = data[0];
    data++;
    size--;

    DabStreamProcessor p;
    p.setOutput([](const uint8_t* ts, size_t n) {
        if (n % 188) abort();
        for (size_t i = 0; i < n; i += 188)
            if (ts[i] != 0x47) abort();
    });
    p.setLogoCallback([](const DabStreamProcessor::ServiceLogo& l) {
        if (!l.len || !l.mime_type) abort();
    });
    p.setEnsemble(0x1234, "Fuzz", "Fuzz");
    p.setEnsembleId(0xE0, 0x1234);
    for (int i = 0; i < 2; i++) {
        TsService s{};
        s.sid = static_cast<uint16_t>(0x1001 + i);
        s.pmt_pid = static_cast<uint16_t>(0x101 + i);
        s.audio_pid = static_cast<uint16_t>(0x1001 + i);
        s.name = "Service";
        s.subchannel_id = static_cast<uint8_t>(1 + i);
        s.bitrate = 64;
        p.addService(s);
    }

    if (mode & 1) {
        MOTHeaderInfo header;
        size_t header_size = 0;
        if (!parseMotHeader(data, size, header, header_size) || header_size > size) return 0;
        const std::vector<uint8_t> file(data + header_size, data + size);
        p.onMotObject(1, 1, header, file.data(), file.size());
    } else {
        PacketDecoder packets;
        packets.setMotCallback([&](uint16_t id, const MOTHeaderInfo& header, const uint8_t* file, size_t len) {
            p.onMotObject(1, id, header, file, len);
        });
        // in frames of 24 to 384 bytes
        const size_t frame = 24 * (1 + (mode >> 1) % 16);
        while (size) {
            const std::vector<uint8_t> x(data, data + std::min(size, frame));
            packets.feedSubchannelData(x.data(), x.size());
            data += x.size();
            size -= x.size();
        }
    }
    // The first tick sends all tables
    p.getMuxer().setUtc(1766691000000);   // 2025-12-25 19:30 UTC, inside the guide of the seeds
    p.getMuxer().tick(0);
    return 0;
}
