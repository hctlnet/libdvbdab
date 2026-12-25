#include "dab_parser.h"
#include "logging.h"
#include "utils/crc_utils.hpp"
#include "utils/byte_utils.hpp"
#include "output/charsets.hpp"
#include <algorithm>
#include <sstream>
#include <iomanip>
#include <cstring>

namespace dvbdab {

// Short form of FIG 0/1 (UEP): size in capacity units, protection level and
// bitrate of each table index (ETSI EN 300 401, table 8)
static const int uep_sizes[64] = {
     16,  21,  24,  29,  35,  24,  29,  35,  42,  52,  29,  35,  42,  52,  32,  42,
     48,  58,  70,  40,  52,  58,  70,  84,  48,  58,  70,  84, 104,  58,  70,  84,
    104,  64,  84,  96, 116, 140,  80, 104, 116, 140, 168,  96, 116, 140, 168, 208,
    116, 140, 168, 208, 232, 128, 168, 192, 232, 280, 160, 208, 280, 192, 280, 416
};
static const int uep_levels[64] = {
    5, 4, 3, 2, 1, 5, 4, 3, 2, 1, 5, 4, 3, 2, 5, 4,
    3, 2, 1, 5, 4, 3, 2, 1, 5, 4, 3, 2, 1, 5, 4, 3,
    2, 5, 4, 3, 2, 1, 5, 4, 3, 2, 1, 5, 4, 3, 2, 1,
    5, 4, 3, 2, 1, 5, 4, 3, 2, 1, 5, 4, 2, 5, 3, 1
};
static const int uep_bitrates[64] = {
     32,  32,  32,  32,  32,  48,  48,  48,  48,  48,  56,  56,  56,  56,  64,  64,
     64,  64,  64,  80,  80,  80,  80,  80,  96,  96,  96,  96,  96, 112, 112, 112,
    112, 128, 128, 128, 128, 128, 160, 160, 160, 160, 160, 192, 192, 192, 192, 192,
    224, 224, 224, 224, 224, 256, 256, 256, 256, 256, 320, 320, 320, 384, 384, 384
};

// Long form (EEP): a subchannel of n times 8 kbit/s (set A) or 32 kbit/s (set B)
// has n times so many capacity units at its protection level
static int get_eep_bitrate(int subchsz, int protlvl) {
    int n = 0;
    switch (protlvl) {
        case 0: n = subchsz / 12; break;  // EEP-1A
        case 1: n = subchsz / 8; break;   // EEP-2A
        case 2: n = subchsz / 6; break;   // EEP-3A
        case 3: n = subchsz / 4; break;   // EEP-4A
        case 4: return subchsz / 27 * 32;  // EEP-1B
        case 5: return subchsz / 21 * 32;  // EEP-2B
        case 6: return subchsz / 18 * 32;  // EEP-3B
        case 7: return subchsz / 15 * 32;  // EEP-4B
        default: return 0;
    }
    return n * 8;
}

// A label of 16 bytes to UTF-8, by its character set (the same sets as
// dynamic labels: complete EBU Latin, UCS-2, UTF-8). A label in an unknown set,
// or with bytes that do not belong to its set, is read as EBU Latin: wrong
// letters are better than a service without a name.
static std::string dab_label_to_utf8(const uint8_t* data, int charset) {
    std::string out;
    if (!dabLabelToUtf8(data, 16, static_cast<uint8_t>(charset), out) ||
        out.find("\xEF\xBF\xBD") != std::string::npos) {   // U+FFFD
        dabLabelToUtf8(data, 16, DAB_CHARSET_EBU_LATIN, out);
    }
    // the blanks that fill it up to 16 bytes
    out.erase(out.find_last_not_of(' ') + 1);
    return out;
}

DABParser::DABParser() : ensemble_id_(0), labelled_(false), basic_ready_(false),
    last_basic_service_count_(0), basic_stable_frames_(0),
    last_service_count_(0), stable_frames_(0), last_label_count_(0), label_stable_frames_(0) {
    reset();
}

DABParser::~DABParser() = default;

void DABParser::reset() {
    subchannels_.clear();
    pending_ascty_.clear();
    service_map_.clear();
    service_labels_.clear();
    ensemble_label_.clear();
    ensemble_id_ = 0;
    labelled_ = false;
    basic_ready_ = false;
    ensemble_ = DABEnsemble{};
    last_basic_service_count_ = 0;
    basic_stable_frames_ = 0;
    last_service_count_ = 0;
    stable_frames_ = 0;
    last_label_count_ = 0;
    label_stable_frames_ = 0;
    start_time_ = std::chrono::steady_clock::now();
    label_first_seen_ms_.clear();
    ensemble_label_first_seen_ms_ = -1;
    fic_frame_ = 0;
    first_service_frame_ = -1;
    service_seen_.clear();
    subch_seen_.clear();
    subch_language_.clear();
    pty_static_.clear();
    pty_dynamic_.clear();
    announcement_support_.clear();
    if (!announcements_.empty()) announcement_revision_++;
    announcements_.clear();
    xpad_spi_.clear();
    has_country_ = false;
    ecc_ = 0;
    lto_half_hours_ = 0;
    international_table_ = 0;
    utc_ms_ = 0;
    utc_frame_ = -1;
    utc_long_ = false;
    utc_minute_ = 0;
    no_fic_.clear();
    no_fic_frame_ = 0;
}

bool DABParser::process_eti_frame(const uint8_t* frame, size_t len) {
    eti_call_count_++;

    // (The FIC is read as long as the stream runs: an ensemble changes -
    // services come and go, move to another subchannel, get another name.)
    if (len < 8) return labelled_;

    uint32_t sync = (frame[0] << 24) | (frame[1] << 16) | (frame[2] << 8) | frame[3];
    if (eti_call_count_ <= 5 || eti_call_count_ % 100 == 0) {
        LOG_DEBUG(FIC, "process_eti_frame #" << eti_call_count_ << " sync=0x" << std::hex << sync
                 << " expect 0x" << ETI_NI_FSYNC0 << " or 0x" << ETI_NI_FSYNC1 << std::dec);
    }
    if (sync != ETI_NI_FSYNC0 && sync != ETI_NI_FSYNC1) {
        LOG_DEBUG(FIC, "sync mismatch! first 8 bytes: 0x" << std::hex
                 << (int)frame[0] << " 0x" << (int)frame[1] << " 0x" << (int)frame[2]
                 << " 0x" << (int)frame[3] << " 0x" << (int)frame[4] << " 0x" << (int)frame[5]
                 << " 0x" << (int)frame[6] << " 0x" << (int)frame[7] << std::dec);
        return labelled_;
    }

    ETI_FC fc = parse_fc(frame + 4);

    if (fc.ficf == 0) {
        // an ensemble that never had a FIC is told by its streams
        if (fic_frame_ == 0) process_no_fic(frame, len, fc);
        return labelled_;
    }
    if (!no_fic_.empty()) {
        // it has one now: what the streams told goes
        no_fic_.clear();
        if (ensemble_.eid == EID_NO_FIC) {
            ensemble_ = DABEnsemble{};
            basic_ready_ = false;
            labelled_ = false;
            revision_++;
        }
    }

    int ficl = 24;
    if (fc.mid == 3) ficl = 32;

    int stc_end = 8 + (fc.nst * 4) + 4;
    const uint8_t* fic_data = frame + stc_end;
    int fic_len = ficl * 4;

    if ((size_t)(stc_end + fic_len) > len) {
        return labelled_;
    }

    fic_frame_++;
    process_fic(fic_data, fic_len, fc.mid);
    expire_announcements();

    if (!service_map_.empty()) {
        drop_stale();
        build_ensemble();
    }

    // Check for basic ready - requires ALL audio subchannels have FIG 0/1 AND FIG 0/2
    if (!basic_ready_ && !service_map_.empty()) {
        size_t valid_services = 0;
        bool all_ready = true;
        // ... or, after a while, the ones that have: a service whose
        // subchannel never comes must not keep all the others silent
        if (first_service_frame_ < 0) first_service_frame_ = fic_frame_;
        bool waited = fic_frame_ - first_service_frame_ >= READY_WAIT_FRAMES;

        for (const auto& [sid, info] : service_map_) {
            if (info.primary_subch >= 0) {
                auto it = subchannels_.find(info.primary_subch);
                if (it == subchannels_.end() || !it->second.codec_known) {
                    all_ready = false;  // Missing FIG 0/1 or FIG 0/2
                } else {
                    valid_services++;
                }
            }
        }

        if (valid_services > 0 && (all_ready || waited)) {
            if (valid_services != last_basic_service_count_) {
                last_basic_service_count_ = valid_services;
                basic_stable_frames_ = 0;
            } else {
                basic_stable_frames_++;
            }

            if (basic_stable_frames_ >= 3) {
                basic_ready_ = true;
                LOG_INFO(FIC, "DAB BASIC READY: " << valid_services << " services, can start audio");
            }
        }
    }

    // Check for completion
    if (!service_map_.empty()) {
        size_t labelled_count = 0;
        for (const auto& [sid, _] : service_map_) {
            if (service_labels_.count(sid) > 0) {
                labelled_count++;
            }
        }

        bool has_ensemble_label = !ensemble_label_.empty();

        if (service_map_.size() != last_service_count_) {
            last_service_count_ = service_map_.size();
            stable_frames_ = 0;
        } else {
            stable_frames_++;
        }

        bool all_labelled = (labelled_count == service_map_.size() && has_ensemble_label);
        bool stable = (stable_frames_ >= 10);
        // Labels that do not come (a service without FIG 1/1) must not keep
        // the ensemble from ever being complete: after a while it is, with
        // the names that are there (a late one is a change like any other)
        bool waited = basic_ready_ && stable_frames_ >= READY_WAIT_FRAMES;

        if (!labelled_ && stable && (all_labelled || waited)) {
            labelled_ = true;
            LOG_INFO(FIC, "DAB COMPLETE: " << service_map_.size() << " services, " << labelled_count
                     << " with labels, ensemble='" << ensemble_label_ << "'");
        }
    }

    return labelled_;
}

// Drops what the FIC no longer has. FIG 0/1 and 0/2 come ten times a second, and what is
// said about a service once a second: whatever has not come for STALE_FRAMES frames is
// gone. (By then a subchannel may belong to another service, and a sender that changes
// from a static to a dynamic programme type does not withdraw the static one.)
void DABParser::drop_stale() {
    const auto drop = [this](auto& told) {
        for (auto it = told.begin(); it != told.end();) {
            if (fic_frame_ - it->second.frame > STALE_FRAMES) it = told.erase(it);
            else ++it;
        }
    };
    drop(subch_language_);
    drop(pty_static_);
    drop(pty_dynamic_);
    drop(announcement_support_);
    drop(xpad_spi_);

    for (auto it = service_map_.begin(); it != service_map_.end();) {
        auto seen = service_seen_.find(it->first);
        if (seen != service_seen_.end() && fic_frame_ - seen->second > STALE_FRAMES) {
            LOG_DEBUG(FIC, "service 0x" << std::hex << it->first << std::dec << " is gone");
            service_labels_.erase(it->first);
            service_seen_.erase(seen);
            it = service_map_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = subchannels_.begin(); it != subchannels_.end();) {
        auto seen = subch_seen_.find(it->first);
        if (seen != subch_seen_.end() && fic_frame_ - seen->second > STALE_FRAMES) {
            subch_seen_.erase(seen);
            it = subchannels_.erase(it);
        } else {
            ++it;
        }
    }
}

void DABParser::process_fic(const uint8_t* fic_data, int fic_len, int /*mode_id*/) {
    int offset = 0;
    while (offset + 32 <= fic_len) {
        process_fib(fic_data + offset);
        offset += 32;
    }
}

static bool fib_crc_ok(const uint8_t* fib, bool debug = false) {
    uint16_t crc = 0xFFFF;
    for (int i = 0; i < 30; i++) {
        crc = (crc << 8) ^ crc16_ccitt_table[(crc >> 8) ^ fib[i]];
    }
    crc ^= 0xFFFF;
    uint16_t stored_crc = (fib[30] << 8) | fib[31];
    if (debug) {
        LOG_DEBUG(FIC, "FIB CRC: calc=0x" << std::hex << crc << " stored=0x" << stored_crc
                 << " ok=" << (crc == stored_crc) << std::dec);
    }
    return !CHECKSUMS_CHECKED || crc == stored_crc;
}

void DABParser::process_fib(const uint8_t* fib) {
    fib_count_++;

    bool debug = fib_count_ <= 10;
    if (!fib_crc_ok(fib, debug)) {
        if (debug) {
            LOG_WARN(FIC, "FIB CRC fail - first 8 bytes: 0x" << std::hex
                     << (int)fib[0] << " 0x" << (int)fib[1] << " 0x" << (int)fib[2]
                     << " 0x" << (int)fib[3] << " 0x" << (int)fib[4] << " 0x" << (int)fib[5]
                     << " 0x" << (int)fib[6] << " 0x" << (int)fib[7] << std::dec);
        }
        return;
    }
    if (debug) {
        LOG_DEBUG(FIC, "FIB OK! Processing FIGs...");
    }

    int pos = 0;
    while (pos < 30) {
        uint8_t hdr = fib[pos];
        if (hdr == 0xFF) break;

        int fig_len = hdr & 0x1F;

        if (pos + 1 + fig_len > 30) break;

        process_fig(fib + pos + 1, fig_len);

        pos += 1 + fig_len;
    }
}

// The FIGs of the multiplex configuration in which the C/N flag tells the current
// configuration from the next one (EN 300 401, clause 6.1)
static bool has_next_configuration(int ext) {
    return (ext >= 1 && ext <= 4) || ext == 7 || ext == 8 || ext == 13 || ext == 14;
}

void DABParser::process_fig(const uint8_t* fig, int fig_len) {
    if (fig_len < 1) return;

    int fig_type = (fig[-1] >> 5) & 0x07;

    // FIG type 0 and 1 have different first data byte structures
    int ext, pd, charset, oe = 0;
    if (fig_type == 0) {
        // FIG 0: ext in bits 0-4, pd in bit 5, OE in bit 6, C/N in bit 7
        ext = fig[0] & 0x1F;
        pd = (fig[0] >> 5) & 0x01;
        oe = (fig[0] >> 6) & 0x01;
        charset = 0;
        // The next configuration is sent for six seconds before a
        // reconfiguration. It becomes the current one (C/N = 0) at the change;
        // until then it must not be mixed into what is on air.
        if ((fig[0] & 0x80) && has_next_configuration(ext)) return;
    } else if (fig_type == 1) {
        // FIG 1: ext in bits 0-2, OE in bit 3, charset in bits 4-7
        ext = fig[0] & 0x07;
        pd = 0;
        charset = (fig[0] >> 4) & 0x0F;
        // Up to V1.4.1 of the standard OE = 1 marks a label of another
        // ensemble, or of an FM or AM service
        if (fig[0] & 0x08) return;
    } else {
        ext = 0;
        pd = 0;
        charset = 0;
    }

    LOG_DEBUG(FIC, "FIG: type=" << fig_type << " ext=" << ext << " pd=" << pd
             << " charset=" << charset
             << " len=" << fig_len << " hdr=0x" << std::hex << (int)fig[-1]
             << " first=0x" << (int)fig[0] << std::dec);

    switch (fig_type) {
        case 0:
            process_fig_0(fig + 1, fig_len - 1, ext, pd, oe);
            break;
        case 1:
            process_fig_1(fig + 1, fig_len - 1, ext, charset);
            break;
    }
}

void DABParser::process_fig_0(const uint8_t* data, int len, int ext, int pd, int oe) {
    switch (ext) {
        case 5: {
            // FIG 0/5 - Service component language
            int pos = 0;
            while (pos < len) {
                if (data[pos] & 0x80) {
                    // long form (a component by its SCId): not what a
                    // programme service has its audio in
                    pos += 3;
                } else {
                    if (pos + 2 > len) break;
                    if (!(data[pos] & 0x40)) {   // in the MSC, in stream mode
                        subch_language_[data[pos] & 0x3F] = {data[pos + 1], fic_frame_};
                    }
                    pos += 2;
                }
            }
            break;
        }

        case 9: {
            // FIG 0/9 - Country, LTO and International table
            if (len < 3) return;
            has_country_ = true;
            lto_half_hours_ = static_cast<int8_t>((data[0] & 0x20 ? -1 : 1) * (data[0] & 0x1F));
            ecc_ = data[1];
            international_table_ = data[2];
            break;
        }

        case 10: {
            // FIG 0/10 - Date and time: MJD (17 bits), LSI, UTC flag, then
            // hours and minutes (short form), or with seconds and
            // milliseconds (long form)
            if (len < 4) return;
            bool long_form = data[2] & 0x08;
            if (long_form && len < 6) return;
            int64_t mjd = (data[0] & 0x7F) << 10 | data[1] << 2 | data[2] >> 6;
            int hours = (data[2] & 0x07) << 2 | data[3] >> 6;
            int minutes = data[3] & 0x3F;
            int seconds = long_form ? data[4] >> 2 : 0;
            int ms = long_form ? (data[4] & 0x03) << 8 | data[5] : 0;
            // 51544 is 2000-01-01; a seconds field of 60 is a leap second
            if (mjd < 51544 || hours > 23 || minutes > 59 || seconds > 60 || ms > 999) return;
            const int64_t minute = (mjd - 40587) * 1440 + hours * 60 + minutes;
            if (!long_form) {
                // The short form, which older senders use, comes once a second
                // as well, but the second is only known at the moment the minute
                // changes
                const bool next_minute = minute == utc_minute_ + 1;
                utc_minute_ = minute;
                if (!next_minute || utc_long_) return;   // the long form is the better one
            }
            utc_ms_ = (minute * 60 + seconds) * 1000 + ms;
            utc_frame_ = fic_frame_;
            utc_long_ = long_form;
            break;
        }

        case 17: {
            // FIG 0/17 - Programme Type (of the services of this ensemble)
            if (pd || oe) return;
            int pos = 0;
            while (pos + 4 <= len) {
                uint32_t sid = (data[pos] << 8) | data[pos + 1];
                bool dynamic = data[pos + 2] & 0x80;
                bool with_language = data[pos + 2] & 0x20;
                bool with_coarse_code = data[pos + 2] & 0x10;
                pos += 3;
                if (with_language) pos++;
                if (pos >= len) break;
                uint8_t pty = data[pos] & 0x1F;
                pos++;
                if (with_coarse_code) pos++;
                (dynamic ? pty_dynamic_ : pty_static_)[sid] = {pty, fic_frame_};
            }
            break;
        }

        case 0: {
            // FIG 0/0 - Ensemble Information
            if (len < 4) return;
            uint16_t eid = (data[0] << 8) | data[1];
            if (ensemble_id_ == 0 || ensemble_id_ != eid) {
                ensemble_id_ = eid;
                LOG_DEBUG(FIC, "FIG 0/0: Ensemble EID=0x" << std::hex << eid << std::dec);
            }
            break;
        }

        case 1: {
            // FIG 0/1 - Sub-channel organization
            int pos = 0;
            while (pos + 3 <= len) {
                int subchid = (data[pos] >> 2) & 0x3F;
                int startaddr = ((data[pos] & 0x03) << 8) | data[pos + 1];
                int form = (data[pos + 2] >> 7) & 0x01;

                SubChannel sc{};
                sc.subchid = subchid;
                sc.startaddr = startaddr;
                if (subchannels_.count(subchid)) {
                    sc.dabplus = subchannels_[subchid].dabplus;
                    sc.codec_known = subchannels_[subchid].codec_known;
                } else if (pending_ascty_.count(subchid)) {
                    // FIG 0/2 arrived first - apply stored ASCTy
                    sc.dabplus = (pending_ascty_[subchid] == 63) ? 1 : 0;
                    sc.codec_known = true;
                    pending_ascty_.erase(subchid);
                } else {
                    sc.dabplus = 0;
                    sc.codec_known = false;
                }

                if (form == 0) {
                    int table_index = data[pos + 2] & 0x3F;
                    sc.eepprot = 0;
                    sc.uep_indx = table_index;
                    sc.bitrate = uep_bitrates[table_index];
                    sc.subchsz = uep_sizes[table_index];
                    sc.protlvl = uep_levels[table_index];
                    pos += 3;
                } else {
                    if (pos + 4 > len) break;
                    int subchsz = ((data[pos + 2] & 0x03) << 8) | data[pos + 3];
                    int protlvl = (data[pos + 2] >> 2) & 0x03;
                    int option = (data[pos + 2] >> 4) & 0x07;

                    sc.subchsz = subchsz;
                    sc.eepprot = 1;
                    sc.protlvl = protlvl + (option ? 4 : 0);
                    sc.bitrate = get_eep_bitrate(subchsz, sc.protlvl);
                    pos += 4;
                }

                subchannels_[subchid] = sc;
                subch_seen_[subchid] = fic_frame_;
            }
            break;
        }

        case 2: {
            // FIG 0/2 - Basic service and component definition
            int pos = 0;
            int min_service_size = pd ? 5 : 3;
            while (pos + min_service_size <= len) {
                uint32_t sid;
                if (pd) {
                    sid = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos + 1] << 16) |
                          ((uint32_t)data[pos + 2] << 8) | data[pos + 3];
                    pos += 4;
                } else {
                    sid = (data[pos] << 8) | data[pos + 1];
                    pos += 2;
                }

                int num_components = data[pos] & 0x0F;
                pos++;

                ServiceInfo info;
                info.sid = sid;
                info.primary_subch = -1;
                info.secondary_subch = -1;

                for (int i = 0; i < num_components && pos + 2 <= len; i++) {
                    int tmid = (data[pos] >> 6) & 0x03;
                    // The CA flag: access control applies to the whole of the
                    // component. "Every DAB receiver shall check" it, and one
                    // without access control does not try to decode the
                    // component (clause 6.3.1). A service with such audio is of
                    // no use here.
                    const bool scrambled = data[pos + 1] & 0x01;
                    if (tmid == 0 && scrambled) {
                        LOG_DEBUG(FIC, "FIG 0/2: SID=0x" << std::hex << sid << std::dec
                                 << " has audio under access control");
                    } else if (tmid == 0) {
                        int ascty = data[pos] & 0x3F;
                        int subchid = (data[pos + 1] >> 2) & 0x3F;
                        int primary = (data[pos + 1] >> 1) & 0x01;

                        if (subchannels_.count(subchid)) {
                            subchannels_[subchid].dabplus = (ascty == 63) ? 1 : 0;
                            subchannels_[subchid].codec_known = true;
                            LOG_DEBUG(FIC, "FIG 0/2: SID=0x" << std::hex << sid
                                     << " subch=" << std::dec << subchid
                                     << " ASCTy=" << ascty
                                     << " -> " << ((ascty == 63) ? "DAB+" : "DAB"));
                        } else {
                            // Subchannel not yet created by FIG 0/1 - store for later
                            pending_ascty_[subchid] = ascty;
                            LOG_DEBUG(FIC, "FIG 0/2: SID=0x" << std::hex << sid
                                     << " subch=" << std::dec << subchid
                                     << " ASCTy=" << ascty << " (pending)");
                        }

                        if (primary && info.primary_subch < 0) {
                            info.primary_subch = subchid;
                        } else if (info.secondary_subch < 0) {
                            info.secondary_subch = subchid;
                        }
                    } else if (tmid == 1) {
                        int dscty = data[pos] & 0x3F;
                        int subchid = (data[pos + 1] >> 2) & 0x3F;
                        int primary = (data[pos + 1] >> 1) & 0x01;

                        LOG_DEBUG(FIC, "FIG 0/2: DATA SID=0x" << std::hex << sid << std::dec
                                 << " subch=" << subchid
                                 << " DSCTy=" << dscty
                                 << " primary=" << primary
                                 << " (packet mode)");

                        // (not taken as the subchannel of the service: a
                        // data service is no radio programme, and waiting
                        // for its audio codec kept the whole ensemble silent)
                        (void)primary;
                    }
                    pos += 2;
                }

                if (info.primary_subch >= 0 && (service_map_.size() < MAX_SERVICES || service_map_.count(sid))) {
                    service_map_[sid] = info;
                    service_seen_[sid] = fic_frame_;
                    LOG_DEBUG(FIC, "FIG 0/2: Found service SID=0x" << std::hex << sid
                             << " subch=" << std::dec << info.primary_subch
                             << " total=" << service_map_.size());
                }
            }
            break;
        }

        case 3: {
            // FIG 0/3 - Service Component in Packet Mode
            int pos = 0;
            while (pos + 5 <= len) {
                int scid = ((data[pos] & 0x0F) << 8) | data[pos + 1];
                pos += 2;

                int scca_flag = (data[pos] >> 4) & 0x01;
                int dg_flag = (data[pos] >> 3) & 0x01;
                pos++;

                int dscty = data[pos] & 0x3F;
                pos++;

                int subchid = data[pos] & 0x3F;
                pos++;

                if (scca_flag && pos + 2 <= len) {
                    pos += 2;
                }

                LOG_DEBUG(FIC, "FIG 0/3: SCId=" << scid
                         << " -> SubChId=" << subchid
                         << " DSCTy=" << dscty
                         << " DG=" << dg_flag
                         << " (packet mode data)");

                packet_mode_map_[scid] = {subchid, 0, dscty, dg_flag != 0};
            }
            break;
        }

        case 13: {
            // FIG 0/13 - User Application Information. (Up to V1.4.1 of the
            // standard OE = 1 marks the services of another ensemble.)
            if (oe) return;
            int pos = 0;
            while (pos < len) {
                uint32_t sid;
                if (pd) {
                    if (pos + 4 > len) break;
                    sid = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos + 1] << 16) |
                          ((uint32_t)data[pos + 2] << 8) | data[pos + 3];
                    pos += 4;
                } else {
                    if (pos + 2 > len) break;
                    sid = (data[pos] << 8) | data[pos + 1];
                    pos += 2;
                }

                if (pos >= len) break;
                int scids = (data[pos] >> 4) & 0x0F;
                int num_apps = data[pos] & 0x0F;
                pos++;
                uint8_t spi_type = 0;

                for (int i = 0; i < num_apps && pos + 2 <= len; i++) {
                    uint16_t ua_word = (data[pos] << 8) | data[pos + 1];
                    int ua_type = (ua_word >> 5) & 0x7FF;
                    int ua_len = ua_word & 0x1F;
                    pos += 2;

                    const uint8_t* ua_data = (pos + ua_len <= len) ? &data[pos] : nullptr;

                    const char* ua_name = "unknown";
                    switch (ua_type) {
                        case 0x002: ua_name = "SlideShow"; break;
                        case 0x003: ua_name = "BWS"; break;
                        case 0x004: ua_name = "TPEG"; break;
                        case 0x005: ua_name = "DGPS"; break;
                        case 0x006: ua_name = "TMC"; break;
                        case 0x007: ua_name = "EPG"; break;
                        case 0x008: ua_name = "DABJava"; break;
                        case 0x009: ua_name = "DMB"; break;
                        case 0x00a: ua_name = "IPDC"; break;
                        case 0x00b: ua_name = "Voice"; break;
                        case 0x00c: ua_name = "Middleware"; break;
                        case 0x00d: ua_name = "Filecasting"; break;
                        case 0x44a: ua_name = "Journaline"; break;
                    }

                    LOG_DEBUG(FIC, "FIG 0/13: SID=0x" << std::hex << sid << std::dec
                             << " SCIdS=" << scids
                             << " UAType=0x" << std::hex << ua_type << std::dec
                             << " (" << ua_name << ")"
                             << " len=" << ua_len);

                    if (ua_type == 0x007 && ua_data && ua_len >= 2) {
                        LOG_INFO(FIC, "  -> EPG/SPI data service detected!");
                    }
                    // the programme guide (SPI, user application 7) in the
                    // X-PAD of the audio of a programme service (clause
                    // 6.3.6): CA flag, CAOrg flag, Rfu, X-PAD application
                    // type; DG flag (0: in MSC data groups), Rfu, DSCTy. Its
                    // data groups start with that type and go on with the
                    // next (clause 7.4.3). The user defined types are 4 to 11
                    // and 16 to 30, and 12 and 13 are for any MOT application.
                    if (!pd && scids == 0 && ua_type == 0x007 && ua_data && ua_len >= 2 &&
                        !(ua_data[0] & 0x80) && !(ua_data[1] & 0x80)) {
                        uint8_t appty = ua_data[0] & 0x1F;
                        if ((appty >= 4 && appty <= 10) || appty == 12 || (appty >= 16 && appty <= 29)) spi_type = appty;
                    }

                    pos += ua_len;
                }
                // (the FIG lists all the user applications of the component)
                if (!pd && scids == 0) {
                    if (spi_type) xpad_spi_[sid] = {spi_type, fic_frame_};
                    else xpad_spi_.erase(sid);
                }
            }
            break;
        }

        case 18: {
            // FIG 0/18 - Announcement support (clause 8.1.6.1): SId, ASu
            // flags, Rfa, number of clusters, the clusters. The number has 3 bits;
            // it had 5 up to V1.4.1 of the standard, and the two are zero now.
            int pos = 0;
            while (pos + 5 <= len) {
                uint32_t sid = (data[pos] << 8) | data[pos + 1];
                uint16_t asu = static_cast<uint16_t>((data[pos + 2] << 8) | data[pos + 3]);
                int n = data[pos + 4] & 0x1F;
                pos += 5;
                if (pos + n > len) break;
                announcement_support_[sid] = {{asu, {data + pos, data + pos + n}}, fic_frame_};
                pos += n;
            }
            break;
        }

        case 19: {
            // FIG 0/19 - Announcement switching (clause 8.1.6.2): cluster, ASw
            // flags, New flag, Rfa, SubChId; ASw all zero ends it. (Before
            // V2.1.1 the bit after the New flag was the Region flag: with it a
            // byte of the region follows.)
            int pos = 0;
            while (pos + 4 <= len) {
                uint8_t cluster = data[pos];
                uint16_t asw = static_cast<uint16_t>((data[pos + 1] << 8) | data[pos + 2]);
                bool region = data[pos + 3] & 0x40;
                uint8_t subch = data[pos + 3] & 0x3F;
                pos += 4 + (region ? 1 : 0);
                auto it = announcements_.find(cluster);
                if (!asw) {
                    if (it != announcements_.end()) {
                        announcements_.erase(it);
                        announcement_revision_++;
                    }
                    continue;
                }
                if (it == announcements_.end() || it->second.types != asw || it->second.subchannel_id != subch)
                    announcement_revision_++;
                announcements_[cluster] = {asw, subch, fic_frame_};
            }
            break;
        }

        case 8: {
            // FIG 0/8 - Service Component Global Definition
            int pos = 0;
            while (pos < len) {
                uint32_t sid;
                if (pd) {
                    if (pos + 4 > len) break;
                    sid = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos + 1] << 16) |
                          ((uint32_t)data[pos + 2] << 8) | data[pos + 3];
                    pos += 4;
                } else {
                    if (pos + 2 > len) break;
                    sid = (data[pos] << 8) | data[pos + 1];
                    pos += 2;
                }

                if (pos >= len) break;
                int ext_flag = (data[pos] >> 7) & 0x01;
                int scids = data[pos] & 0x0F;
                pos++;

                if (pos >= len) break;
                int ls_flag = (data[pos] >> 7) & 0x01;

                if (ls_flag == 0) {
                    int subchid = data[pos] & 0x3F;
                    LOG_DEBUG(FIC, "FIG 0/8: SID=0x" << std::hex << sid << std::dec
                             << " SCIdS=" << scids
                             << " -> SubChId=" << subchid << " (MSC)");
                    pos++;
                } else {
                    if (pos + 1 >= len) break;
                    int scid = ((data[pos] & 0x0F) << 8) | data[pos + 1];
                    LOG_DEBUG(FIC, "FIG 0/8: SID=0x" << std::hex << sid << std::dec
                             << " SCIdS=" << scids
                             << " -> SCId=" << scid << " (long form)");
                    pos += 2;
                }

                if (ext_flag && pos < len) {
                    pos++;
                }
            }
            break;
        }
    }
}

