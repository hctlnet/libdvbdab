// Tests for dynamic labels: the PAD decoder (X-PAD data groups to labels),
// the character sets, and RDS RadioText in UECP frames. Synthetic PAD, no
// capture needed.

#include "../src/output/pad_decoder.hpp"
#include "../src/output/charsets.hpp"
#include "../src/output/rds_uecp.hpp"
#include "../src/output/ts_muxer.hpp"
#include "../src/parsers/packet_decoder.hpp"
#include "../src/utils/crc_utils.hpp"
#include "../src/dab_tables.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace dvbdab;

static int failures = 0;

static void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

using Bytes = std::vector<uint8_t>;

// a dynamic label segment as data group (EN 300 401, 7.4.5.2): prefix, characters, CRC
static Bytes segment(int toggle, int num, bool last, uint8_t charset, const std::string& chars) {
    Bytes dg;
    bool first = num == 0;
    dg.push_back(static_cast<uint8_t>(toggle << 7 | (first ? 0x40 : 0) | (last ? 0x20 : 0) | (chars.size() - 1)));
    dg.push_back(static_cast<uint8_t>(first ? charset << 4 : num << 4));
    dg.insert(dg.end(), chars.begin(), chars.end());
    uint16_t c = crc16_ccitt_xor(dg.data(), dg.size());
    dg.push_back(c >> 8);
    dg.push_back(c & 0xFF);
    return dg;
}

// DL Plus tags (TS 102 980) for the label with this toggle
static Bytes dlplus(int link, uint8_t type, uint8_t start, uint8_t len, bool item_toggle = false,
                    bool item_running = false) {
    Bytes dg = {0x12, static_cast<uint8_t>(link << 7 | 3), static_cast<uint8_t>(item_toggle << 3 | item_running << 2),
                type, start, len};
    uint16_t c = crc16_ccitt_xor(dg.data(), dg.size());
    dg.push_back(c >> 8);
    dg.push_back(c & 0xFF);
    return dg;
}

// The PAD of one frame with this data group in a variable size X-PAD: one
// contents indicator (data group start, 24 bytes), the end marker, the bytes;
// all in reverse order before the F-PAD
static void feed(PadDecoder& pad, const Bytes& dg) {
    Bytes x = {static_cast<uint8_t>(5 << 5 | 2), 0x00};
    x.insert(x.end(), dg.begin(), dg.end());
    x.resize(2 + 24, 0);
    Bytes room(x.rbegin(), x.rend());
    const uint8_t fpad[2] = {0x20, 0x02};
    pad.process(room.data(), room.size(), fpad);
}

static void feed_label(PadDecoder& pad, int toggle, const std::string& text, size_t per_segment = 16,
                       uint8_t charset = DAB_CHARSET_EBU_LATIN) {
    int n = static_cast<int>((text.size() + per_segment - 1) / per_segment);
    for (int i = 0; i < n; i++)
        feed(pad, segment(toggle, i, i == n - 1, charset, text.substr(i * per_segment, per_segment)));
}

// An MSC data group of this many bytes with its CRC, and the X-PAD data group that says
// its length
static Bytes data_group(size_t len, uint8_t seed) {
    Bytes dg = {0x43, 0x00};
    while (dg.size() + 2 < len) dg.push_back(static_cast<uint8_t>(seed + dg.size() * 5));
    const uint16_t c = crc16_ccitt_xor(dg.data(), dg.size());
    dg.push_back(static_cast<uint8_t>(c >> 8));
    dg.push_back(static_cast<uint8_t>(c));
    return dg;
}

static Bytes length_indicator(const Bytes& dg) {
    Bytes l = {static_cast<uint8_t>(dg.size() >> 8), static_cast<uint8_t>(dg.size())};
    const uint16_t c = crc16_ccitt_xor(l.data(), l.size());
    l.push_back(static_cast<uint8_t>(c >> 8));
    l.push_back(static_cast<uint8_t>(c));
    return l;
}

// One frame with this X-PAD field, in its logical order: a short one (indicator 1) or one
// of variable size (2), with contents indicators or without. The frame may have more room.
static void feed_field(PadDecoder& pad, int indicator, bool with_ci, const Bytes& field, size_t more_room = 0) {
    Bytes room(more_room, 0xEE);
    room.insert(room.end(), field.rbegin(), field.rend());
    const uint8_t fpad[2] = {static_cast<uint8_t>(indicator << 4), static_cast<uint8_t>(with_ci ? 0x02 : 0x00)};
    pad.process(room.data(), room.size(), fpad);
}

// The next n bytes of a data group, padded with zeros behind its end
static Bytes take(const Bytes& dg, size_t& at, size_t n) {
    Bytes out;
    while (out.size() < n) out.push_back(at < dg.size() ? dg[at++] : 0);
    return out;
}

