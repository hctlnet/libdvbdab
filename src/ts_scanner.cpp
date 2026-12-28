// TS Scanner - Auto-detect DAB ensembles from raw transport stream

#include <dvbdab/ts_scanner.hpp>
#include "eti_input.hpp"
#include "dab_parser.h"
#include "ensemble_manager.hpp"
#include "utils/byte_utils.hpp"
#include <array>
#include <chrono>
#include <fstream>
#include <map>
#include <vector>

namespace dvbdab {

// What the scanner knows about a PID, and what reads it once it looks as if it
// carries an ensemble
struct PidState {
    int packets{0};              // number of packets with a payload, counted up to ETINA_PACKETS
    bool starts{false};          // whether one of them had a payload unit start
    int bbf_syncs{0};            // number of payloads that begin with 0xB8, as BBFrames in a TS do
    int counter{-1};             // TS NI: the frame counter at the last payload unit start
    int counter_steps{0};        // TS NI: how often in a row it has gone up by one
    size_t rest{0};              // ETI-NA: number of packets to let pass before the next try

    std::unique_ptr<EtiInput> input;
    std::unique_ptr<DABParser> fic;  // the ensemble in its frames
    bool tsni{false};            // the input reads TS NI, else ETI-NA
    bool streaming{false};       // ETI frames came out of it
};

struct TsScanner::Impl {
    // Hybrid PID tracking: static array for O(1) lookup
    std::array<PidState, 8192> pids;

    // The PIDs that carry ETI frames, and the ensembles read from them
    std::vector<EtiNaDetectionInfo> etina_results;
    std::map<uint16_t, DiscoveredEnsemble> etina_ensembles;
    std::vector<uint16_t> etina_streaming_pids;
    std::map<uint16_t, DiscoveredEnsemble> tsni_ensembles;
    std::vector<uint16_t> tsni_streaming_pids;

    // A PID is read as TS NI after this many steps of the frame counter, and as
    // ETI-NA after this many packets without a payload unit start, unless as many
    // as BBF_SYNCS of them began like BBFrames.
    static constexpr int TSNI_STEPS = 4;
    static constexpr int ETINA_PACKETS = 100;
    static constexpr int BBF_SYNCS = 3;
    // A PID that has been searched for ETI-NA frames in vain is left alone for a
    // while. The search costs too much to go on forever on every PID with data.
    static constexpr size_t ETINA_TRY = 600;
    static constexpr size_t ETINA_REST = 2000;

    // Early exit tracking
    size_t total_packets{0};
    static constexpr unsigned int EARLY_EXIT_MS = 1000;  // Exit early after 1 second if no DAB found

    // Timing
    std::chrono::steady_clock::time_point start_time;
    unsigned int timeout_ms{500};
    bool started{false};
    bool done{false};

    // Partial TS packet buffer
    std::vector<uint8_t> partial_ts;

    // Helper to convert ETI-NA ensemble to DiscoveredEnsemble
    DiscoveredEnsemble toDiscoveredEtina(uint16_t pid, const DABEnsemble& ens,
                                          const EtiNaDetectionInfo& info) {
        DiscoveredEnsemble de;
        de.ip = 0;  // No IP for ETI-NA
        de.port = 0;
        de.pid = pid;
        de.eid = ens.eid;
        de.label = ens.label;
        de.is_etina = true;
        de.etina_info.padding_bytes = info.padding_bytes;
        de.etina_info.sync_bit_offset = info.sync_bit_offset;
        de.etina_info.inverted = info.inverted;

        for (const auto& svc : ens.services) {
            DiscoveredService ds;
            ds.sid = svc.sid;
            ds.label = svc.label;
            ds.bitrate = svc.bitrate;
            ds.subchannel_id = static_cast<uint8_t>(svc.subchannel_id);
            ds.dabplus = svc.dabplus;
            ds.language = svc.language;
            ds.pty = svc.pty;
            de.services.push_back(ds);
        }
        return de;
    }

    // Helper to convert TS NI V.11 ensemble to DiscoveredEnsemble
    DiscoveredEnsemble toDiscoveredTsni(uint16_t pid, const DABEnsemble& ens) {
        DiscoveredEnsemble de;
        de.ip = 0;  // No IP for TSNI
        de.port = 0;
        de.pid = pid;
        de.eid = ens.eid;
        de.label = ens.label;
        de.is_tsni = true;  // Mark as TSNI format

        for (const auto& svc : ens.services) {
            DiscoveredService ds;
            ds.sid = svc.sid;
            ds.label = svc.label;
            ds.bitrate = svc.bitrate;
            ds.subchannel_id = static_cast<uint8_t>(svc.subchannel_id);
            ds.dabplus = svc.dabplus;
            ds.language = svc.language;
            ds.pty = svc.pty;
            de.services.push_back(ds);
        }
        return de;
    }

