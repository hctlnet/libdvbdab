#pragma once
// RDS RadioText in UECP frames (IEC 62106-10), as DVB carries RDS next to radio
// audio: a PES of stream type 0x89 with an ancillary_data_descriptor saying "RDS
// via UECP" (ETSI EN 300 468). tvheadend passes such a stream on as "RDS", Kodi
// shows its RadioText.

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace dvbdab {

// the longest RadioText (IEC 62106: 64 characters)
constexpr size_t RDS_RT_MAX = 64;

// A text for RadioText: in the RDS character set, at most RDS_RT_MAX
// characters - a longer one is cut at its last space within them (if that is
// not before the middle), else after RDS_RT_MAX
std::string rdsRadioText(const std::string& utf8);

// The same, and where each character of the source went: for character i
// (a code point of utf8) `at[i]` is its position in `text` and `width[i]` the
// number of RDS characters it became (usually 1); at[i] < 0 when it was cut
struct RdsText {
    std::string text;
    std::vector<int> at;
    std::vector<int> width;
};
RdsText rdsRadioTextMapped(const std::string& utf8);

// A text longer than a RadioText, whole: in parts of at most RDS_RT_MAX
// characters, cut at spaces, to be sent one after the other (at most
// RDS_RT_PARTS; a DAB label has up to 128 characters). Each part with the
// places of the characters of the source that are in it (-1 for the
// others), so the RT+ tags of a part come from rtPlusTags() as before. A
// text that fits has one part, an empty one none.
constexpr size_t RDS_RT_PARTS = 4;
std::vector<RdsText> rdsRadioTextParts(const std::string& utf8);

// A UECP frame with the whole label as it is, UTF-8, for receivers that
// know it: a manufacturer's specific command (MEC 0x2D) with the
// designation "dl" and the command 0x01, then the text - at most
// UECP_LABEL_MAX bytes of it, cut between two characters. RadioText has 64
// characters of the RDS character set; a DAB label has up to 128 of any.
// Empty without a text. Deprecated: uecpDabLabelFrame() is the form of the
// standard, and a later version no longer sends this one.
constexpr size_t UECP_LABEL_MAX = 250;
std::vector<uint8_t> uecpLabelFrame(const std::string& utf8);

// A UECP frame with the label as UECP carries a dynamic label of DAB (MEC
// 0xAA, IEC 62106-10 G.6): the DAB character set of it (ETSI TS 101 756) and
// the text, at most UECP_DAB_LABEL_MAX bytes as on DAB itself - in the
// character set utf8ToDabLabel() chooses, so a label that came from DAB
// goes whole. Without a text the dynamic label command that removes the
// label (MEC 0x48, command 1).
constexpr size_t UECP_DAB_LABEL_MAX = 128;
std::vector<uint8_t> uecpDabLabelFrame(const std::string& utf8);

// A UECP frame with the DL Plus tags of that label as a dynamic label command
// (MEC 0x48, IEC 62106-10 G.7): the DL Plus tags command of ETSI TS 102 980 with
// the item bits and up to four tags ({content type, start marker, length
// marker}, in characters of the label). Empty without tags.
std::vector<uint8_t> uecpDlPlusFrame(const std::vector<std::array<uint8_t, 3>>& tags, bool item_toggle,
                                     bool item_running);

// A UECP frame that sets TP and TA (MEC 0x03, EBU SPB 490 clause 3.3.5):
// the service carries traffic announcements (TP), one is on now (TA)
std::vector<uint8_t> uecpTrafficFrame(bool tp, bool ta);

// A UECP frame that sets the programme type (PTY, MEC 0x07, EBU SPB 490
// clause 3.3.6): the code of the RDS table (IEC 62106-2 annex D), 0-31
std::vector<uint8_t> uecpPtyFrame(uint8_t pty);

// A UECP frame with an RDS group 14B (EON: TP and TA of another network,
// IEC 62106-2 clause 6.2.11) as a free-format group (MEC 0x24, sent once):
// the station pi_tn tells that the one with pi_on has traffic
// announcements (tp_on) and that one is on there now (ta_on)
std::vector<uint8_t> uecpEonTrafficFrame(uint16_t pi_tn, uint16_t pi_on, bool tp_on, bool ta_on);

// A UECP frame with a RadioText message (MEC 0x0A) of rds_text (from
// rdsRadioText; empty: no text). toggle_ab: the text is a new one, so the encoder is
// to change the A/B flag, at which receivers clear their display and read the text
// anew; false when the same text is sent again
std::vector<uint8_t> uecpRadioTextFrame(const std::string& rds_text, bool toggle_ab);

// A slide of the slideshow of a service (an image file, JPEG or PNG), for
// receivers that know it: in pieces, each a manufacturer's specific command
// (MEC 0x2D) with the designation "dl" and the command 0x02 in a UECP frame
// of its own - the number of the slide (another one for another slide), the
// number of the piece and how many pieces there are (2 bytes each, high byte
// first), then up to UECP_SLIDE_PIECE bytes of the file. A receiver has the
// slide when it has all its pieces. No frames for an empty file or one of
// more than UECP_SLIDE_MAX bytes. Deprecated: the slideshow of RDS2
// (uecpRftFileFrames()) is the form of the standard, and a later version no
// longer sends these.
constexpr size_t UECP_SLIDE_PIECE = 240;
constexpr size_t UECP_SLIDE_MAX = 128 * 1024;
std::vector<std::vector<uint8_t>> uecpSlideFrames(uint8_t slide, const uint8_t* data, size_t len);

// The slideshow of RDS2 (IEC 62106-6:2023, Annex F: the ODA with the AID
// 0xFF80), as an RDS2 encoder takes it over UECP (IEC 62106-10:2021, A.8) and
// a receiver can read it from the UECP in DVB the same way. Up to 16 slides
// (0..15); the image of slide S is the file with the ID 4 * S, a new image of
// a slide has the next version (3 bits). The files go with the RDS2 file
// transfer (RFT); the directory trigger group says which slide is on.
constexpr uint16_t RDS2_AID_SLIDESHOW = 0xFF80;
constexpr size_t UECP_RFT_FRAME = 246;     // bytes of the file in one message (MEC 0x55)
constexpr size_t UECP_RFT_MAX = 163833;    // the largest file: 666 messages

// A file of the ODA aid for the RFT (MEC 0x55, A.8.5): one UECP frame per
// UECP_RFT_FRAME bytes, numbered from 1, each with the file ID (0..63), the
// version (0..7) and the number of frames; with the CRC flag, which the
// slideshow asks for (F.7.1). None for an empty file or one of more than
// UECP_RFT_MAX bytes.
std::vector<std::vector<uint8_t>> uecpRftFileFrames(uint16_t aid, uint8_t file_id, uint8_t version,
                                                    const uint8_t* data, size_t len);

// The assignment of the RFT pipe (0..15) to the ODA aid (MEC 0x51, A.8.2):
// for files, sent again and again (cyclic), the CRC mode left to the encoder
std::vector<uint8_t> uecpRftAssignFrame(uint16_t aid, uint8_t pipe);

// The directory trigger group of the slideshow (Figure F.4) in a UECP frame
// (MEC 0x56, A.8.6): the slide that is on now with its image of this version
// and no text; toggle: changed whenever the directory changes. No next slides
// (blocks C and D empty): what comes next is not known before.
std::vector<uint8_t> uecpSlideshowDirectoryFrame(uint8_t slide, uint8_t image_version, bool toggle);

// A tag of RadioText Plus (RT+, IEC 62106-6): a part of the RadioText and
// what it is (the content types are those of DL Plus). start and length - 1
// in characters of the RadioText.
struct RtPlusTag {
    uint8_t content_type{0};   // 0 = dummy (no tag)
    uint8_t start{0};          // 0..63
    uint8_t length_minus_1{0}; // 0..63 in the first place of a group, 0..31 in the second
};

// The RT+ tags a RadioText can take from DL Plus tags of the label it was
// made of (`mapped` from rdsRadioTextMapped of that label): each as
// {content type, start, length - 1} in characters of the label. Tags that
// were cut off, or do not fit the fields of RT+, are left out.
std::vector<RtPlusTag> rtPlusTags(const RdsText& mapped,
                                  const std::vector<std::array<uint8_t, 3>>& dl_plus_tags);

// A UECP frame that announces RT+ (ODA configuration, MEC 0x40: application
// 0x4BD7 in group 11A) and carries the tags, two per ODA data message (MEC
// 0x46). Empty without tags.
std::vector<uint8_t> uecpRtPlusFrame(const std::vector<RtPlusTag>& tags, bool item_toggle, bool item_running);

} // namespace dvbdab