static Bytes operator+(Bytes a, const Bytes& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// How data groups go over several X-PAD fields (EN 300 401, clause 7.4.2)
static void test_fields() {
    // (application type, code of the length) of a contents indicator
    const auto ci = [](int type, int length) { return static_cast<uint8_t>(length << 5 | type); };
    const Bytes slide = data_group(400, 0x20);
    PadDecoder pad;
    std::vector<Bytes> got;
    pad.setMotDataGroupCallback([&](const uint8_t* d, size_t n) { got.emplace_back(d, d + n); });

    for (int more_room : {0, 25}) {
        got.clear();
        size_t at = 0;
        const Bytes first = Bytes{ci(1, 0), ci(12, 7), 0} + length_indicator(slide) + take(slide, at, 48);
        feed_field(pad, 2, true, first, static_cast<size_t>(more_room));
        while (at < slide.size()) feed_field(pad, 2, false, take(slide, at, first.size()), static_cast<size_t>(more_room));
        check(got.size() == 1 && got[0] == slide,
              more_room ? "the same in a frame with more room than the field (MPEG audio)"
                        : "a data group in fields without contents indicators: each as long as the first one, all of it data");
    }
    {
        got.clear();
        size_t at = 0;
        feed_field(pad, 2, true, Bytes{ci(1, 0), ci(12, 5), 0} + length_indicator(slide) + take(slide, at, 24));
        feed_field(pad, 2, false, take(slide, at, 31));
        feed_field(pad, 2, true, Bytes{ci(13, 7), 0} + take(slide, at, 48));   // another length: with a list
        while (at < slide.size()) feed_field(pad, 2, false, take(slide, at, 50));
        check(got.size() == 1 && got[0] == slide, "and on in longer fields after a new list");
    }
    {
        got.clear();
        size_t at = 0;
        feed_field(pad, 2, true, Bytes{ci(1, 0), ci(12, 7), 0} + length_indicator(slide) + take(slide, at, 48));
        feed_field(pad, 2, true, Bytes(50, 0));   // an end marker alone
        while (at < slide.size()) feed_field(pad, 2, true, Bytes{ci(13, 7), 0} + take(slide, at, 48));
        check(got.size() == 1 && got[0] == slide, "a field that says it has no data does not end a data group");
        at = 0;
        got.clear();
        feed_field(pad, 2, true, Bytes{ci(1, 0), ci(12, 7), 0} + length_indicator(slide) + take(slide, at, 48));
        feed_field(pad, 2, true, Bytes{ci(13, 7), ci(3, 7), 0} + take(slide, at, 48));   // 99 bytes announced, 51 there
        while (at < slide.size()) feed_field(pad, 2, true, Bytes{ci(13, 7), 0} + take(slide, at, 48));
        check(got.empty(), "but one that is shorter than it says does");
    }
    {
        // short X-PAD: 4 bytes a frame, the length indicator in two of them (clause 7.4.5.1.3)
        got.clear();
        std::string label;
        pad.setDLSCallback([&](const std::string& t) { label = t; });
        const Bytes dg = data_group(40, 0x44), length = length_indicator(dg), text = segment(0, 0, true, 0, "On air");
        const auto short_field = [&](uint8_t type, const Bytes& from, size_t& at) {
            feed_field(pad, 1, type != 0, type ? Bytes{type} + take(from, at, 3) : take(from, at, 4));
        };
        size_t l = 0, at = 0, t = 0;
        short_field(1, length, l);
        short_field(0, length, l);
        short_field(12, dg, at);
        short_field(0, dg, at);
        short_field(2, text, t);   // a label in between
        while (t < text.size()) short_field(0, text, t);
        short_field(13, dg, at);
        while (at < dg.size()) short_field(0, dg, at);
        check(got.size() == 1 && got[0] == dg && label == "On air",
              "short X-PAD: a data group whose length comes in two frames, with a label in between");
        got.clear();
        l = at = 0;
        short_field(1, length, l);
        pad.discontinuity();
        short_field(0, length, l);
        short_field(12, dg, at);
        while (at < dg.size()) short_field(0, dg, at);
        check(got.empty(), "short X-PAD: half a length indicator says nothing");
    }
}

// Characters that are none, and labels that are not what they say
static void test_label_characters() {
    std::string label;
    std::vector<DLPlusTag> tags;
    const auto fresh = [&](PadDecoder& pad) {
        label.clear();
        tags.clear();
        pad.setDLSCallback([&](const std::string& t) { label = t; });
        pad.setDLPlusCallback([&](const std::string&, const std::vector<DLPlusTag>& t) { tags = t; });
    };
    const auto command = [](const Bytes& body) {
        Bytes dg = {0x12, static_cast<uint8_t>(body.size() - 1)};
        dg.insert(dg.end(), body.begin(), body.end());
        const uint16_t c = crc16_ccitt_xor(dg.data(), dg.size());
        dg.push_back(static_cast<uint8_t>(c >> 8));
        dg.push_back(static_cast<uint8_t>(c));
        return dg;
    };
    // A headline, a line break and two word breaks. As sent: the title from 6 (with both word
    // breaks in it, 11 characters), the artist from 18 (5).
    const std::string sent = "Jetzt\x0B" "Nacht\x1F" "zu\x1F" "g\x0A" "-Adele";
    for (const int charset : {0, 6, 15}) {
        PadDecoder pad;
        fresh(pad);
        std::string bytes = sent;
        if (charset == 6) {
            bytes.clear();
            for (char c : sent) bytes += std::string(1, '\0') + c;
        }
        feed_label(pad, 0, bytes, 16, static_cast<uint8_t>(charset));
        feed(pad, command({0x05, 1, 6, 9, 4, 18, 4}));
        const std::string set = charset == 0 ? "EBU Latin" : charset == 6 ? "UCS-2" : "UTF-8";
        check(label == "Jetzt Nachtzug -Adele", (set + ": breaks are shown as a space, word breaks not at all").c_str());
        check(tags.size() == 2 && tags[0].extract(label) == "Nachtzug" && tags[1].extract(label) == "Adele" &&
                  pad.getDLPlusTags().size() == 2 && pad.getDLPlusTags()[1].start_marker == 16,
              (set + ": and the tags, which count them, are where they belong").c_str());
    }
    {
        PadDecoder pad;
        fresh(pad);
        feed_label(pad, 0, "A\x1F" "B");
        feed(pad, command({0x0D, 0, 0, 0, 4, 1, 0}));
        check(tags.size() == 1 && tags[0].content_type == DLPlusContentType::DUMMY && tags[0].item_toggle &&
                  tags[0].item_running && tags[0].extract(label) == "A",
              "a tag of nothing but a word break marks nothing, its item bits stay");
    }
    const auto utf8 = [&](const std::string& bytes) {
        PadDecoder pad;
        fresh(pad);
        feed_label(pad, 0, bytes, 16, DAB_CHARSET_UTF8);
        return label;
    };
    check(utf8(std::string(127, 'a') + "\xC3") == std::string(127, 'a') &&
              utf8(std::string(60, 'b') + "\xE2\x82") == std::string(60, 'b') && utf8("c\xF0\x9F\x8E") == "c",
          "UTF-8: a label cut within its last character has all the others");
    check(utf8("K\xF6ln: 12 Grad") == "K\xEF\xBF\xBDln: 12 Grad", "UTF-8: a byte that is no character does not cost the label");
    check(utf8("\xF0\x9F\x8E\xB5 \xC3\x84rzte") == "\xF0\x9F\x8E\xB5 \xC3\x84rzte", "UTF-8: characters of two and four bytes");
    const std::string no = "\xEF\xBF\xBD";
    check(utf8("a\xC0\x80z") == "a" + no + no + "z" && utf8("a\xED\xA0\x80z") == "a" + no + no + no + "z" &&
              utf8("a\xF4\x90\x80\x80z") == "a" + no + no + no + no + "z" && utf8("a\xE2\x82z") == "a" + no + "z" &&
              utf8("a\xFF" "b\x80z") == "a" + no + "b" + no + "z",
          "UTF-8: what only looks like a character is none");
    check(utf8("a\x09" "b\xC2\x85" "c\x7F" "d") == "a b c d", "other control characters are a space as well");

    {
        // The labels A and C with the same toggle bit; B in between, with the other one, was lost
        PadDecoder pad;
        fresh(pad);
        std::vector<std::string> labels;
        pad.setDLSCallback([&](const std::string& t) { labels.push_back(t); });
        feed_label(pad, 0, "Queen - Bohemian Rhapsody");
        feed(pad, command({0x05, 4, 0, 4, 1, 8, 16}));
        check(tags.size() == 2 && tags[1].extract(labels.back()) == "Bohemian Rhapsody", "a label with tags");
        tags.clear();
        feed_label(pad, 0, "Traffic: A3 near Cologne blocked");
        check(labels.size() == 2 && labels[1] == "Traffic: A3 near Cologne blocked",
              "a new label with the toggle bit of the old one is not mixed with it");
        check(tags.empty() && pad.getDLPlusTags().empty(), "and does not get its tags");
        feed(pad, command({0x05, 4, 0, 4, 1, 8, 16}));
        check(tags.size() == 2, "it has its own, even when they are the same");
        // the same first segment, then the end: shorter, and with another text
        feed(pad, segment(0, 0, true, 0, "Traffic: A3 near"));
        check(labels.size() == 3 && labels[2] == "Traffic: A3 near", "a label that is the beginning of the old one");
        feed_label(pad, 0, "Traffic: A3 near Bonn");
        feed_label(pad, 0, "Traffic: A3 near Bonn");
        check(labels.back() == "Traffic: A3 near Bonn" && labels.size() == 4, "one that begins as the old one did");
    }
}

int main() {
    test_fields();
    test_label_characters();
    {
        PadDecoder pad;
        std::vector<std::string> labels;
        pad.setDLSCallback([&](const std::string& t) { labels.push_back(t); });
        feed_label(pad, 0, "Hello World");
        check(labels.size() == 1 && labels[0] == "Hello World", "a label in one segment");
        feed_label(pad, 0, "Hello World");
        check(labels.size() == 1, "the same label again is not a new one");
        feed_label(pad, 1, "A longer text that needs three segments");
        check(labels.size() == 2 && labels[1] == "A longer text that needs three segments", "a label in three segments");
    }
    {
        PadDecoder pad;
        std::vector<std::string> labels;
        pad.setDLSCallback([&](const std::string& t) { labels.push_back(t); });
        const std::string text = "Segments come in any order here!";
        feed(pad, segment(0, 1, true, 0, text.substr(16)));
        check(labels.empty(), "the last segment alone is no label");
        feed(pad, segment(0, 0, false, 0, text.substr(0, 16)));
        check(labels.size() == 1 && labels[0] == text, "both segments are, whatever their order");
    }
    {
        PadDecoder pad;
        std::vector<std::string> labels;
        pad.setDLSCallback([&](const std::string& t) { labels.push_back(t); });
        Bytes bad = segment(0, 0, true, 0, "Damaged text");
        bad[5] ^= 0x04;
        feed(pad, bad);
        check(labels.empty() && pad.getCrcErrors() == 1, "a data group with a wrong CRC is not taken");
        feed(pad, segment(0, 0, true, 0, "Damaged text"));
        check(labels.size() == 1 && labels[0] == "Damaged text", "and the label comes with the next good one");
    }
    {
        // a segment of the old label must not complete the new one
        PadDecoder pad;
        std::vector<std::string> labels;
        pad.setDLSCallback([&](const std::string& t) { labels.push_back(t); });
        feed(pad, segment(0, 0, false, 0, "First half of on"));
        feed(pad, segment(1, 1, true, 0, "e, end of other"));
        check(labels.empty(), "segments of two toggle states are no label");
    }
    {
        PadDecoder pad;
        std::string text;
        std::vector<DLPlusTag> tags;
        pad.setDLPlusCallback([&](const std::string& t, const std::vector<DLPlusTag>& tg) {
            text = t;
            tags = tg;
        });
        feed_label(pad, 0, "Artist - Title");
        feed(pad, dlplus(0, static_cast<uint8_t>(DLPlusContentType::ITEM_TITLE), 9, 4));
        check(tags.size() == 1 && tags[0].extract(text) == "Title", "DL Plus tags of the label");
        check(!tags[0].item_toggle && !tags[0].item_running, "without the item bits of the command");
        feed(pad, dlplus(0, static_cast<uint8_t>(DLPlusContentType::ITEM_TITLE), 9, 4, true, true));
        check(tags.size() == 1 && tags[0].item_toggle && tags[0].item_running,
              "a command with other item bits is a new one, and the tags have them");
        // the markers count characters: two letters of two bytes before the tag
        DLPlusTag lied{DLPlusContentType::ITEM_TITLE, 8, 3};
        check(lied.extract("\xC3\x84rzte \xE2\x80\x93 Lied") == "Lied" &&
                  DLPlusTag{DLPlusContentType::ITEM_ARTIST, 0, 4}.extract("\xC3\x84rzte - Lied") == "\xC3\x84rzte",
              "a tag is taken out by characters, not bytes");
        // a marker behind the end of the text
        DLPlusTag t{DLPlusContentType::ITEM_TITLE, 100, 20};
        check(t.extract("short").empty(), "a tag behind the end of the text is empty");
    }
    {
        std::string out;
        const uint8_t ebu[] = {0x91, 0x97, 0x99};
        check(dabLabelToUtf8(ebu, 3, DAB_CHARSET_EBU_LATIN, out) && out == "\xC3\xA4\xC3\xB6\xC3\xBC",
              "EBU Latin: a, o and u with diaeresis");
        const uint8_t ucs2[] = {0x00, 0xE4, 0x20, 0xAC};
        check(dabLabelToUtf8(ucs2, 4, DAB_CHARSET_UCS2_BE, out) && out == "\xC3\xA4\xE2\x82\xAC", "UCS-2");
        const uint8_t utf8[] = {'o', 'k', 0xC3, 0xA4};
        check(dabLabelToUtf8(utf8, 4, DAB_CHARSET_UTF8, out) && out == "ok\xC3\xA4", "UTF-8");
        check(!dabLabelToUtf8(ebu, 3, 3, out), "a character set that is not known is refused");
        const uint8_t odd[] = {0x00};
        dabLabelToUtf8(odd, 1, DAB_CHARSET_UCS2_BE, out);
        const uint8_t cut[] = {'a', 0xE2, 0x82};
        check(out.empty() && dabLabelToUtf8(cut, 3, DAB_CHARSET_UTF8, out) && out == "a",
              "half a UCS-2 character and a cut UTF-8 sequence are left out");
    }
    {
        check(utf8ToRds("\xC3\xA4") == "\x91", "RDS: a with diaeresis");
        check(utf8ToRds("Fu\xC3\x9F" "ball") == "Fu\x8D" "ball", "RDS: sharp s");
        check(utf8ToRds("\xE2\x80\x9C" "a\xE2\x80\x9D \xE2\x80\x93 b\xE2\x80\x99s\xE2\x80\xA6") == "\"a\" - b's...",
              "RDS: typographic quotes, dash and ellipsis by what comes closest");
        check(utf8ToRds("\xE4\xB8\xAD") == "?", "RDS: a character the set does not have becomes ?");
        std::string longtext;
        for (int i = 0; i < 20; i++) longtext += "word" + std::to_string(i) + " ";
        std::string rt = rdsRadioText(longtext);
        check(rt.size() <= RDS_RT_MAX && rt.size() >= RDS_RT_MAX / 2 && rt.back() != ' ' &&
                  longtext.compare(0, rt.size(), rt) == 0 && longtext[rt.size()] == ' ',
              "RadioText: a long text is cut at a word within 64 characters");
        check(rdsRadioText(std::string(200, 'x')).size() == RDS_RT_MAX, "and one without a space after 64");
    }
    {
        // a text with the bytes a frame must not have inside
        std::string text = "A\xFD" "B\xFE" "C\xFF" "D";
        std::vector<uint8_t> f = uecpRadioTextFrame(text, true);
        bool framed = f.size() > 2 && f.front() == 0xFE && f.back() == 0xFF;
        Bytes u;
        bool clean = true;
        for (size_t i = 1; i + 1 < f.size(); i++) {
            if (f[i] >= 0xFE) clean = false;
            if (f[i] == 0xFD && i + 2 < f.size()) u.push_back(static_cast<uint8_t>(0xFD + f[++i]));
            else u.push_back(f[i]);
        }
        check(framed && clean, "UECP: start, end, and none of them inside the frame");
        bool crc_ok = u.size() > 6 && crc16_ccitt_xor(u.data(), u.size() - 2) ==
                                          static_cast<uint16_t>(u[u.size() - 2] << 8 | u[u.size() - 1]);
        check(crc_ok, "UECP: the CRC of the frame");
        bool msg_ok = u.size() == 6u + 5 + text.size() && u[3] == 5 + text.size() && u[4] == 0x0A &&
                      u[7] == 1 + text.size() && u[8] == 0x01 &&
                      std::string(u.begin() + 9, u.end() - 2) == text;
        check(msg_ok, "UECP: a RadioText message with the text and the A/B flag");
    }

    {
        // RadioText Plus: the tags of DL Plus, by where their characters are in the RadioText
        const uint8_t TITLE = 1, ARTIST = 4, ALBUM = 2;
        RdsText m = rdsRadioTextMapped("Artist - Title");
        std::vector<RtPlusTag> tags = rtPlusTags(m, {{ARTIST, 0, 5}, {TITLE, 9, 4}});
        check(m.text == "Artist - Title" && tags.size() == 2 && tags[0].content_type == ARTIST && tags[0].start == 0 &&
                  tags[0].length_minus_1 == 5 && tags[1].content_type == TITLE && tags[1].start == 9 &&
                  tags[1].length_minus_1 == 4,
              "RT+: tags of a label that is the RadioText as it is");

        // the frame, read as Kodi reads it (VideoPlayerRadioRDS.cpp)
        struct Group {
            bool toggle, running;
            int typ[2], start[2], len[2];
        };
        auto read = [](const std::vector<uint8_t>& f, bool& announced) {
            std::vector<Group> groups;
            Bytes u;
            for (size_t i = 1; i + 1 < f.size(); i++) {
                if (f[i] == 0xFD && i + 2 < f.size()) u.push_back(static_cast<uint8_t>(0xFD + f[++i]));
                else u.push_back(f[i]);
            }
            announced = false;
            if (u.size() < 6 || u[3] + 6u != u.size() ||
                crc16_ccitt_xor(u.data(), u.size() - 2) != static_cast<uint16_t>(u[u.size() - 2] << 8 | u[u.size() - 1]))
                return groups;
            const uint8_t* e = u.data() + 4;
            size_t left = u[3];
            while (left > 0) {
                if (e[0] == 0x40 && left >= 8) {   // ODA configuration: 8 bytes
                    announced = e[1] == 0x16 && e[2] == 0x4B && e[3] == 0xD7;
                    e += 8;
                    left -= 8;
                } else if (e[0] == 0x46 && left >= 10 && e[1] == 8 && e[2] == 0x4B && e[3] == 0xD7) {
                    Group g;
                    g.toggle = e[5] & 0x10;
                    g.running = e[5] & 0x08;
                    g.typ[0] = (0x38 & e[5] << 3) | e[6] >> 5;
                    g.start[0] = (0x3e & e[6] << 1) | e[7] >> 7;
                    g.len[0] = 0x3f & e[7] >> 1;
                    g.typ[1] = (0x20 & e[7] << 5) | e[8] >> 3;
                    g.start[1] = (0x38 & e[8] << 3) | e[9] >> 5;
                    g.len[1] = 0x1f & e[9];
                    groups.push_back(g);
                    e += 10;
                    left -= 10;
                } else {
                    groups.clear();
                    break;
                }
            }
            return groups;
        };
        bool announced = false;
        std::vector<Group> g = read(uecpRtPlusFrame(tags, true, true), announced);
        check(announced && g.size() == 1 && g[0].toggle && g[0].running && g[0].typ[0] == ARTIST && g[0].start[0] == 0 &&
                  g[0].len[0] == 5 && g[0].typ[1] == TITLE && g[0].start[1] == 9 && g[0].len[1] == 4,
              "RT+: the application is announced, a group has both tags and the item bits");
        g = read(uecpRtPlusFrame(tags, false, false), announced);
        check(g.size() == 1 && !g[0].toggle && !g[0].running, "RT+: item bits that are not set");
        check(uecpRtPlusFrame({}, true, true).empty(), "RT+: no frame without tags");

        // a character that becomes three ("..."), and letters outside ASCII
        m = rdsRadioTextMapped("Wait\xE2\x80\xA6 Title \xC3\xA4\xC3\xB6");
        tags = rtPlusTags(m, {{TITLE, 6, 4}, {ALBUM, 12, 1}});
        check(m.text.substr(0, 13) == "Wait... Title" && tags.size() == 2 && tags[0].start == 8 &&
                  tags[0].length_minus_1 == 4 && tags[1].start == 14 && tags[1].length_minus_1 == 1 &&
                  m.text.substr(tags[0].start, tags[0].length_minus_1 + 1u) == "Title",
              "RT+: markers follow the characters into the RadioText");

        // a label longer than a RadioText: tags behind the cut or across it are left out
        std::string longlabel = "Artist Name - " + std::string(20, 'a') + " " + std::string(20, 'b') + " " +
                                std::string(20, 'c') + " the end";
        m = rdsRadioTextMapped(longlabel);
        tags = rtPlusTags(m, {{ARTIST, 0, 10}, {TITLE, 14, 70}, {ALBUM, 80, 6}, {0, 0, 0}, {70, 0, 3}});
        check(m.text.size() <= RDS_RT_MAX && tags.size() == 1 && tags[0].content_type == ARTIST,
              "RT+: of a label that was cut only the tags that are whole in the RadioText; no dummy, no type above 63");

        // three tags, one too long for a second place: two groups, the long one in a first place
        m = rdsRadioTextMapped(std::string(40, 't') + " by Artist on Album");
        tags = rtPlusTags(m, {{ARTIST, 44, 5}, {TITLE, 0, 39}, {ALBUM, 54, 4}});
        g = read(uecpRtPlusFrame(tags, false, true), announced);
        check(tags.size() == 3 && g.size() == 2 && g[0].typ[0] == TITLE && g[0].len[0] == 39 && g[0].typ[1] == ARTIST &&
                  g[0].start[1] == 44 && g[1].typ[0] == ALBUM && g[1].start[0] == 54 && g[1].typ[1] == 0,
              "RT+: a tag of 40 characters takes a first place, three tags are two groups");
    }
    {
        // in the TS: the RT+ frame follows the RadioText in its PES, and goes with the text
        TsMuxer mux;
        std::vector<uint8_t> ts;
        mux.setOutput([&](const uint8_t* d, size_t n) { ts.insert(ts.end(), d, d + n); });
        TsService svc{};
        svc.sid = 0x1000;
        svc.pmt_pid = 0x100;
        svc.audio_pid = 0x1000;
        svc.rds_pid = 0x1100;
        mux.addService(svc);
        auto run = [&](int64_t from) {
            for (int i = 0; i < 200; i++) mux.tick(from + i * 2160);
        };
        const uint8_t oda[] = {0x46, 0x08, 0x4B, 0xD7};
        auto count = [&](size_t from) {
            size_t n = 0;
            for (auto it = ts.begin() + static_cast<std::ptrdiff_t>(from);
                 (it = std::search(it, ts.end(), oda, oda + 4)) != ts.end(); ++it)
                n++;
            return n;
        };
        mux.setRadioText(0x1000, "Artist - Title");
        mux.setRadioTextPlus(0x1000, "Another text", {{4, 0, 5}}, true, true);
        run(90000);
        check(count(0) == 0, "RT+ tags of a label that is not the RadioText are not sent");
        size_t mark = ts.size();
        mux.setRadioTextPlus(0x1000, "Artist - Title", {{4, 0, 5}, {1, 9, 4}}, true, true);
        run(90000 + 200 * 2160);
        check(count(mark) >= 1, "RT+ tags of the RadioText are in the TS");
        // the whole label as a DAB dynamic label message, its tags as they are in a DL Plus command behind it
        const Bytes label = {0xAA, 0x0F, 0x00, 'A', 'r', 't', 'i', 's', 't', ' ', '-', ' ', 'T', 'i', 't', 'l', 'e'};
        const Bytes command = {0x48, 0x08, 0x02, 0x0D, 0x04, 0x00, 0x05, 0x01, 0x09, 0x04};
        auto at = [&](const Bytes& what, size_t from) {
            return static_cast<size_t>(std::search(ts.begin() + static_cast<std::ptrdiff_t>(from), ts.end(),
                                                   what.begin(), what.end()) - ts.begin());
        };
        check(at(label, mark) < ts.size() && at(command, at(label, mark)) < ts.size(),
              "the label and its DL Plus tags are in the TS as UECP has them for DAB");
        // the A/B flag is changed for a new text only: not by the same text sent again 3 s later. The
        // configuration byte (bit 0) before the text, in every RadioText message (MEC 0x0A, DSN, PSN, length)
        auto toggles = [&](size_t from) {
            const Bytes head = {0x0A, 0x00, 0x00, 0x0F}, text = {'A', 'r', 't', 'i', 's', 't', ' ', '-'};
            std::string out;
            for (size_t p = from; (p = at(head, p)) < ts.size(); p++)
                if (at(text, p) == p + 5) out += static_cast<char>('0' + (ts[p + 4] & 1));
            return out;
        };
        run(90000 + 1000 * 2160);
        run(90000 + 1200 * 2160);
        const std::string flags = toggles(0);
        check(flags.size() >= 3 && flags[0] == '1' && flags.find('1', 1) == std::string::npos,
              "the A/B flag is changed when a text goes out first, not when it is sent again");
        // the tags are withdrawn, the text stays: a group without tags says so, and a DL Plus command
        mark = ts.size();
        mux.setRadioTextPlus(0x1000, "Artist - Title", {{0, 0, 0}}, false, false);
        run(90000 + 1400 * 2160);
        const Bytes empty_group = {0x46, 0x08, 0x4B, 0xD7, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        const Bytes empty_command = {0x48, 0x05, 0x02, 0x00, 0x00, 0x00, 0x00};
        check(count(mark) >= 1 && at(empty_group, mark) < ts.size() && at(empty_command, mark) < ts.size() &&
                  at(command, mark) == ts.size(),
              "tags withdrawn while the text stays: an RT+ group and a DL Plus command without tags");
        mark = ts.size();
        mux.setRadioText(0x1000, "Something else");
        run(90000 + 1600 * 2160);
        check(count(mark) == 0, "with a new RadioText the old tags are gone");
        const Bytes other = {0xAA, 0x0F, 0x00, 'S', 'o', 'm', 'e', 't', 'h', 'i', 'n', 'g', ' ', 'e', 'l', 's', 'e'};
        check(at(other, mark) < ts.size() && at(command, mark) == ts.size(), "and so is the DL Plus command");
        mark = ts.size();
        mux.setRadioText(0x1000, "");
        run(90000 + 1800 * 2160);
        const Bytes removed = {0x00, 0x00, 0x00, 0x03, 0x48, 0x01, 0x01};
        check(at(removed, mark) < ts.size(), "no label: the command that removes it");

        // TP and TA (UECP MEC 0x03 in a frame of its own: length 4, element, DSN, PSN, the flags)
        const Bytes tp = {0x00, 0x04, 0x03, 0x00, 0x00, 0x02}, tp_ta = {0x00, 0x04, 0x03, 0x00, 0x00, 0x03};
        check(at(tp, 0) == ts.size(), "TP and TA: no frame for a service that has none of them");
        mark = ts.size();
        mux.setTraffic(0x1000, true, false);
        mux.tick(90000 + 601 * 2160);
        check(at(tp, mark) < ts.size(), "TP: at once, with the RadioText");
        mark = ts.size();
        mux.setTraffic(0x1000, true, true);
        mux.tick(90000 + 602 * 2160);
        check(at(tp_ta, mark) < ts.size(), "TA: at once when an announcement starts");
        mark = ts.size();
        run(90000 + 800 * 2160);
        check(at(tp_ta, mark) < ts.size(), "and again with the RadioText while it lasts");
        mark = ts.size();
        mux.setTraffic(0x1000, false, false);
        mux.tick(90000 + 801 * 2160);
        const Bytes none = {0x00, 0x04, 0x03, 0x00, 0x00, 0x00};
        check(at(none, mark) < ts.size(), "and TP and TA off once it had them");

        // EON: group 14B of another service with an announcement for this one
        const Bytes eon_on = {0x07, 0x24, 0x1D, 0x18, 0x10, 0x00, 0x20, 0x00},
                    eon_off = {0x07, 0x24, 0x1D, 0x10, 0x10, 0x00, 0x20, 0x00};
        mark = ts.size();
        mux.setOtherTraffic(0x1000, {0x2000});
        mux.tick(90000 + 802 * 2160);
        check(at(eon_on, mark) < ts.size(), "EON: group 14B with PI(ON) and TA(ON) at once");
        mark = ts.size();
        run(90000 + 1000 * 2160);
        check(at(eon_on, mark) < ts.size(), "and again with the RadioText while it lasts");
        mark = ts.size();
        mux.setOtherTraffic(0x1000, {});
        mux.tick(90000 + 1001 * 2160);
        check(at(eon_off, mark) < ts.size(), "TA(ON) off at its end");
        mark = ts.size();
        run(90000 + 1200 * 2160);
        check(at(eon_off, mark) == ts.size() && at(eon_on, mark) == ts.size(), "and then no group 14B any more");

        // the programme type (UECP MEC 0x07 in a frame of its own: length 4, element, DSN, PSN, the type)
        const Bytes pop = {0x00, 0x04, 0x07, 0x00, 0x00, 0x0A}, news = {0x00, 0x04, 0x07, 0x00, 0x00, 0x01};
        check(at(pop, 0) == ts.size() && at(news, 0) == ts.size(), "PTY: no frame for a service that has none");
        mark = ts.size();
        mux.setProgrammeType(0x1000, 10);
        mux.tick(90000 + 1201 * 2160);
        check(at(pop, mark) < ts.size(), "PTY: at once, with the RadioText");
        mark = ts.size();
        run(90000 + 1400 * 2160);
        check(at(pop, mark) < ts.size(), "and again with the RadioText");
        mark = ts.size();
        mux.setProgrammeType(0x1000, 1);
        mux.tick(90000 + 1401 * 2160);
        check(at(news, mark) < ts.size() && at(pop, mark) == ts.size(), "another programme type at once, in its place");
        check(rdsPty(10, 0x01) == 10 && rdsPty(10, 0x02) == 0 && rdsPty(10, 0) == 0,
              "PTY of DAB to RDS: with the RDS table only");
    }

    {
        // a label longer than a RadioText: its parts, each a RadioText, and the tags in each
        const std::string text = "Now on air: The Morning Show with the latest news, the weather and "
                                 "the traffic for the whole region, every half hour";
        auto parts = rdsRadioTextParts(text);
        bool ok = text.size() > 64 && parts.size() == 2 && parts[0].text.size() <= 64 && parts[1].text.size() <= 64 &&
                  parts[0].text + " " + parts[1].text == text && rdsRadioTextMapped(text).text == parts[0].text;
        check(ok, "a long label is whole in two RadioTexts, cut at a space");
        check(rdsRadioTextParts("Short").size() == 1 && rdsRadioTextParts("Short")[0].text == "Short" &&
                  rdsRadioTextParts("").empty() && rdsRadioTextMapped("").text.empty(),
              "a short label is one RadioText, an empty one none");
        std::string huge;
        for (int i = 0; i < 60; i++) huge += "word ";
        auto many = rdsRadioTextParts(huge);
        bool fits = many.size() == RDS_RT_PARTS;
        for (const auto& m : many) fits = fits && !m.text.empty() && m.text.size() <= 64 && m.text.back() != ' ';
        check(fits, "no more parts than RDS_RT_PARTS, none longer than a RadioText");
        size_t at = text.find("traffic");
        std::vector<std::array<uint8_t, 3>> tags = {{1, static_cast<uint8_t>(at), 6}, {4, 12, 15}};
        auto t0 = rtPlusTags(parts[0], tags), t1 = rtPlusTags(parts[1], tags);
        check(ok && t0.size() == 1 && t0[0].content_type == 4 && t0[0].start == 12 && t0[0].length_minus_1 == 15 &&
                  t1.size() == 1 && t1[0].content_type == 1 && t1[0].start == parts[1].text.find("traffic") &&
                  t1[0].length_minus_1 == 6,
              "each part has the RT+ tags that are in it, by where they are in that part");

        // the whole label in a frame of its own
        auto unstuff = [](const std::vector<uint8_t>& f) {
            std::vector<uint8_t> u;
            for (size_t i = 1; i + 1 < f.size(); i++) {
                if (f[i] == 0xFD && i + 2 < f.size()) u.push_back(static_cast<uint8_t>(0xFD + f[++i]));
                else u.push_back(f[i]);
            }
            return u;
        };
        auto f = uecpLabelFrame(text);
        auto u = unstuff(f);
        bool frame_ok = f.size() > 12 && f.front() == 0xFE && f.back() == 0xFF && u.size() == 4 + 5 + text.size() + 2 &&
                        u[3] == 5 + text.size() && u[4] == 0x2D && u[5] == 3 + text.size() && u[6] == 'd' &&
                        u[7] == 'l' && u[8] == 0x01 && std::string(u.begin() + 9, u.end() - 2) == text &&
                        crc16_ccitt_xor(u.data(), u.size() - 2) == static_cast<uint16_t>(u[u.size() - 2] << 8 | u.back());
        check(frame_ok, "the whole label in a manufacturer's specific command (MEC 0x2D, 'dl', 0x01)");
        std::string wide;
        for (int i = 0; i < 150; i++) wide += "\xC3\xA4";   // 150 times a letter of two bytes
        auto w = unstuff(uecpLabelFrame(wide));
        check(uecpLabelFrame("").empty() && w.size() == 4 + 5 + 250 + 2 && w[5] == 253 && w[w.size() - 3] == 0xA4,
              "a label of more than 250 bytes is cut between two characters; none without a text");

        // in the TS: the parts take turns, and each changes the A/B flag when it comes on, not when it is
        // sent again; the whole label goes with them
        TsMuxer mux;
        std::vector<uint8_t> rds;   // the PES payloads of the RDS PID
        mux.setOutput([&](const uint8_t* d, size_t n) {
            for (size_t i = 0; i + 188 <= n; i += 188) {
                const uint8_t* t = d + i;
                if ((((t[1] & 0x1F) << 8) | t[2]) != 0x1100) continue;
                size_t off = 4 + ((t[3] & 0x20) ? 1 + t[4] : 0);
                if ((t[1] & 0x40) && off + 9 <= 188) off += 9 + t[off + 8];
                if (off < 188) rds.insert(rds.end(), t + off, t + 188);
            }
        });
        TsService svc{};
        svc.sid = 0x1000;
        svc.pmt_pid = 0x100;
        svc.audio_pid = 0x1000;
        svc.rds_pid = 0x1100;
        mux.addService(svc);
        mux.setRadioText(0x1000, text);
        mux.setRadioTextPlus(0x1000, text, tags, false, true);
        for (int i = 0; i < 1000; i++) mux.tick(90000 + i * 2160);   // 24 s
        // the RadioText frames in order: which part came on, whether its first one changes the A/B
        // flag, and whether one that repeats it does
        std::vector<std::pair<int, int>> seen;
        bool repeated = false, changed_again = false;
        for (size_t i = 0; i + 5 < rds.size(); i++) {
            if (rds[i] != 0xFE || rds[i + 5] != 0x0A) continue;
            size_t len = rds[i + 8];
            if (len < 1 || i + 9 + len > rds.size()) continue;
            std::string rt(rds.begin() + static_cast<std::ptrdiff_t>(i) + 10, rds.begin() + static_cast<std::ptrdiff_t>(i + 9 + len));
            int part = rt == parts[0].text ? 0 : rt == parts[1].text ? 1 : -1;
            if (seen.empty() || seen.back().first != part) {
                seen.push_back({part, rds[i + 9] & 1});
            } else {
                repeated = true;
                if (rds[i + 9] & 1) changed_again = true;
            }
        }
        bool turns = seen.size() >= 4;
        for (size_t i = 0; turns && i < seen.size(); i++) {
            turns = seen[i].first == static_cast<int>(i % 2) && seen[i].second == 1;
        }
        check(turns, "in the TS the parts of a long label take turns, each a new RadioText (A/B flag)");
        check(repeated && !changed_again, "and a part that is sent again while it is on is the same RadioText");
        size_t labels = 0;
        for (auto it = rds.begin(); (it = std::search(it, rds.end(), text.begin(), text.end())) != rds.end(); ++it) labels++;
        check(labels >= 6, "and the whole label goes with every one of them");
    }

    {
        // the slideshow: MOT data groups in the X-PAD, through a MOT decoder
        // an MSC data group with CRC, segment field and transport id: type 3
        // (MOT header) or 4 (body); its data begins with the segmentation header
        auto mot_dg = [](uint8_t type, uint16_t seg, bool last, uint16_t tid, const Bytes& data) {
            Bytes dg = {static_cast<uint8_t>(0x70 | type), 0x00, static_cast<uint8_t>((last ? 0x80 : 0) | seg >> 8),
                        static_cast<uint8_t>(seg), 0x12, static_cast<uint8_t>(tid >> 8), static_cast<uint8_t>(tid),
                        static_cast<uint8_t>(data.size() >> 8), static_cast<uint8_t>(data.size())};
            dg.insert(dg.end(), data.begin(), data.end());
            uint16_t crc = crc16_ccitt_xor(dg.data(), dg.size());
            dg.push_back(static_cast<uint8_t>(crc >> 8));
            dg.push_back(static_cast<uint8_t>(crc));
            return dg;
        };
        // the frames of the X-PAD for a data group: its length (application
        // type 1, when with_length) and its start (12, 48 bytes) in the
        // first, continuations (13) in the others
        auto feed_mot = [](PadDecoder& pad, const Bytes& dg, bool with_length = true, size_t stop_after = 1000) {
            const uint8_t fpad[2] = {0x20, 0x02};
            for (size_t at = 0, n = 0; at < dg.size() && n < stop_after; at += 48, n++) {
                Bytes x;
                if (at == 0 && with_length) {
                    x = {static_cast<uint8_t>(0 << 5 | 1), static_cast<uint8_t>(7 << 5 | 12), 0x00,
                         static_cast<uint8_t>(dg.size() >> 8), static_cast<uint8_t>(dg.size())};
                    uint16_t crc = crc16_ccitt_xor(x.data() + 3, 2);
                    x.push_back(static_cast<uint8_t>(crc >> 8));
                    x.push_back(static_cast<uint8_t>(crc));
                } else {
                    x = {static_cast<uint8_t>(7 << 5 | (at == 0 ? 12 : 13)), 0x00};
                }
                size_t head = x.size();
                x.insert(x.end(), dg.begin() + static_cast<std::ptrdiff_t>(at),
                         dg.begin() + static_cast<std::ptrdiff_t>(std::min(at + 48, dg.size())));
                x.resize(head + 48, 0);
                Bytes room(x.rbegin(), x.rend());
                pad.process(room.data(), room.size(), fpad);
            }
        };
        Bytes image = {0xFF, 0xD8, 0xFF, 0xE0};
        for (int i = 0; i < 296; i++) image.push_back(static_cast<uint8_t>(i * 7 + (i % 5 == 0 ? 0xF0 : 0)));
        const std::string file = "slide.jpg";
        // MOT header: body size, header size, content type 2 (image), subtype 1 (JFIF), the ContentName
        size_t hs = 7 + 3 + file.size();
        Bytes header = {static_cast<uint8_t>(image.size() >> 20), static_cast<uint8_t>(image.size() >> 12),
                        static_cast<uint8_t>(image.size() >> 4),
                        static_cast<uint8_t>((image.size() & 0x0F) << 4 | ((hs >> 9) & 0x0F)),
                        static_cast<uint8_t>(hs >> 1), static_cast<uint8_t>((hs & 1) << 7 | 2 << 1), 0x01,
                        0xCC, static_cast<uint8_t>(1 + file.size()), 0x00};
        header.insert(header.end(), file.begin(), file.end());

        PadDecoder pad;
        PacketDecoder mot;
        std::vector<Bytes> objects;
        std::string name;
        size_t groups = 0;
        mot.setMotCallback([&](uint16_t, const MOTHeaderInfo& h, const uint8_t* d, size_t n) {
            objects.emplace_back(d, d + n);
            name = h.content_name;
        });
        pad.setMotDataGroupCallback([&](const uint8_t* d, size_t n) {
            groups++;
            mot.feedDataGroup(d, n);
        });
        feed_mot(pad, mot_dg(3, 0, true, 0x1234, header));
        feed_label(pad, 0, "A label between the data groups of a slide");
        feed_mot(pad, mot_dg(4, 0, false, 0x1234, Bytes(image.begin(), image.begin() + 150)));
        feed_mot(pad, mot_dg(4, 1, true, 0x1234, Bytes(image.begin() + 150, image.end())));
        check(groups == 3 && objects.size() == 1 && objects[0] == image && name == file &&
                  pad.getDLSText() == "A label between the data groups of a slide",
              "a slide from the MOT data groups of the X-PAD, a label in between");

        size_t before = groups;
        feed_mot(pad, mot_dg(4, 0, true, 0x2222, image), false);
        check(groups == before, "a data group whose length was not said is not taken");
        feed_mot(pad, mot_dg(4, 0, true, 0x2222, image), true, 3);
        pad.discontinuity();
        feed_mot(pad, mot_dg(4, 1, true, 0x3333, Bytes(40, 0x55)));
        check(groups == before + 1, "after lost frames a data group begins anew");
        PadDecoder quiet;
        feed_mot(quiet, mot_dg(4, 0, true, 0x1234, image));
        check(groups == before + 1, "a decoder without a callback takes the same frames without harm");
    }

    {
        // a user application in data groups, here the programme guide on the
        // X-PAD application types 8 (start) and 9 (continuation) that FIG
        // 0/13 gives it: a slideshow data group between them stays whole, a
        // frame without contents indicator continues it with type 9
        auto dg_of = [](uint8_t type, size_t len, uint8_t seed) {
            Bytes dg = {static_cast<uint8_t>(0x40 | type), 0x00};   // CRC flag, no segment field
            for (size_t i = 0; dg.size() + 2 < len; i++) dg.push_back(static_cast<uint8_t>(seed + i * 3));
            uint16_t crc = crc16_ccitt_xor(dg.data(), dg.size());
            dg.push_back(static_cast<uint8_t>(crc >> 8));
            dg.push_back(static_cast<uint8_t>(crc));
            return dg;
        };
        auto length_of = [](const Bytes& dg) {
            Bytes l = {static_cast<uint8_t>(dg.size() >> 8), static_cast<uint8_t>(dg.size())};
            uint16_t crc = crc16_ccitt_xor(l.data(), 2);
            l.push_back(static_cast<uint8_t>(crc >> 8));
            l.push_back(static_cast<uint8_t>(crc));
            return l;
        };
        static const size_t sizes[8] = {4, 6, 8, 12, 16, 24, 32, 48};
        // one frame of variable X-PAD: subfields (application type, bytes) with
        // contents indicators, or without: a field as long as the last one, all of
        // it a continuation of its last subfield
        size_t field = 0;
        auto frame = [&field](PadDecoder& pad, const std::vector<std::pair<uint8_t, Bytes>>& subs, bool with_ci) {
            Bytes x, data;
            if (!with_ci) {
                check(subs.size() == 1 && subs[0].second.size() == field, "(the field is as long as the one before)");
                feed_field(pad, 2, false, subs[0].second);
                return;
            }
            for (const auto& [app, b] : subs) {
                int code = 0;
                while (sizes[code] < b.size()) code++;
                x.push_back(static_cast<uint8_t>(code << 5 | app));
                Bytes f = b;
                f.resize(sizes[code], 0);
                data.insert(data.end(), f.begin(), f.end());
            }
            if (subs.size() < 4) x.push_back(0);   // end marker
            x.insert(x.end(), data.begin(), data.end());
            field = x.size();
            feed_field(pad, 2, true, x);
        };
        auto part = [](const Bytes& b, size_t from, size_t to) {
            return Bytes(b.begin() + static_cast<std::ptrdiff_t>(from), b.begin() + static_cast<std::ptrdiff_t>(to));
        };
        Bytes spi = dg_of(4, 60, 0x10), mot = dg_of(3, 40, 0x80);
        PadDecoder pad;
        std::vector<Bytes> got_spi, got_mot;
        pad.setAppDataGroupCallback(8, [&](const uint8_t* d, size_t n) { got_spi.emplace_back(d, d + n); });
        pad.setMotDataGroupCallback([&](const uint8_t* d, size_t n) { got_mot.emplace_back(d, d + n); });
        frame(pad, {{1, length_of(spi)}, {8, part(spi, 0, 24)}}, true);
        frame(pad, {{0, part(spi, 24, 55)}}, false);
        frame(pad, {{1, length_of(mot)}, {12, part(mot, 0, 16)}}, true);
        frame(pad, {{9, part(spi, 55, 60)}}, true);
        frame(pad, {{13, part(mot, 16, 40)}}, true);
        check(got_spi.size() == 1 && got_spi[0] == spi, "X-PAD data groups of a user application on types 8 and 9");
        check(got_mot.size() == 1 && got_mot[0] == mot,
              "and a slideshow data group that starts while one of them is open is whole as well");
        pad.setAppDataGroupCallback(8, nullptr);
        frame(pad, {{1, length_of(spi)}, {8, part(spi, 0, 24)}}, true);
        frame(pad, {{9, part(spi, 24, 48)}}, true);
        frame(pad, {{9, part(spi, 48, 60)}}, true);
        check(got_spi.size() == 1, "an application taken away gets nothing");
    }

    {
        // slides in the TS: pieces in the RDS stream of the service
        TsMuxer mux;
        std::vector<uint8_t> rds;
        mux.setOutput([&](const uint8_t* d, size_t n) {
            for (size_t i = 0; i + 188 <= n; i += 188) {
                const uint8_t* t = d + i;
                if ((((t[1] & 0x1F) << 8) | t[2]) != 0x1100) continue;
                size_t off = 4 + ((t[3] & 0x20) ? 1 + t[4] : 0);
                if ((t[1] & 0x40) && off + 9 <= 188) off += 9 + t[off + 8];
                if (off < 188) rds.insert(rds.end(), t + off, t + 188);
            }
        });
        TsService svc{};
        svc.sid = 0x1000;
        svc.pmt_pid = 0x100;
        svc.audio_pid = 0x1000;
        svc.rds_pid = 0x1100;
        mux.addService(svc);
        // what a receiver makes of the frames: per slide number the pieces, a slide when all are there
        struct Got { int id; Bytes image; };
        auto slides = [&]() {
            std::vector<Got> out;
            std::map<int, std::map<int, Bytes>> pieces;
            for (size_t i = 0; i < rds.size(); i++) {
                if (rds[i] != 0xFE) continue;
                size_t j = i + 1;
                Bytes u;
                for (; j < rds.size() && rds[j] != 0xFF; j++) {
                    if (rds[j] == 0xFD && j + 1 < rds.size()) u.push_back(static_cast<uint8_t>(0xFD + rds[++j]));
                    else u.push_back(rds[j]);
                }
                if (u.size() >= 16 && u[4] == 0x2D && u[6] == 'd' && u[7] == 'l' && u[8] == 0x02 &&
                    crc16_ccitt_xor(u.data(), u.size() - 2) == static_cast<uint16_t>(u[u.size() - 2] << 8 | u.back())) {
                    int id = u[9], piece = u[10] << 8 | u[11], count = u[12] << 8 | u[13];
                    auto& p = pieces[id];
                    p[piece] = Bytes(u.begin() + 14, u.end() - 2);
                    if (static_cast<int>(p.size()) == count) {
                        Bytes image;
                        for (auto& [k, b] : p) image.insert(image.end(), b.begin(), b.end());
                        out.push_back({id, image});
                        p.clear();
                    }
                }
                i = j;
            }
            return out;
        };
        Bytes one(3000), two(700);
        for (size_t i = 0; i < one.size(); i++) one[i] = static_cast<uint8_t>(i * 13 + (i % 3 ? 0 : 0xFD));
        for (size_t i = 0; i < two.size(); i++) two[i] = static_cast<uint8_t>(0xFF - i);
        int64_t t = 90000;
        auto run = [&](int seconds) {
            for (int i = 0; i < seconds * 1000 / 24; i++, t += 2160) mux.tick(t);
        };
        mux.setSlide(0x1000, one.data(), one.size());
        run(2);
        auto got = slides();
        check(got.size() == 1 && got[0].image == one, "a slide goes out in pieces and is whole again");
        mux.setSlide(0x1000, one.data(), one.size());
        run(10);
        check(slides().size() == 1, "the same slide again is not sent again at once");
        run(15);
        got = slides();
        check(got.size() == 2 && got[1].id == got[0].id && got[1].image == one, "but every 20 s, under its number");
        mux.setSlide(0x1000, two.data(), two.size());
        run(2);
        got = slides();
        check(got.size() == 3 && got[2].id != got[1].id && got[2].image == two, "another slide has another number");
        Bytes big(UECP_SLIDE_MAX + 1, 0x11);
        mux.setSlide(0x1000, big.data(), big.size());
        mux.setSlide(0x1000, big.data(), 0);
        run(25);
        got = slides();
        check(got.size() == 4 && got[3].image == two, "a slide that is too large or empty leaves the one that is on");
    }

    {
        // the label and its DL Plus tags as UECP has them for DAB (IEC 62106-10, G.6 and G.7)
        auto message = [](const Bytes& frame) {
            Bytes u;
            for (size_t i = 1; i + 1 < frame.size(); i++) {
                if (frame[i] == 0xFD) u.push_back(static_cast<uint8_t>(0xFD + frame[++i]));
                else u.push_back(frame[i]);
            }
            return u.size() > 6 ? Bytes(u.begin() + 4, u.end() - 2) : Bytes();
        };
        check(message(uecpDabLabelFrame("DAB Dynamic Label")) ==
                  Bytes{0xAA, 0x12, 0x00, 0x44, 0x41, 0x42, 0x20, 0x44, 0x79, 0x6E, 0x61, 0x6D,
                        0x69, 0x63, 0x20, 0x4C, 0x61, 0x62, 0x65, 0x6C},
              "DAB label: the example of the standard (MEC 0xAA)");
        check(message(uecpDlPlusFrame({{1, 22, 22}, {4, 50, 10}}, false, true)) ==
                  Bytes{0x48, 0x08, 0x02, 0x05, 0x01, 0x16, 0x16, 0x04, 0x32, 0x0A},
              "DL Plus: the example of the standard (MEC 0x48)");
        check(uecpDlPlusFrame({}, true, true).empty() && message(uecpDabLabelFrame("")) == Bytes{0x48, 0x01, 0x01},
              "no tags: no command; no label: the command that removes it");
        // what a receiver reads back
        auto back = [&](const std::string& text, int charset, size_t bytes) {
            Bytes m = message(uecpDabLabelFrame(text));
            std::string out;
            return m.size() == 3 + bytes && m[0] == 0xAA && m[1] == 1 + bytes && m[2] == charset << 4 &&
                   dabLabelToUtf8(m.data() + 3, m.size() - 3, static_cast<uint8_t>(charset), out) ? out : std::string("?");
        };
        std::string german;
        for (int i = 0; i < 64; i++) german += "\xC3\xA4" "b";   // 128 characters, 192 bytes of UTF-8
        check(back(german, DAB_CHARSET_EBU_LATIN, 128) == german,
              "DAB label: 128 characters of EBU Latin go whole, whatever they take in UTF-8");
        check(back("Fu\xC3\x9F" "ball \xE2\x82\xAC 5", DAB_CHARSET_EBU_LATIN, 11) == "Fu\xC3\x9F" "ball \xE2\x82\xAC 5",
              "DAB label: sharp s and the euro sign are in EBU Latin");
        std::string cjk20, cjk60, cjk100;
        for (int i = 0; i < 100; i++) {
            std::string c = {'\xE4', '\xB8', static_cast<char>(0x80 + i % 60)};
            if (i < 20) cjk20 += c;
            if (i < 60) cjk60 += c;
            cjk100 += c;
        }
        check(back(cjk20, DAB_CHARSET_UTF8, 60) == cjk20, "DAB label: other characters in UTF-8");
        check(back(cjk60, DAB_CHARSET_UCS2_BE, 120) == cjk60, "DAB label: in UCS-2 when UTF-8 takes more than 128 bytes");
        check(back(cjk100, DAB_CHARSET_UTF8, 126) == cjk100.substr(0, 126),
              "DAB label: one that fits in no character set is cut between two characters");
    }

    {
        // the RDS2 slideshow, message by message (IEC 62106-10, A.8)
        auto message = [](const Bytes& frame) {
            Bytes u;
            for (size_t i = 1; i + 1 < frame.size(); i++) {
                if (frame[i] == 0xFD) u.push_back(static_cast<uint8_t>(0xFD + frame[++i]));
                else u.push_back(frame[i]);
            }
            bool ok = u.size() > 6 && u[3] == u.size() - 6 &&
                      crc16_ccitt_xor(u.data(), u.size() - 2) == static_cast<uint16_t>(u[u.size() - 2] << 8 | u.back());
            return ok ? Bytes(u.begin() + 4, u.end() - 2) : Bytes();
        };
        Bytes file(UECP_RFT_FRAME + 1);
        for (size_t i = 0; i < file.size(); i++) file[i] = static_cast<uint8_t>(i);
        auto frames = uecpRftFileFrames(RDS2_AID_SLIDESHOW, 8, 5, file.data(), file.size());
        Bytes m1 = frames.size() == 2 ? message(frames[0]) : Bytes(), m2 = frames.size() == 2 ? message(frames[1]) : Bytes();
        check(m1.size() == 2 + 7 + UECP_RFT_FRAME && m1[0] == 0x55 && m1[1] == 7 + UECP_RFT_FRAME && m1[2] == 0xFF &&
                  m1[3] == 0x80 && m1[4] == 8 && m1[5] == (5 << 2) && m1[6] == 2 && m1[7] == 0x80 && m1[8] == 1 &&
                  Bytes(m1.begin() + 9, m1.end()) == Bytes(file.begin(), file.begin() + UECP_RFT_FRAME),
              "RFT: the first message of a file (MEC 0x55): AID, file ID, version, 2 frames, CRC flag, frame 1");
        check(m2.size() == 2 + 7 + 1 && m2[1] == 8 && m2[8] == 2 && m2[9] == file.back(),
              "RFT: the second one with the last byte");
        check(uecpRftFileFrames(RDS2_AID_SLIDESHOW, 0, 0, file.data(), 0).empty() &&
                  uecpRftFileFrames(RDS2_AID_SLIDESHOW, 0, 0, Bytes(UECP_RFT_MAX + 1).data(), UECP_RFT_MAX + 1).empty(),
              "RFT: no frames for an empty file or one that is too large");
        Bytes big(UECP_RFT_MAX, 0x55);
        auto most = uecpRftFileFrames(RDS2_AID_SLIDESHOW, 63, 7, big.data(), big.size());
        Bytes last = most.empty() ? Bytes() : message(most.back());
        check(most.size() == 666 && last.size() > 8 && (last[5] & 3) == 2 && last[6] == 154 && (last[7] & 3) == 2 &&
                  last[8] == 154 && last[4] == 63 && (last[5] >> 2) == 7,
              "RFT: the largest file has 666 frames (10 bits)");
        check(message(uecpRftAssignFrame(RDS2_AID_SLIDESHOW, 0)) == Bytes{0x51, 0x05, 0x05, 0x70, 0x42, 0xFF, 0x80},
              "RFT: the assignment of pipe 0 to the slideshow (MEC 0x51)");
        check(message(uecpSlideshowDirectoryFrame(9, 3, true)) ==
                  Bytes{0x56, 0xFF, 0x80, 0x00, 0x4B, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00},
              "slideshow: the directory trigger group (MEC 0x56): T, an image of version 3, slide 9");
    }

    {
        // the RDS2 slideshow in the TS: what a receiver makes of it
        TsMuxer mux;
        std::vector<uint8_t> rds;
        mux.setOutput([&](const uint8_t* d, size_t n) {
            for (size_t i = 0; i + 188 <= n; i += 188) {
                const uint8_t* t = d + i;
                if ((((t[1] & 0x1F) << 8) | t[2]) != 0x1100) continue;
                size_t off = 4 + ((t[3] & 0x20) ? 1 + t[4] : 0);
                if ((t[1] & 0x40) && off + 9 <= 188) off += 9 + t[off + 8];
                if (off < 188) rds.insert(rds.end(), t + off, t + 188);
            }
        });
        TsService svc{};
        svc.sid = 0x1000;
        svc.pmt_pid = 0x100;
        svc.audio_pid = 0x1000;
        svc.rds_pid = 0x1100;
        mux.addService(svc);
        struct Seen {
            std::map<int, Bytes> files;       // file ID * 8 + version -> the file, once whole
            std::vector<std::array<int, 4>> directories;  // toggle, image, version, slide - in order
            std::vector<int> order;           // 1: a file was whole, 2: a directory came
        };
        auto receive = [&]() {
            Seen seen;
            std::map<int, std::map<int, Bytes>> parts;
            for (size_t i = 0; i < rds.size(); i++) {
                if (rds[i] != 0xFE) continue;
                size_t j = i + 1;
                Bytes u;
                for (; j < rds.size() && rds[j] != 0xFF; j++) {
                    if (rds[j] == 0xFD && j + 1 < rds.size()) u.push_back(static_cast<uint8_t>(0xFD + rds[++j]));
                    else u.push_back(rds[j]);
                }
                i = j;
                if (u.size() < 8 || crc16_ccitt_xor(u.data(), u.size() - 2) !=
                                        static_cast<uint16_t>(u[u.size() - 2] << 8 | u.back()))
                    continue;
                const uint8_t* m = u.data() + 4;
                if (m[0] == 0x55 && (m[2] << 8 | m[3]) == RDS2_AID_SLIDESHOW) {
                    int key = (m[4] & 0x3F) * 8 + (m[5] >> 2 & 7);
                    int total = (m[5] & 3) << 8 | m[6], number = (m[7] & 3) << 8 | m[8];
                    auto& p = parts[key];
                    p[number] = Bytes(m + 9, m + 2 + m[1]);
                    if (static_cast<int>(p.size()) == total) {
                        Bytes whole;
                        for (auto& [k, b] : p) whole.insert(whole.end(), b.begin(), b.end());
                        if (!seen.files.count(key)) seen.order.push_back(1);
                        seen.files[key] = whole;
                        p.clear();
                    }
                } else if (m[0] == 0x56 && (m[1] << 8 | m[2]) == RDS2_AID_SLIDESHOW) {
                    seen.directories.push_back({m[4] >> 6 & 1, m[4] >> 3 & 1, m[4] & 7, m[6] & 0x0F});
                    seen.order.push_back(2);
                }
            }
            return seen;
        };
        Bytes one(3000), two(700);
        for (size_t i = 0; i < one.size(); i++) one[i] = static_cast<uint8_t>(i * 7 + (i % 5 ? 0 : 0xFE));
        for (size_t i = 0; i < two.size(); i++) two[i] = static_cast<uint8_t>(i ^ 0xA5);
        int64_t t = 90000;
        auto run = [&](int seconds) {
            for (int i = 0; i < seconds * 1000 / 24; i++, t += 2160) mux.tick(t);
        };
        mux.setSlide(0x1000, one.data(), one.size());
        run(2);
        Seen s = receive();
        check(s.files.count(0 * 8 + 0) && s.files[0] == one, "slideshow: the image of slide 0, version 0, is whole");
        check(!s.directories.empty() && s.order.front() == 1 && s.directories[0][1] == 1 && s.directories[0][2] == 0 &&
                  s.directories[0][3] == 0,
              "slideshow: the directory says slide 0 is on - only after its file");
        int toggle = s.directories.empty() ? -1 : s.directories[0][0];
        size_t before = s.directories.size();
        run(10);
        s = receive();
        check(s.directories.size() >= before + 4 && s.directories.size() <= before + 6,
              "slideshow: the directory again every 2 s");
        mux.setSlide(0x1000, two.data(), two.size());
        run(2);
        s = receive();
        check(s.files.count(4 * 8 + 0) && s.files[32] == two && s.directories.back()[3] == 1 &&
                  s.directories.back()[0] != toggle,
              "slideshow: another image is slide 1 (file ID 4), the toggle changes");
        for (int k = 0; k < 15; k++) {
            Bytes other(100, static_cast<uint8_t>(k));
            mux.setSlide(0x1000, other.data(), other.size());
            run(1);
        }
        s = receive();
        check(s.files.count(0 * 8 + 1) && s.files[1] == Bytes(100, 14) && s.directories.back()[3] == 0 &&
                  s.directories.back()[2] == 1,
              "slideshow: after 16 slides slide 0 again, its image now version 1");
    }

    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