    Impl()
    {
        partial_ts.reserve(TS_PACKET_SIZE);
    }

    void processTsPacket(const uint8_t* ts) {
        // Verify sync byte
        if (ts[0] != 0x47) {
            return;
        }

        // Count valid packets for early exit
        total_packets++;

        const uint16_t pid = ts_get_pid(ts);
        if (pid == 0x1FFF) return;
        PidState& state = pids[pid];

        // A packet that the demodulator could not correct says nothing about what
        // a PID carries; even its PID may be wrong. In a stream that is being read
        // it still takes up its place, because without it everything behind it
        // would move.
        if (ts[1] & 0x80) {
            if (state.input) state.input->feed(ts);
            return;
        }
        if (!ts_has_payload(ts)) return;
        const size_t at = ts_payload_offset(ts);
        if (at >= TS_PACKET_SIZE) return;

        if (!state.input) lookAt(pid, state, ts, ts + at, TS_PACKET_SIZE - at);
        if (!state.input) return;
        state.input->feed(ts);

        if (!state.streaming && !state.tsni && state.input->packetsSinceFrame() >= ETINA_TRY) {
            state.input.reset();
            state.fic.reset();
            state.rest = ETINA_REST;
        }
    }

    // Decides whether a PID may carry ETI frames, and if so gives it an input that
    // reads them. MPE and BBFrames are not taken apart here; that is up to the
    // caller (DVBDAB_FORMAT_IPV4).
    void lookAt(uint16_t pid, PidState& state, const uint8_t* ts, const uint8_t* payload, size_t len) {
        const bool start = ts_payload_start(ts);
        if (start) state.starts = true;
        if (state.packets < ETINA_PACKETS) state.packets++;

        // TS NI: every frame begins with a payload unit start, a pointer field of 0
        // and the frame counter, which goes up by one and from 249 back to 0. A
        // table has its table_id in this place, which stays the same.
        if (start && len > 1 && payload[0] == 0) {
            const int counter = payload[1];
            state.counter_steps = state.counter >= 0 && counter == (state.counter + 1) % 250 ? state.counter_steps + 1 : 0;
            state.counter = counter;
            if (state.counter_steps >= TSNI_STEPS) {
                state.counter_steps = 0;
                read(pid, state, true);
                return;
            }
        }

        // ETI-NA: a continuous stream without any payload unit start. BBFrames in
        // a TS have none either, but often begin a packet with 0xB8.
        if (!start && payload[0] == 0xB8 && state.bbf_syncs < BBF_SYNCS) state.bbf_syncs++;
        if (state.rest > 0) {
            state.rest--;
            return;
        }
        if (!state.starts && state.bbf_syncs < BBF_SYNCS && state.packets >= ETINA_PACKETS) read(pid, state, false);
    }

    void read(uint16_t pid, PidState& state, bool tsni) {
        state.tsni = tsni;
        state.fic = std::make_unique<DABParser>();
        state.input = std::make_unique<EtiInput>(
            tsni ? EtiInput::Format::TS_NI : EtiInput::Format::ETI_NA,
            [this, pid, &state](const uint8_t* eti, size_t len) { onFrame(pid, state, eti, len); });
    }

    void onFrame(uint16_t pid, PidState& state, const uint8_t* eti, size_t len) {
        // The CRCs tell what the frame is worth, as in
        // EnsembleManager::processEtiFrame(): with a wrong header it is no ETI frame
        // at all, and with wrong data its FIC is not read.
        const int check = EnsembleManager::checkEtiFrame(eti, len);
        if (check == 1) return;
        if (!state.streaming) {
            state.streaming = true;
            if (state.tsni) {
                tsni_streaming_pids.push_back(pid);
            } else {
                etina_streaming_pids.push_back(pid);
                etina_results.push_back(etinaInfo(pid, state));
            }
        }
        if (check != 0) return;
        state.fic->process_eti_frame(eti, len);
        if (!state.fic->is_complete()) return;
        const DABEnsemble& ens = state.fic->get_ensemble();
        if (state.tsni) tsni_ensembles[pid] = toDiscoveredTsni(pid, ens);
        else etina_ensembles[pid] = toDiscoveredEtina(pid, ens, etinaInfo(pid, state));
    }

    static EtiNaDetectionInfo etinaInfo(uint16_t pid, const PidState& state) {
        const EtinaLayout& l = state.input->layout();
        EtiNaDetectionInfo info;
        info.pid = pid;
        info.padding_bytes = l.padding;
        info.sync_bit_offset = l.bit_offset;
        info.inverted = l.inverted;
        return info;
    }