void DABParser::process_fig_1(const uint8_t* data, int len, int ext, int charset) {
    if (len < 2) return;

    switch (ext) {
        case 0: {
            // FIG 1/0 - Ensemble label
            if (len < 18) return;
            ensemble_id_ = (data[0] << 8) | data[1];
            ensemble_label_ = dab_label_to_utf8(data + 2, charset);

            auto now = std::chrono::steady_clock::now();
            int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_time_).count();
            if (ensemble_label_first_seen_ms_ < 0) {
                ensemble_label_first_seen_ms_ = now_ms;
                LOG_DEBUG(FIC, "FIG 1/0: Ensemble EID=0x" << std::hex << ensemble_id_
                         << std::dec << " label='" << ensemble_label_ << "' @" << now_ms << "ms (NEW)");
            }
            break;
        }

        case 1: {
            // FIG 1/1 - Programme service label
            if (len < 20) return;
            uint32_t sid = (data[0] << 8) | data[1];
            service_labels_[sid] = dab_label_to_utf8(data + 2, charset);

            auto now = std::chrono::steady_clock::now();
            int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_time_).count();
            if (label_first_seen_ms_.count(sid) == 0) {
                label_first_seen_ms_[sid] = now_ms;
                LOG_DEBUG(FIC, "FIG 1/1: SID=0x" << std::hex << sid << std::dec
                         << " '" << service_labels_[sid] << "' @" << now_ms << "ms (NEW, total=" << label_first_seen_ms_.size() << ")");
            }
            break;
        }
    }
}

