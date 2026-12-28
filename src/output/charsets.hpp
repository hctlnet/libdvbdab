#pragma once
// Character sets of DAB labels (ETSI TS 101 756) and of RDS (IEC 62106, annex E)

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

namespace dvbdab {

// The DAB character set codes of a label (ETSI TS 101 756, table 1) this library reads
constexpr uint8_t DAB_CHARSET_EBU_LATIN = 0;  // complete EBU Latin based repertoire (table 19)
constexpr uint8_t DAB_CHARSET_UCS2_BE = 6;    // ISO/IEC 10646, UCS-2, big endian
constexpr uint8_t DAB_CHARSET_UTF8 = 15;      // ISO/IEC 10646, UTF-8

// A DAB label in its character set to UTF-8 into out; false for a character set
// it does not know. A NUL ends the label. In every character set, a preferred line
// break (0x0A), the end of a headline (0x0B) and any other control character become
// a space, and a preferred word break (0x1F) is left out: word_breaks, if given, gets
// the positions of these, counted in characters of the label as sent. Bytes that are
// no character of the set become U+FFFD. If the label ends within a character, that
// character is left out.
bool dabLabelToUtf8(const uint8_t* data, size_t len, uint8_t charset, std::string& out,
                    std::vector<size_t>* word_breaks = nullptr);

// A text (UTF-8) as a DAB label of at most max bytes: in EBU Latin when that
// repertoire has all its characters (as most labels come), else in UTF-8, else
// (too long for that) in UCS-2. One that fits in none of them is cut after its
// last character within max bytes. The character set goes to charset.
std::string utf8ToDabLabel(const std::string& utf8, size_t max, uint8_t& charset);

// UTF-8 to the RDS character set (IEC 62106, annex E: the G0 code table); a
// character that set does not have becomes '?'
std::string utf8ToRds(const std::string& utf8);

} // namespace dvbdab
