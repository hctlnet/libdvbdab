#pragma once
/**
 * @file ts_muxer.hpp
 * @brief FFmpeg-free MPEG-TS muxer for DAB audio streaming
 *
 * Implements complete MPEG-TS multiplexing with proper PSI/SI tables:
 * - PAT (Program Association Table) - program to PMT PID mapping
 * - PMT (Program Map Table) - elementary stream configuration per service
 * - SDT (Service Description Table) - service names and metadata
 * - EIT p/f (Event Information Table) - now/next playing info
 * - EIT schedule (table_id 0x50+) - full EPG schedule data
 * - PES audio packets with PCR for stream synchronization
 *
 * References:
 *   ISO/IEC 13818-1 - MPEG-2 Systems (TS packet structure, PES)
 *   ETSI EN 300 468 - DVB SI (PAT, PMT, SDT, EIT)
 */

#include <array>
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <functional>
#include <ctime>
#include "ts_tables.hpp"
#include "rds_uecp.hpp"

namespace dvbdab {

/**
 * @brief Callback for TS packet output
 * @param data Pointer to 188-byte aligned TS packet(s)
 * @param len  Total length in bytes (multiple of 188)
 */
using TsCallback = std::function<void(const uint8_t* data, size_t len)>;

/**
 * @brief FFmpeg-free MPEG-TS muxer for DAB audio streaming
 *
 * Generates compliant MPEG-TS output with full DVB SI support including
 * PAT, PMT, SDT, and EIT (both present/following and schedule).
 *
 * @par Usage
 * @code
 *   TsMuxer muxer;
 *   muxer.setOutput([](const uint8_t* data, size_t len) {
 *       write(fd, data, len);
 *   });
 *   muxer.setEnsemble(0x1234, "My Ensemble");
 *   muxer.addService({.sid=1, .pmt_pid=0x100, .audio_pid=0x101, ...});
 *   muxer.feedAudioFrame(1, adts_data, len, pts);
 * @endcode
 *
 * @par Thread Safety
 * Not thread-safe. All methods must be called from the same thread.
 */
class TsMuxer {
public:
    TsMuxer();

    /// @name Configuration
    /// @{

    /// Set output callback for TS packets
    void setOutput(TsCallback callback) { output_ = std::move(callback); }

    /**
     * @brief Set ensemble/network information
     * @param tsid Transport Stream ID (used in PAT, SDT)
     * @param name Ensemble name (used in SDT)
     * @param provider Provider name (used in SDT, default "DAB")
     */
    void setEnsemble(uint16_t tsid, const std::string& name, const std::string& provider = "DAB");

    /**
     * @brief Add a service to the multiplex
     * @param service Service configuration
     */
    void addService(const TsService& service);

    /**
     * @brief Remove a service (it left the ensemble): the PAT and SDT get a
     *        new version without it
     */
    void removeService(uint16_t sid);

    /// True if a service with this ID is part of the multiplex
    bool hasService(uint16_t sid) const { return sid_to_index_.count(sid) != 0; }

    /// @}

    /// @name Legacy Compatibility
    /// @{
    bool initialize() { return true; }  ///< No-op (FFmpeg compatibility)
    void finalize() {}                   ///< No-op (FFmpeg compatibility)
    /// @}

    /// @name Audio Input
    /// @{

    /**
     * @brief Feed audio frame by service ID
     * @param sid  Service ID
     * @param data Audio data (ADTS for DAB+, raw MPEG frames for DAB)
     * @param len  Data length in bytes
     * @param pts  Presentation timestamp in 90kHz units
     */
    void feedAudioFrame(uint16_t sid, const uint8_t* data, size_t len, int64_t pts);

    /**
     * @brief Feed a DAB+ AU as it came, in a LATM frame, for the second audio
     *        stream of a service (its latm_pid; nothing without one)
     * @param sid  Service ID
     * @param data The LATM frame (LOAS)
     * @param len  Its length in bytes
     * @param pts  Presentation timestamp in 90kHz units, on the time line of its audio
     */
    void feedLatmFrame(uint16_t sid, const uint8_t* data, size_t len, int64_t pts);