// MPEG audio Layer II bitrates (kbit/s) by the index of the frame header:
// MPEG-1 (48 kHz in DAB) and MPEG-2 LSF (24 kHz)
static const int mp2_bitrates_48[16] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0};
static const int mp2_bitrates_24[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};

// The sampling rate (kHz) of the DAB audio frame that starts here: an MPEG
// Layer II header of 48 kHz (MPEG-1) or 24 kHz (MPEG-2 LSF) with the bitrate
// of the sub-channel; 0: none
static int mp2_frame_start(const uint8_t* d, int bitrate) {
    if (d[0] != 0xFF || (d[1] & 0xF0) != 0xF0) return 0;   // syncword
    if (((d[1] >> 1) & 3) != 2) return 0;                  // Layer II
    if (((d[2] >> 2) & 3) != 1) return 0;                  // 48 kHz, or 24 kHz in LSF
    int index = d[2] >> 4;
    if (d[1] & 0x08) return mp2_bitrates_48[index] == bitrate ? 48 : 0;
    return mp2_bitrates_24[index] == bitrate ? 24 : 0;
}

// The capacity units of a sub-channel by its bitrate and the TPL of its
// stream characterization (EN 300 799: 0x10 + level - 1 for UEP, 0x20 +
// set B * 4 + level - 1 for EEP); 0 when the two do not go together
static int tpl_capacity_units(int tpl, int bitrate) {
    if ((tpl & 0x38) == 0x10) {
        for (int i = 0; i < 64; i++) {
            if (uep_bitrates[i] == bitrate && uep_levels[i] == (tpl & 7) + 1) return uep_sizes[i];
        }
        return 0;
    }
    if ((tpl & 0x38) != 0x20) return 0;
    static const int cu_a[4] = {12, 8, 6, 4};
    static const int cu_b[4] = {27, 21, 18, 15};
    if (tpl & 4) return bitrate % 32 ? 0 : bitrate / 32 * cu_b[tpl & 3];
    return bitrate % 8 ? 0 : bitrate / 8 * cu_a[tpl & 3];
}

