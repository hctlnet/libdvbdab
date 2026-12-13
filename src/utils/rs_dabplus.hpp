#pragma once
/**
 * @file rs_dabplus.hpp
 * @brief The Reed-Solomon code of the DAB+ audio super frame (ETSI TS 102 563 clause 6)
 *
 * RS(120, 110, t = 5), shortened from the systematic RS(255, 245): GF(2^8)
 * with P(x) = x^8 + x^4 + x^3 + x^2 + 1, alpha = 2, the code generator
 * G(x) = (x + alpha^0)(x + alpha^1) ... (x + alpha^9). A code word is 110
 * bytes of the super frame and 10 parity bytes; it corrects up to 5 wrong
 * bytes.
 *
 * The super frame of a subchannel of s x 8 kbit/s has s code words,
 * virtually interleaved: code word i is the bytes i + j * s of the super
 * frame (j = 0 .. 119), its parity the last 10 of them - the audio data is
 * sent in its own order (clause 6.4).
 */

#include <cstddef>
#include <cstdint>

namespace dvbdab {

// Corrects one code word of 120 bytes (110 data, 10 parity) in place: the
// number of bytes corrected (0: it was right), -1 when it has more errors than
// the code corrects (it is left as it was)
int rsDabPlusDecode(uint8_t* codeword);

// The 10 parity bytes of 110 data bytes
void rsDabPlusEncode(const uint8_t* data, uint8_t* parity);

// What correcting a whole super frame did
struct RsSuperframeResult {
    size_t corrected = 0;   // bytes corrected
    size_t failed = 0;      // code words with more errors than the code corrects
};

// Corrects the super frame of a subchannel in place: 120 * s bytes, s = its
// number of code words (bit rate / 8 kbit/s)
RsSuperframeResult rsDabPlusSuperframe(uint8_t* superframe, size_t s);

} // namespace dvbdab
