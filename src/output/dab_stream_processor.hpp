#pragma once
// DabStreamProcessor - THE unified ETI frame processor
// Used by BOTH test programs AND streaming - SAME CODE PATH

#include "ts_muxer.hpp"
#include "dabplus_decoder.hpp"
#include "aac_transcoder.hpp"
#include "dab_mp2_decoder.hpp"
#include "logo_store.hpp"
#include "../parsers/packet_decoder.hpp"
#include "../parsers/ehb_parser.hpp"
#include "../parsers/spi_si_parser.hpp"
#include <dvbdab/dvbdab.hpp>
#include <map>
#include <set>
#include <memory>
#include <functional>
#include <string>
#include <vector>

namespace dvbdab {

class DabStreamProcessor {
public:
    DabStreamProcessor();

    // Set TS output callback
    void setOutput(TsCallback callback) { muxer_.setOutput(std::move(callback)); }

    // Configure ensemble (the id becomes the one of the TS)
    void setEnsemble(uint16_t eid, const std::string& name, const std::string& provider = "DAB");

    // The ensemble as its FIC names it: its extended country code (FIG 0/9) and
    // its EId, 0 = not known (yet). The programme guide names both with its
    // services, because it may also list those of other ensembles
    void setEnsembleId(uint8_t ecc, uint16_t eid);

    // Add a service
    void addService(const TsService& service);

    // Remove a service (it left the ensemble, or comes again as another one)
    void removeService(uint16_t sid);

    // The services as they were added
    const std::vector<TsService>& getServices() const { return services_; }

    // Whether the service of this subchannel is started
    bool isStarted(uint8_t subchannel_id) const;

    // True if the service / sub-channel was added
    bool hasService(uint16_t sid) const { return muxer_.hasService(sid); }
    bool hasSubchannel(uint8_t subchannel_id) const { return subchannels_.count(subchannel_id) != 0; }

    // Start decoding a service
    void startService(uint8_t subchannel_id);

    // Stop decoding a service
    void stopService(uint8_t subchannel_id);

    // Start all configured services
    void startAllServices();

    // What becomes of DAB+ audio (DVBDAB_AAC_ADTS 0, _LATM 1, _TRANSCODE 2,
    // _LC_AND_LATM 3 of dvbdab_c.h; transcoding only if built with it, else
    // ADTS); before the services are added. With 3 a DAB+ service has its
    // AUs as they came in LATM on its latm_pid too
    void setAacOutput(int mode);

    // The output PIDs the user takes (count < 0: all, the default). With
    // transcoding, the DAB+ audio of a service is decoded and encoded again
    // only while its PMT or audio PID is among them; else it is not put out.
    void setWantedPids(const uint16_t* pids, int count);

    // Feed an ETI-NI frame - THE main entry point
    // Handles audio decoding, EPG extraction, and TS output
    void feedEtiFrame(const uint8_t* eti_ni, size_t len);

    // The same; the subchannels with their bit set in invalid_scids (SCID
    // 0..63) did not come in this frame (from an incomplete EDI packet): for
    // them it is a lost frame. The frame counter (FCT) of the ETI header
    // tells lost frames too: the audio keeps its time line, gaps stay gaps.
    void feedEtiFrame(const uint8_t* eti_ni, size_t len, uint64_t invalid_scids);
    // and damaged_scids: their data came with errors (the CRC of the ETI frame
    // did not match). A DAB+ decoder corrects them with the RS code of its
    // superframes, and packets of data services have checksums of their own;
    // for DAB audio the frame is lost
    void feedEtiFrame(const uint8_t* eti_ni, size_t len, uint64_t invalid_scids, uint64_t damaged_scids);

    // Update service label
    void updateServiceLabel(uint16_t sid, const std::string& name);
    void updateServiceInfo(uint16_t sid, const std::string& language, uint8_t content);
    /// The time of the ensemble as of the frame that is fed next (UTC, ms since 1970)
    void setUtc(int64_t utc_ms) { muxer_.setUtc(utc_ms); }

    // Get muxer for direct access if needed
    TsMuxer& getMuxer() { return muxer_; }
    const TsMuxer& getMuxer() const { return muxer_; }

    // Set schedule callback for external tracking (e.g., gap detection)
    void setScheduleCallback(std::function<void(const ServiceSchedule&)> callback) {
        external_schedule_callback_ = std::move(callback);
    }

    // Statistics
    size_t getEtiFrameCount() const { return eti_frame_count_; }
    size_t getEtiFramesLost() const { return eti_frames_lost_; }   ///< frames missing by the frame counter