// What a window of frames says a stream carries: DAB audio when most frames
// (every one at 48 kHz, every second one at 24 kHz) start with the header of
// a Layer II frame of the stream's bitrate, DAB+ audio when most fifth frames
// start a superframe (its Fire code), else no audio. "Most": frames that got
// lost on the way must not turn an audio stream into none.
int DABParser::no_fic_kind(const NoFicStream& s) {
    if (s.frames < NO_FIC_WINDOW / 2) return NO_FIC_NONE;
    if (s.mp2_48 * 5 >= s.frames * 3) return NO_FIC_DAB;
    if (std::max(s.mp2_24[0], s.mp2_24[1]) * 10 >= s.frames * 3) return NO_FIC_DAB;
    int fire = 0;
    for (int n : s.fire) fire = std::max(fire, n);
    if (fire * 25 >= s.frames * 3) return NO_FIC_DABPLUS;
    return NO_FIC_NONE;
}

// An ensemble without FIC (FICF 0 in every frame: a feed to transmitters or
// multiplexers that make the FIC themselves - 36E 12734H, EDI with eight
// Layer II programmes and data streams). Nothing says what its streams are:
// no ensemble, no services, no labels, and the start addresses of the stream
// characterization need not be those of an ensemble. The streams themselves
// tell the audio ones: a DAB audio frame starts every stream frame (48 kHz;
// every second one at 24 kHz) with its MPEG header, a DAB+ superframe every
// fifth with its Fire code. Each audio stream is a service, "Service
// <SubChId>" with the id SID_NO_FIC_BASE + SubChId, of an ensemble with the
// id EID_NO_FIC and no label; the other streams (data) are none. The streams
// are read as long as the frames come: one that comes, goes, or carries
// something else for two windows changes the ensemble.
void DABParser::process_no_fic(const uint8_t* frame, size_t len, const ETI_FC& fc) {
    size_t pos = 8 + size_t(fc.nst) * 4 + 4;   // the streams follow the header
    if (pos > len) return;
    no_fic_frame_++;

    bool changed = false;
    for (unsigned i = 0; i < fc.nst; i++) {
        const uint8_t* stc = frame + 8 + i * 4;
        int scid = stc[0] >> 2;
        int stl = ((stc[2] & 0x03) << 8) | stc[3];
        size_t size = size_t(stl) * 8;
        if (pos + size > len) break;
        const uint8_t* data = frame + pos;
        pos += size;

        NoFicStream& s = no_fic_[scid];
        if (s.stl != stl) {
            // new, or of another size: what it is must be told anew
            changed = changed || s.kind > NO_FIC_NONE;
            s = NoFicStream{};
            s.stl = stl;
        }
        s.sad = ((stc[0] & 0x03) << 8) | stc[1];
        s.tpl = stc[2] >> 2;
        s.seen = no_fic_frame_;

        // a stream of n times 8 kbit/s has 3 n words in a frame
        int bitrate = stl % 3 ? 0 : stl * 8 / 3;
        s.frames++;
        if (bitrate && size >= 11) {
            int rate = mp2_frame_start(data, bitrate);
            if (rate == 48) s.mp2_48++;
            if (rate == 24) s.mp2_24[fc.fct % 2]++;
            if (firecode_check(data)) s.fire[fc.fct % 5]++;
        }
        if (s.frames < NO_FIC_WINDOW) continue;

        int kind = no_fic_kind(s);
        if (s.kind < 0 || kind == s.kind) {
            changed = changed || s.kind < 0;
            s.kind = kind;
            s.other = -1;
        } else if (kind == s.other) {
            s.kind = kind;   // the second window that says so
            s.other = -1;
            changed = true;
        } else {
            s.other = kind;
        }
        s.frames = s.mp2_48 = s.mp2_24[0] = s.mp2_24[1] = 0;
        std::fill(std::begin(s.fire), std::end(s.fire), 0);
    }

    // streams the frames no longer have
    for (auto it = no_fic_.begin(); it != no_fic_.end();) {
        if (no_fic_frame_ - it->second.seen > STALE_FRAMES) {
            changed = changed || it->second.kind > NO_FIC_NONE;
            it = no_fic_.erase(it);
        } else {
            ++it;
        }
    }

    if (changed) build_no_fic_ensemble();
}

