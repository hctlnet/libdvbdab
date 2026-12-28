#include "pf_reassembler.hpp"
#include "../logging.h"
#include "../utils/crc_utils.hpp"
#include <algorithm>

namespace dvbdab {

PF_Reassembler::PF_Reassembler() {
    reset();
}

void PF_Reassembler::reset() {
    collectors_.clear();
    newest_ = -1;
    next_ = -1;
    behind_ = 0;
    plen_ = 0;
}

bool PF_Reassembler::parse_pf_header(const uint8_t* pkt, size_t len, PF_Header& hdr) {
    if (len < 12 || pkt[0] != 'P' || pkt[1] != 'F') return false;

    hdr.pseq = (pkt[2] << 8) | pkt[3];
    hdr.findex = (pkt[4] << 16) | (pkt[5] << 8) | pkt[6];
    hdr.fcount = (pkt[7] << 16) | (pkt[8] << 8) | pkt[9];

    uint16_t fec_addr_plen = (pkt[10] << 8) | pkt[11];
    hdr.fec = (fec_addr_plen >> 15) & 1;
    hdr.addr = (fec_addr_plen >> 14) & 1;
    hdr.plen = fec_addr_plen & 0x3FFF;

    // Calculate required header length
    size_t hdr_len = 12;
    if (hdr.fec) hdr_len += 2;   // RSk, RSz bytes
    if (hdr.addr) hdr_len += 4;  // Source, Dest
    hdr_len += 2;                // HCRC

    if (len < hdr_len) return false;

    size_t idx = 12;

    // RS parameters (when FEC=1)
    if (hdr.fec) {
        hdr.rsk = pkt[idx++];
        hdr.rsz = pkt[idx++];
    }

    // Optional transport header
    if (hdr.addr) {
        hdr.source = (pkt[idx] << 8) | pkt[idx + 1];
        hdr.dest = (pkt[idx + 2] << 8) | pkt[idx + 3];
        idx += 4;
    }

    // HCRC over the header before it: a header that is damaged (or bytes that
    // only start like one) must not set the fragment count
    if (CHECKSUMS_CHECKED &&
        crc16_ccitt_xor(pkt, idx) != static_cast<uint16_t>((pkt[idx] << 8) | pkt[idx + 1])) {
        return false;
    }
    idx += 2;

    // What an AF packet cannot be
    if (hdr.fcount == 0 || hdr.fcount > MAX_PF_FRAGMENTS || hdr.findex >= hdr.fcount ||
        static_cast<size_t>(hdr.fcount) * hdr.plen > MAX_PF_PAYLOAD) {
        return false;
    }

    // Sanity check: plen should fit within the packet
    if (hdr.plen > len - idx) {
        LOG_DEBUG(PF, "plen=" << hdr.plen << " > available=" << (len - idx));
        return false;
    }

    hdr.valid = true;
    return true;
}

uint32_t PF_Reassembler::Collector::last_missing() const {
    uint32_t i = fcount;
    for (auto it = fragments.rbegin(); it != fragments.rend() && it->first + 1 == i; ++it) i--;
    return i ? i - 1 : 0;
}

bool PF_Reassembler::Collector::reached(uint32_t findex) const {
    if (fragments.empty()) return false;
    const uint32_t last = fragments.rbegin()->first;
    // (AF packets may differ in their number of fragments: the last one is the end of any)
    return last >= findex || last + 1 == fcount;
}

void PF_Reassembler::add_fragment(const PF_Header& hdr, const uint8_t* pkt, size_t len) {
    // Calculate header size
    size_t hdr_size = 12;
    if (hdr.fec) hdr_size += 2;   // RSk, RSz
    if (hdr.addr) hdr_size += 4;  // Source, Dest
    hdr_size += 2;                // HCRC

    if (len < hdr_size || hdr.plen > len - hdr_size) return;
    const uint8_t* payload = pkt + hdr_size;

    // The number nearest to the newest one that has these 16 bits
    const auto count_on = [&hdr](int64_t from) {
        return from + static_cast<int16_t>(static_cast<uint16_t>(hdr.pseq - static_cast<uint16_t>(from)));
    };
    int64_t number = newest_ < 0 ? 65536 + hdr.pseq : count_on(newest_);

    // A sender that starts anew, or another one that takes over, goes on with
    // numbers of its own. If they are far behind the newest one, its packets
    // would pass for old ones until it has caught up, which takes up to 13
    // minutes. A few such packets in a row are therefore the start of a new
    // count.
    if (number + AFS_OPEN <= newest_) {
        if (++behind_ < BEHIND_MAX) return;
        LOG_DEBUG(PF, "the sequence numbers begin anew at " << hdr.pseq);
        reset();
        number = 65536 + hdr.pseq;
    }
    behind_ = 0;
    newest_ = std::max(newest_, number);
    if (!hdr.fec && hdr.findex + 1 < hdr.fcount) plen_ = hdr.plen;

    if (number < next_) return;   // handed out already

    Collector& c = collectors_[number];
    if (c.fcount == 0) {
        c.fcount = hdr.fcount;
        c.fec = hdr.fec;
        c.rsk = hdr.fec ? hdr.rsk : 0;
        c.rsz = hdr.fec ? hdr.rsz : 0;
    }
    if (hdr.findex >= c.fcount || hdr.fec != c.fec || c.bytes + hdr.plen > MAX_PF_PAYLOAD) return;
    if (c.fragments.emplace(hdr.findex, std::vector<uint8_t>(payload, payload + hdr.plen)).second) c.bytes += hdr.plen;
}

// Whether the missing part of an AF packet will not come any more (c: what has
// come of it, nullptr: nothing at all)
bool PF_Reassembler::overdue(int64_t number, const Collector* c) const {
    if (number + AFS_OPEN <= newest_) return true;
    const uint32_t missing = c ? c->last_missing() : MAX_PF_FRAGMENTS;
    for (auto it = collectors_.lower_bound(number + AFS_AHEAD); it != collectors_.end(); ++it)
        if (it->second.reached(missing)) return true;
    return false;
}

bool PF_Reassembler::take(AF_Packet& out) {
    out.first = next_ < 0;
    if (next_ < 0) {
        // Begin with the first one that is complete; nothing before it is waited for
        auto it = collectors_.begin();
        while (it != collectors_.end() && !it->second.complete()) ++it;
        const bool found = it != collectors_.end();
        if (found) next_ = it->first;
        else it = collectors_.lower_bound(newest_ - AFS_OPEN + 1);
        collectors_.erase(collectors_.begin(), it);
        if (!found) return false;
    }
    while (!collectors_.empty()) {
        const auto it = collectors_.begin();
        if (it->first > next_) {
            // nothing has come of the next one
            if (!overdue(next_, nullptr)) return false;
            next_ = std::min(it->first, std::max(next_ + 1, newest_ - AFS_OPEN + 1));
            continue;
        }
        const Collector& c = it->second;
        out.complete = c.complete();
        if (!out.complete && !overdue(next_, &c)) return false;
        out.pseq = static_cast<uint16_t>(next_);
        const bool usable = join(c, out);
        collectors_.erase(it);
        next_++;
        if (usable) return true;
    }
    return false;
}

bool PF_Reassembler::join(const Collector& c, AF_Packet& out) const {
    out.data.clear();
    out.valid.clear();
    if (!out.complete) return join_partial(c, out);
    if (c.fec) return join_fec(c, out);
    for (const auto& f : c.fragments) out.data.insert(out.data.end(), f.second.begin(), f.second.end());
    out.valid.emplace_back(0, out.data.size());
    return true;
}

// FEC mode: RS block de-interleaving (ETSI TS 102 821), the same logic as in
// pf_parser.c of eti-tools
bool PF_Reassembler::join_fec(const Collector& c, AF_Packet& out) const {
    const size_t plen = c.fragments.begin()->second.size();
    const size_t rs_block_size = c.fcount * plen;
    if (plen == 0 || rs_block_size > MAX_PF_PAYLOAD) return false;

    // Step 1: De-interleave all fragments: rs_block[k * fcount + j] = fragment[j][k]
    std::vector<uint8_t> rs_block(rs_block_size);
    for (const auto& [j, f] : c.fragments) {
        for (size_t k = 0; k < plen && k < f.size(); k++) rs_block[k * c.fcount + j] = f[k];
    }

    // Step 2: Each chunk has RSk data bytes and 48 bytes of parity; the last
    // RSz data bytes of all are padding
    const size_t chunk_size = static_cast<size_t>(c.rsk) + 48;
    const size_t chunks = rs_block_size / chunk_size;
    size_t af_size = chunks * c.rsk;
    if (af_size > c.rsz) af_size -= c.rsz;

    out.data.resize(af_size);
    size_t pos = 0;
    for (size_t i = 0; i < chunks && pos < af_size; i++) {
        const uint8_t* chunk = rs_block.data() + chunk_size * i;
        const size_t n = std::min(static_cast<size_t>(c.rsk), af_size - pos);
        std::copy(chunk, chunk + n, out.data.begin() + pos);
        pos += n;
    }
    out.valid.emplace_back(0, out.data.size());
    return true;
}

bool PF_Reassembler::join_partial(const Collector& c, AF_Packet& out) const {
    if (c.fec) return false;
    // all fragments but the last have plen bytes: known from this AF, or from an earlier one
    size_t plen = plen_;
    if (const auto& f = *c.fragments.begin(); f.first + 1 < c.fcount) plen = f.second.size();
    if (plen == 0 || c.fcount * plen > MAX_PF_PAYLOAD) return false;
    out.data.assign(c.fcount * plen, 0);
    for (const auto& [i, f] : c.fragments) {
        const size_t at = i * plen;
        if (f.size() > plen) continue;
        std::copy(f.begin(), f.end(), out.data.begin() + at);
        // fragments that adjoin become one range, because a TAG may lie across their border
        if (!out.valid.empty() && out.valid.back().second == at) out.valid.back().second = at + f.size();
        else out.valid.emplace_back(at, at + f.size());
    }
    return !out.valid.empty();
}

} // namespace dvbdab
