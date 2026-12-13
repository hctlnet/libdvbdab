#pragma once
// DAB+ Audio Decoder - ported from eti-tools ni2out.c
// Original Copyright (C) 2008 David Crawley (OpenDAB)
// SPDX-License-Identifier: GPL-3.0-or-later
// Extracts AAC audio units from DAB+ subchannel data

#include <cstdint>
#include <cstddef>
#include <vector>
#include <functional>
#include <array>
#include <memory>

namespace dvbdab {

// Forward declaration
class PadDecoder;

// Callback for decoded AAC frames with ADTS headers
using AacFrameCallback = std::function<void(const uint8_t* data, size_t len)>;

// The same with the position of the AU on the time line of the subchannel:
// au_slot counts the AUs from frame 0 (num_aus per superframe of 5 frames),
// lost frames and superframes leave their slots out
using AacTimedFrameCallback = std::function<void(const uint8_t* data, size_t len, int64_t au_slot)>;

// Forward declare DL Plus types
struct DLPlusTag;

// Callback for DLS text updates
using DLSUpdateCallback = std::function<void(const std::string& text)>;

// Callback for DL Plus updates (text + parsed tags)
using DLPlusUpdateCallback = std::function<void(const std::string& text, const std::vector<DLPlusTag>& tags)>;

// DAB+ stream parameters from superframe header
struct DabPlusParams {
    bool dac_rate;          // 0=32kHz, 1=48kHz
    bool sbr_flag;          // SBR used
    bool aac_channel_mode;  // 0=mono, 1=stereo
    bool ps_flag;           // Parametric stereo
    int mpeg_surround;      // MPEG surround config (0-7)
    int num_aus;            // Number of Access Units (2, 3, 4, or 6)
};

class DabPlusDecoder {
public:
    explicit DabPlusDecoder(int bitrate);
    ~DabPlusDecoder();  // Defined in .cpp for PadDecoder incomplete type

    // Set callback for decoded AAC frames
    void setCallback(AacFrameCallback cb) { callback_ = std::move(cb); }

    // Set callback for decoded AAC frames with their AU slot (see above)
    void setTimedCallback(AacTimedFrameCallback cb) { timed_callback_ = std::move(cb); }

    // Put the AUs out as LATM in LOAS (AudioSyncStream, a StreamMuxConfig in
    // every frame) instead of ADTS: its AudioSpecificConfig says 960 samples
    // per AU (frameLengthFlag), SBR and PS explicitly
    void setLatm(bool latm) { latm_ = latm; }

    // The same AUs once more, each as a LATM frame (as with setLatm), next
    // to what the other callbacks get: for an output that has them in both
    // forms
    void setLatmCallback(AacTimedFrameCallback cb) { latm_callback_ = std::move(cb); }

    // The time of an AU in 90 kHz units (valid after the first superframe):
    // 960 samples (LATM) or the 1024 an ADTS header stands for, at the
    // sampling rate of the AAC core
    int64_t getAuDuration90k() const;

    // The real length of an AU in 90 kHz units (960 samples of the core)
    int64_t getRealAuDuration90k() const;

    // Set callback for DLS text updates
    void setDLSCallback(DLSUpdateCallback cb);

    // Set callback for DL Plus updates (includes parsed artist/title tags)
    void setDLPlusCallback(DLPlusUpdateCallback cb);
    /// The MOT data groups of the X-PAD (the slideshow), see PadDecoder
    void setMotDataGroupCallback(std::function<void(const uint8_t* data, size_t len)> cb);
    /// The data groups of another user application of the X-PAD, see PadDecoder
    void setAppDataGroupCallback(uint8_t start_type, std::function<void(const uint8_t* data, size_t len)> cb);

    // Get current DLS text (if any)
    const std::string& getDLSText() const;

    // Feed one subchannel frame (called 5 times to build superframe)
    // Returns true if a complete superframe was processed
    bool feedFrame(const uint8_t* data, size_t len);

    // The same with the number of the frame (24 ms each, consecutive numbers
    // for consecutive frames): a gap is a lost frame. The frames go to their
    // place in the superframe; of a superframe with lost frames the AUs that
    // came complete (and pass their CRC) are still put out, one without its
    // first frame (the header) is lost.
    bool feedFrame(const uint8_t* data, size_t len, int64_t frame_no);

