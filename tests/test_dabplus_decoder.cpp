// Tests for the DAB+ decoder (superframes of five frames to AUs): synthetic
// superframes with a right Fire code and AU CRCs, with lost frames, and frame
// sizes a DAB+ subchannel cannot have. No capture needed.

#include "../src/output/dabplus_decoder.hpp"
#include "../src/utils/crc_utils.hpp"
#include "../src/utils/rs_dabplus.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace dvbdab;

static int failures = 0;

static void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

// A superframe of a subchannel of 24 kbit/s (72 bytes per frame) or more, at 48
// kHz: with SBR 3 AUs, else 6; their bytes are `fill`, their CRCs right. An AU
// with a PAD begins with it (as the bytes of its data stream element).
static std::vector<uint8_t> superframe(uint8_t fill, size_t fs = 72, bool sbr = true,
                                       const std::vector<std::vector<uint8_t>>& pads = {}) {
    const size_t audio = fs * 5 - (fs / 3 / 8) * 10;  // without the RS parity
    std::vector<uint8_t> sf(fs * 5, 0);
    sf[2] = sbr ? 0x60 : 0x40;                   // dac_rate, sbr_flag
    const size_t aus = sbr ? 3 : 6, head = sbr ? 6 : 11;
    std::vector<size_t> start;
    for (size_t i = 0; i <= aus; i++) start.push_back(head + (audio - head) * i / aus);
    // the starts of the second AU and the ones after it: 12 bits each from bit 24
    for (size_t i = 1; i < aus; i++) {
        const size_t bit = 24 + (i - 1) * 12;
        for (size_t b = 0; b < 12; b++)
            if (start[i] >> (11 - b) & 1) sf[(bit + b) / 8] |= static_cast<uint8_t>(0x80 >> (bit + b) % 8);
    }
    for (size_t i = 0; i < aus; i++) {
        size_t len = start[i + 1] - start[i];
        for (size_t k = 0; k + 2 < len; k++) sf[start[i] + k] = fill;
        if (i < pads.size() && !pads[i].empty()) {
            sf[start[i]] = 0x80;
            sf[start[i] + 1] = static_cast<uint8_t>(pads[i].size());
            std::copy(pads[i].begin(), pads[i].end(), sf.begin() + static_cast<std::ptrdiff_t>(start[i] + 2));
        }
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

// the RS parity of a superframe (ETSI TS 102 563 clause 6): code word i is the
// bytes i + j * s, j < 110 data, 110 .. 119 parity
static void with_parity(std::vector<uint8_t>& sf, size_t fs = 72) {
    const size_t s = fs / 24;
    for (size_t i = 0; i < s; i++) {
        uint8_t data[110], par[10];
        for (size_t j = 0; j < 110; j++) data[j] = sf[i + j * s];
        rsDabPlusEncode(data, par);
        for (size_t j = 0; j < 10; j++) sf[i + (110 + j) * s] = par[j];
    }
}

// Feeds superframes with their RS parity, some of them with bytes changed at these
// places, and keeps the AUs that come out: their slot, and whether each has the bytes
// it was sent with
struct Run {
    std::vector<int64_t> slots;
    size_t aus = 0, wrong = 0;
    int64_t frame = 0;
    int sent = 0;
    bool sbr = true;
    DabPlusDecoder d{24};
    Run() {
        d.setTimedCallback([this](const uint8_t* au, size_t len, int64_t slot) {
            aus++;
            slots.push_back(slot);
            for (size_t i = 7; i < len; i++)
                if (au[i] != static_cast<uint8_t>(sent)) {
                    wrong++;
                    break;
                }
        });
    }
    void feed(int count, const std::vector<size_t>& at = {}, unsigned lost_frames = 0) {
        for (int i = 0; i < count; i++) {
            sent++;
            auto sf = superframe(static_cast<uint8_t>(sent), 72, sbr);
            with_parity(sf);
            for (size_t a : at) sf[a] ^= 0x5A;
            for (unsigned f = 0; f < 5; f++, frame++)
                if (!(lost_frames >> f & 1)) d.feedFrame(sf.data() + f * 72, 72, frame);
        }
    }
};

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

    {
        // the code: up to 5 wrong bytes in a code word corrected, 6 refused
        std::srand(7);
        int right = 0, refused = 0, wrong = 0;
        for (int round = 0; round < 3500; round++) {
            uint8_t cw[120], orig[120];
            for (int i = 0; i < 110; i++) cw[i] = static_cast<uint8_t>(std::rand());
            rsDabPlusEncode(cw, cw + 110);
            std::memcpy(orig, cw, sizeof(cw));
            int n = round % 7;
            bool used[120] = {false};
            for (int e = 0; e < n; e++) {
                int p;
                do p = std::rand() % 120; while (used[p]);
                used[p] = true;
                cw[p] ^= static_cast<uint8_t>(1 + std::rand() % 255);
            }
            int r = rsDabPlusDecode(cw);
            if (n <= 5 && r == n && !std::memcmp(cw, orig, sizeof(cw))) right++;
            else if (n == 6 && r < 0) refused++;
            else wrong++;
        }
        check(right == 3000 && refused == 500 && wrong == 0,
              "RS(120,110): 0 to 5 wrong bytes in a code word corrected, 6 refused, none wrongly");
    }
    {
        // wrong bytes, wherever they come from: the RS code of the whole superframe corrects
        // them. A superframe in which everything is right is not looked at.
        Run r;
        r.feed(2);
        check(r.aus == 6 && r.d.getRsCorrected() == 0, "superframes without errors");
        r.feed(1, {72 + 10, 72 + 40, 3 * 72 + 5, 3 * 72 + 33, 3 * 72 + 60});
        check(r.aus == 9 && r.wrong == 0 && r.d.getCrcErrors() == 0 && r.d.getRsCorrected() == 5 && r.d.getRsFailed() == 0,
              "five wrong bytes in a superframe: all its AUs come out, and all are right");
        r.feed(1, {355});
        check(r.aus == 12 && r.d.getRsCorrected() == 5, "a wrong byte in the parity alone does not matter");
        r.feed(2);
        check(r.aus == 18 && r.d.getSyncLosses() == 0, "and on it goes");
    }
    {
        // more than the code corrects: six wrong bytes in one of the three code words, all in
        // the second AU. The other AUs stay as they came.
        Run r;
        r.sbr = false;   // (so that the ones after it count)
        std::vector<size_t> at;
        for (size_t k = 0; k < 6; k++) at.push_back(69 + 3 * k);
        r.feed(1);
        r.feed(1, at);
        check(r.aus == 11 && r.wrong == 0 && r.d.getCrcErrors() == 1 && r.d.getRsFailed() == 1 && r.d.getAusLost() == 0,
              "an AU beyond correction is dropped, the others come out");
        check(r.slots == std::vector<int64_t>{0, 1, 2, 3, 4, 5, 6, 8, 9, 10, 11}, "in their slots");
    }
    {
        // the header: corrected by the RS code, the alignment kept; one it cannot correct loses
        // that superframe only, and so does one of a superframe with a lost frame
        Run r;
        r.feed(1);
        r.feed(1, {2, 3});
        check(r.aus == 6 && r.wrong == 0 && r.d.getHeadersRepaired() == 1, "a damaged header: the superframe comes out");
        r.feed(1, {0, 3, 6, 9, 12, 15});
        check(r.aus == 6 && r.d.getRsFailed() == 1 && r.d.getAusLost() == 3, "one the code cannot correct: it is lost");
        r.feed(1);
        r.feed(1, {4}, 1u << 3);
        r.feed(1, {4});
        r.feed(1, {}, 1);
        r.feed(1, {4});
        check(r.aus == 15 && r.wrong == 0 && r.d.getSyncLosses() == 0 && r.d.getSuperframesNoHeader() == 1,
              "the superframes after it are whole, even if their own header needs correction");
    }
    {
        // superframes begin somewhere else: the sender has started anew, and its frames go on
        // without a gap
        Run r;
        r.feed(3);
        auto cut = superframe(4);
        for (size_t f = 0; f < 3; f++) r.d.feedFrame(cut.data() + f * 72, 72, r.frame++);
        r.feed(3);
        check(r.aus == 9 + 1 + 6 && r.wrong == 0 && r.d.getSyncLosses() == 1,
              "a new alignment costs one superframe, and what is missing of the one that was cut");
        r.feed(2);
        check(r.aus == 9 + 1 + 12, "and no other");
    }
    {
        // frames of zeros satisfy the Fire code, but are no header
        Run r;
        const std::vector<uint8_t> zeros(72, 0);
        for (int i = 0; i < 7; i++) r.d.feedFrame(zeros.data(), 72, r.frame++);
        r.feed(2);
        check(r.aus == 6 && r.d.getSyncLosses() == 0, "a subchannel that begins with zeros");
        // padding: the last frames of a superframe begin with zeros, its header is damaged
        std::vector<uint8_t> quiet = superframe(0);
        with_parity(quiet);
        quiet[3] ^= 0x10;
        for (size_t f = 0; f < 5; f++) r.d.feedFrame(quiet.data() + f * 72, 72, r.frame++);
        r.sent++;
        check(r.aus == 9 && r.d.getHeadersRepaired() == 1 && r.d.getSyncLosses() == 0,
              "zeros within a superframe with a damaged header are not taken for the next one");
        r.feed(1);
        check(r.aus == 12, "which comes where it is due");
    }
    {
        // a lost frame: with SBR the AUs after it wait for the next superframe, without they go on
        for (const bool sbr : {true, false}) {
            Run r;
            r.sbr = sbr;
            r.feed(1);
            r.feed(1, {}, 1u << 1);   // bytes 72 to 143: of the second AU, without SBR also of the third
            r.feed(1);
            const auto expected = sbr ? std::vector<int64_t>{0, 1, 2, 6, 7, 8} : std::vector<int64_t>{0, 1, 2, 3, 4, 5, 9, 10, 11, 12, 13, 14, 15, 16, 17};
            std::vector<int64_t> got = r.slots;
            // (the first AU of the damaged superframe reaches into the lost frame or not)
            got.erase(std::remove_if(got.begin(), got.end(), [&](int64_t s) { return s == (sbr ? 3 : 6); }), got.end());
            check(got == expected, sbr ? "with SBR nothing of the superframe after a lost AU" : "without SBR every AU that came whole");
        }
    }
    {
        // the PAD of the AUs that are left out with SBR: their label is whole all the same
        const std::string text = "A label in three AUs of a superframe";
        std::vector<std::vector<uint8_t>> pads;
        for (size_t i = 0; i < 3; i++) {
            const std::string part = text.substr(i * 12, 12);
            std::vector<uint8_t> x = {static_cast<uint8_t>(4 << 5 | 2), 0,
                                      static_cast<uint8_t>((i == 0 ? 0x40 : 0) | (i == 2 ? 0x20 : 0) | (part.size() - 1)),
                                      static_cast<uint8_t>(i << 4)};
            x.insert(x.end(), part.begin(), part.end());
            const uint16_t c = crc16_ccitt_xor(x.data() + 2, x.size() - 2);
            x.push_back(static_cast<uint8_t>(c >> 8));
            x.push_back(static_cast<uint8_t>(c));
            std::vector<uint8_t> pad(x.rbegin(), x.rend());
            pad.push_back(0x20);   // F-PAD: variable X-PAD
            pad.push_back(0x02);   // with contents indicators
            pads.push_back(pad);
        }
        DabPlusDecoder d(48);
        std::string label;
        size_t aus = 0;
        d.setTimedCallback([&](const uint8_t*, size_t, int64_t) { aus++; });
        d.setDLSCallback([&](const std::string& t) { label = t; });
        int64_t frame = 0;
        for (size_t hit : {size_t(0), size_t(1)}) {
            auto sf = superframe(9, 144, true, pads);
            with_parity(sf, 144);
            // beyond correction, in the AU with this number, behind its PAD
            for (size_t k = 0; k < 6; k++) sf[6 + 218 * hit + 60 + 6 * k] ^= 0xFF;
            for (size_t f = 0; f < 5; f++) d.feedFrame(sf.data() + f * 144, 144, frame++);
        }
        check(aus == 1 && label == text, "the label comes together from AUs whose audio is left out");
    }

    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