    /// What became of the frames of one service
    struct ServiceStats {
        bool dabplus{false};
        bool started{false};
        bool transcoding{false};      ///< its transcoder runs
        int output{0};                ///< 0 MP2, 1 AAC in ADTS, 2 AAC in LATM, 3 AAC-LC transcoded,
                                      ///< 4 AAC-LC transcoded and AAC in LATM, 5 ADTS and LATM
        uint64_t frames{0};           ///< frames of its subchannel that came
        uint64_t audio_units{0};      ///< DAB+ AUs or MP2 frames taken out of them
        uint64_t audio_units_lost{0}; ///< DAB+: AUs of lost frames and of superframes without their header
        uint64_t crc_errors{0};       ///< DAB+: AUs dropped by their CRC
        uint64_t sync_losses{0};      ///< DAB+: times superframes began somewhere else; DAB: frames without an MP2 header
        uint64_t transcode_errors{0}; ///< AUs the decoder of the transcoder refused
        uint64_t silent_units{0};     ///< AUs the transcoder put out as silence
        uint64_t labels{0};           ///< dynamic labels that came whole
        uint64_t pad_crc_errors{0};   ///< PAD data groups dropped by their CRC
        uint64_t rs_corrected{0};     ///< DAB+: bytes the RS code of the superframes corrected
        uint64_t rs_failed{0};        ///< DAB+: RS code words with more errors than it corrects
        uint64_t headers_repaired{0}; ///< DAB+: superframe headers the RS code made right
    };
    /// false when no service has this subchannel
    bool getServiceStats(uint8_t subchannel_id, ServiceStats& stats) const;

    /// A logo of a service: an image file (PNG or JPEG) from a carousel of
    /// the programme guide, whose service information gives it to the service
    using ServiceLogo = LogoStore::Logo;
    /// Each logo of each service is told once, and again when its image
    /// changed (a service has logos of several sizes). Without a callback
    /// the images of the carousel are not kept.
    void setLogoCallback(std::function<void(const ServiceLogo&)> cb) { logos_.setCallback(std::move(cb)); }

    /// A slide of the slideshow of an audio service (MOT in its X-PAD, ETSI
    /// TS 101 499): an image file, JPEG or PNG, usually 320x240. What the
    /// stations send differs: the cover of the title that plays, the
    /// programme that is on, news, traffic, the logo of the station.
    struct ServiceSlide {
        uint16_t sid;
        const char* name;        ///< ContentName of the MOT object
        const char* mime_type;   ///< "image/jpeg" or "image/png"
        int width, height;       ///< pixels, from the image; 0 = not known
        const uint8_t* data;
        size_t len;
    };
    /// Each slide as it is complete (they are sent to be shown at once);
    /// set before the services are started. The slides of a service that
    /// has an RDS stream and is taken go out in that stream as well (see
    /// TsMuxer::setSlide).
    void setSlideCallback(std::function<void(const ServiceSlide&)> cb) { slide_callback_ = std::move(cb); }

    /// A complete object of the MOT carousel of a data service (what the
    /// packet decoders of the data subchannels call; public for tests)
    void onMotObject(uint16_t transport_id, const MOTHeaderInfo& header, const uint8_t* data, size_t len);
    /// The same with its origin: a packet subchannel or the X-PAD of an audio
    /// service. (Each packet address of a subchannel is a carousel of its own,
    /// with its own transport ids and names.)
    void onMotObject(uint32_t source, uint16_t transport_id, const MOTHeaderInfo& header, const uint8_t* data,
                     size_t len);

    /// The announcement types that may interrupt a service, and its
    /// clusters (FIG 0/18): TP in its RDS for traffic announcements
    void updateServiceAnnouncements(uint16_t sid, uint16_t support, const std::vector<uint8_t>& clusters);
    /// The X-PAD application type of the programme guide of a service
    /// (FIG 0/13; 0 = none): its data groups go to the programme guide
    void updateServiceXpadSpi(uint16_t sid, uint8_t type);
    /// Its programme type as RDS has it (0 = none), into its RDS
    void updateServicePty(uint16_t sid, uint8_t pty);
    /// The announcements on air (FIG 0/19): TA in the RDS of the service
    /// whose audio carries a traffic announcement
    void setAnnouncements(const std::vector<DABAnnouncement>& list);
    size_t getAudioFrameCount() const { return audio_frame_count_; }
    size_t getEpgScheduleCount() const { return epg_schedule_count_; }
    size_t getTsPacketCount() const { return muxer_.getPacketCount(); }
    size_t getDataSubchannelCount() const { return data_subchannels_.size(); }   ///< those that are read now

private:
    // the dynamic label and DL Plus tags of a service (DAB+ or DAB)
    void onLabel(uint8_t subchannel_id, const std::string& text);
    void onDLPlus(uint8_t subchannel_id, const std::string& text, const std::vector<DLPlusTag>& tags);