    /**
     * @brief Drop the frames of a service that wait for their PES (its audio
     *        stops: what comes when it starts again is of another time)
     * @param latm Those of its second audio stream as well
     */
    void dropAudio(uint16_t sid, bool latm);

    /**
     * @brief Feed audio frame by subchannel ID (legacy compatibility)
     * @param subchannel_id DAB subchannel ID
     * @param data Audio data
     * @param len  Data length in bytes
     * @param pts  Presentation timestamp in 90kHz units
     */
    void feedAudioFrame(uint8_t subchannel_id, const uint8_t* data, size_t len, int64_t pts);

    /**
     * @brief Lets time go on without an audio frame in the output, for a service
     *        that is not wanted: PAT, PMT, SDT and EIT still go out on time
     * @param sid The service that frame is of
     * @param pts Presentation timestamp in 90kHz units (real time)
     */
    void tick(uint16_t sid, int64_t pts);

    /// The same without any service
    void tick(int64_t pts);

    /// @}

    /// @name Metadata Updates
    /// @{

    /**
     * @brief The dynamic label of a service, put out as RDS RadioText on its
     *        rds_pid (on a change and then every few seconds); "" = none.
     *        RadioText has 64 characters of the RDS character set: the label
     *        goes whole next to it, as a DAB dynamic label message of UECP.
     * @param sid  Service ID
     * @param text The label (UTF-8)
     *
     * Services that share a subchannel share its RDS stream. The label, its
     * tags and the slide belong to the subchannel and stay when one of the
     * services goes. What RDS can only say once per programme - TP, TA, EON and
     * PTY, see below - is that of the first service.
     */
    void setRadioText(uint16_t sid, const std::string& text);

    /**
     * @brief The DL Plus tags of the dynamic label that was set last
     * @param sid   Service ID
     * @param text  The label the tags are about (as given to setRadioText)
     * @param tags  Each {content type, start marker, length marker}, in characters of the label
     * @param item_toggle, item_running  The two bits of the DL Plus command
     *
     * They go out as RadioText Plus (RT+) with the RadioText: the tags that
     * are still in it after its cut to 64 characters. And as they are, in a
     * DAB dynamic label command, with the whole label.
     */
    void setRadioTextPlus(uint16_t sid, const std::string& text, const std::vector<std::array<uint8_t, 3>>& tags,
                          bool item_toggle, bool item_running);

    /// Traffic announcements of a service as RDS TP and TA (UECP TA/TP): TP
    /// - it has them, TA - one is on now. They go out with its RadioText,
    /// at once when they change.
    void setTraffic(uint16_t sid, bool tp, bool ta);

    /// The programme type of a service as RDS has it (UECP PTY, the RDS
    /// table, 0 = none): with its RadioText, at once when it changes.
    void setProgrammeType(uint16_t sid, uint8_t pty);

    /// The services whose traffic announcement on now may interrupt this
    /// one (EON: the RDS group 14B with their PI and TA(ON), see
    /// uecpEonTrafficFrame): with the RadioText while it lasts, at once when
    /// it starts, and once with TA(ON) off when it ended.
    void setOtherTraffic(uint16_t sid, const std::set<uint16_t>& on);

    /// The same as RadioText "artist - title" (or the title alone)
    void setNowPlaying(uint16_t sid, const std::string& title, const std::string& artist = "");

    /// Update now-playing by subchannel ID (legacy compatibility)
    void setNowPlayingBySubch(uint8_t subchannel_id, const std::string& title, const std::string& artist = "");

    /**
     * @brief Sets what the programme guide says about a service, for the EIT
     * @param service_id Service ID; ignored if the TS does not have it
     * @param schedule   Its programmes, and the period the schedule is for
     *
     * Everything the service has in this period is replaced. A schedule without
     * a period is for the time from the start of its first programme to the end
     * of its last one. Programmes outside the period stay.
     */
    void updateSchedule(uint16_t service_id, const EpgSchedule& schedule);

