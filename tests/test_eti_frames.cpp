// Shows the ETI frames of one PID of a TS capture (ETI-NA, or TS NI with a third
// argument "tsni"): what their CRCs say, and how the stream lies in its packets

#include "eti_input.hpp"
#include "ensemble_manager.hpp"
#include "utils/byte_utils.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace dvbdab;

int main(int argc, char* argv[]) {
    const char* file_path = argc > 1 ? argv[1] : "test_streams/9E-12092H.ts";
    const int target_pid = argc > 2 ? std::atoi(argv[2]) : 1062;
    const bool tsni = argc > 3 && std::strcmp(argv[3], "tsni") == 0;

    FILE* f = std::fopen(file_path, "rb");
    if (!f) {
        std::fprintf(stderr, "Cannot open %s\n", file_path);
        return 1;
    }

    size_t frames[3] = {};   // right, with a wrong header, with wrong data
    EtiInput input(tsni ? EtiInput::Format::TS_NI : EtiInput::Format::ETI_NA, [&](const uint8_t* eti, size_t len) {
        const int result = EnsembleManager::checkEtiFrame(eti, len);
        frames[result]++;
        if (frames[0] + frames[1] + frames[2] <= 10)
            std::printf("frame counter %3u, %2u streams: %s\n", eti[4], eti[5] & 0x7F,
                        result == 0 ? "right" : result == 1 ? "wrong header" : "wrong data");
    });

    uint8_t ts[188];
    size_t packets = 0;
    while (std::fread(ts, 1, sizeof(ts), f) == sizeof(ts)) {
        if (ts[0] != 0x47 || ts_get_pid(ts) != target_pid) continue;
        packets++;
        input.feed(ts);
    }
    std::fclose(f);

    const EtinaLayout& l = input.layout();
    std::printf("%zu packets of PID %d, %llu missing\n", packets, target_pid,
                static_cast<unsigned long long>(input.packetsMissing()));
    std::printf("%zu frames right, %zu with wrong data, %zu with a wrong header\n", frames[0], frames[2], frames[1]);
    if (!tsni)
        std::printf("padding %d, bit offset %d, %s, multiframes searched for again %llu times\n", l.padding, l.bit_offset,
                    l.inverted ? "inverted" : "not inverted", static_cast<unsigned long long>(input.resyncs()));
    return frames[0] ? 0 : 1;
}
