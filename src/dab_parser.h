#pragma once
/**
 * @file dab_parser.h
 * @brief DAB FIC/FIG parser - extracts ensemble and service info from ETI frames
 *
 * Data flow: ETI-NI frames → FIC → FIB → FIG → Ensemble/Services
 *
 * Parses Fast Information Channel (FIC) data from ETI frames to extract:
 * - Ensemble information (EId, label)
 * - Service information (SId, labels, audio/data type)
 * - Subchannel configuration (bitrate, protection)
 * - Details of a service: language, programme type, announcements, a
 *   programme guide in its X-PAD
 *
 * FIG types parsed:
 * - FIG 0/0: Ensemble information
 * - FIG 0/1: Subchannel organization (basic)
 * - FIG 0/2: Service organization
 * - FIG 0/5: Service component language
 * - FIG 0/9: Country, LTO and international table
 * - FIG 0/10: Date and time
 * - FIG 0/17: Programme type
 * - FIG 0/8: Service component linkage
 * - FIG 0/13: User application information (EPG detection)
 * - FIG 1/0: Ensemble label
 * - FIG 1/1: Service label
 *
 * An ensemble whose frames have no FIC (FICF 0 - a feed to transmitters that
 * make the FIC themselves) is told by its streams: see process_no_fic().
 *
 * References:
 *   ETSI EN 300 401 - DAB system specification
 *   ETSI EN 300 799 - ETI (Ensemble Transport Interface)
 */

#include <dvbdab/dvbdab.hpp>
#include <map>
#include <chrono>