    int feed(const uint8_t* data, size_t len) {
        if (done) {
            return 1;
        }

        // Start timing on first feed
        if (!started) {
            started = true;
            start_time = std::chrono::steady_clock::now();
        }

        size_t pos = 0;

        // Handle partial TS packet from previous feed
        if (!partial_ts.empty()) {
            size_t needed = TS_PACKET_SIZE - partial_ts.size();
            if (len < needed) {
                partial_ts.insert(partial_ts.end(), data, data + len);
                return 0;
            }

            partial_ts.insert(partial_ts.end(), data, data + needed);
            pos = needed;
            processTsPacket(partial_ts.data());
            partial_ts.clear();
        }

        // Process complete TS packets
        while (pos + TS_PACKET_SIZE <= len) {
            processTsPacket(data + pos);
            pos += TS_PACKET_SIZE;
        }

        // Save remaining partial TS packet
        if (pos < len) {
            partial_ts.assign(data + pos, data + len);
        }

        // Check timeout. A timeout of 0 takes the clock out: the scan then ends
        // when all it found is read, or when the caller stops feeding - what a
        // caller needs that reads a capture, faster or slower than real time
        const bool clocked = timeout_ms != 0;
        auto elapsed = std::chrono::steady_clock::now() - start_time;
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        if (clocked && static_cast<unsigned int>(elapsed_ms) >= timeout_ms) {
            done = true;
            return 1;
        }

        // Check if all discovered ETI-NA ensembles are complete
        size_t etina_streaming_count = etina_streaming_pids.size();
        size_t etina_complete_count = etina_ensembles.size();
        bool etina_complete = (etina_streaming_count == 0) ||
                             (etina_complete_count >= etina_streaming_count);

        // Check if all discovered TSNI ensembles are complete
        size_t tsni_streaming_count = tsni_streaming_pids.size();
        size_t tsni_complete_count = tsni_ensembles.size();
        bool tsni_complete = (tsni_streaming_count == 0) ||
                            (tsni_complete_count >= tsni_streaming_count);

        // If we have any DAB content and all are complete, we're done
        bool has_content = (etina_streaming_count > 0) || (tsni_streaming_count > 0);
        if (has_content && etina_complete && tsni_complete) {
            done = true;
            return 1;
        }

        // Early exit if no DAB found after 1 second
        // This avoids waiting for full timeout on streams with no DAB traffic
        if (clocked && static_cast<unsigned int>(elapsed_ms) >= EARLY_EXIT_MS &&
            etina_streaming_pids.empty() &&
            tsni_streaming_pids.empty()) {
            // No ETI-NA, no TSNI after 1 second - no DAB here
            done = true;
            return 1;
        }

        return 0;
    }
};

TsScanner::TsScanner()
    : impl_(std::make_unique<Impl>())
{
}

TsScanner::~TsScanner() = default;

void TsScanner::setTimeout(unsigned int timeout_ms) {
    impl_->timeout_ms = timeout_ms;
}

int TsScanner::feed(const uint8_t* data, size_t len) {
    return impl_->feed(data, len);
}

std::vector<DiscoveredEnsemble> TsScanner::getResults() {
    std::vector<DiscoveredEnsemble> results;
    results.reserve(impl_->etina_ensembles.size() + impl_->tsni_ensembles.size());
    // ETI-NA ensembles
    for (const auto& [pid, ens] : impl_->etina_ensembles) {
        results.push_back(ens);
    }
    // Add TSNI ensembles
    for (const auto& [pid, ens] : impl_->tsni_ensembles) {
        results.push_back(ens);
    }
    return results;
}

bool TsScanner::isDone() const {
    return impl_->done;
}

bool TsScanner::hadTraffic() const {
    return impl_->total_packets > 0;
}

std::vector<EtiNaDetectionInfo> TsScanner::getEtiNaResults() const {
    return impl_->etina_results;
}

// File-based scanning
std::vector<DiscoveredEnsemble> scanTsFile(
    const std::string& file_path,
    unsigned int timeout_ms)
{
    TsScanner scanner;
    scanner.setTimeout(timeout_ms);

    std::ifstream file(file_path, std::ios::binary);
    if (!file) {
        return {};
    }

    std::vector<uint8_t> buffer(65536);

    while (file.read(reinterpret_cast<char*>(buffer.data()), buffer.size()) || file.gcount()) {
        size_t bytes_read = file.gcount();
        if (scanner.feed(buffer.data(), bytes_read) != 0) {
            break;
        }
    }

    return scanner.getResults();
}

} // namespace dvbdab