    /**
     * @brief Update service label (triggers SDT regeneration)
     * @param sid  Service ID
     * @param name New service name
     */
    void updateServiceLabel(uint16_t sid, const std::string& name);

    /**
     * @brief What the ensemble says about a service: language and content
     * @param sid      Service ID
     * @param language ISO 639-2 code of its audio; empty = not known
     * @param content  DVB content nibbles; 0 = not known
     *
     * A change gets into the PMT and the EIT with a new version.
     */
    void updateServiceInfo(uint16_t sid, const std::string& language, uint8_t content);

    /**
     * @brief What the AAC audio of a service is, for the AAC_descriptor of its PMT
     * @param sid         Service ID
     * @param aac_profile profile_and_level (ISO/IEC 14496-3); 0 = not known
     * @param aac_type    AAC_type (EN 300 468); 0 = not said
     *
     * A change gets into the PMT with a new version.
     */
    void updateAudioInfo(uint16_t sid, uint8_t aac_profile, uint8_t aac_type);

    /**
     * @brief The slide of the slideshow of a service that is on now
     * @param sid  Service ID
     * @param data The image file (JPEG or PNG) as it was sent
     * @param len  Its size
     *
     * It goes out in the RDS stream of the service (see uecpSlideFrames),
     * at once and then every 20 s; another image replaces it.
     */
    void setSlide(uint16_t sid, const uint8_t* data, size_t len);

    /// No slide is on any more (nobody takes the service: when someone does
    /// again, the one of now is another)
    void dropSlide(uint16_t sid);

    /**
     * @brief The time of the ensemble (FIG 0/10), UTC in ms since 1970
     *
     * Call it with the time of the frame that is fed. With it the TS has a
     * TDT; without, none (the clock of the host is not the one of a
     * recording).
     */
    void setUtc(int64_t utc_ms) { utc_ms_ = utc_ms; }

    /// Update service label by subchannel ID (legacy compatibility)
    void updateServiceLabelBySubch(uint8_t subchannel_id, const std::string& name);

    /// @}

    /// @name Statistics
    /// @{
    size_t getPacketCount() const { return packet_count_; }  ///< Total TS packets output
    /// @}

private:
    // Build and output PSI tables
    void outputPat();
    void outputPmt(const TsService& service);
    void outputSdt();

    // EIT schedule (0x50+) methods
    void outputEitScheduleCarousel();  // Output complete EIT table for all services

    // EIT present/following (0x4E) of the services with a schedule, by the
    // time of the ensemble; and which service has which EIT, for the SDT
    void outputEitPresentFollowing();
    void refreshEitFlags();

    // Output a section as TS packets
    // set_discontinuity: set discontinuity_indicator on first packet (for EIT version changes)
    void outputSection(uint16_t pid, const std::vector<uint8_t>& section, bool set_discontinuity = false);

    // Output PES packet with optional PCR (stream_id 0xC0: audio, 0xBD: private stream 1)
    void outputPes(uint16_t pid, const uint8_t* data, size_t len, int64_t pts, bool insert_pcr, int64_t pcr,
                   uint8_t stream_id = 0xC0);

    // Sends the RadioText of every RDS stream for which it is due
    void outputRadioTexts();

    // Write single TS packet
    void writePacket(const uint8_t* packet);

    // Callbacks and state
    TsCallback output_;
    size_t packet_count_{0};

    // Ensemble info
    uint16_t tsid_{0x0001};
    uint16_t onid_{0x1000};
    std::string ensemble_name_{"DAB"};
    std::string provider_name_{"DAB"};

    // Services
    std::vector<TsService> services_;
    std::map<uint16_t, size_t> sid_to_index_;
    std::map<uint8_t, uint16_t> subch_to_sid_;

    // Continuity counters per PID
    std::map<uint16_t, uint8_t> cc_;

    // PSI version numbers
    uint8_t pat_version_{0};
    uint8_t sdt_version_{0};

    // An RDS stream belongs to the first of the services that share its PID
    const TsService* rdsOwner(uint16_t rds_pid) const;
    bool ownsRds(uint16_t sid) const;
    uint16_t rdsPid(uint16_t sid) const;       // 0 = the service has none