    // The same for a frame that came with errors (damaged: the CRC over the
    // data of its ETI frame did not match): the Reed-Solomon code of the
    // superframe corrects up to 5 wrong bytes in each code word once the
    // superframe is whole, the CRC of each AU drops what is left
    bool feedFrame(const uint8_t* data, size_t len, int64_t frame_no, bool damaged);

    // Reset decoder state
    void reset();

    // Get current parameters (valid after first superframe)
    const DabPlusParams& getParams() const { return params_; }

    /// Get output sample rate in Hz (32000 or 48000 per ETSI TS 102 563)
    int getOutputSampleRate() const {
        return params_.dac_rate ? 48000 : 32000;
    }

    /// Get samples per frame (2048 for SBR, 1024 otherwise)
    int getSamplesPerFrame() const {
        return params_.sbr_flag ? 2048 : 1024;
    }

    // Statistics
    size_t getFrameCount() const { return frame_count_; }
    size_t getSuperframeCount() const { return superframe_count_; }
    size_t getAuCount() const { return au_count_; }
    size_t getCrcErrors() const { return crc_errors_; }
    size_t getAusLost() const { return aus_lost_; }               // AUs in lost frames
    size_t getSuperframesNoHeader() const { return sf_no_header_; } // first frame lost
    size_t getSyncLosses() const { return sync_losses_; }
    size_t getRsCorrected() const { return rs_corrected_; }       // bytes the RS code corrected
    size_t getRsFailed() const { return rs_failed_; }             // RS code words beyond correction
    size_t getHeadersRepaired() const { return headers_repaired_; } // headers the RS code made right
    size_t getLabelCount() const;      // dynamic labels that came whole
    size_t getPadCrcErrors() const;    // PAD data groups dropped by their CRC

private:
    // FireCode CRC check (bytes 0-1 vs bytes 2-10)
    static bool checkFireCode(const uint8_t* buf);

    // AU CRC check (CRC-16 CCITT)
    static bool checkAuCrc(const uint8_t* buf, size_t len);

    // Build ADTS header for AAC frame
    void buildAdtsHeader(uint8_t* header, size_t au_len);

    // The LOAS frame of an AU into out (room for len + 32 bytes); its length
    size_t buildLatmFrame(uint8_t* out, const uint8_t* au, size_t len);

    // Process the superframe collected so far (sf_mask_: the frames it has)
    void processSuperframe();

    // Frame idx (0-4) of the superframe being collected
    void storeFrame(const uint8_t* data, int idx, bool damaged = false);

    // Process the superframe being collected, if it has a frame
    void finishSuperframe();

    int bitrate_;
    size_t frame_size_;           // Single frame size in bytes
    bool synced_ = false;         // FireCode sync acquired
    int64_t next_frame_ = 0;      // frame number for feedFrame() without one
    size_t other_size_ = 0;       // frames of another size than frame_size_ in a row:
    int other_count_ = 0;         //   the subchannel has that size now
    int64_t sf_start_ = 0;        // frame number of the first frame of the superframe
    uint8_t sf_mask_ = 0;         // frames of it collected (bit 0..4)

    // Superframe buffer (5 frames)
    std::vector<uint8_t> superframe_buf_;

    DabPlusParams params_{};
    AacFrameCallback callback_;
    AacTimedFrameCallback timed_callback_;
    AacTimedFrameCallback latm_callback_;
    bool latm_ = false;
    DLSUpdateCallback dls_callback_;
    DLPlusUpdateCallback dlplus_callback_;

    // PAD decoder for DLS/DL Plus extraction
    std::unique_ptr<PadDecoder> pad_decoder_;
    int64_t pad_next_slot_ = -1;  // the AU slot the PAD decoder expects next

    // Statistics
    size_t frame_count_ = 0;
    size_t superframe_count_ = 0;
    size_t au_count_ = 0;
    size_t crc_errors_ = 0;
    size_t aus_lost_ = 0;
    size_t sf_no_header_ = 0;
    size_t sync_losses_ = 0;
    size_t rs_corrected_ = 0;
    size_t rs_failed_ = 0;
    size_t headers_repaired_ = 0;

    // The first frame of the superframe being collected has a header whose
    // FireCode did not match: kept, as the RS code of the whole superframe may
    // correct it; checked again once the superframe is whole
    bool header_unchecked_ = false;
    uint8_t damaged_mask_ = 0;   // frames of the superframe that came with errors (bit 0..4)

    // Output buffer for ADTS frame
    std::array<uint8_t, 2048> output_buf_;
    std::array<uint8_t, 2048> latm_buf_;   // the LATM frame for latm_callback_
};

} // namespace dvbdab
