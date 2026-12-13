// Tests for the DAB+ decoder (superframes of five frames to AUs): synthetic
// superframes with a right Fire code and AU CRCs, with lost frames, and frame
// sizes a DAB+ subchannel cannot have. No capture needed.

#include "../src/output/dabplus_decoder.hpp"
#include "../src/utils/crc_utils.hpp"
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace dvbdab;

static int failures = 0;

static void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

// A superframe of a subchannel of 24 kbit/s (72 bytes per frame) or more: 48
// kHz with SBR, so 3 AUs; their bytes are `fill`, their CRCs right
static std::vector<uint8_t> superframe(uint8_t fill, size_t fs = 72) {
    const size_t audio = fs * 5 - (fs / 3 / 8) * 10;  // without the RS parity
    std::vector<uint8_t> sf(fs * 5, 0);
    sf[2] = 0x60;                                // dac_rate, sbr_flag: 3 AUs
    const size_t start[4] = {6, 6 + (audio - 6) / 3, 6 + (audio - 6) * 2 / 3, audio};
    // au_start of AU 2 and 3: 12 bits each from bit 24
    sf[3] = start[1] >> 4;
    sf[4] = static_cast<uint8_t>((start[1] & 0x0F) << 4 | (start[2] >> 8));
    sf[5] = start[2] & 0xFF;
    for (int i = 0; i < 3; i++) {
        size_t len = start[i + 1] - start[i];
        for (size_t k = 0; k + 2 < len; k++) sf[start[i] + k] = fill;
        uint16_t c = static_cast<uint16_t>(~crc16_ccitt(sf.data() + start[i], len - 2));
        sf[start[i] + len - 2] = c >> 8;
        sf[start[i] + len - 1] = c & 0xFF;
    }
    uint16_t crc = 0;
    for (int i = 0; i < 9; i++) crc = static_cast<uint16_t>((crc << 8) ^ firecode_table[((crc >> 8) ^ sf[2 + i]) & 0xFF]);
    sf[0] = crc >> 8;
    sf[1] = crc & 0xFF;
    return sf;
}

int main() {
    {
        DabPlusDecoder d(24);
        size_t aus = 0;
        d.setTimedCallback([&](const uint8_t*, size_t, int64_t) { aus++; });
        int64_t fn = 0;
        for (int s = 0; s < 20; s++) {
            auto sf = superframe(static_cast<uint8_t>(s + 1));
            for (int f = 0; f < 5; f++) d.feedFrame(sf.data() + f * 72, 72, fn++);
        }
        check(aus == 60, "20 superframes with SBR are 60 AUs");
    }
    {
        // every fourth superframe loses its third frame: the others are whole
        DabPlusDecoder d(24);
        size_t aus = 0;
        d.setTimedCallback([&](const uint8_t*, size_t, int64_t) { aus++; });
        int64_t fn = 0;
        for (int s = 0; s < 20; s++) {
            auto sf = superframe(static_cast<uint8_t>(s + 1));
            for (int f = 0; f < 5; f++, fn++) {
                if (s % 4 == 3 && f == 2) continue;
                d.feedFrame(sf.data() + f * 72, 72, fn);
            }
        }
        check(aus >= 45 && aus < 60, "a lost frame costs AUs of its superframe only");
    }
    {
        // sizes no DAB+ subchannel has: nothing is taken, nothing read behind them
        DabPlusDecoder d(24);
        size_t aus = 0;
        d.setTimedCallback([&](const uint8_t*, size_t, int64_t) { aus++; });
        std::vector<uint8_t> zeros(64, 0);
        bool taken = false;
        int64_t fn = 0;
        for (size_t len : {size_t(0), size_t(8), size_t(23), size_t(25)}) {
            for (int i = 0; i < 12; i++) {
                std::vector<uint8_t> exact(zeros.begin(), zeros.begin() + len);
                taken |= d.feedFrame(exact.data(), len, fn++);
            }
        }
        check(!taken && aus == 0, "frames of 0, 8, 23 and 25 bytes are not taken");
        auto sf = superframe(7);
        for (int s = 0; s < 4; s++)
            for (int f = 0; f < 5; f++) d.feedFrame(sf.data() + f * 72, 72, fn++);
        check(aus == 12, "and the decoder works with the real size after them");
    }

    {
        // the subchannel gets another size (a reconfiguration of the ensemble)
        DabPlusDecoder d(24);
        size_t aus = 0;
        d.setTimedCallback([&](const uint8_t*, size_t, int64_t) { aus++; });
        int64_t fn = 0;
        for (int s = 0; s < 4; s++) {
            auto sf = superframe(static_cast<uint8_t>(s + 1));
            for (int f = 0; f < 5; f++) d.feedFrame(sf.data() + f * 72, 72, fn++);
        }
        size_t before = aus;
        for (int s = 0; s < 10; s++) {
            auto sf = superframe(static_cast<uint8_t>(s + 1), 96);
            for (int f = 0; f < 5; f++) d.feedFrame(sf.data() + f * 96, 96, fn++);
        }
        check(before == 12 && aus >= before + 18, "after a change of the subchannel size the decoder goes on with the new one");
    }
    {
        // the AUs in both forms: ADTS to the timed callback, LATM to the LATM
        // callback - the same frames, slots and lengths as a decoder in LATM gives
        DabPlusDecoder both(24), latm(24);
        std::vector<std::vector<uint8_t>> adts_out, latm_out, ref_out;
        std::vector<int64_t> slots, latm_slots, ref_slots;
        both.setTimedCallback([&](const uint8_t* d, size_t n, int64_t s) { adts_out.emplace_back(d, d + n); slots.push_back(s); });
        both.setLatmCallback([&](const uint8_t* d, size_t n, int64_t s) { latm_out.emplace_back(d, d + n); latm_slots.push_back(s); });
        latm.setLatm(true);
        latm.setTimedCallback([&](const uint8_t* d, size_t n, int64_t s) { ref_out.emplace_back(d, d + n); ref_slots.push_back(s); });
        int64_t fn = 0;
        for (int s = 0; s < 6; s++) {
            auto sf = superframe(static_cast<uint8_t>(s + 1));
            for (int f = 0; f < 5; f++, fn++) {
                if (s == 3 && f == 1) continue;   // a lost frame: the same AUs go missing in both
                both.feedFrame(sf.data() + f * 72, 72, fn);
                latm.feedFrame(sf.data() + f * 72, 72, fn);
            }
        }
        bool adts = !adts_out.empty();
        for (const auto& a : adts_out) adts = adts && a.size() > 7 && a[0] == 0xFF && (a[1] & 0xF0) == 0xF0;
        check(adts && latm_out == ref_out && latm_slots == ref_slots && slots == latm_slots &&
                  !latm_out.empty() && latm_out[0][0] == 0x56 && (latm_out[0][1] & 0xE0) == 0xE0,
              "with a LATM callback each AU comes in ADTS and once more as the LATM frame a LATM decoder makes");
    }

    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