void DABParser::build_no_fic_ensemble() {
    DABEnsemble e;
    e.eid = EID_NO_FIC;
    e.source_ip = ensemble_.source_ip;
    e.source_port = ensemble_.source_port;

    bool all_known = true;
    for (const auto& [scid, s] : no_fic_) {
        if (s.kind < 0) all_known = false;
        if (s.kind <= NO_FIC_NONE) continue;
        DABService svc;
        svc.sid = SID_NO_FIC_BASE + static_cast<uint32_t>(scid);
        svc.label = "Service " + std::to_string(scid);
        svc.bitrate = s.stl * 8 / 3;
        svc.subchannel_id = scid;
        svc.start_addr = s.sad;
        svc.subchannel_size = tpl_capacity_units(s.tpl, svc.bitrate);
        svc.dabplus = s.kind == NO_FIC_DABPLUS;
        if ((s.tpl & 0x38) == 0x10) {
            svc.protection_level = (s.tpl & 7) + 1;
        } else if ((s.tpl & 0x38) == 0x20) {
            svc.protection_level = s.tpl & 7;
            svc.eep_protection = true;
        }
        e.services.push_back(svc);
    }
    // not before every stream is told: the first ones would be an ensemble
    // of their own for a moment
    if (!all_known && ensemble_.eid != EID_NO_FIC) return;

    if (e.services.empty()) {
        // no audio in it (any more): no ensemble
        if (ensemble_.eid == EID_NO_FIC) {
            ensemble_ = DABEnsemble{};
            ensemble_.source_ip = e.source_ip;
            ensemble_.source_port = e.source_port;
            basic_ready_ = false;
            labelled_ = false;
            revision_++;
        }
        return;
    }
    ensemble_ = std::move(e);
    revision_++;
    if (!basic_ready_) {
        LOG_INFO(FIC, "DAB without FIC: " << ensemble_.services.size()
                 << " audio streams of " << no_fic_.size() << " are its services");
    }
    // there is nothing more to wait for: no labels come
    basic_ready_ = true;
    labelled_ = true;
}