    // RadioText per RDS stream: the UECP frame of its text, when it went out last
    struct RadioText {
        std::vector<RdsText> parts;  // the label as RadioTexts: one, or several for a long one
        size_t part{0};              // the one that is on
        int64_t part_since{-1};      // since when (-1: not sent yet)
        std::string text;            // the part that is on, in the RDS character set
        bool fresh{false};           // not sent yet: its first frame changes the A/B flag
        std::vector<uint8_t> frame;
        std::vector<uint8_t> plus_frame;  // its RT+ tags, when it has some
        std::vector<uint8_t> label_frame; // the whole label, for receivers that know that
        std::vector<uint8_t> dab_frames;  // the whole label and its DL Plus tags, as UECP has them for DAB
        std::vector<uint8_t> traffic_frame;  // TP and TA, once it had one of them
        uint8_t traffic{0};                  // TP (bit 1) and TA (bit 0) in it
        std::vector<uint8_t> pty_frame;      // the programme type, once it had one
        uint8_t pty{0};
        // the other services with an announcement for it: PI(ON) -> on now
        // (an ended one goes out once more, off)
        std::map<uint16_t, bool> other_traffic;
        // the DL Plus tags of the label ({content type, start, length - 1} in its characters)
        std::vector<std::array<uint8_t, 3>> tags;
        bool item_toggle{false}, item_running{false};
        int64_t sent{-1};            // when it went out (-1 = due)
    };
    std::map<uint16_t, RadioText> radio_text_;
    static constexpr int64_t RADIO_TEXT_REPEAT_PTS = 3 * 90000;  // again after 3 s
    static constexpr int64_t RADIO_TEXT_PART_PTS = 6 * 90000;    // a part of a long label is on for 6 s
    void showRadioTextPart(RadioText& rt, size_t part);

    // The slide that is on, in UECP frames, per RDS stream: sent a few frames per
    // tick, and again every SLIDE_REPEAT_PTS for receivers that came later
    // The frames are those of the "dl" pieces and then those of the RDS2 file
    // of the slide (rds_uecp.hpp). The directory of the RDS2 slideshow says
    // which slide is on: sent every SLIDESHOW_DIRECTORY_PTS, and for a new
    // slide only once its file is out.
    struct Slide {
        uint8_t id{0};
        uint32_t hash{0};
        std::vector<std::vector<uint8_t>> frames;
        size_t next{0};           // the next frame to send; frames.size() = all sent
        int64_t sent{-1};         // when the last one of them went out
        uint8_t rds2_slide{15};   // the RDS2 slide of the image (0..15; the first one is 0)
        uint16_t rds2_used{0};    // the slides that had an image, one bit each
        std::array<uint8_t, 16> rds2_version{};   // the version of the image of each slide
        bool rds2_toggle{false};
        std::vector<uint8_t> rds2_directory;      // assignment and directory trigger, in UECP frames
        std::vector<uint8_t> rds2_pending;        // those of the new slide, until its file is out
        int64_t rds2_directory_sent{-1};
    };
    std::map<uint16_t, Slide> slides_;
    static constexpr int64_t SLIDE_REPEAT_PTS = 20 * 90000;
    static constexpr int64_t SLIDESHOW_DIRECTORY_PTS = 2 * 90000;   // F.8.1: at least every 5 s
    static constexpr size_t SLIDE_FRAMES_PER_PES = 5;
    void outputSlides();

    // Audio frame buffering for PES aggregation (reduces overhead, improves playback)
    // - of an audio stream, by its PID: services that share a subchannel
    // share its streams, and one of them can go while they go on
    struct AudioStream {
        std::vector<uint8_t> data;
        int64_t first_pts{0};
        int64_t last_pts{-1};   // of the last frame fed (also after a flush), -1 = none
        int64_t step{0};        // PTS from one frame to the next, as seen so far
        int64_t out_pts{-1};    // of the last frame put out, -1 = none
    };
    std::map<uint16_t, AudioStream> audio_streams_;
    bool usesPid(uint16_t pid) const;             // whether a service has this stream
    int64_t ownTime(const TsService& svc) const;
    static constexpr int64_t PES_TARGET_PTS = 5400;   // a PES of 60 ms at least (and a PCR within 100 ms)
    static constexpr int64_t PCR_LEAD_PTS = 36000;    // the PCR is 400 ms before the PTS
    static constexpr size_t PES_TARGET_SIZE = 1400;  // Target ~1400 bytes per PES (FFmpeg uses ~1355)

