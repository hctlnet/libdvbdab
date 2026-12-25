#pragma once
/**
 * @file mot_decoder.hpp
 * @brief Multimedia Object Transfer (MOT, ETSI EN 301 234): puts the files
 *        that DAB sends in segments back together
 *
 * A file ("object") has a header, which says what it is, and a body. In header
 * mode, which slideshows use, the header is sent like the body. In directory
 * mode, which programme guides use, a directory lists the headers of all
 * objects of a data carousel, and the carousel goes round and round.
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace dvbdab {

/// What the header of an object says (EN 301 234, clause 6)
struct MOTHeaderInfo {
    uint32_t body_size = 0;
    uint8_t content_type = 0;
    uint16_t content_subtype = 0;
    std::string content_name;
    bool valid = false;

    /// The packet address the object came with, which tells the objects of
    /// several services in one subchannel apart; 0 for the X-PAD of an audio service
    uint16_t packet_address = 0;
    bool compressed = false;         ///< the body is compressed (CompressionType)
    bool scrambled = false;          ///< the body is scrambled (CAInfo)
    std::vector<uint8_t> profiles;   ///< the profiles of the user application the object is meant for (ProfileSubset); empty: all
    /// The parameters whose meaning depends on the user application (ids from 0x25 on), as they were sent
    std::map<uint8_t, std::vector<uint8_t>> parameters;

    /// Whether a receiver of that profile needs the object
    bool isForProfile(uint8_t profile) const;
};

/// Reads a header. header_size is the size that it claims to have. Returns
/// false if its core is incomplete or its sizes are impossible.
bool parseMotHeader(const uint8_t* data, size_t len, MOTHeaderInfo& info, size_t& header_size);

/// Called with each object that is complete
using MotObjectCallback = std::function<void(uint16_t transport_id, const MOTHeaderInfo& header,
                                              const uint8_t* body_data, size_t body_len)>;

/**
 * @brief Collects the segments of headers, bodies and directories
 *
 * An object is handed out when its header and all of its body are there, and
 * again with every round of its carousel. Objects that are scrambled or
 * compressed are skipped, and so is one whose body does not have the size that
 * its header names.
 *
 * The sender must not decide how much memory a receiver uses, so there is a
 * limit for everything that is being collected. When it is reached, objects
 * that no directory lists are dropped first, beginning with those that have
 * been without a new segment the longest.
 */
class MotDecoder {
public:
    /// What a segment belongs to; the values are the types of the MSC data groups
    enum class Part : uint8_t { HEADER = 3, BODY = 4, DIRECTORY = 6 };

    /// max_bytes: the limit for the objects being collected
    explicit MotDecoder(size_t max_bytes) : max_bytes_(max_bytes) {}

    void setCallback(MotObjectCallback cb) { callback_ = std::move(cb); }

    /// Forgets everything that has been collected
    void reset();

    /// A segment, without the segmentation header in front of it. The address
    /// is that of the packets it came in; each address is a stream of its own.
    void addSegment(uint16_t address, Part part, uint16_t transport_id, uint16_t number, bool last,
                    const uint8_t* data, size_t len);

    /// How many bytes are being collected, including a share for the bookkeeping
    size_t bytes() const { return bytes_; }
    size_t objects() const { return objects_.size(); }

private:
    struct Segments {
        std::map<uint16_t, std::vector<uint8_t>> parts;   // by their number
        int last{-1};                                     // the number of the last one, -1 = not known yet

        bool whole() const { return last >= 0 && parts.size() == static_cast<size_t>(last) + 1; }
        // Whether this segment cannot belong together with those that are there
        bool contradicts(uint16_t number, bool is_last, const uint8_t* data, size_t len) const;
        std::vector<uint8_t> join() const;
    };
    struct Object {
        Segments header, body;
        size_t bytes{0};       // of both, with the shares
        uint64_t touched{0};   // clock_ at its last segment
        bool listed{false};    // whether the directory of its carousel lists it
    };
    struct Entry {
        uint16_t transport_id;
        size_t at, size;       // of the header inside the directory
    };
    struct Carousel {
        std::vector<uint8_t> directory;   // the current one
        std::vector<Entry> entries;       // what it lists, by transport id
        uint16_t next_id{0};              // the directory being collected
        Segments next;
        size_t next_bytes{0};
        uint64_t touched{0};
    };
    using Objects = std::map<uint32_t, Object>;           // packet address << 16 | transport id
    using Queue = std::set<std::pair<uint64_t, uint32_t>>;  // touched and key: the one longest without a segment first

    static constexpr size_t MAX_OBJECT = 512 * 1024;
    static constexpr size_t MAX_DIRECTORY = 128 * 1024;
    static constexpr size_t MAX_CAROUSELS = 16;
    static constexpr size_t SEGMENT_SHARE = 128;          // what a segment costs besides its bytes
    static constexpr size_t OBJECT_SHARE = 512;           // and an object
    // A listed object that none of this many segments belonged to is no longer being sent
    static constexpr uint64_t STILL_SENT = 65536;

    static bool readDirectory(const std::vector<uint8_t>& directory, std::vector<Entry>& entries);
    static const Entry* find(const std::vector<Entry>& entries, uint16_t transport_id);

    void addToDirectory(uint16_t address, uint16_t transport_id, uint16_t number, bool last,
                        const uint8_t* data, size_t len);
    void newDirectory(uint16_t address, Carousel& carousel, std::vector<uint8_t> directory);
    void dropCarousel(std::map<uint16_t, Carousel>::iterator carousel);
    void setListed(Objects::iterator object, bool listed);
    void complete(Objects::iterator object, bool header_changed);
    void clear(Object& object, Segments& segments);
    Objects::iterator remove(Objects::iterator object);
    bool makeRoom(size_t need);
    Queue& queue(const Object& object) { return object.listed ? listed_ : unlisted_; }

    size_t max_bytes_;
    MotObjectCallback callback_;
    Objects objects_;
    Queue listed_, unlisted_;                 // all objects but the one being added to
    std::map<uint16_t, Carousel> carousels_;  // by packet address
    size_t bytes_{0};
    uint64_t clock_{0};                       // counts the segments
};

} // namespace dvbdab