    // Called when EHB parser produces a schedule
    void onScheduleParsed(const ServiceSchedule& schedule);

    // Convert ServiceSchedule to EpgSchedule
    static EpgSchedule convertSchedule(const ServiceSchedule& schedule);

    // TS muxer
    TsMuxer muxer_;

    // A subchannel with audio and what runs for it. Services may share one
    // (the variants of a station between their regional programmes): it is
    // decoded once, and goes on for the others when one of them leaves.
    struct Subchannel {
        std::vector<uint16_t> sids;     // its services; the first one has the label and the slides
        std::unique_ptr<DabPlusDecoder> dabplus;    // the one or the other, when it is started
        std::unique_ptr<DabMp2Decoder> mp2;
        std::unique_ptr<AacTranscoder> transcoder;  // while one of its services is wanted
        int aac_told{-1};                           // what the PMT was told of its DAB+ audio: profile << 8 | type
        int64_t mp2_last_frame{-1};                 // the last frame number it got
        // MOT decoders for data groups of its X-PAD: of the slideshow, and
        // of the programme guide on the application type it was attached with
        std::unique_ptr<PacketDecoder> slides;
        std::unique_ptr<PacketDecoder> guide;
        uint8_t guide_type{0};
        std::string last_label, last_dlplus;        // for the log
        bool started() const { return dabplus || mp2; }
    };
    std::map<uint8_t, Subchannel> subchannels_;
    /// The service of a subchannel that has its label, its slides and its
    /// audio stream; nullptr: none
    const uint16_t* firstService(uint8_t subchannel_id) const;
    const TsService* findService(uint16_t sid) const;
    void startDabPlus(uint8_t subchannel_id, Subchannel& sub, const TsService& svc);
    void startMp2(uint8_t subchannel_id, Subchannel& sub, const TsService& svc);
    template <typename Decoder> void attachPad(uint8_t subchannel_id, Decoder& dec);

    // The subchannels that no audio service uses, and the decoders of their
    // packets: this is one of the ways the programme guide comes. Only a few
    // are read at a time; one that has been silent for some seconds makes room
    // for another.
    struct DataSubchannel {
        PacketDecoder decoder;
        int64_t last_frame{0};
    };
    std::map<uint8_t, DataSubchannel> data_subchannels_;
    static constexpr size_t MAX_DATA_SUBCHANNELS = 8;
    static constexpr int64_t DATA_GONE_FRAMES = 250;   // 6 s
    DataSubchannel* dataSubchannel(uint8_t scid);

    std::map<uint64_t, uint32_t> files_read_;   // programme information: carousel and transport id -> hash of the file
    std::set<uint64_t> mot_objects_seen_;       // carousels and transport ids that were logged

    // The announcements on air, and what RDS says about the services: PTY, and
    // TP/TA from the announcements
    std::vector<DABAnnouncement> announcements_;
    void updateRds();

    // The programme guide in the X-PAD of an audio service
    void attachXpadSpi(uint8_t subchannel_id);
    EhbParser ehb_parser_;
    uint8_t ecc_{0};
    uint16_t eid_{0};

    // Service info
    std::vector<TsService> services_;

    int aac_output_{0};
    bool latm_copy_{false};   // the AUs of DAB+ also in LATM, on the latm_pid of a service
    bool wanted_all_{true};
    std::set<uint16_t> wanted_pids_;
    bool isWanted(const TsService& svc) const;
    bool isRdsWanted(const TsService& svc) const;   // the service, or its RDS stream alone
    void makeTranscoder(uint8_t subchannel_id, int bitrate);
    void noteAacParams(uint8_t subchannel_id, const DabPlusParams& p);

    // Frame numbers from the FCT of the ETI frames (24 ms each)
    int last_fct_{-1};
    int64_t frame_no_{0};

    LogoStore logos_;

    // Slideshow
    std::function<void(const ServiceSlide&)> slide_callback_;
    std::function<void(const uint8_t*, size_t)> makeSlides(uint8_t subchannel_id);
    void onSlide(uint8_t subchannel_id, uint16_t tid, const MOTHeaderInfo& hdr, const uint8_t* data, size_t len);

    // External schedule callback
    std::function<void(const ServiceSchedule&)> external_schedule_callback_;

    // Statistics
    size_t eti_frame_count_{0};
    size_t eti_frames_lost_{0};
    size_t audio_frame_count_{0};
    size_t epg_schedule_count_{0};
};

} // namespace dvbdab