namespace dvbdab {

/// @name ETI Frame Constants (ETSI EN 300 799)
/// @{
constexpr uint32_t ETI_NI_FSYNC0 = 0xFFF8C549;  ///< Sync word for odd frames
constexpr uint32_t ETI_NI_FSYNC1 = 0xFF073AB6;  ///< Sync word for even frames
constexpr int ETI_NI_RAW_SIZE = 6144;           ///< ETI-NI frame size in bytes
/// @}

/// FC (Frame Characterization) word - see ETSI EN 300 799 Section 6.1
#pragma pack(push, 1)
struct ETI_FC {
    uint32_t fl  : 11;  // Frame length
    uint32_t mid : 2;   // DAB mode (1-4)
    uint32_t fp  : 3;   // Frame phase
    uint32_t nst : 7;   // Number of streams
    uint32_t ficf: 1;   // FIC flag
    uint32_t fct : 8;   // Frame count
};
#pragma pack(pop)

// Parse FC word from big-endian bytes
inline ETI_FC parse_fc(const uint8_t* p) {
    uint32_t val = (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
    ETI_FC fc;
    fc.fct  = (val >> 24) & 0xFF;
    fc.ficf = (val >> 23) & 0x01;
    fc.nst  = (val >> 16) & 0x7F;
    fc.fp   = (val >> 13) & 0x07;
    fc.mid  = (val >> 11) & 0x03;
    fc.fl   = val & 0x7FF;
    return fc;
}

/**
 * @brief DAB FIC/FIG Parser - extracts ensemble and service info from ETI frames
 *
 * Processes ETI-NI frames and extracts FIC data to build ensemble information.
 * The parser tracks readiness in two stages:
 * - Basic ready: subchannel and service structure known (can start audio)
 * - Complete: all service labels received (full EPG-ready info)
 *
 * Usage:
 * @code
 *   DABParser parser;
 *   while (!parser.is_complete()) {
 *       parser.process_eti_frame(eti_data, 6144);
 *   }
 *   auto ensemble = parser.get_ensemble();
 *   for (const auto& svc : ensemble.services) {
 *       std::cout << svc.label << " subch=" << svc.subchannel_id << "\n";
 *   }
 * @endcode
 */
class DABParser {
public:
    DABParser();
    ~DABParser();

    /// Reset parser state
    void reset();

    /**
     * @brief Process raw ETI-NI frame data
     * @param frame ETI-NI frame data (must be ETI_NI_RAW_SIZE bytes)
     * @param len   Length of frame data
     * @return true when service info is complete (all labels received)
     */
    bool process_eti_frame(const uint8_t* frame, size_t len);

    /// Get parsed ensemble info (valid after is_basic_ready())
    const DABEnsemble& get_ensemble() const { return ensemble_; }

    /// Check if service info is complete (all labels received)
    bool is_complete() const { return labelled_; }

    /// Check if basic service info is ready (FIG 0/1 + 0/2 parsed, can start audio)
    bool is_basic_ready() const { return basic_ready_; }

    /// Goes up with every change of the ensemble (a service added or gone,
    /// on another subchannel, with another codec, bitrate or label; the
    /// ensemble label): the FIC is read as long as the stream runs
    uint32_t revision() const { return revision_; }

    /// The date and time the ensemble sends (FIG 0/10): UTC in milliseconds
    /// since 1970 as of the FIC frame `frame` (frames() counts them, 24 ms
    /// apart). false when none came yet; from a sender that only gives hours and
    /// minutes, the time is known once the minute has changed.
    bool utc(int64_t& utc_ms, int64_t& frame) const {
        if (utc_frame_ < 0) return false;
        utc_ms = utc_ms_;
        frame = utc_frame_;
        return true;
    }
    int64_t frames() const { return fic_frame_; }

    /// The announcements on air (FIG 0/19), and a counter that goes up
    /// with every one that starts, changes or ends
    std::vector<DABAnnouncement> announcements() const;
    uint32_t announcement_revision() const { return announcement_revision_; }

    /// That time as of the last frame; false when the ensemble sent none
    bool utc_now(int64_t& utc_ms) const {
        if (utc_frame_ < 0) return false;
        utc_ms = utc_ms_ + (fic_frame_ - utc_frame_) * 24;
        return true;
    }

    /// Get EPG subchannel(s) detected from FIG 0/13 + FIG 0/8
    const std::vector<int>& get_epg_subchannels() const { return epg_subchannels_; }

private:
    void process_fic(const uint8_t* fic_data, int fic_len, int mode_id);
    void process_fib(const uint8_t* fib);
    void process_fig(const uint8_t* fig, int fig_len);
    void process_fig_0(const uint8_t* data, int len, int ext, int pd, int oe);
    void process_fig_1(const uint8_t* data, int len, int ext, int charset);

    struct SubChannel {
        int subchid;
        int startaddr;
        int subchsz;
        int bitrate;
        int eepprot;
        int protlvl;
        int uep_indx;
        int dabplus;
        bool codec_known = false;  // true when ASCTy from FIG 0/2 has been applied
    };
    std::map<int, SubChannel> subchannels_;
    std::map<int, int> pending_ascty_;  // subchid -> ascty (FIG 0/2 before FIG 0/1)

    struct ServiceInfo {
        uint32_t sid;
        int primary_subch;
        int secondary_subch;
    };
    std::map<uint32_t, ServiceInfo> service_map_;
    static constexpr size_t MAX_SERVICES = 253;   // as many as the PAT of a TS has room for

    struct PacketModeInfo {
        int subchid;
        int packet_addr;
        int dscty;
        bool dg_flag;
    };
    std::map<int, PacketModeInfo> packet_mode_map_;

    std::vector<int> epg_subchannels_;

    std::map<uint32_t, std::string> service_labels_;
    std::string ensemble_label_;
    uint16_t ensemble_id_;

    std::chrono::steady_clock::time_point start_time_;
    std::map<uint32_t, int64_t> label_first_seen_ms_;
    int64_t ensemble_label_first_seen_ms_ = -1;

    bool labelled_;
    bool basic_ready_;
    DABEnsemble ensemble_;

    size_t last_basic_service_count_;
    size_t basic_stable_frames_;
    size_t last_service_count_;
    size_t stable_frames_;
    size_t last_label_count_;
    size_t label_stable_frames_;

    int eti_call_count_ = 0;
    int fib_count_ = 0;

    void build_ensemble();
    void drop_stale();

    // An ensemble without FIC: what each stream of the frames carries, by its
    // first bytes over a window of frames (process_no_fic())
    struct NoFicStream {
        int stl = 0;             // length in a frame, 64 bit words
        int sad = 0;             // start address and TPL of the stream characterization
        int tpl = 0;
        int64_t seen = 0;        // the frame it was last in
        int frames = 0;          // frames of this window
        int mp2_48 = 0;          // ... that start with a Layer II header of 48 kHz and the stream's bitrate
        int mp2_24[2] = {0, 0};  // ... of 24 kHz (an audio frame takes two), by the frame count modulo 2
        int fire[5] = {0, 0, 0, 0, 0};  // ... that start a DAB+ superframe, by the frame count modulo 5
        int kind = -1;           // -1: not known yet, else NO_FIC_NONE, _DAB, _DABPLUS
        int other = -1;          // what the last window said when it was not `kind`
    };
    enum { NO_FIC_NONE = 0, NO_FIC_DAB = 1, NO_FIC_DABPLUS = 2 };
    static constexpr int NO_FIC_WINDOW = 50;   // frames (1.2 s) to tell what a stream is
    std::map<int, NoFicStream> no_fic_;
    int64_t no_fic_frame_ = 0;
    void process_no_fic(const uint8_t* frame, size_t len, const ETI_FC& fc);
    static int no_fic_kind(const NoFicStream& s);
    void build_no_fic_ensemble();

    // FIC frames: the count, where each service and subchannel was last in
    // FIG 0/2 or 0/1, and when the first service came
    static constexpr int64_t STALE_FRAMES = 500;       // 12 s
    static constexpr int64_t READY_WAIT_FRAMES = 250;  // 6 s
    int64_t fic_frame_ = 0;
    int64_t first_service_frame_ = -1;
    std::map<uint32_t, int64_t> service_seen_;
    std::map<int, int64_t> subch_seen_;
    uint32_t revision_ = 0;

    // What the FIC says about a service or a subchannel, and the FIC frame it was last in
    template <class T> struct Told {
        T value{};
        int64_t frame{0};
    };
    // Announcement support of a service (FIG 0/18): its ASu flags and clusters
    struct AnnouncementSupport {
        uint16_t types{0};
        std::vector<uint8_t> clusters;
    };
    std::map<uint32_t, Told<AnnouncementSupport>> announcement_support_;
    // Announcements on air (FIG 0/19), by cluster; one that is not repeated
    // for ANNOUNCEMENT_TIMEOUT_FRAMES is over (it is sent at least once a
    // second while it lasts, EN 300 401 clause 8.1.6.2; its end may be lost)
    struct Announcement {
        uint16_t types{0};
        uint8_t subchannel_id{0};
        int64_t frame{0};   // the FIC frame it was in last
    };
    std::map<uint8_t, Announcement> announcements_;
    uint32_t announcement_revision_ = 0;
    static constexpr int64_t ANNOUNCEMENT_TIMEOUT_FRAMES = 209;   // 5 s
    void expire_announcements();
    // The X-PAD application type of the programme guide of a service (FIG 0/13)
    std::map<uint32_t, Told<uint8_t>> xpad_spi_;

    // Language of a subchannel (FIG 0/5), programme type of a service (FIG 0/17)
    std::map<int, Told<uint8_t>> subch_language_;
    std::map<uint32_t, Told<uint8_t>> pty_static_;
    std::map<uint32_t, Told<uint8_t>> pty_dynamic_;

    // FIG 0/9
    bool has_country_ = false;
    uint8_t ecc_ = 0;
    int8_t lto_half_hours_ = 0;
    uint8_t international_table_ = 0;

    // FIG 0/10: UTC (ms since 1970) as of FIC frame utc_frame_ (-1: none yet)
    int64_t utc_ms_ = 0;
    int64_t utc_frame_ = -1;
    bool utc_long_ = false;
    int64_t utc_minute_ = 0;   // of the last short form (minutes since 1970)
};

} // namespace dvbdab
