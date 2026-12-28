/**
 * edi_extract - Extract audio from EDI streams without FIC
 *
 * Writes the data of subchannels in an MPE capture to files, exactly as they
 * are in the stream. Works even when FIC data is not present.
 *
 * Usage: edi_extract <format> <input.ts> <subchannel> <output> [pid]
 *   format: mpe
 *   subchannel: subchannel index (1-64) or "all" for all audio
 *   output: output filename (or prefix if "all")
 *   pid: PID for MPE format (default 3000)
 *
 * With "all", the name of a file tells what is in it:
 *   - .mp2: MPEG Layer II audio, which any player takes
 *   - .raw: anything else, such as the superframes of DAB+
 */

#include "edi_capture.hpp"
#include <iostream>
#include <fstream>
#include <map>
#include <cstring>

struct SubchannelData {
    std::vector<uint8_t> buffer;
    size_t frame_count = 0;
    int mp2_votes = 0;
};

static void print_usage(const char* prog) {
    std::cerr << "Usage: " << prog << " <format> <input.ts> <subchannel> <output> [pid]\n";
    std::cerr << "  format: mpe\n";
    std::cerr << "  subchannel: index (1-64) or 'all' for all audio channels\n";
    std::cerr << "  output: output file (or prefix for 'all')\n";
    std::cerr << "  pid: PID for MPE format (default 3000)\n";
    std::cerr << "\nExamples:\n";
    std::cerr << "  " << prog << " mpe input.ts 1 channel1.mp2 3000\n";
    std::cerr << "  " << prog << " mpe input.ts all output_ 3000\n";
}

int main(int argc, char* argv[]) {
    if (argc < 5) {
        print_usage(argv[0]);
        return 1;
    }

    const char* format = argv[1];
    const char* filename = argv[2];
    const char* subchan_arg = argv[3];
    const char* output_arg = argv[4];
    int mpe_pid = (argc > 5) ? std::stoi(argv[5]) : 3000;

    bool extract_all = (strcmp(subchan_arg, "all") == 0);
    int target_subchan = extract_all ? -1 : std::stoi(subchan_arg);

    // MPE captures only: the library takes IPv4 packets, GSE and BBFrames
    // are the receiver's (since 2.0)
    if (strcmp(format, "mpe") != 0) {
        std::cerr << "Unknown format: " << format << " (only mpe)\n";
        return 1;
    }

    std::map<int, SubchannelData> subchannels;
    size_t af_count = 0;

    EdiHandlers on;
    on.af = [&] { af_count++; };
    on.tag = [&](uint32_t id, const uint8_t* val, size_t len) {
        const int idx = estNumber(id, len);
        if (!idx || (!extract_all && idx != target_subchan)) return;
        auto& data = subchannels[idx];
        data.buffer.insert(data.buffer.end(), val + 3, val + len);
        data.frame_count++;
        if (looksLikeMp2(val + 3, len - 3)) data.mp2_votes++;
    };

    std::cout << "Processing " << filename << "..." << std::endl;
    if (!readCapture(filename, static_cast<uint16_t>(mpe_pid), on)) {
        std::cerr << "Cannot open: " << filename << std::endl;
        return 1;
    }

    std::cout << "AF packets processed: " << af_count << std::endl;

    // Write output
    int written = 0;
    for (const auto& [idx, data] : subchannels) {
        if (data.buffer.empty()) continue;

        // Determine codec
        bool is_mp2 = (static_cast<size_t>(data.mp2_votes) > data.frame_count / 2);
        const char* ext = is_mp2 ? ".mp2" : ".raw";
        std::string codec = is_mp2 ? "MP2" : "unknown";

        // Build output filename
        std::string outname;
        if (extract_all) {
            outname = std::string(output_arg) + std::to_string(idx) + ext;
        } else {
            outname = output_arg;
        }

        std::ofstream outfile(outname, std::ios::binary);
        if (!outfile) {
            std::cerr << "Cannot create: " << outname << std::endl;
            continue;
        }

        outfile.write(reinterpret_cast<const char*>(data.buffer.data()), data.buffer.size());
        written++;

        double bitrate = 0;
        if (data.frame_count > 0) {
            double avg = (double)data.buffer.size() / data.frame_count;
            bitrate = (avg * 8) / 24.0;
        }

        std::cout << "  Subchannel " << idx << ": "
                  << data.buffer.size() << " bytes, "
                  << data.frame_count << " frames, "
                  << (int)bitrate << " kbps, "
                  << codec << " -> " << outname << std::endl;
    }

    if (written == 0) {
        std::cerr << "No data extracted" << std::endl;
        return 1;
    }

    std::cout << "\nExtracted " << written << " subchannel(s)" << std::endl;
    std::cout << "Play with: ffplay <file> or mpv <file>" << std::endl;

    return 0;
}
