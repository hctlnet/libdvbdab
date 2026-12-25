#pragma once
/**
 * @file eti_input.hpp
 * @brief Reads ETI frames from the TS packets of one PID
 *
 * Two formats carry a DAB ensemble directly in a PID, without IP in between:
 *
 *   ETI-NA  ETI(NA, G.704), ETS 300 799 clause 8. One ETI frame is spread over
 *           a multiframe of 192 E1 frames of 32 bytes. The TS packets carry
 *           this E1 stream in pieces, and every payload starts with the same
 *           number of padding bytes (0xFF).
 *   TS NI   TS NI V.11. Every ETI frame starts in a packet that has the payload
 *           unit start indicator set, right behind the pointer field.
 *
 * The streamer and the scanner both use the class below, so that lost and
 * damaged packets are dealt with in the same way everywhere.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace dvbdab {

/// Where the E1 frames of an ETI-NA stream are found in its TS packets
struct EtinaLayout {
    int padding{-1};        ///< number of 0xFF bytes at the start of every payload, -1 while unknown
    int bit_offset{0};      ///< bits by which the E1 frames are shifted against the bytes (0-7)
    bool inverted{false};   ///< every bit of the stream is inverted
};

class EtiInput {
public:
    enum class Format { ETI_NA, TS_NI };

    /// Receives every frame as ETI(NI): 6144 bytes including the sync word.
    /// The frame may be damaged; its CRCs tell (EnsembleManager::checkEtiFrame()).
    using FrameCallback = std::function<void(const uint8_t* eti, size_t len)>;

    EtiInput(Format format, FrameCallback callback);

    /// ETI-NA: the padding to start with, if the caller knows it. Should no
    /// frame come out, the padding is searched for as if it were unknown.
    void setPadding(int bytes);

    /// Takes one TS packet (188 bytes) of the PID exactly as it was received,
    /// including its error indicator and continuity counter.
    void feed(const uint8_t* ts);

    /// ETI-NA: the layout of the stream, valid whenever a frame is delivered
    const EtinaLayout& layout() const { return layout_; }

    /// ETI-NA: how often the multiframes had to be searched for again
    uint64_t resyncs() const { return resyncs_; }
    /// Packets missing according to the continuity counter
    uint64_t packetsMissing() const { return packets_missing_; }
    /// Packets received since the last frame was delivered
    size_t packetsSinceFrame() const { return packets_since_frame_; }

private:
    bool counterTrusted() const;
    void takeDamaged(size_t packets);
    void take(const uint8_t* ts, bool damaged);
    void payload(const uint8_t* data, size_t len, bool start);
    void deliver(std::array<uint8_t, 6144>& eti);

    // In these functions data is a null pointer for a packet that is missing.
    void naPayload(const uint8_t* data, size_t len);
    void naHunt(const uint8_t* data, size_t len);
    bool naTryPadding(int padding);
    void naReadFrames();
    bool naFindMultiframe();
    void naFrame(const uint8_t* multiframe);
    void niPayload(const uint8_t* data, size_t len, bool start);
    void niFrame();

    Format format_;
    FrameCallback callback_;

    // The packets of the PID
    std::array<uint8_t, 188> last_packet_{};
    std::vector<uint8_t> damaged_;   // packets with the error indicator that followed it
    int counter_{-1};                // continuity counter of the last packet, -1 before the first one
    int counter_trust_{0};
    size_t payload_offset_{4};       // where the payload started in the last packet
    size_t usual_offset_{4};         // where it started in the last two packets that agreed
    uint64_t packets_missing_{0};
    size_t packets_since_frame_{0};

    // ETI-NA
    EtinaLayout layout_;
    std::vector<uint8_t> e1_;        // the E1 stream, that is, the payloads without their padding
    size_t e1_pos_{0};               // start of the next multiframe, or where the search for it goes on
    size_t e1_since_frame_{0};       // bytes received since the last frame
    bool in_step_{false};            // whether e1_pos_ is the start of a multiframe
    bool variant_5376_{false};       // the variant with more error protection and less data
    uint64_t resyncs_{0};

    // ETI-NA while the padding is unknown: the latest payloads, untouched
    struct HeldPayload {
        size_t len;
        int leading_ff;              // -1 for a missing packet
    };
    std::vector<uint8_t> held_;
    std::vector<HeldPayload> held_payloads_;
    int held_new_{0};

    // TS NI
    std::vector<uint8_t> ni_;        // the current frame without its sync word; empty between two frames
    int ni_counter_{-1};             // frame counter (FCT) of the frame that started last
};

} // namespace dvbdab
