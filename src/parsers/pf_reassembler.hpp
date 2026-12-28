#pragma once

#include <cstdint>
#include <cstddef>
#include <map>
#include <utility>
#include <vector>

namespace dvbdab {

// An AF packet holds one ETI frame (6144 bytes at most) and its TAG heads,
// with FEC the parity of its Reed-Solomon blocks on top: the fragments of one
// AF are never more than this, and never more than this many
constexpr size_t MAX_PF_PAYLOAD = 65536;
constexpr uint32_t MAX_PF_FRAGMENTS = 1024;

// PF (Protocol Fragment) packet header - ETSI TS 102 821
struct PF_Header {
    uint16_t pseq;       // Packet sequence number
    uint32_t findex;     // Fragment index (0 to fcount-1)
    uint32_t fcount;     // Total fragment count
    bool fec;            // FEC flag
    bool addr;           // Address flag
    uint16_t plen;       // Payload length
    uint8_t rsk;         // RS k parameter (optional)
    uint8_t rsz;         // RS z parameter (optional)
    uint16_t source;     // Source address (optional)
    uint16_t dest;       // Destination address (optional)
    bool valid;
};

// An AF packet put together from its fragments
struct AF_Packet {
    uint16_t pseq = 0;
    bool first = false;      // the first one of a stream, or the first after its numbers began anew
    bool complete = false;   // all fragments came
    std::vector<uint8_t> data;                       // zeros where a fragment did not come
    std::vector<std::pair<size_t, size_t>> valid;    // the ranges [begin, end) that came

    // whether the bytes [begin, end) came
    bool covers(size_t begin, size_t end) const {
        for (const auto& r : valid)
            if (r.first <= begin && end <= r.second) return true;
        return false;
    }
};

// Puts the AF packets of a stream together from their fragments and hands them
// out one by one, in the order of their numbers.
//
// A fragment of a later AF packet does not mean that an earlier one is over: a
// sender may interleave the fragments of several AF packets (TS 102 821, 7.4.3),
// and a network may swap packets. But fragments with the same index follow the
// order of the AF packets. Whatever is missing of one is therefore lost as soon
// as the second one after it has got as far. Until then, the ones behind it
// wait.
class PF_Reassembler {
public:
    PF_Reassembler();
    void reset();

    // Parse PF header from packet
    bool parse_pf_header(const uint8_t* pkt, size_t len, PF_Header& hdr);

    // Take the fragment of a packet whose header has been parsed. Call take()
    // afterwards until it returns false.
    void add_fragment(const PF_Header& hdr, const uint8_t* pkt, size_t len);

    // The next AF packet; false if there is none at the moment. An incomplete
    // one has the data that came. (With FEC there are no incomplete ones,
    // because the data is spread over all fragments.)
    bool take(AF_Packet& out);

private:
    // An AF packet waits for its fragments until the one this many later has
    // got as far ...
    static constexpr int64_t AFS_AHEAD = 2;
    // ... but never for longer than this many AF packets (0.8 s)
    static constexpr int64_t AFS_OPEN = 32;
    // This many packets in a row with a number far behind start a new count
    static constexpr int BEHIND_MAX = 8;

    struct Collector {
        uint32_t fcount = 0;
        size_t bytes = 0;           // of the fragments collected
        bool fec = false;           // FEC enabled flag
        uint8_t rsk = 0;            // RS k (data bytes per chunk)
        uint8_t rsz = 0;            // RS z (trailing bytes to remove)
        std::map<uint32_t, std::vector<uint8_t>> fragments;  // findex -> data

        bool complete() const { return fcount && fragments.size() == fcount; }
        // the last of the fragments that have not come (there must be one)
        uint32_t last_missing() const;
        // whether the sender has got as far as this fragment
        bool reached(uint32_t findex) const;
    };

    bool overdue(int64_t number, const Collector* c) const;
    bool join(const Collector& c, AF_Packet& out) const;
    bool join_fec(const Collector& c, AF_Packet& out) const;
    bool join_partial(const Collector& c, AF_Packet& out) const;

    // By the number of the AF packet, counted on beyond its 16 bits
    std::map<int64_t, Collector> collectors_;
    int64_t newest_ = -1;    // the highest number seen (-1: none yet)
    int64_t next_ = -1;      // the number that is handed out next (-1: the first complete one)
    int behind_ = 0;         // packets in a row with a number far behind
    uint16_t plen_ = 0;      // payload length of a fragment but the last
};

} // namespace dvbdab
