/**
 * edi_info - Analyze EDI streams in an MPE capture
 *
 * Extracts subchannel information from EDI streams without requiring FIC.
 * Detects audio codec (MP2 or DAB+) by analyzing the data.
 *
 * Usage: edi_info <format> <input.ts> [pid]
 *   format: mpe
 *   pid: PID for MPE format (default 3000)
 */

#include "edi_capture.hpp"
#include "utils/crc_utils.hpp"
#include <iostream>
#include <iomanip>
#include <map>
#include <cstring>

using namespace dvbdab;

struct SubchannelInfo {
    uint8_t scid;           // SubChannel ID
    uint16_t sad;           // Start Address
    uint8_t tpl;            // Type + Protection Level
    size_t frame_count = 0;
    size_t total_bytes = 0;
    std::vector<uint8_t> first_frame;
    int mp2_votes = 0;
    int dabplus_votes = 0;
};

// The header of a DAB+ superframe: the Fire code is right, and there are not only zeros
static bool looks_like_dabplus(const uint8_t* data, size_t len) {
    return len >= 11 && firecode_check(data);
}

int main(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Usage: " << argv[0] << " <format> <input.ts> [pid]\n";
        std::cerr << "  format: mpe\n";
        std::cerr << "  pid: PID for MPE format (default 3000)\n";
        return 1;
    }

    const char* format = argv[1];
    const char* filename = argv[2];
    int mpe_pid = (argc > 3) ? std::stoi(argv[3]) : 3000;

    // MPE captures only: the library takes IPv4 packets, GSE and BBFrames
    // are the receiver's (since 2.0)
    if (strcmp(format, "mpe") != 0) {
        std::cerr << "Unknown format: " << format << " (only mpe)\n";
        return 1;
    }

    std::map<int, SubchannelInfo> subchannels;
    std::map<std::pair<uint32_t, uint16_t>, size_t> streams;
    size_t af_count = 0;
    bool has_fic = false;
    uint8_t dab_mode = 0;

    EdiHandlers on;
    on.udp = [&](uint32_t ip, uint16_t port) { streams[{ip, port}]++; };
    on.af = [&] { af_count++; };
    on.tag = [&](uint32_t id, const uint8_t* val, size_t len) {
        // deti tag - check for FIC
        if (id == 0x64657469 && len >= 6) {
            if ((read_be16(val) >> 14) & 1) has_fic = true;
            dab_mode = (read_be32(val + 2) >> 22) & 0x03;
        }
        const int idx = estNumber(id, len);
        if (!idx) return;

        auto& info = subchannels[idx];
        if (info.frame_count == 0) {
            const uint32_t sstc = read_be24(val);
            info.scid = (sstc >> 18) & 0x3F;
            info.sad = (sstc >> 8) & 0x3FF;
            info.tpl = (sstc >> 2) & 0x3F;
        }

        const uint8_t* audio = val + 3;
        const size_t audio_len = len - 3;
        info.frame_count++;
        info.total_bytes += audio_len;
        if (info.first_frame.empty()) {
            info.first_frame.assign(audio, audio + std::min<size_t>(audio_len, 32));
        }
        if (looksLikeMp2(audio, audio_len)) info.mp2_votes++;
        if (looks_like_dabplus(audio, audio_len)) info.dabplus_votes++;
    };

    if (!readCapture(filename, static_cast<uint16_t>(mpe_pid), on)) {
        std::cerr << "Cannot open: " << filename << std::endl;
        return 1;
    }

    // Output results
    std::cout << "=== EDI Stream Analysis ===" << std::endl;
    std::cout << "File: " << filename << std::endl;
    std::cout << "Format: " << format << std::endl;
    std::cout << "AF packets: " << af_count << std::endl;
    std::cout << "DAB mode: " << (int)dab_mode << std::endl;
    std::cout << "FIC present: " << (has_fic ? "yes" : "NO") << std::endl;
    std::cout << std::endl;

    std::cout << "=== Streams ===" << std::endl;
    for (const auto& [key, count] : streams) {
        std::cout << "  " << ((key.first >> 24) & 0xFF) << "."
                  << ((key.first >> 16) & 0xFF) << "."
                  << ((key.first >> 8) & 0xFF) << "."
                  << (key.first & 0xFF) << ":" << key.second
                  << " - " << count << " packets" << std::endl;
    }
    std::cout << std::endl;

    std::cout << "=== Subchannels ===" << std::endl;
    std::cout << std::left
              << std::setw(6) << "Index"
              << std::setw(6) << "SCID"
              << std::setw(10) << "Bitrate"
              << std::setw(12) << "Codec"
              << std::setw(10) << "Frames"
              << "Header" << std::endl;
    std::cout << std::string(70, '-') << std::endl;

    for (const auto& [idx, info] : subchannels) {
        double bitrate_kbps = 0;
        if (info.frame_count > 0) {
            double avg_frame = (double)info.total_bytes / info.frame_count;
            bitrate_kbps = (avg_frame * 8) / 24.0;
        }

        std::string codec = "unknown";
        if (static_cast<size_t>(info.mp2_votes) > info.frame_count / 2) {
            codec = "MP2";
        } else if (static_cast<size_t>(info.dabplus_votes) > info.frame_count / 10) {
            codec = "DAB+";
        } else if (bitrate_kbps < 16) {
            codec = "data";
        }

        std::cout << std::left
                  << std::setw(6) << idx
                  << std::setw(6) << (int)info.scid
                  << std::setw(10) << (std::to_string((int)bitrate_kbps) + " kbps")
                  << std::setw(12) << codec
                  << std::setw(10) << info.frame_count;

        // Show header bytes
        for (size_t j = 0; j < std::min(info.first_frame.size(), (size_t)8); j++) {
            std::cout << std::hex << std::setw(2) << std::setfill('0')
                      << (int)info.first_frame[j] << " ";
        }
        std::cout << std::dec << std::setfill(' ') << std::endl;
    }

    if (!has_fic) {
        std::cout << "\nNote: No FIC data - use edi_extract to extract raw audio" << std::endl;
    }

    return 0;
}