    // What waits of a stream, as a PES: of the audio of a service with its
    // PCR, of its second stream (the AUs in LATM) without
    void flushAudio(uint16_t pid, AudioStream& st);
    void flushLatm(uint16_t pid, AudioStream& st);

    // A frame into the buffer of a stream: what is there goes out first
    // (flush) when the frame does not follow it, and the buffer with the
    // frame when it is long enough
    void bufferFrame(uint16_t pid, const uint8_t* data, size_t len, int64_t pts,
                     void (TsMuxer::*flush)(uint16_t, AudioStream&));

    // The clock by which tables, RadioTexts and slides are sent (90 kHz). The time lines
    // of the audio streams need not agree: in ADTS a DAB+ AU counts 1024 samples instead
    // of its 960, each stream may end or start anew, and all the AUs of a superframe come
    // at once. The clock therefore follows the steps of a single stream, the one that
    // leads. When that one falls silent, the first of the others that has gone on for
    // SILENT_PTS since then takes over.
    void advance(uint16_t pid, int64_t pts);   // the stream on this PID (0 = none) reached pts
    // (longer than two superframes, so that losing one does not make a stream count as silent)
    static constexpr int64_t SILENT_PTS = 22500;
    int64_t clock_{-1};                        // -1 = not started
    uint16_t leader_{0};                       // the PID of the stream that leads
    int64_t leader_pts_{0};                    // and the time it reached
    std::map<uint16_t, int64_t> followers_;    // the others: where each of them went on after that
    int64_t pts_{-1};                          // the last PTS the clock was advanced with

    // Last output of the tables, by the clock (-1 = not yet): PAT/PMT every 230 ms, SDT
    // every ~667 ms
    int64_t psi_sent_{-1};
    static constexpr int64_t PSI_INTERVAL_PTS = 20700;  // 230ms in 90kHz PTS units
    static constexpr int64_t SDT_INTERVAL_PTS = 60000;  // ~667ms in 90kHz PTS units
    int64_t sdt_sent_{-1};
    // Whether something that was last sent at `sent` is due again. If so, `sent` becomes now
    bool due(int64_t& sent, int64_t interval) const;

    // EIT schedule storage
    std::map<uint16_t, EpgSchedule> service_schedules_;
    std::map<uint16_t, uint8_t> eit_schedule_version_;
    std::map<uint16_t, bool> schedule_changed_;  // Track if schedule changed since last carousel
    bool eit_carousel_pending_{false};  // True when there are pending changes to apply
    static constexpr int64_t EIT_INTERVAL_PTS = 10 * 90000;  // the whole schedule every 10 s
    int64_t eit_sent_{-1};

    // EIT present/following: what was sent last per service, to know when
    // it changes (the events by their start time, 0 = none)
    struct PresentFollowing {
        int64_t present{0}, following{0};
        uint8_t schedule_version{0};
        uint8_t version{0};
        bool sent{false};
    };
    std::map<uint16_t, PresentFollowing> eit_pf_;
    static constexpr int64_t EIT_PF_INTERVAL_PTS = 2 * 90000;
    int64_t pf_sent_{-1};

    // TDT: the time of the ensemble, when it sends one
    static constexpr int64_t TDT_INTERVAL_PTS = 5 * 90000;
    int64_t utc_ms_{-1};
    int64_t tdt_sent_{-1};
    static constexpr size_t MAX_PROGRAMMES = 1024;       // of one service
    static constexpr time_t SCHEDULE_PAST_SECONDS = 6 * 3600;  // how long a programme is kept after its end
};

} // namespace dvbdab
