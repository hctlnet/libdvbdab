#include "mot_decoder.hpp"
#include "../logging.h"
#include <algorithm>

namespace dvbdab {

namespace {

// Parameters of the header (EN 301 234, table 2)
constexpr uint8_t PARAM_CONTENT_NAME = 0x0C;
constexpr uint8_t PARAM_COMPRESSION_TYPE = 0x11;
constexpr uint8_t PARAM_PROFILE_SUBSET = 0x21;
constexpr uint8_t PARAM_CA_INFO = 0x23;
constexpr uint8_t PARAM_APPLICATION = 0x25;   // ids from here on are defined by the user application

constexpr size_t HEADER_CORE = 7;
constexpr size_t DIRECTORY_CORE = 13;

} // namespace

bool MOTHeaderInfo::isForProfile(uint8_t profile) const {
    return profiles.empty() || std::find(profiles.begin(), profiles.end(), profile) != profiles.end();
}

// The core of the header is BodySize (28 bits), HeaderSize (13 bits, for the
// core and the parameters), ContentType (6) and ContentSubType (9)
bool parseMotHeader(const uint8_t* data, size_t len, MOTHeaderInfo& info, size_t& header_size) {
    info = MOTHeaderInfo{};
    header_size = 0;
    if (len < HEADER_CORE) return false;
    info.body_size = static_cast<uint32_t>(data[0]) << 20 | static_cast<uint32_t>(data[1]) << 12 |
                     static_cast<uint32_t>(data[2]) << 4 | data[3] >> 4;
    header_size = static_cast<size_t>((data[3] & 0x0F) << 9 | data[4] << 1 | data[5] >> 7);
    info.content_type = (data[5] >> 1) & 0x3F;
    info.content_subtype = static_cast<uint16_t>((data[5] & 0x01) << 8 | data[6]);
    if (header_size < HEADER_CORE) return false;

    // The parameters: two bits say how long the value is, six bits are the id
    const size_t end = std::min(header_size, len);
    size_t pos = HEADER_CORE;
    while (pos < end) {
        const uint8_t length_type = data[pos] >> 6, id = data[pos] & 0x3F;
        pos++;
        size_t size = 0;
        if (length_type == 1) {
            size = 1;
        } else if (length_type == 2) {
            size = 4;
        } else if (length_type == 3) {
            if (pos >= end) break;
            size = data[pos++];
            if (size & 0x80) {
                if (pos >= end) break;
                size = (size & 0x7F) << 8 | data[pos++];
            }
        }
        if (size > end - pos) break;
        const uint8_t* value = data + pos;
        pos += size;

        if (id == PARAM_CONTENT_NAME) {
            // The first byte names the character set
            if (size > 1) info.content_name.assign(reinterpret_cast<const char*>(value + 1), size - 1);
        } else if (id == PARAM_COMPRESSION_TYPE) {
            info.compressed = true;
        } else if (id == PARAM_CA_INFO) {
            info.scrambled = true;
        } else if (id == PARAM_PROFILE_SUBSET) {
            info.profiles.assign(value, value + size);
        } else if (id >= PARAM_APPLICATION) {
            info.parameters[id].assign(value, value + size);
        }
    }
    info.valid = true;
    return true;
}

bool MotDecoder::Segments::contradicts(uint16_t number, bool is_last, const uint8_t* data, size_t len) const {
    if (last >= 0 && (number > last || is_last != (number == last))) return true;
    if (is_last && !parts.empty() && parts.rbegin()->first > number) return true;
    const auto held = parts.find(number);
    return held != parts.end() &&
           (held->second.size() != len || !std::equal(held->second.begin(), held->second.end(), data));
}

std::vector<uint8_t> MotDecoder::Segments::join() const {
    size_t size = 0;
    for (const auto& [number, bytes] : parts) size += bytes.size();
    std::vector<uint8_t> all;
    all.reserve(size);
    for (const auto& [number, bytes] : parts) all.insert(all.end(), bytes.begin(), bytes.end());
    return all;
}

void MotDecoder::reset() {
    objects_.clear();
    listed_.clear();
    unlisted_.clear();
    carousels_.clear();
    bytes_ = 0;
}

void MotDecoder::addSegment(uint16_t address, Part part, uint16_t transport_id, uint16_t number, bool last,
                            const uint8_t* data, size_t len) {
    clock_++;
    if (part == Part::DIRECTORY) {
        addToDirectory(address, transport_id, number, last, data, len);
        return;
    }

    const uint32_t key = static_cast<uint32_t>(address) << 16 | transport_id;
    auto it = objects_.find(key);
    if (it != objects_.end()) {
        // Out of the queue: an object must not be dropped to make room for its own segment
        queue(it->second).erase({it->second.touched, key});
    } else {
        if (!makeRoom(OBJECT_SHARE)) return;
        it = objects_.emplace(key, Object{}).first;
        it->second.bytes = OBJECT_SHARE;
        bytes_ += OBJECT_SHARE;
        const auto carousel = carousels_.find(address);
        it->second.listed = carousel != carousels_.end() && find(carousel->second.entries, transport_id);
    }
    Object& object = it->second;
    Segments& segments = part == Part::HEADER ? object.header : object.body;

    // Segments may come in any order and any number of times. One that
    // contradicts the others means that the sender has given the id to another
    // object. A new header then makes the old body worthless, while a new body
    // may well belong to a header that has just come.
    if (segments.contradicts(number, last, data, len)) {
        clear(object, segments);
        if (part == Part::HEADER) clear(object, object.body);
    }
    const bool repeated = segments.parts.count(number) != 0 && (!last || segments.last >= 0);
    if (!segments.parts.count(number)) {
        const size_t need = len + SEGMENT_SHARE;
        if (object.bytes + need > MAX_OBJECT || !makeRoom(need)) {
            remove(it);
            return;
        }
        segments.parts.emplace(number, std::vector<uint8_t>(data, data + len));
        object.bytes += need;
        bytes_ += need;
    }
    if (last) segments.last = number;
    object.touched = clock_;
    queue(object).insert({object.touched, key});
    if (!repeated) complete(it, part == Part::HEADER);
}

// Hands an object out once all of it is there, and then forgets it: the
// carousel will bring it again. header_changed: the last segment belongs to the
// header. Otherwise a header that is there has been read before, and reading a
// long one again with each segment of the body would take a lot of time.
void MotDecoder::complete(Objects::iterator it, bool header_changed) {
    const uint16_t address = static_cast<uint16_t>(it->first >> 16), transport_id = static_cast<uint16_t>(it->first);
    MOTHeaderInfo info;
    size_t header_size = 0;
    bool readable = false;
    if (it->second.header.whole()) {
        if (!header_changed && !it->second.body.whole()) return;
        const std::vector<uint8_t> header = it->second.header.join();
        readable = parseMotHeader(header.data(), header.size(), info, header_size);
        if (readable && info.body_size == 0) {
            // Nothing will follow: this header only updates an object that was sent earlier
            remove(it);
            return;
        }
        if (!it->second.body.whole()) return;
    } else {
        if (!it->second.listed || !it->second.body.whole()) return;
        const Carousel& carousel = carousels_.at(address);
        const Entry* entry = find(carousel.entries, transport_id);
        if (!entry) return;
        readable = parseMotHeader(carousel.directory.data() + entry->at, entry->size, info, header_size);
    }
    info.packet_address = address;
    const std::vector<uint8_t> body = it->second.body.join();
    remove(it);
    if (!readable || info.body_size != body.size()) {
        LOG_DEBUG(MOT, "\"" << info.content_name << "\" dropped: " << body.size() << " bytes came, its header says "
                  << info.body_size);
        return;
    }
    if (info.scrambled || info.compressed) return;
    if (callback_) callback_(transport_id, info, body.data(), body.size());
}

void MotDecoder::clear(Object& object, Segments& segments) {
    for (const auto& [number, bytes] : segments.parts) {
        object.bytes -= bytes.size() + SEGMENT_SHARE;
        bytes_ -= bytes.size() + SEGMENT_SHARE;
    }
    segments = Segments{};
}

MotDecoder::Objects::iterator MotDecoder::remove(Objects::iterator it) {
    queue(it->second).erase({it->second.touched, it->first});
    bytes_ -= it->second.bytes;
    return objects_.erase(it);
}

// Drops objects until there is room for that many more bytes. Returns false if
// everything that is left is still being sent.
bool MotDecoder::makeRoom(size_t need) {
    if (need > max_bytes_) return false;
    while (bytes_ > max_bytes_ - need) {
        const bool any_unlisted = !unlisted_.empty();
        const Queue& candidates = any_unlisted ? unlisted_ : listed_;
        if (candidates.empty()) return false;
        const auto oldest = *candidates.begin();
        if (!any_unlisted && clock_ - oldest.first < STILL_SENT) return false;
        remove(objects_.find(oldest.second));
    }
    return true;
}

// The directory comes again in every round of the carousel, and a segment that
// was lost in one round comes with the next. A changed directory has a new
// transport id. There is only one directory at any time.
void MotDecoder::addToDirectory(uint16_t address, uint16_t transport_id, uint16_t number, bool last,
                                const uint8_t* data, size_t len) {
    auto it = carousels_.find(address);
    if (it == carousels_.end()) {
        if (carousels_.size() >= MAX_CAROUSELS) {
            auto oldest = carousels_.begin();
            for (auto c = carousels_.begin(); c != carousels_.end(); ++c) {
                if (c->second.touched < oldest->second.touched) oldest = c;
            }
            dropCarousel(oldest);
        }
        it = carousels_.emplace(address, Carousel{}).first;
    }
    Carousel& carousel = it->second;
    carousel.touched = clock_;
    if (transport_id != carousel.next_id || carousel.next.contradicts(number, last, data, len)) {
        carousel.next = Segments{};
        carousel.next_bytes = 0;
        carousel.next_id = transport_id;
    }
    if (!carousel.next.parts.count(number)) {
        carousel.next_bytes += len + SEGMENT_SHARE;
        if (carousel.next_bytes > MAX_DIRECTORY) {
            carousel.next = Segments{};
            carousel.next_bytes = 0;
            return;
        }
        carousel.next.parts.emplace(number, std::vector<uint8_t>(data, data + len));
    }
    if (last) carousel.next.last = number;
    if (!carousel.next.whole()) return;

    std::vector<uint8_t> directory = carousel.next.join();
    carousel.next = Segments{};
    carousel.next_bytes = 0;
    if (directory != carousel.directory) newDirectory(address, carousel, std::move(directory));
}

// A directory has a CompressionFlag, a reserved bit, DirectorySize (30 bits),
// NumberOfObjects (16), DataCarouselPeriod (24), the size of the segments (16),
// the length of an extension (16) and the extension itself. Then follow the
// transport id and the header of each object.
bool MotDecoder::readDirectory(const std::vector<uint8_t>& directory, std::vector<Entry>& entries) {
    entries.clear();
    if (directory.size() < DIRECTORY_CORE || directory[0] & 0x80) return false;
    const size_t count = static_cast<size_t>(directory[4] << 8 | directory[5]);
    size_t pos = DIRECTORY_CORE + static_cast<size_t>(directory[11] << 8 | directory[12]);
    for (size_t i = 0; i < count && pos + 2 + HEADER_CORE <= directory.size(); i++) {
        const uint16_t transport_id = static_cast<uint16_t>(directory[pos] << 8 | directory[pos + 1]);
        pos += 2;
        MOTHeaderInfo info;
        size_t size = 0;
        if (!parseMotHeader(directory.data() + pos, directory.size() - pos, info, size) ||
            size > directory.size() - pos) {
            break;   // that is no header, so there is no telling where the next one begins
        }
        entries.push_back({transport_id, pos, size});
        pos += size;
    }
    std::stable_sort(entries.begin(), entries.end(),
                     [](const Entry& a, const Entry& b) { return a.transport_id < b.transport_id; });
    // If an id is listed more than once, its first header counts
    entries.erase(std::unique(entries.begin(), entries.end(),
                              [](const Entry& a, const Entry& b) { return a.transport_id == b.transport_id; }),
                  entries.end());
    return true;
}

const MotDecoder::Entry* MotDecoder::find(const std::vector<Entry>& entries, uint16_t transport_id) {
    const auto it = std::lower_bound(entries.begin(), entries.end(), transport_id,
                                     [](const Entry& e, uint16_t id) { return e.transport_id < id; });
    return it != entries.end() && it->transport_id == transport_id ? &*it : nullptr;
}

// Only looks at the objects that the old or the new directory lists: there may
// be thousands of others, and a new directory may come in every packet.
void MotDecoder::newDirectory(uint16_t address, Carousel& carousel, std::vector<uint8_t> directory) {
    std::vector<Entry> entries;
    if (!readDirectory(directory, entries)) return;
    LOG_DEBUG(MOT, "directory of packet address " << address << ": " << entries.size() << " objects");

    const uint32_t first = static_cast<uint32_t>(address) << 16;
    for (const Entry& before : carousel.entries) {
        const Entry* now = find(entries, before.transport_id);
        if (now && before.size == now->size &&
            std::equal(carousel.directory.begin() + static_cast<std::ptrdiff_t>(before.at),
                       carousel.directory.begin() + static_cast<std::ptrdiff_t>(before.at + before.size),
                       directory.begin() + static_cast<std::ptrdiff_t>(now->at))) continue;
        const auto it = objects_.find(first | before.transport_id);
        if (it != objects_.end()) remove(it);   // it is gone, or its id stands for something else now
    }
    std::vector<uint32_t> waiting;   // the objects that only lacked their header
    for (const Entry& now : entries) {
        const auto it = objects_.find(first | now.transport_id);
        if (it == objects_.end()) continue;
        setListed(it, true);
        if (it->second.body.whole()) waiting.push_back(it->first);
    }
    carousel.directory = std::move(directory);
    carousel.entries = std::move(entries);
    for (const uint32_t key : waiting) {
        const auto it = objects_.find(key);
        if (it != objects_.end()) complete(it, false);
    }
}

void MotDecoder::dropCarousel(std::map<uint16_t, Carousel>::iterator carousel) {
    const uint32_t first = static_cast<uint32_t>(carousel->first) << 16;
    for (const Entry& entry : carousel->second.entries) {
        const auto it = objects_.find(first | entry.transport_id);
        if (it != objects_.end()) setListed(it, false);
    }
    carousels_.erase(carousel);
}

void MotDecoder::setListed(Objects::iterator it, bool listed) {
    if (it->second.listed == listed) return;
    queue(it->second).erase({it->second.touched, it->first});
    it->second.listed = listed;
    queue(it->second).insert({it->second.touched, it->first});
}

} // namespace dvbdab
