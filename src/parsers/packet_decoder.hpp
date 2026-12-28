#pragma once
/**
 * @file packet_decoder.hpp
 * @brief DAB packet mode (ETSI EN 300 401, clauses 5.3.2 and 5.3.3): gets the
 *        data groups out of a data subchannel and hands on the files in them
 *
 * Used for programme guides, logos and other data services.
 */

#include "mot_decoder.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>

namespace dvbdab {

/// The header of an MSC data group (EN 300 401, clause 5.3.3.1)
struct DataGroupHeader {
    bool crc_flag = false;
    bool segment_flag = false;
    bool user_access_flag = false;
    uint8_t type = 0;
    // If segment_flag is set
    bool last_segment = false;
    uint16_t segment_number = 0;
    // If user_access_flag is set
    bool transport_id_flag = false;
    uint16_t transport_id = 0;
};

/// Called with the data field of each complete data group
using DataGroupCallback = std::function<void(uint16_t address, const DataGroupHeader& header,
                                              const uint8_t* data, size_t len)>;

/**
 * @brief Reads the packets of a data subchannel
 *
 * A subchannel can carry several services, each with a packet address of its
 * own. Their data groups are put together here, and those with MOT segments go
 * on to a MotDecoder.
 */
class PacketDecoder {
public:
    /// The limit for the files that are being collected, in bytes
    static constexpr size_t MAX_FILES = 8 * 1024 * 1024;

    explicit PacketDecoder(size_t max_files = MAX_FILES) : mot_(max_files) {}

    /// Forgets everything that has been collected, and the statistics
    void reset();

    /// Called with each complete file, and again with every round of its carousel
    void setMotCallback(MotObjectCallback cb) { mot_.setCallback(std::move(cb)); }
    void setDataGroupCallback(DataGroupCallback cb) { group_callback_ = std::move(cb); }

    /// The data of the subchannel in one frame (24 ms)
    void feedSubchannelData(const uint8_t* data, size_t len);

    /// A complete data group that came another way, in the X-PAD of an audio service
    void feedDataGroup(const uint8_t* data, size_t len) { dataGroup(0, data, len); }

    // Statistics
    size_t getPacketCount() const { return packets_; }       ///< without the padding
    size_t getDataGroupCount() const { return groups_seen_; }
    size_t getCrcErrors() const { return crc_errors_; }      ///< damaged packets (those in a row count once), and damaged data groups

private:
    // The data group that is being collected from the packets of an address
    struct Group {
        std::vector<uint8_t> data;
        uint8_t next_index{0};     // the continuity index the next packet has to have
        bool collecting{false};
        uint64_t touched{0};
    };

    static constexpr size_t MAX_DATA_GROUP = 8191;   // EN 300 401, clause 5.3.3
    static constexpr size_t MAX_ADDRESSES = 32;      // how many services are read at a time

    void packet(const uint8_t* packet);
    void dataGroup(uint16_t address, const uint8_t* data, size_t len);

    MotDecoder mot_;
    DataGroupCallback group_callback_;
    std::map<uint16_t, Group> groups_;   // by packet address
    size_t packets_{0};                  // also the clock of `touched`
    size_t groups_seen_{0};
    size_t crc_errors_{0};
};

} // namespace dvbdab
