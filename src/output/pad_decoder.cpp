// PAD (Programme Associated Data) of DAB and DAB+ audio: dynamic labels and DL Plus
// References: ETSI EN 300 401 (clause 7.4), ETSI TS 102 980, ETSI TS 102 563

#include "pad_decoder.hpp"
#include "charsets.hpp"
#include "../logging.h"
#include "../utils/crc_utils.hpp"

#include <algorithm>

namespace dvbdab {

namespace {

// X-PAD data subfield lengths by the length indicator of a contents indicator (table 26)
constexpr size_t XPAD_SUBFIELD_LEN[8] = {4, 6, 8, 12, 16, 24, 32, 48};

// X-PAD application types (table 27)
constexpr uint8_t APP_DG_LENGTH = 1;   // data group length indicator
constexpr uint8_t APP_DL_START = 2;
constexpr uint8_t APP_DL_CONT = 3;
constexpr uint8_t APP_MOT_START = 12;
constexpr uint8_t APP_MOT_CONT = 13;
// (not in the table of the standard: the rest of a length indicator has no type of its own)
constexpr uint8_t APP_DG_LENGTH_CONT = 0x20 | APP_DG_LENGTH;

} // namespace

// the application type that continues one (start of a data group -> its
// continuation; a user application in data groups uses two consecutive
// types, clause 7.4.3)
uint8_t PadDecoder::continuation(uint8_t app_type) const {
    switch (app_type) {
    case APP_DG_LENGTH: return APP_DG_LENGTH_CONT;
    case 2: return 3;    // dynamic label
    case 12: return 13;  // MOT
    case 14: return 15;  // MOT, conditional access
    default:
        for (const auto& a : apps_) {
            if (a.type == app_type) return static_cast<uint8_t>(app_type + 1);
        }
        return app_type;
    }
}

void PadDecoder::setAppDataGroupCallback(uint8_t start_type, DataGroupCallback cb) {
    for (auto it = apps_.begin(); it != apps_.end(); ++it) {
        if (it->type == start_type) {
            if (cb) {
                it->callback = std::move(cb);
            } else {
                apps_.erase(it);
            }
            return;
        }
    }
    if (!cb) return;
    AppDataGroups a;
    a.type = start_type;
    a.callback = std::move(cb);
    apps_.push_back(std::move(a));
}

PadDecoder::PadDecoder() = default;
PadDecoder::~PadDecoder() = default;

void PadDecoder::reset() {
    discontinuity();
    seg_toggle_ = -1;
    for (auto& s : seg_) s.clear();
    seg_have_ = 0;
    seg_last_ = -1;
    label_toggle_ = -1;
    label_text_.clear();
    label_breaks_.clear();
    label_done_ = false;
    dropTags();
    pad_count_ = dls_count_ = dlplus_count_ = crc_errors_ = 0;
}

void PadDecoder::discontinuity() {
    // a data group and an X-PAD continuation do not go on over lost frames;
    // segments already checked stay (a label is sent again and again)
    dg_.clear();
    dg_need_ = 0;
    dg_active_ = false;
    last_type_ = 0;
    last_field_ = 0;
    dg_len_.clear();
    dg_len_next_ = 0;
    mot_dg_.clear();
    mot_len_ = 0;
    mot_active_ = false;
    for (auto& a : apps_) {
        a.dg.clear();
        a.len = 0;
        a.active = false;
    }
}

// the MOT data group has all the bytes its length indicator said
void PadDecoder::motComplete() {
    if (!mot_active_ || mot_dg_.size() < mot_len_) return;
    if (mot_callback_) mot_callback_(mot_dg_.data(), mot_len_);
    mot_dg_.clear();
    mot_len_ = 0;
    mot_active_ = false;
}

void PadDecoder::processAu(const uint8_t* au, size_t au_len) {
    // TS 102 563: the PAD is in a data stream element (ID_DSE = 4) at the start of the AU:
    // element_id (3 bits), element_instance_tag (4), data_byte_align_flag (1), count (8)
    // [esc_count (8) when count is 255], the data bytes
    if (au_len < 2 || (au[0] >> 5) != 4) return;
    size_t start = 2;
    size_t count = au[1];
    if (count == 255) {
        if (au_len < 3) return;
        count += au[2];
        start = 3;
    }
    if (count < 2 || start + count > au_len) return;
    process(au + start, count - 2, au + start + count - 2);
}

void PadDecoder::process(const uint8_t* xpad, size_t room, const uint8_t* fpad) {
    pad_count_++;
    // F-PAD type 00: byte L-1 has the X-PAD indicator; byte L the contents indicator flag
    if ((fpad[0] >> 6) != 0) return;
    uint8_t xpad_ind = (fpad[0] >> 4) & 0x03;
    bool ci_flag = (fpad[1] & 0x02) != 0;
    // byte k of the X-PAD (its bytes are in reverse order at the end of the room)
    auto xb = [&](size_t k) { return xpad[room - 1 - k]; };
    uint8_t buf[4 + 4 * 48];   // the longest field there is

    if (xpad_ind == 1) {
        // short X-PAD: 4 bytes, with a contents indicator the first of them
        if (room < 4) return;
        size_t at = 0;
        uint8_t app = continuation(last_type_);
        if (ci_flag) {
            app = xb(0) & 0x1F;
            at = 1;
        }
        size_t n = 4 - at;
        for (size_t k = 0; k < n; k++) buf[k] = xb(at + k);
        last_type_ = app;
        last_field_ = 4;
        if (app) subfield(app, buf, n);
        return;
    }
    if (xpad_ind != 2) return;  // none (0) or reserved (3)

    // variable size X-PAD: with a contents indicator list (up to 4, an end
    // marker of type 0 after fewer); without one the field is as long as the
    // last one, and all of it continues the last subfield
    struct Sub { uint8_t app; size_t len; };
    Sub subs[4];
    size_t nsubs = 0, at = 0, total = 0;
    if (ci_flag) {
        while (nsubs < 4 && at < room) {
            uint8_t ci = xb(at++);
            uint8_t app = ci & 0x1F;
            if (!app) break;
            subs[nsubs++] = {app, XPAD_SUBFIELD_LEN[ci >> 5]};
            total += XPAD_SUBFIELD_LEN[ci >> 5];
        }
    } else if (last_type_) {
        subs[nsubs++] = {continuation(last_type_), last_field_};
        total = last_field_;
    }
    if (!nsubs) {
        // Only an end marker: the field has no data (clause 7.4.3), and a data
        // group that goes on later comes with a contents indicator. (Or there is
        // no list, and the frame this one continues was lost.)
        last_type_ = 0;
        return;
    }
    if (at + total > room) {
        discontinuity();  // does not fit: the X-PAD of this frame is not what it says
        return;
    }
    last_field_ = at + total;
    for (size_t i = 0; i < nsubs; i++) {
        for (size_t k = 0; k < subs[i].len; k++) buf[k] = xb(at + k);
        subfield(subs[i].app, buf, subs[i].len);
        at += subs[i].len;
    }
    last_type_ = subs[nsubs - 1].app;
}

void PadDecoder::subfield(uint8_t app_type, const uint8_t* data, size_t len) {
    if (app_type == APP_DL_START) {
        dg_.assign(data, data + len);
        dg_need_ = 0;
        dg_active_ = true;
    } else if (app_type == APP_DL_CONT && dg_active_) {
        dg_.insert(dg_.end(), data, data + len);
    } else if (app_type == APP_DG_LENGTH || app_type == APP_DG_LENGTH_CONT) {
        // the length of the data group that begins next (EN 300 401, 7.4.5.1.1):
        // Rfa (2 bits), length (14 bits), CRC; in short X-PAD the last byte comes in
        // the next frame (7.4.5.1.3). (A data group of another application that is
        // not complete yet goes on.)
        if (app_type == APP_DG_LENGTH) {
            dg_len_.clear();
            dg_len_next_ = 0;
        } else if (dg_len_.empty()) {
            return;
        }
        dg_len_.insert(dg_len_.end(), data, data + len);
        if (dg_len_.size() < 4) return;
        if (!CHECKSUMS_CHECKED || crc16_ccitt_xor(dg_len_.data(), 2) == static_cast<uint16_t>(dg_len_[2] << 8 | dg_len_[3]))
            dg_len_next_ = static_cast<size_t>(dg_len_[0] & 0x3F) << 8 | dg_len_[1];
        dg_len_.clear();
        return;
    } else if (app_type == APP_MOT_START) {
        mot_dg_.assign(data, data + len);
        mot_len_ = mot_callback_ ? dg_len_next_ : 0;
        dg_len_next_ = 0;
        mot_active_ = mot_len_ > 0;
        motComplete();
        return;
    } else if (app_type == APP_MOT_CONT) {
        if (mot_active_) {
            mot_dg_.insert(mot_dg_.end(), data, data + len);
            motComplete();
        }
        return;
    } else {
        // a user application in data groups (setAppDataGroupCallback)
        for (auto& a : apps_) {
            if (app_type == a.type) {
                a.dg.assign(data, data + len);
                a.len = dg_len_next_;
                dg_len_next_ = 0;
                a.active = a.len > 0;
            } else if (app_type == a.type + 1 && a.active) {
                a.dg.insert(a.dg.end(), data, data + len);
            } else {
                continue;
            }
            if (a.active && a.dg.size() >= a.len) {
                a.active = false;
                a.callback(a.dg.data(), a.len);
                a.dg.clear();
            }
            break;
        }
        return;  // (others: not read here)
    }

    // the length of a dynamic label data group follows from its prefix (clause 7.4.5.2):
    // a segment or DL Plus command has a field of (low nibble + 1) bytes, "remove label" none;
    // 2 bytes prefix, the field, 2 bytes CRC
    if (!dg_need_ && dg_.size() >= 2) {
        uint8_t p0 = dg_[0];
        if (!(p0 & 0x10)) {
            dg_need_ = 2 + (p0 & 0x0F) + 1 + 2;
        } else if ((p0 & 0x0F) == 1) {
            dg_need_ = 4;
        } else if ((p0 & 0x0F) == 2) {
            dg_need_ = 2 + (dg_[1] & 0x0F) + 1 + 2;
        } else {
            dg_active_ = false;  // another command
            return;
        }
    }
    if (!dg_need_ || dg_.size() < dg_need_) return;
    dg_active_ = false;  // done; what follows in the subfield is padding
    uint16_t crc = static_cast<uint16_t>(dg_[dg_need_ - 2] << 8 | dg_[dg_need_ - 1]);
    if (CHECKSUMS_CHECKED && crc16_ccitt_xor(dg_.data(), dg_need_ - 2) != crc) {
        crc_errors_++;
        return;
    }
    dataGroup(dg_.data(), dg_need_);
}

void PadDecoder::dataGroup(const uint8_t* dg, size_t len) {
    uint8_t p0 = dg[0];
    if (!(p0 & 0x10)) {
        segment(dg, len - 4);
    } else if ((p0 & 0x0F) == 1) {
        // remove label
        seg_toggle_ = -1;
        seg_have_ = 0;
        seg_last_ = -1;
        label_done_ = false;
        label_toggle_ = -1;
        if (!label_text_.empty()) {
            label_text_.clear();
            label_breaks_.clear();
            label_tags_.clear();
            if (dls_callback_) dls_callback_(label_text_);
        }
    } else {
        dlPlus(dg, len - 4);
    }
}

void PadDecoder::segment(const uint8_t* dg, size_t field_len) {
    // prefix: toggle (b7), first (b6), last (b5), C = 0 (b4), field length - 1 (b3-0);
    // second byte: the character set (b7-4) of the first segment, else its number (b6-4)
    int toggle = dg[0] >> 7;
    bool first = (dg[0] & 0x40) != 0;
    bool last = (dg[0] & 0x20) != 0;
    int num = first ? 0 : (dg[1] >> 4) & 0x07;
    std::vector<uint8_t> sent(dg, dg + 2 + field_len);
    // Other content under the same toggle bit is a new label, too: the one in between was
    // lost, or the encoder does not change the bit. Nothing of the old label belongs to
    // it, and the tags were about the old one.
    const bool reused = toggle == seg_toggle_ && (seg_have_ & (1u << num)) && seg_[num] != sent;
    if (reused) dropTags();
    if (reused || toggle != seg_toggle_) {
        seg_toggle_ = toggle;
        seg_have_ = 0;
        seg_last_ = -1;
        label_done_ = false;
    }
    seg_[num] = std::move(sent);
    seg_have_ |= static_cast<uint8_t>(1u << num);
    if (last) seg_last_ = num;
    uint8_t all = static_cast<uint8_t>((1u << (seg_last_ + 1)) - 1);
    if (!label_done_ && seg_last_ >= 0 && (seg_have_ & all) == all) labelComplete();
}

void PadDecoder::labelComplete() {
    label_done_ = true;
    std::vector<uint8_t> raw;
    for (int i = 0; i <= seg_last_; i++) raw.insert(raw.end(), seg_[i].begin() + 2, seg_[i].end());
    const uint8_t charset = seg_[0][1] >> 4;
    std::string text;
    std::vector<size_t> breaks;
    if (!dabLabelToUtf8(raw.data(), raw.size(), charset, text, &breaks)) {
        if (!charset_warned_) {
            LOG_WARN(PAD, "dynamic label in character set " << static_cast<int>(charset) << ", not read");
            charset_warned_ = true;
        }
        return;
    }
    while (!text.empty() && text.back() == ' ') text.pop_back();
    dls_count_++;
    if (label_toggle_ != seg_toggle_ || text != label_text_) {
        label_toggle_ = seg_toggle_;
        label_text_ = text;
        label_breaks_ = std::move(breaks);
        label_tags_.clear();
        if (tags_link_ != label_toggle_) dropTags();
        tags_done_ = false;
        if (dls_callback_) dls_callback_(label_text_);
    }
    emitTags();
}

void PadDecoder::dropTags() {
    tags_.clear();
    tags_link_ = -1;
    tags_done_ = false;
    label_tags_.clear();
}

void PadDecoder::dlPlus(const uint8_t* dg, size_t field_len) {
    // TS 102 980: second prefix byte: link bit (b7) = the toggle of the label the
    // command is about; the field: CId (b7-4, 0 = DL Plus tags), CB = item toggle
    // (b3), item running (b2), number of tags - 1 (b1-0), then 3 bytes per tag:
    // content type, start marker, length marker (7 bits each)
    int link = dg[1] >> 7;
    const uint8_t* f = dg + 2;
    if (field_len < 1 || (f[0] >> 4) != 0) return;
    size_t nt = (f[0] & 0x03) + 1;
    if (field_len < 1 + 3 * nt) return;
    std::vector<DLPlusTag> tags;
    for (size_t i = 0; i < nt; i++) {
        DLPlusTag t;
        t.content_type = static_cast<DLPlusContentType>(f[1 + 3 * i] & 0x7F);
        t.start_marker = f[2 + 3 * i] & 0x7F;
        t.length_marker = f[3 + 3 * i] & 0x7F;
        t.item_toggle = (f[0] & 0x08) != 0;
        t.item_running = (f[0] & 0x04) != 0;
        if (t.content_type != DLPlusContentType::DUMMY) tags.push_back(t);
    }
    // no tag at all: the programme withdraws them while the label stays. An
    // empty tag says so, and carries the item bits
    if (tags.empty()) {
        DLPlusTag none{DLPlusContentType::DUMMY, 0, 0};
        none.item_toggle = (f[0] & 0x08) != 0;
        none.item_running = (f[0] & 0x04) != 0;
        tags.push_back(none);
    }
    bool same = link == tags_link_ && tags.size() == tags_.size() &&
                std::equal(tags.begin(), tags.end(), tags_.begin(), [](const DLPlusTag& a, const DLPlusTag& b) {
                    return a.content_type == b.content_type && a.start_marker == b.start_marker &&
                           a.length_marker == b.length_marker && a.item_toggle == b.item_toggle &&
                           a.item_running == b.item_running;
                });
    if (same) return;
    tags_ = std::move(tags);
    tags_link_ = link;
    tags_done_ = false;
    emitTags();
}

void PadDecoder::emitTags() {
    // the tags go with the label they are linked to, once it is complete
    if (tags_done_ || tags_link_ < 0 || tags_link_ != label_toggle_ || label_text_.empty()) return;
    tags_done_ = true;
    // The markers count the characters as they were sent. label_text_ lacks the word
    // breaks, so a tag moves back by those before it and shrinks by those within it.
    label_tags_.clear();
    for (DLPlusTag t : tags_) {
        size_t before = 0, within = 0;
        for (size_t at : label_breaks_) {
            if (at < t.start_marker) before++;
            else if (at <= static_cast<size_t>(t.start_marker) + t.length_marker) within++;
        }
        if (t.content_type == DLPlusContentType::DUMMY || within > t.length_marker) {
            // it marks nothing, or nothing but word breaks, and is only there for its item bits
            t.content_type = DLPlusContentType::DUMMY;
            t.start_marker = t.length_marker = 0;
        } else {
            t.start_marker = static_cast<uint8_t>(t.start_marker - before);
            t.length_marker = static_cast<uint8_t>(t.length_marker - within);
        }
        label_tags_.push_back(t);
    }
    dlplus_count_++;
    if (dlplus_callback_) dlplus_callback_(label_text_, label_tags_);
}

const char* dlPlusContentTypeToString(DLPlusContentType type) {
    switch (type) {
    case DLPlusContentType::DUMMY: return "DUMMY";
    case DLPlusContentType::ITEM_TITLE: return "TITLE";
    case DLPlusContentType::ITEM_ALBUM: return "ALBUM";
    case DLPlusContentType::ITEM_TRACKNUMBER: return "TRACK";
    case DLPlusContentType::ITEM_ARTIST: return "ARTIST";
    case DLPlusContentType::ITEM_COMPOSITION: return "COMPOSITION";
    case DLPlusContentType::ITEM_MOVEMENT: return "MOVEMENT";
    case DLPlusContentType::ITEM_CONDUCTOR: return "CONDUCTOR";
    case DLPlusContentType::ITEM_COMPOSER: return "COMPOSER";
    case DLPlusContentType::ITEM_BAND: return "BAND";
    case DLPlusContentType::ITEM_COMMENT: return "COMMENT";
    case DLPlusContentType::ITEM_GENRE: return "GENRE";
    case DLPlusContentType::INFO_NEWS: return "NEWS";
    case DLPlusContentType::INFO_NEWS_LOCAL: return "NEWS_LOCAL";
    case DLPlusContentType::INFO_STOCKMARKET: return "STOCK";
    case DLPlusContentType::INFO_SPORT: return "SPORT";
    case DLPlusContentType::INFO_LOTTERY: return "LOTTERY";
    case DLPlusContentType::INFO_HOROSCOPE: return "HOROSCOPE";
    case DLPlusContentType::INFO_DAILY_DIVERSION: return "DAILY_DIV";
    case DLPlusContentType::INFO_HEALTH: return "HEALTH";
    case DLPlusContentType::INFO_EVENT: return "EVENT";
    case DLPlusContentType::INFO_SCENE: return "SCENE";
    case DLPlusContentType::INFO_CINEMA: return "CINEMA";
    case DLPlusContentType::INFO_TV: return "TV";
    case DLPlusContentType::INFO_DATE_TIME: return "DATETIME";
    case DLPlusContentType::INFO_WEATHER: return "WEATHER";
    case DLPlusContentType::INFO_TRAFFIC: return "TRAFFIC";
    case DLPlusContentType::INFO_ALARM: return "ALARM";
    case DLPlusContentType::INFO_ADVERTISEMENT: return "AD";
    case DLPlusContentType::INFO_URL: return "URL";
    case DLPlusContentType::INFO_OTHER: return "INFO_OTHER";
    case DLPlusContentType::STATIONNAME_SHORT: return "STATION_SHORT";
    case DLPlusContentType::STATIONNAME_LONG: return "STATION_LONG";
    case DLPlusContentType::PROGRAMME_NOW: return "PROG_NOW";
    case DLPlusContentType::PROGRAMME_NEXT: return "PROG_NEXT";
    case DLPlusContentType::PROGRAMME_PART: return "PROG_PART";
    case DLPlusContentType::PROGRAMME_HOST: return "HOST";
    case DLPlusContentType::PROGRAMME_EDITORIAL_STAFF: return "STAFF";
    case DLPlusContentType::PROGRAMME_FREQUENCY: return "FREQ";
    case DLPlusContentType::PROGRAMME_HOMEPAGE: return "HOMEPAGE";
    case DLPlusContentType::PROGRAMME_SUBCHANNEL: return "SUBCHANNEL";
    case DLPlusContentType::PHONE_HOTLINE: return "PHONE_HOTLINE";
    case DLPlusContentType::PHONE_STUDIO: return "PHONE_STUDIO";
    case DLPlusContentType::PHONE_OTHER: return "PHONE_OTHER";
    case DLPlusContentType::SMS_STUDIO: return "SMS_STUDIO";
    case DLPlusContentType::SMS_OTHER: return "SMS_OTHER";
    case DLPlusContentType::EMAIL_HOTLINE: return "EMAIL_HOTLINE";
    case DLPlusContentType::EMAIL_STUDIO: return "EMAIL_STUDIO";
    case DLPlusContentType::EMAIL_OTHER: return "EMAIL_OTHER";
    case DLPlusContentType::MMS_OTHER: return "MMS_OTHER";
    case DLPlusContentType::CHAT: return "CHAT";
    case DLPlusContentType::CHAT_CENTER: return "CHAT_CENTER";
    case DLPlusContentType::VOTE_QUESTION: return "VOTE_Q";
    case DLPlusContentType::VOTE_CENTRE: return "VOTE_CENTER";
    case DLPlusContentType::PRIVATE_1: return "PRIVATE_1";
    case DLPlusContentType::PRIVATE_2: return "PRIVATE_2";
    case DLPlusContentType::PRIVATE_3: return "PRIVATE_3";
    default: return "UNKNOWN";
    }
}

} // namespace dvbdab
