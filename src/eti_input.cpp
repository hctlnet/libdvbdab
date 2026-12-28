#include "eti_input.hpp"
#include "logging.h"
#include "utils/byte_utils.hpp"
#include <algorithm>
#include <cstring>

namespace dvbdab {

namespace {

constexpr size_t TS_PACKET = 188;
constexpr size_t ETI_FRAME = 6144;
constexpr size_t ETI_SYNC = 4;

// A sender may not maintain the continuity counter at all, and then it must not
// make us believe that packets are missing. The counter is trusted once it has
// been right for 16 packets, and for as long as it is right more often than wrong.
constexpr int TRUSTED = 16;
constexpr int TRUST_MAX = 32;
constexpr size_t COUNTER_VALUES = 16;

// ETI(NA, G.704): a multiframe consists of 3 superblocks of 8 blocks, and a block
// of 8 E1 frames of 32 bytes
constexpr size_t E1_FRAME = 32;
constexpr size_t BLOCK = 8 * E1_FRAME;
constexpr size_t BLOCKS = 3 * 8;
constexpr size_t MULTIFRAME = BLOCKS * BLOCK;
constexpr size_t E1_FRAMES = MULTIFRAME / E1_FRAME;

// The interleaver fills a superblock column by column, from 8 rows of 240 bytes
constexpr size_t ROWS = 8;
constexpr size_t COLUMNS = 240;

// Every other E1 frame starts with the frame alignment signal (FAS) of G.704, the
// bits 0011011 behind one bit of any value. A position counts as the start of an
// E1 frame if at least 12 of 16 consecutive signals are there. Random data does
// not get there by chance: the odds are about 1 in 10^22.
constexpr uint8_t FAS = 0x1B;
constexpr uint8_t FAS_MASK = 0x7F;
constexpr size_t FAS_DISTANCE = 2 * E1_FRAME;
constexpr size_t FAS_CHECKED = 16;
constexpr size_t FAS_WRONG_MAX = 4;
constexpr size_t FAS_SPAN = FAS_CHECKED * FAS_DISTANCE + 1;   // bytes the search looks at
constexpr size_t FAS_POSITIONS = 8 * 2 * FAS_DISTANCE;        // bit offsets, polarities, bytes

// Every block carries its number in its second byte. A multiframe starts where at
// least 10 of 12 consecutive blocks have the numbers of the first half. ETS 300 799
// leaves open how the multiframe relates to the frame alignment signal, so any of
// the 192 E1 frames may be the first one.
constexpr size_t START_BLOCKS = BLOCKS / 2;
constexpr size_t START_WRONG_MAX = 2;
constexpr size_t START_SPAN = FAS_DISTANCE + MULTIFRAME + START_BLOCKS * BLOCK;   // bytes the search looks at

// In step, 10 blocks with the right number are enough, wherever they are. This way
// everything the search accepts as a start is also accepted as being in step.
constexpr size_t STEP_WRONG_MAX = START_WRONG_MAX + BLOCKS - START_BLOCKS;

// If this much data brings no frame, the padding must be a different one
constexpr size_t FRUITLESS = 4 * MULTIFRAME;

// The padding is searched for whenever 16 more payloads have arrived; the last 8 of
// the previous round are looked at again, so that nothing falls between two rounds
constexpr int HUNT_PAYLOADS = 16;
constexpr size_t HUNT_KEEP = 8;
constexpr int HUNT_CANDIDATES = 6;
constexpr int PADDING_MAX = 120;

// The E1 stream from p on, with bit offset and inversion undone
struct E1View {
    const uint8_t* p;
    int shift;
    uint8_t invert;
    uint8_t operator[](size_t i) const {
        const unsigned v = shift ? p[i] << shift | p[i + 1] >> (8 - shift) : p[i];
        return static_cast<uint8_t>(v ^ invert);
    }
};

E1View view(const uint8_t* p, const EtinaLayout& layout) {
    return {p, layout.bit_offset, static_cast<uint8_t>(layout.inverted ? 0xFF : 0)};
}

// Looks for an E1 frame that starts within the first 64 bytes, trying the possible
// positions from `position` on. Returns true for the first one that fits, with
// `position` and the layout set to it; the byte offset is position % FAS_DISTANCE.
bool findE1(const uint8_t* p, size_t& position, EtinaLayout& layout) {
    for (; position < FAS_POSITIONS; position++) {
        EtinaLayout l = layout;
        l.bit_offset = static_cast<int>(position / FAS_DISTANCE / 2);
        l.inverted = position / FAS_DISTANCE % 2;
        const E1View e1 = view(p + position % FAS_DISTANCE, l);
        size_t wrong = 0;
        for (size_t i = 0; i < FAS_CHECKED && wrong <= FAS_WRONG_MAX; i++)
            wrong += (e1[i * FAS_DISTANCE] & FAS_MASK) != FAS;
        if (wrong > FAS_WRONG_MAX) continue;
        layout = l;
        return true;
    }
    return false;
}

// Whether a block has the number it must have as the k-th one of a multiframe: the
// block within its superblock (3 bits), followed by the superblock (2 bits)
bool blockNumbered(const E1View& multiframe, size_t k) {
    return multiframe[k * BLOCK + 1] >> 3 == static_cast<int>((k % 8) << 2 | k / 8);
}

size_t blocksWrong(const E1View& multiframe, size_t blocks) {
    size_t wrong = 0;
    for (size_t k = 0; k < blocks; k++) wrong += !blockNumbered(multiframe, k);
    return wrong;
}

} // namespace

EtiInput::EtiInput(Format format, FrameCallback callback) : format_(format), callback_(std::move(callback)) {}

void EtiInput::setPadding(int bytes) {
    if (bytes > 0 && bytes <= PADDING_MAX) layout_.padding = bytes;
}

// Completes a frame with its sync word, which alternates with the frame counter (FCT)
void EtiInput::deliver(std::array<uint8_t, ETI_FRAME>& eti) {
    static constexpr uint8_t EVEN[ETI_SYNC] = {0xFF, 0x07, 0x3A, 0xB6};
    static constexpr uint8_t ODD[ETI_SYNC] = {0xFF, 0xF8, 0xC5, 0x49};
    std::memcpy(eti.data(), eti[ETI_SYNC] % 2 ? ODD : EVEN, ETI_SYNC);
    packets_since_frame_ = 0;
    if (callback_) callback_(eti.data(), eti.size());
}

// ---------------------------------------------------------------------------
// The packets of the PID
// ---------------------------------------------------------------------------

bool EtiInput::counterTrusted() const { return counter_trust_ >= TRUSTED; }

void EtiInput::feed(const uint8_t* ts) {
    if (ts[1] & 0x80) {
        // The demodulator could not repair this packet. Most of its bytes are still
        // right, and leaving it out would move everything behind it. On the other
        // hand its header may be wrong as well, so it may not even belong to this
        // PID. The continuity counter of the next intact packet tells.
        damaged_.insert(damaged_.end(), ts, ts + TS_PACKET);
        if (!counterTrusted() || damaged_.size() >= COUNTER_VALUES * TS_PACKET) takeDamaged(1);
        return;
    }
    if (!ts_has_payload(ts)) return;   // such packets do not advance the counter

    const int counter = ts_get_cc(ts);
    size_t between = 0;                // packets between the last intact one and this one
    if (counter_ >= 0) {
        const int step = (counter - counter_) & 0x0F;
        if (step == 0 && std::memcmp(ts, last_packet_.data(), TS_PACKET) == 0) {
            // ISO/IEC 13818-1 allows a sender to transmit every packet twice
            if (counterTrusted()) return;
        } else {
            const bool announced = ts_has_adaptation(ts) && ts[4] > 0 && (ts[5] & 0x80);   // discontinuity_indicator
            if (counterTrusted() && !announced) between = static_cast<size_t>((step - 1) & 0x0F);
            if (step == 1 + static_cast<int>(damaged_.size() / TS_PACKET))
                counter_trust_ = std::min(counter_trust_ + 1, TRUST_MAX);
            else
                counter_trust_ = std::max(counter_trust_ - 1, 0);
        }
    }

    // Damaged packets take their place in the stream, and missing ones are replaced
    // by zeros. Everything behind them stays where it belongs, and only the frames
    // these packets are part of are damaged.
    const size_t damaged = std::min(between, damaged_.size() / TS_PACKET);
    takeDamaged(damaged);
    damaged_.clear();
    packets_missing_ += between - damaged;
    for (size_t i = damaged; i < between; i++) payload(nullptr, TS_PACKET - usual_offset_, false);

    counter_ = counter;
    std::memcpy(last_packet_.data(), ts, TS_PACKET);
    take(ts, false);
}

// Takes the first `packets` damaged packets, each as the next one of the stream
void EtiInput::takeDamaged(size_t packets) {
    for (size_t i = 0; i < packets; i++) {
        if (counter_ >= 0) counter_ = (counter_ + 1) & 0x0F;
        take(damaged_.data() + i * TS_PACKET, true);
    }
    damaged_.erase(damaged_.begin(), damaged_.begin() + static_cast<std::ptrdiff_t>(packets * TS_PACKET));
}

void EtiInput::take(const uint8_t* ts, bool damaged) {
    packets_since_frame_++;
    size_t offset = usual_offset_;     // the header of a damaged packet cannot be relied on
    if (!damaged) {
        offset = ts_payload_offset(ts);
        if (offset >= TS_PACKET) return;
        if (offset == payload_offset_) usual_offset_ = offset;
        payload_offset_ = offset;
    }
    const uint8_t* data = ts + offset;
    const size_t len = TS_PACKET - offset;

    // A damaged packet only starts a TS NI frame if it carries the next frame counter
    bool start = ts_payload_start(ts) && len > 1;
    if (damaged && start) start = data[0] == 0 && ni_counter_ >= 0 && data[1] == (ni_counter_ + 1) % 250;
    payload(data, len, start);
}

void EtiInput::payload(const uint8_t* data, size_t len, bool start) {
    if (format_ == Format::ETI_NA) naPayload(data, len);
    else niPayload(data, len, start);
}

// ---------------------------------------------------------------------------
// ETI-NA
// ---------------------------------------------------------------------------

void EtiInput::naPayload(const uint8_t* data, size_t len) {
    if (layout_.padding < 0) {
        naHunt(data, len);
        return;
    }
    const size_t padding = static_cast<size_t>(layout_.padding);
    if (len <= padding) return;
    if (data) e1_.insert(e1_.end(), data + padding, data + len);
    else e1_.insert(e1_.end(), len - padding, 0);
    e1_since_frame_ += len - padding;
    naReadFrames();
}

// Collects payloads until the padding is found. The number of leading 0xFF bytes
// alone does not tell it: the data behind the padding often starts with 0xFF too (in
// 43 % of the packets of one ensemble), and a damaged packet may have fewer of them.
// The proof is that E1 frames appear once the right number is removed.
void EtiInput::naHunt(const uint8_t* data, size_t len) {
    int leading_ff = -1;
    if (data) {
        held_.insert(held_.end(), data, data + len);
        leading_ff = static_cast<int>(std::find_if(data, data + len, [](uint8_t b) { return b != 0xFF; }) - data);
    } else {
        held_.insert(held_.end(), len, 0);
    }
    held_payloads_.push_back({len, leading_ff});
    if (++held_new_ < HUNT_PAYLOADS) return;
    held_new_ = 0;

    // The most frequent numbers are tried first
    std::array<int, PADDING_MAX + 1> seen{};
    for (const auto& h : held_payloads_)
        if (h.leading_ff >= 0 && h.leading_ff <= PADDING_MAX) seen[static_cast<size_t>(h.leading_ff)]++;
    for (int i = 0; i < HUNT_CANDIDATES; i++) {
        const auto most = std::max_element(seen.begin(), seen.end());
        if (*most == 0) break;
        *most = 0;
        if (naTryPadding(static_cast<int>(most - seen.begin()))) return;
    }

    if (held_payloads_.size() <= HUNT_KEEP) return;
    const auto keep = held_payloads_.end() - static_cast<std::ptrdiff_t>(HUNT_KEEP);
    size_t bytes = 0;
    for (auto h = held_payloads_.begin(); h != keep; ++h) bytes += h->len;
    held_.erase(held_.begin(), held_.begin() + static_cast<std::ptrdiff_t>(bytes));
    held_payloads_.erase(held_payloads_.begin(), keep);
}

// Removes this many bytes from every payload collected. If that brings E1 frames to
// light, the padding is settled and the stream starts with them.
bool EtiInput::naTryPadding(int padding) {
    std::vector<uint8_t> e1;
    e1.reserve(held_.size());
    auto data = held_.cbegin();
    for (const auto& h : held_payloads_) {
        const auto end = data + static_cast<std::ptrdiff_t>(h.len);
        e1.insert(e1.end(), data + std::min<std::ptrdiff_t>(padding, end - data), end);
        data = end;
    }
    for (size_t from = 0; from + FAS_SPAN <= e1.size(); from += FAS_SPAN / 2) {
        size_t position = 0;
        if (!findE1(e1.data() + from, position, layout_)) continue;
        layout_.padding = padding;
        LOG_DEBUG(STREAM, "ETI-NA: E1 frames found behind " << padding << " bytes of padding, bit offset "
                  << layout_.bit_offset << (layout_.inverted ? ", inverted" : ""));
        e1_.assign(e1.begin() + static_cast<std::ptrdiff_t>(from), e1.end());
        e1_pos_ = 0;
        e1_since_frame_ = e1_.size();
        in_step_ = false;
        held_.clear();
        held_payloads_.clear();
        naReadFrames();
        return true;
    }
    return false;
}

// Reads all the multiframes that have arrived completely
void EtiInput::naReadFrames() {
    while (in_step_ || naFindMultiframe()) {
        if (e1_.size() - e1_pos_ < MULTIFRAME + 1) break;
        const uint8_t* multiframe = e1_.data() + e1_pos_;
        if (blocksWrong(view(multiframe, layout_), BLOCKS) > STEP_WRONG_MAX) {
            // The stream has moved because more was lost than the continuity counter
            // can tell. If that happened during the previous multiframe, this one
            // started earlier than expected, so the search begins right behind the
            // start of the previous one, which is still in the buffer.
            LOG_DEBUG(STREAM, "ETI-NA: lost the multiframes, searching for them again");
            in_step_ = false;
            resyncs_++;
            e1_pos_ -= MULTIFRAME - E1_FRAME;
            continue;
        }
        naFrame(multiframe);
        e1_pos_ += MULTIFRAME;
        e1_since_frame_ = 0;
    }
    if (e1_pos_ >= 2 * MULTIFRAME) {
        const size_t done = e1_pos_ - MULTIFRAME;
        e1_.erase(e1_.begin(), e1_.begin() + static_cast<std::ptrdiff_t>(done));
        e1_pos_ -= done;
    }
    if (e1_since_frame_ > FRUITLESS) {
        LOG_DEBUG(STREAM, "ETI-NA: no frames with " << layout_.padding << " bytes of padding, searching for it again");
        layout_ = EtinaLayout{};
        e1_.clear();
        e1_pos_ = 0;
        e1_since_frame_ = 0;
        in_step_ = false;
        held_new_ = 0;
    }
}

// Searches for the start of a multiframe from e1_pos_ on. Returns false when it takes
// more data to go on.
bool EtiInput::naFindMultiframe() {
    for (; e1_.size() - e1_pos_ >= START_SPAN; e1_pos_ += FAS_SPAN / 2) {
        const uint8_t* from = e1_.data() + e1_pos_;
        for (size_t position = 0; findE1(from, position, layout_); position++) {
            size_t start = position % E1_FRAME;   // the frame before may have no alignment signal
            for (size_t i = 0; i <= E1_FRAMES; i++, start += E1_FRAME) {
                if (blocksWrong(view(from + start, layout_), START_BLOCKS) > START_WRONG_MAX) continue;
                e1_pos_ += start;
                in_step_ = true;
                return true;
            }
        }
    }
    return false;
}

// Turns one multiframe into an ETI(NI) frame (ETS 300 799 clause 8)
void EtiInput::naFrame(const uint8_t* multiframe) {
    const E1View e1 = view(multiframe, layout_);

    // Undo the interleaving. G.704 occupies the first and the seventeenth byte of
    // every E1 frame; they are not part of the interleaved data.
    std::array<uint8_t, 3 * ROWS * COLUMNS> rows;
    size_t in = 0;
    for (size_t superblock = 0; superblock < 3; superblock++) {
        for (size_t column = 0; column < COLUMNS; column++) {
            for (size_t row = 0; row < ROWS; row++) {
                if (in % 16 == 0) in++;
                rows[(superblock * ROWS + row) * COLUMNS + column] = e1[in++];
            }
        }
    }

    // A signalling bit of the second block tells the variant: 5592 or 5376 bytes of
    // data in a frame. It is only believed if the number next to it is right.
    if (blockNumbered(e1, 1)) variant_5376_ = e1[BLOCK + 1] & 0x02;
    const size_t data_columns = variant_5376_ ? 226 : 235;   // the rest is Reed-Solomon parity

    // The first two rows of a superblock have the management and supervision bytes of
    // its blocks in every 30th column
    std::array<uint8_t, ETI_FRAME> eti;
    size_t out = ETI_SYNC;
    for (size_t row = 0; row < 3 * ROWS; row++) {
        for (size_t column = 0; column < data_columns; column++) {
            if (row % ROWS < 2 && column % 30 == 0) continue;
            eti[out++] = rows[row * COLUMNS + column];
        }
    }
    std::fill(eti.begin() + static_cast<std::ptrdiff_t>(out), eti.end(), 0x55);
    deliver(eti);
}

// ---------------------------------------------------------------------------
// TS NI
// ---------------------------------------------------------------------------

void EtiInput::niPayload(const uint8_t* data, size_t len, bool start) {
    if (start) {
        niFrame();   // the previous frame was a short one
        ni_.assign(data + 1, data + len);
        ni_counter_ = ni_[0];
        return;
    }
    if (ni_.empty()) return;   // the start of this frame is missing
    if (data) ni_.insert(ni_.end(), data, data + len);
    else ni_.insert(ni_.end(), len, 0);
    if (ni_.size() >= ETI_FRAME - ETI_SYNC) niFrame();
}

void EtiInput::niFrame() {
    if (ni_.size() >= 4) {
        std::array<uint8_t, ETI_FRAME> eti;
        const size_t len = std::min(ni_.size(), eti.size() - ETI_SYNC);
        const auto end = std::copy_n(ni_.begin(), len, eti.begin() + ETI_SYNC);
        std::fill(end, eti.end(), 0x55);
        deliver(eti);
    }
    ni_.clear();
}

} // namespace dvbdab