void DABParser::expire_announcements() {
    for (auto it = announcements_.begin(); it != announcements_.end();) {
        if (fic_frame_ - it->second.frame > ANNOUNCEMENT_TIMEOUT_FRAMES) {
            it = announcements_.erase(it);
            announcement_revision_++;
        } else {
            ++it;
        }
    }
}

std::vector<DABAnnouncement> DABParser::announcements() const {
    std::vector<DABAnnouncement> v;
    for (const auto& [cluster, a] : announcements_) v.push_back({cluster, a.types, a.subchannel_id});
    return v;
}

void DABParser::build_ensemble() {
    DABEnsemble e;
    e.eid = ensemble_id_;
    e.label = ensemble_label_;
    e.source_ip = ensemble_.source_ip;
    e.source_port = ensemble_.source_port;
    e.has_country = has_country_;
    e.ecc = ecc_;
    e.lto_half_hours = lto_half_hours_;
    e.international_table = international_table_;

    for (const auto& [sid, info] : service_map_) {
        if (info.primary_subch < 0) continue;

        // only with its subchannel and codec known (FIG 0/1 and 0/2)
        auto it = subchannels_.find(info.primary_subch);
        if (it == subchannels_.end() || !it->second.codec_known) continue;

        DABService svc;
        svc.sid = sid;
        svc.label = service_labels_.count(sid) ? service_labels_[sid] : "";

        const SubChannel& sc = it->second;
        svc.subchannel_id = sc.subchid;
        svc.start_addr = sc.startaddr;
        svc.subchannel_size = sc.subchsz;
        svc.bitrate = sc.bitrate;
        svc.dabplus = (sc.dabplus == 1);
        svc.protection_level = sc.protlvl;
        svc.eep_protection = (sc.eepprot == 1);
        auto lang = subch_language_.find(sc.subchid);
        if (lang != subch_language_.end()) svc.language = lang->second.value;
        // what the service is (static) before what is on right now (dynamic)
        if (auto st = pty_static_.find(sid); st != pty_static_.end()) svc.pty = st->second.value;
        if (svc.pty == 0) {
            if (auto dy = pty_dynamic_.find(sid); dy != pty_dynamic_.end()) svc.pty = dy->second.value;
        }
        if (auto as = announcement_support_.find(sid); as != announcement_support_.end()) {
            svc.announcement_support = as->second.value.types;
            svc.announcement_clusters = as->second.value.clusters;
        }
        if (auto x = xpad_spi_.find(sid); x != xpad_spi_.end()) svc.xpad_spi_type = x->second.value;

        e.services.push_back(svc);
    }

    std::sort(e.services.begin(), e.services.end(),
              [](const DABService& a, const DABService& b) { return a.sid < b.sid; });

    // A change of what a receiver must know (not of where in the frame a
    // subchannel lies): the revision goes up
    auto same = [](const DABService& a, const DABService& b) {
        return a.sid == b.sid && a.label == b.label && a.bitrate == b.bitrate &&
               a.subchannel_id == b.subchannel_id && a.dabplus == b.dabplus &&
               a.language == b.language && a.pty == b.pty &&
               a.announcement_support == b.announcement_support &&
               a.announcement_clusters == b.announcement_clusters && a.xpad_spi_type == b.xpad_spi_type;
    };
    bool changed = e.eid != ensemble_.eid || e.label != ensemble_.label ||
                   e.has_country != ensemble_.has_country || e.ecc != ensemble_.ecc ||
                   e.lto_half_hours != ensemble_.lto_half_hours ||
                   e.international_table != ensemble_.international_table ||
                   e.services.size() != ensemble_.services.size() ||
                   !std::equal(e.services.begin(), e.services.end(), ensemble_.services.begin(), same);
    ensemble_ = std::move(e);
    if (changed) revision_++;

    LOG_DEBUG(FIC, "Parsed ensemble '" << ensemble_.label << "' (0x"
             << std::hex << ensemble_.eid << std::dec << ") with "
             << ensemble_.services.size() << " services");
}

} // namespace dvbdab
