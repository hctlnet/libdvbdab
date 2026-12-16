/*
 * libdvbdab C API implementation
 */
#include <dvbdab/dvbdab_c.h>
#include <dvbdab/ts_scanner.hpp>
#include "etina_pipeline.hpp"
#include "logging.h"
#include "dab_parser.h"
#include "dab_tables.hpp"
#include "output/dab_stream_processor.hpp"
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <map>
#include <memory>

using namespace dvbdab;

struct dvbdab_scanner {
    TsScanner scanner;
};

/* A label as UTF-8 into the C structures: cut at a character boundary, so a
 * multi-byte character is never split (invalid UTF-8 ends up in JSON and
 * config files of the caller) */
static void copy_label(char *dst, const std::string &src)
{
    const size_t room = DVBDAB_LABEL_SIZE - 1;
    size_t n = src.size() < room ? src.size() : room;
    while (n > 0 && n < src.size() && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) {
        n--;
    }
    memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

/* What the FIC says about a service and its ensemble into the C structures */
static void copy_service_info(dvbdab_service_t &out, uint8_t language, uint8_t pty)
{
    snprintf(out.language, sizeof(out.language), "%s", dabLanguageIso639(language));
    out.pty = pty;
}

static void copy_ensemble_info(dvbdab_ensemble_t &out, const DABEnsemble &ens)
{
    out.has_country = ens.has_country ? 1 : 0;
    out.ecc = ens.ecc;
    out.lto_half_hours = ens.lto_half_hours;
    out.international_table = ens.international_table;
}

extern "C" {

dvbdab_scanner_t *dvbdab_scanner_create(void)
{
    try {
        return new dvbdab_scanner();
    } catch (...) {
        return nullptr;
    }
}

void dvbdab_scanner_destroy(dvbdab_scanner_t *scanner)
{
    delete scanner;
}

void dvbdab_scanner_set_timeout(dvbdab_scanner_t *scanner, unsigned int timeout_ms)
{
    if (scanner) {
        try {
            scanner->scanner.setTimeout(timeout_ms);
        } catch (...) {
        }
    }
}

int dvbdab_scanner_feed(dvbdab_scanner_t *scanner, const uint8_t *data, size_t len)
{
    if (!scanner || !data || len == 0) {
        return 1;
    }
    try {
        return scanner->scanner.feed(data, len);
    } catch (...) {
        return 1;   /* an exception must not cross into C: stop scanning */
    }
}

int dvbdab_scanner_is_done(dvbdab_scanner_t *scanner)
{
    if (!scanner) return 1;
    return scanner->scanner.isDone() ? 1 : 0;
}

int dvbdab_scanner_had_traffic(dvbdab_scanner_t *scanner)
{
    if (!scanner) return 0;
    return scanner->scanner.hadTraffic() ? 1 : 0;
}

dvbdab_results_t *dvbdab_scanner_get_results(dvbdab_scanner_t *scanner)
{
    if (!scanner) return nullptr;

    auto results = static_cast<dvbdab_results_t*>(calloc(1, sizeof(dvbdab_results_t)));
    if (!results) return nullptr;

    /* no exception (bad_alloc, length_error) may cross into C */
    try {
    // Get ensembles
    auto ensembles = scanner->scanner.getResults();
    results->ensemble_count = static_cast<int>(ensembles.size());

    if (results->ensemble_count > 0) {
        results->ensembles = static_cast<dvbdab_ensemble_t*>(
            calloc(results->ensemble_count, sizeof(dvbdab_ensemble_t)));
        if (!results->ensembles) {
            dvbdab_results_free(results);
            return nullptr;
        }

        for (int i = 0; i < results->ensemble_count; i++) {
            const auto& ens = ensembles[i];
            auto& out = results->ensembles[i];

            out.eid = ens.eid;
            copy_label(out.label, ens.label);
            out.source_ip = ens.ip;
            out.source_port = ens.port;
            out.source_pid = ens.pid;
            out.service_count = static_cast<int>(ens.services.size());

            // Source type flags
            out.is_etina = ens.is_etina ? 1 : 0;
            out.is_tsni = ens.is_tsni ? 1 : 0;
            if (ens.is_etina) {
                out.etina_padding = ens.etina_info.padding_bytes;
                out.etina_bit_offset = ens.etina_info.sync_bit_offset;
                out.etina_inverted = ens.etina_info.inverted ? 1 : 0;
            }

            if (out.service_count > 0) {
                out.services = static_cast<dvbdab_service_t*>(
                    calloc(out.service_count, sizeof(dvbdab_service_t)));
                if (!out.services) {
                    out.service_count = 0;
                    continue;
                }

                for (int j = 0; j < out.service_count; j++) {
                    const auto& svc = ens.services[j];
                    auto& svc_out = out.services[j];

                    svc_out.sid = svc.sid;
                    copy_label(svc_out.label, svc.label);
                    svc_out.bitrate = svc.bitrate;
                    svc_out.subchannel_id = svc.subchannel_id;
                    svc_out.dabplus = svc.dabplus ? 1 : 0;
                    copy_service_info(svc_out, svc.language, svc.pty);
                }
            }
        }
    }

    // Get ETI-NA results
    auto etina = scanner->scanner.getEtiNaResults();
    results->etina_count = static_cast<int>(etina.size());

    if (results->etina_count > 0) {
        results->etina_streams = static_cast<dvbdab_etina_info_t*>(
            calloc(results->etina_count, sizeof(dvbdab_etina_info_t)));
        if (!results->etina_streams) {
            results->etina_count = 0;
        }

        for (int i = 0; i < results->etina_count; i++) {
            const auto& e = etina[i];
            auto& out = results->etina_streams[i];

            out.pid = e.pid;
            out.padding_bytes = e.padding_bytes;
            out.sync_bit_offset = e.sync_bit_offset;
            out.inverted = e.inverted ? 1 : 0;
        }
    }

    return results;
    } catch (...) {
        dvbdab_results_free(results);
        return nullptr;
    }
}

void dvbdab_results_free(dvbdab_results_t *results)
{
    if (!results) return;

    if (results->ensembles) {
        for (int i = 0; i < results->ensemble_count; i++) {
            free(results->ensembles[i].services);
        }
        free(results->ensembles);
    }

    free(results->etina_streams);
    free(results);
}

} // extern "C" - pause for C++ helpers

/* ============================================================================
 * ETI-NA Streaming Implementation
 * ============================================================================ */

#include "utils/byte_utils.hpp"

// Use TS constants and helpers from dvbdab namespace
using dvbdab::TS_PACKET_SIZE;
using dvbdab::TS_HEADER_SIZE;
using dvbdab::ts_get_pid;
using dvbdab::ts_has_payload;
using dvbdab::ts_has_adaptation;
using dvbdab::ts_payload_start;

// Local helpers not in byte_utils.hpp
static inline bool ts_is_sync(const uint8_t* ts) { return ts[0] == 0x47; }

// TS payload extraction with length output (unique to this file)
static inline const uint8_t* ts_get_payload_with_len(const uint8_t* ts, size_t* payload_len) {
    if (!ts_has_payload(ts)) {
        *payload_len = 0;
        return nullptr;
    }
    size_t offset = TS_HEADER_SIZE;
    if (ts_has_adaptation(ts)) {
        offset += 1 + ts[4];  // AF length byte + AF data
    }
    if (offset >= TS_PACKET_SIZE) {
        *payload_len = 0;
        return nullptr;
    }
    *payload_len = TS_PACKET_SIZE - offset;
    return &ts[offset];
}

// Generic TS packet processor - extracts payloads from matching PID
// Callback signature: void(const uint8_t* payload, size_t payload_len, bool pusi)
// Returns number of bytes consumed from buffer
template<typename Callback>
static size_t process_ts_payloads(std::vector<uint8_t>& ts_buffer, uint16_t target_pid, Callback&& callback) {
    size_t offset = 0;
    while (offset + TS_PACKET_SIZE <= ts_buffer.size()) {
        const uint8_t* ts = ts_buffer.data() + offset;

        // Find sync byte (handle lost sync)
        if (!ts_is_sync(ts)) {
            offset++;
            continue;
        }

        if (ts_get_pid(ts) != target_pid) {
            offset += TS_PACKET_SIZE;
            continue;
        }

        size_t payload_len;
        const uint8_t* payload = ts_get_payload_with_len(ts, &payload_len);
        if (!payload || payload_len == 0) {
            offset += TS_PACKET_SIZE;
            continue;
        }

        callback(payload, payload_len, ts_payload_start(ts));
        offset += TS_PACKET_SIZE;
    }
    return offset;
}

// Helper to clean up processed data from buffer
static void ts_buffer_consume(std::vector<uint8_t>& ts_buffer, size_t consumed) {
    if (consumed > 0) {
        ts_buffer.erase(ts_buffer.begin(), ts_buffer.begin() + consumed);
    }
}

/* ============================================================================
 * Unified DAB Streaming Implementation
 * ============================================================================ */

#include "ensemble_manager.hpp"
#include "parsers/udp_extractor.hpp"

struct dvbdab_streamer {
    // Configuration
    dvbdab_streamer_config_t config;

    // Output callback
    dvbdab_ts_output_cb output_cb;
    void* output_opaque;

    // ETI-NA modular pipeline state
    EtinaPipelineState etina_pipeline;
    bool etina_detected{false};  // True once pipeline is producing ETI frames
    int etina_bad_frames{0};     // frames with a wrong header in a row
    bool etina_resync{false};    // search the E1 sync anew after this feed
    uint64_t etina_resyncs{0};   // how often that was done

    // Partial TS packet buffer for ETI-NA/TSNI (handles unaligned input chunks)
    std::vector<uint8_t> ts_buffer;

    // TSNI (TS NI V.11) state
    std::vector<uint8_t> tsni_frame_buffer;  // Frame accumulation buffer
    bool tsni_detected{false};  // True once TSNI is producing ETI frames
    static constexpr size_t TSNI_FRAME_SIZE = 6140;  // ETI-NI frame size

    // UDP extraction (IPv4)
    std::unique_ptr<UdpExtractor> udp_extractor;

    // DAB parsing - EnsembleManager for all formats (IPv4/ETI-NA/TSNI)
    std::unique_ptr<EnsembleManager> manager;
    StreamKey stream_key{};   // the stream whose frames go out (set with its first frame)

    // Unified stream processor (audio + EPG + TS muxing)
    std::unique_ptr<DabStreamProcessor> processor;

    // State
    bool processor_initialized;
    bool basic_ready;
    bool complete;
    bool auto_start_all;  // Auto-start all services when ensemble ready

    // The output PIDs the user takes (dvbdab_streamer_set_wanted_pids), for
    // a processor made after it: all, or these
    bool wanted_all{true};
    std::vector<uint16_t> wanted_pids;

    // Logos of the services (dvbdab_streamer_set_logo_callback)
    dvbdab_logo_cb logo_cb{nullptr};
    void* logo_opaque{nullptr};

    // Debug counters (per-streamer)
    int ts_output_count{0};
    size_t ts_output_bytes{0};

    // Cached ensemble for get_ensemble
    DABEnsemble cached_ensemble;

    // The announcements the processor has (their revision; none told yet: -1)
    int64_t announcement_revision{-1};
};

// Add the services of the ensemble the processor does not have yet
static void add_missing_services(dvbdab_streamer* s, const DABEnsemble& ensemble) {
    // Use subchannel_id for deterministic PID allocation
    for (const auto& svc : ensemble.services) {
        if (s->processor->hasService(static_cast<uint16_t>(svc.sid))) continue;
        TsService cs;
        cs.sid = static_cast<uint16_t>(svc.sid);
        cs.pmt_pid = 0x0100 + svc.subchannel_id;
        cs.audio_pid = 0x1000 + svc.subchannel_id;
        cs.rds_pid = 0x1100 + svc.subchannel_id;
        cs.latm_pid = 0x1200 + svc.subchannel_id;   // (used with DVBDAB_AAC_LC_AND_LATM only)
        cs.name = svc.label;
        cs.provider = ensemble.label;
        cs.dabplus = svc.dabplus;
        cs.subchannel_id = svc.subchannel_id;
        cs.bitrate = svc.bitrate;
        cs.language = dabLanguageIso639(svc.language);
        cs.content = dabPtyToDvbContent(svc.pty, ensemble.international_table);
        cs.announcement_support = svc.announcement_support;
        cs.announcement_clusters = svc.announcement_clusters;
        cs.xpad_spi_type = svc.xpad_spi_type;
        cs.rds_pty = rdsPty(svc.pty, ensemble.international_table);
        // Estimate sample rate based on codec and bitrate
        // DAB (MP2) at low bitrates typically uses 24kHz (MPEG-2 Layer II)
        // DAB+ (AAC) typically uses 48kHz or 32kHz
        // Note: actual PTS calculation parses sample rate from frame headers
        if (svc.dabplus) {
            cs.sample_rate = 48000;  // DAB+ typically 48kHz
        } else {
            cs.sample_rate = (svc.bitrate <= 80) ? 24000 : 48000;  // DAB MP2
        }

        s->processor->addService(cs);
    }
}

// Helper to configure processor from ensemble
static void setup_processor_from_ensemble(dvbdab_streamer* s, const DABEnsemble& ensemble) {
    if (s->processor_initialized || !s->processor) return;

    // Use config EID if provided, otherwise use discovered EID
    uint16_t eid = (s->config.eid != 0) ? s->config.eid : ensemble.eid;
    s->processor->setEnsemble(eid, ensemble.label, ensemble.label);

    add_missing_services(s, ensemble);

    s->processor_initialized = true;
}

// Forward declaration
static int internal_start_all_services(dvbdab_streamer* s);
static void auto_start_services_if_ready(dvbdab_streamer* s);

// The ensemble is not what the processor was set up from any more: at
// "complete" (services whose FIG 0/2 came late, the labels) and with every
// change after it. Services that left go; one that is on another subchannel
// or has another codec or bitrate now goes and comes again (its PIDs follow
// the subchannel) and is started again if it was; new ones come; names
// follow. The PAT, PMT and SDT get new versions with it.
static void sync_processor_services(dvbdab_streamer* s, const DABEnsemble& ensemble) {
    if (!s->processor || !s->processor_initialized) return;

    std::vector<uint8_t> restart;
    const std::vector<TsService> have = s->processor->getServices();
    for (const auto& old : have) {
        const DABService* now = nullptr;
        for (const auto& svc : ensemble.services) {
            if (static_cast<uint16_t>(svc.sid) == old.sid) {
                now = &svc;
                break;
            }
        }
        if (now && now->subchannel_id == old.subchannel_id && now->dabplus == old.dabplus &&
            now->bitrate == old.bitrate) {
            continue;
        }
        bool started = s->processor->isStarted(old.subchannel_id);
        s->processor->removeService(old.sid);
        if (now && started) restart.push_back(static_cast<uint8_t>(now->subchannel_id));
    }

    add_missing_services(s, ensemble);

    uint16_t eid = (s->config.eid != 0) ? s->config.eid : ensemble.eid;
    s->processor->setEnsemble(eid, ensemble.label, ensemble.label);
    for (const auto& svc : ensemble.services) {
        s->processor->updateServiceLabel(static_cast<uint16_t>(svc.sid), svc.label);
        s->processor->updateServiceInfo(static_cast<uint16_t>(svc.sid), dabLanguageIso639(svc.language),
                                        dabPtyToDvbContent(svc.pty, ensemble.international_table));
        s->processor->updateServiceAnnouncements(static_cast<uint16_t>(svc.sid), svc.announcement_support,
                                                 svc.announcement_clusters);
        s->processor->updateServiceXpadSpi(static_cast<uint16_t>(svc.sid), svc.xpad_spi_type);
        s->processor->updateServicePty(static_cast<uint16_t>(svc.sid), rdsPty(svc.pty, ensemble.international_table));
    }

    for (uint8_t subch : restart) s->processor->startService(subch);
    auto_start_services_if_ready(s);
}

// Called when processor is ready and auto_start_all is set
static void auto_start_services_if_ready(dvbdab_streamer* s) {
    if (!s->processor_initialized || !s->auto_start_all) return;
    // Start all services if not yet started
    internal_start_all_services(s);
}

// Shared ETI frame processing - used by all input formats (ETI-NA, IPv4, TSNI)
// All formats produce ETI frames that are processed identically here
// Called via eti_callback from EnsembleManager
static void process_eti_frame(dvbdab_streamer* s, const StreamKey& key, const uint8_t* eti_ni, size_t len,
                              uint64_t invalid_scids, uint64_t damaged_scids) {
    if (!s->processor_initialized || !s->processor) return;
    // the time of the ensemble, for the TDT
    int64_t utc_ms;
    s->stream_key = key;
    if (s->manager && s->manager->getUtc(key, utc_ms)) s->processor->setUtc(utc_ms);
    // the announcements on air (TA in the RDS of the services), when they changed
    uint32_t ann_revision;
    if (s->manager && s->manager->getAnnouncements(key, ann_revision, nullptr) &&
        static_cast<int64_t>(ann_revision) != s->announcement_revision) {
        std::vector<DABAnnouncement> list;
        s->manager->getAnnouncements(key, ann_revision, &list);
        s->announcement_revision = ann_revision;
        s->processor->setAnnouncements(list);
    }
    // Feed to unified processor - handles audio + EPG + TS muxing; the
    // subchannels in invalid_scids did not come in this frame, those in
    // damaged_scids came with errors
    s->processor->feedEtiFrame(eti_ni, len, invalid_scids, damaged_scids);
}

extern "C" { // Resume C API

#define DVBDAB_STR_(x) #x
#define DVBDAB_STR(x) DVBDAB_STR_(x)

unsigned int dvbdab_version(void)
{
    return DVBDAB_VERSION_MAJOR << 16 | DVBDAB_VERSION_MINOR << 8 | DVBDAB_VERSION_PATCH;
}

const char *dvbdab_version_string(void)
{
    return DVBDAB_STR(DVBDAB_VERSION_MAJOR) "." DVBDAB_STR(DVBDAB_VERSION_MINOR) "." DVBDAB_STR(DVBDAB_VERSION_PATCH);
}

int dvbdab_streamer_get_stats(dvbdab_streamer_t *streamer, dvbdab_stats_t *stats, size_t size)
{
    if (!streamer || !stats || size == 0) return -1;
    try {
        dvbdab_stats_t st;
        memset(&st, 0, sizeof(st));
        if (streamer->manager) {
            st.eti_bad_frames = streamer->manager->getEtiBadHeaders();
            st.eti_bad_data = streamer->manager->getEtiBadData();
            st.edi_partial_frames = streamer->manager->getPartialFrames(streamer->stream_key);
        }
        st.etina_resyncs = streamer->etina_resyncs;
        if (streamer->processor) {
            st.eti_frames = streamer->processor->getEtiFrameCount();
            st.eti_frames_lost = streamer->processor->getEtiFramesLost();
            st.ts_packets = streamer->processor->getTsPacketCount();
            for (const auto& svc : streamer->processor->getServices()) {
                st.services++;
                if (streamer->processor->isStarted(svc.subchannel_id)) st.services_started++;
            }
        }
        memcpy(stats, &st, size < sizeof(st) ? size : sizeof(st));
        return 0;
    } catch (...) {
        return -1;
    }
}

int dvbdab_streamer_get_service_stats(dvbdab_streamer_t *streamer, int subchannel_id,
                                       dvbdab_service_stats_t *stats, size_t size)
{
    if (!streamer || !stats || size == 0 || !streamer->processor || subchannel_id < 0 || subchannel_id > 63) return -1;
    try {
        DabStreamProcessor::ServiceStats in;
        if (!streamer->processor->getServiceStats(static_cast<uint8_t>(subchannel_id), in)) return -1;
        dvbdab_service_stats_t st;
        memset(&st, 0, sizeof(st));
        st.frames = in.frames;
        st.audio_units = in.audio_units;
        st.audio_units_lost = in.audio_units_lost;
        st.crc_errors = in.crc_errors;
        st.sync_losses = in.sync_losses;
        st.transcode_errors = in.transcode_errors;
        st.silent_units = in.silent_units;
        st.labels = in.labels;
        st.pad_crc_errors = in.pad_crc_errors;
        st.dabplus = in.dabplus ? 1 : 0;
        st.output = in.output;
        st.started = in.started ? 1 : 0;
        st.transcoding = in.transcoding ? 1 : 0;
        st.rs_corrected = in.rs_corrected;
        st.rs_failed = in.rs_failed;
        st.headers_repaired = in.headers_repaired;
        memcpy(stats, &st, size < sizeof(st) ? size : sizeof(st));
        return 0;
    } catch (...) {
        return -1;
    }
}

int dvbdab_streamer_get_time(dvbdab_streamer_t *streamer, int64_t *utc_ms)
{
    if (!streamer || !utc_ms || !streamer->manager) return 0;
    try {
        int64_t ms;
        if (!streamer->manager->getUtc(streamer->stream_key, ms)) return 0;
        *utc_ms = ms;
        return 1;
    } catch (...) {
        return 0;
    }
}

int dvbdab_aac_transcode(void)
{
    return AacTranscoder::available() ? 1 : 0;
}

dvbdab_streamer_t *dvbdab_streamer_create(const dvbdab_streamer_config_t *config)
{
    if (!config) return nullptr;

    try {
        auto s = new dvbdab_streamer();
        s->config = *config;
        s->output_cb = nullptr;
        s->output_opaque = nullptr;
        s->processor_initialized = false;
        s->basic_ready = false;
        s->complete = false;
        s->auto_start_all = false;

        switch (config->format) {
        case DVBDAB_FORMAT_ETI_NA:
            // ETI-NA: TS -> etina_pipeline -> ETI-NI -> EnsembleManager -> audio
            // Uses same EnsembleManager path as IPv4 for FIC parsing and callbacks
            s->manager = std::make_unique<EnsembleManager>();

            // Set ensemble callbacks - for ETI-NA the key is (pid, 0)
            s->manager->setBasicReadyCallback([s](const StreamKey& key, const DABEnsemble& ens) {
                // ETI-NA key: ip=pid, port=0
                if (key.ip == static_cast<uint32_t>(s->config.pid) && key.port == 0) {
                    s->cached_ensemble = ens;
                    s->basic_ready = true;
                    if (s->processor) {
                        setup_processor_from_ensemble(s, ens);
                        auto_start_services_if_ready(s);
                    }
                }
            });

            s->manager->setCompleteCallback([s](const StreamKey& key, const DABEnsemble& ens) {
                if (key.ip == static_cast<uint32_t>(s->config.pid) && key.port == 0) {
                    s->cached_ensemble = ens;
                    s->complete = true;
                    sync_processor_services(s, ens);
                }
            });

            s->manager->setChangedCallback([s](const StreamKey& key, const DABEnsemble& ens) {
                if (key.ip == static_cast<uint32_t>(s->config.pid) && key.port == 0) {
                    s->cached_ensemble = ens;
                    sync_processor_services(s, ens);
                }
            });

            // ETI callback from EnsembleManager -> shared ETI processing for audio
            s->manager->setEtiCheckedCallback([s](const StreamKey& key, const uint8_t* data, size_t len, uint16_t,
                                          uint64_t invalid_scids, uint64_t damaged_scids) {
                if (key.ip != static_cast<uint32_t>(s->config.pid) || key.port != 0) return;
                process_eti_frame(s, key, data, len, invalid_scids, damaged_scids);
            });
            break;

        case DVBDAB_FORMAT_IPV4:
            // the IPv4 packets the caller took out of their encapsulation
            // (MPE, GSE) -> UDP -> EnsembleManager -> ETI
            s->manager = std::make_unique<EnsembleManager>();

            // Create UDP extractor. With a filter only its stream gets parsed:
            // a GSE stream (an MPE PID) can carry several ensembles.
            s->udp_extractor = std::make_unique<UdpExtractor>(
                [s](uint32_t ip, uint16_t port, const uint8_t* payload, size_t len) {
                    if (s->config.filter_ip &&
                        (ip != s->config.filter_ip || port != s->config.filter_port))
                        return;
                    s->manager->processUdp(ip, port, payload, len);
                });

            // Set ensemble callbacks
            s->manager->setBasicReadyCallback([s](const StreamKey& key, const DABEnsemble& ens) {
                if (key.ip == s->config.filter_ip && key.port == s->config.filter_port) {
                    s->cached_ensemble = ens;
                    s->basic_ready = true;
                    if (s->processor) {
                        setup_processor_from_ensemble(s, ens);
                        auto_start_services_if_ready(s);
                    }
                }
            });

            s->manager->setCompleteCallback([s](const StreamKey& key, const DABEnsemble& ens) {
                if (key.ip == s->config.filter_ip && key.port == s->config.filter_port) {
                    s->cached_ensemble = ens;
                    s->complete = true;
                    sync_processor_services(s, ens);
                }
            });

            s->manager->setChangedCallback([s](const StreamKey& key, const DABEnsemble& ens) {
                if (key.ip == s->config.filter_ip && key.port == s->config.filter_port) {
                    s->cached_ensemble = ens;
                    sync_processor_services(s, ens);
                }
            });

            // ETI callback from EnsembleManager -> shared ETI processing
            s->manager->setEtiCheckedCallback([s](const StreamKey& key, const uint8_t* data, size_t len, uint16_t,
                                          uint64_t invalid_scids, uint64_t damaged_scids) {
                if (key.ip != s->config.filter_ip || key.port != s->config.filter_port) return;
                process_eti_frame(s, key, data, len, invalid_scids, damaged_scids);
            });
            break;

        case DVBDAB_FORMAT_TSNI:
            // TSNI: TS -> parse sections with incrementing table_id -> ETI-NI -> EnsembleManager -> audio
            // Similar to ETI-NA but with different encapsulation (PUSI + pointer + sequence byte)
            s->manager = std::make_unique<EnsembleManager>();
            s->tsni_frame_buffer.reserve(s->TSNI_FRAME_SIZE + 188);

            // Set ensemble callbacks - for TSNI the key is (pid, 0) like ETI-NA
            s->manager->setBasicReadyCallback([s](const StreamKey& key, const DABEnsemble& ens) {
                if (key.ip == static_cast<uint32_t>(s->config.pid) && key.port == 0) {
                    s->cached_ensemble = ens;
                    s->basic_ready = true;
                    if (s->processor) {
                        setup_processor_from_ensemble(s, ens);
                        auto_start_services_if_ready(s);
                    }
                }
            });

            s->manager->setCompleteCallback([s](const StreamKey& key, const DABEnsemble& ens) {
                if (key.ip == static_cast<uint32_t>(s->config.pid) && key.port == 0) {
                    s->cached_ensemble = ens;
                    s->complete = true;
                    sync_processor_services(s, ens);
                }
            });

            s->manager->setChangedCallback([s](const StreamKey& key, const DABEnsemble& ens) {
                if (key.ip == static_cast<uint32_t>(s->config.pid) && key.port == 0) {
                    s->cached_ensemble = ens;
                    sync_processor_services(s, ens);
                }
            });

            // ETI callback from EnsembleManager -> shared ETI processing for audio
            s->manager->setEtiCheckedCallback([s](const StreamKey& key, const uint8_t* data, size_t len, uint16_t,
                                          uint64_t invalid_scids, uint64_t damaged_scids) {
                if (key.ip != static_cast<uint32_t>(s->config.pid) || key.port != 0) return;
                process_eti_frame(s, key, data, len, invalid_scids, damaged_scids);
            });
            break;

        default:
            delete s;
            return nullptr;
        }

        return s;
    } catch (...) {
        return nullptr;
    }
}

void dvbdab_streamer_destroy(dvbdab_streamer_t *streamer)
{
    delete streamer;
}

// the logos of the processor go to the callback of the user, when there is one
static void set_processor_logo_callback(dvbdab_streamer* s) {
    if (!s->processor) return;
    if (!s->logo_cb) {
        s->processor->setLogoCallback(nullptr);
        return;
    }
    s->processor->setLogoCallback([s](const DabStreamProcessor::ServiceLogo& l) {
        if (!s->logo_cb) return;
        dvbdab_logo_t logo;
        memset(&logo, 0, sizeof(logo));
        logo.sid = l.sid;
        logo.mime_type = l.mime_type;
        logo.width = l.width;
        logo.height = l.height;
        logo.data = l.data;
        logo.len = l.len;
        s->logo_cb(s->logo_opaque, &logo);
    });
}

void dvbdab_streamer_set_logo_callback(dvbdab_streamer_t *streamer, dvbdab_logo_cb callback, void *opaque)
{
    if (!streamer) return;
    streamer->logo_cb = callback;
    streamer->logo_opaque = opaque;
    set_processor_logo_callback(streamer);
}

void dvbdab_streamer_set_output(dvbdab_streamer_t *streamer,
                                 dvbdab_ts_output_cb callback, void *opaque)
{
    if (!streamer) return;

    streamer->output_cb = callback;
    streamer->output_opaque = opaque;

    if (!streamer->processor) {
        try {
            streamer->processor = std::make_unique<DabStreamProcessor>();
            streamer->processor->setAacOutput(streamer->config.aac_output);
            if (!streamer->wanted_all)
                streamer->processor->setWantedPids(streamer->wanted_pids.data(),
                                                   static_cast<int>(streamer->wanted_pids.size()));
            streamer->processor->setOutput([streamer](const uint8_t* data, size_t len) {
                streamer->ts_output_count++;
                streamer->ts_output_bytes += len;
                if (streamer->output_cb) {
                    streamer->output_cb(streamer->output_opaque, data, len);
                }
            });
            set_processor_logo_callback(streamer);
            // an ensemble that was ready before there was an output: set up now
            if (streamer->basic_ready) {
                setup_processor_from_ensemble(streamer, streamer->cached_ensemble);
                auto_start_services_if_ready(streamer);
            }
        } catch (...) {
            streamer->processor.reset();
            streamer->processor_initialized = false;
        }
    }
}

int dvbdab_streamer_feed(dvbdab_streamer_t *streamer, const uint8_t *data, size_t len)
{
    if (!streamer || !data || len == 0) return -1;

    /* no exception (bad_alloc, length_error) may cross into C */
    try {
    switch (streamer->config.format) {
    case DVBDAB_FORMAT_ETI_NA: {
        streamer->ts_buffer.insert(streamer->ts_buffer.end(), data, data + len);

        size_t consumed = process_ts_payloads(streamer->ts_buffer, streamer->config.pid,
            [streamer](const uint8_t* payload, size_t payload_len, bool /*pusi*/) {
                // Feed to modular pipeline, get ETI frames via callback
                etina_feed_payload(streamer->etina_pipeline, payload, payload_len,
                    [streamer](const uint8_t* eti_ni, size_t len) {
                        if (!streamer->manager) return;
                        streamer->etina_detected = true;
                        // Frames with a wrong header one after the other:
                        // the E1 frames are out of step (a TS packet was
                        // lost, 172 bytes of them). Search the sync anew.
                        int r = streamer->manager->processEtiFrame(streamer->config.pid, eti_ni, len);
                        if (r == 1) {
                            if (++streamer->etina_bad_frames >= 8) streamer->etina_resync = true;
                        } else {
                            streamer->etina_bad_frames = 0;
                        }
                    });
            });

        ts_buffer_consume(streamer->ts_buffer, consumed);
        if (streamer->etina_resync) {
            LOG_DEBUG(STREAM, "ETI-NA: frames out of step, the sync is searched anew");
            streamer->etina_pipeline = EtinaPipelineState{};
            streamer->etina_bad_frames = 0;
            streamer->etina_resync = false;
            streamer->etina_resyncs++;
        }
        break;
    }

    case DVBDAB_FORMAT_IPV4:
        if (!streamer->udp_extractor) return -1;
        streamer->udp_extractor->process(data, len);
        break;

    case DVBDAB_FORMAT_TSNI: {
        // TSNI: TS NI V.11 format - ETI-NI frames with incrementing sequence byte (0x69-0x9A)
        if (!streamer->manager) return -1;

        streamer->ts_buffer.insert(streamer->ts_buffer.end(), data, data + len);

        size_t consumed = process_ts_payloads(streamer->ts_buffer, streamer->config.pid,
            [streamer](const uint8_t* payload, size_t payload_len, bool pusi) {
                if (pusi && payload_len > 1) {
                    // Frame boundary - output previous frame if we have data
                    if (streamer->tsni_frame_buffer.size() >= 4) {
                        uint8_t seq_byte = streamer->tsni_frame_buffer[0];
                        std::vector<uint8_t> frame;
                        frame.reserve(streamer->TSNI_FRAME_SIZE);

                        // ETI-NI sync: ff 07 3a b6 (even) or ff f8 c5 49 (odd)
                        if (seq_byte % 2 == 0) {
                            frame.insert(frame.end(), {0xff, 0x07, 0x3a, 0xb6});
                        } else {
                            frame.insert(frame.end(), {0xff, 0xf8, 0xc5, 0x49});
                        }
                        frame.insert(frame.end(), streamer->tsni_frame_buffer.begin(),
                                     streamer->tsni_frame_buffer.end());

                        if (frame.size() < streamer->TSNI_FRAME_SIZE) {
                            frame.resize(streamer->TSNI_FRAME_SIZE, 0x55);
                        }

                        streamer->tsni_detected = true;
                        streamer->manager->processEtiFrame(streamer->config.pid, frame.data(), frame.size());
                    }

                    // Start new frame - skip pointer_field (byte 0)
                    streamer->tsni_frame_buffer.clear();
                    streamer->tsni_frame_buffer.insert(streamer->tsni_frame_buffer.end(),
                                                       payload + 1, payload + payload_len);
                } else if (!streamer->tsni_frame_buffer.empty()) {
                    // Continuation - append payload to frame buffer; a frame is
                    // TSNI_FRAME_SIZE bytes, a stream that never starts a new
                    // one (no PUSI) must not grow it without bound
                    if (streamer->tsni_frame_buffer.size() + payload_len >
                        2 * streamer->TSNI_FRAME_SIZE) {
                        streamer->tsni_frame_buffer.clear();
                        return;
                    }
                    streamer->tsni_frame_buffer.insert(streamer->tsni_frame_buffer.end(),
                                                       payload, payload + payload_len);
                }
            });

        ts_buffer_consume(streamer->ts_buffer, consumed);
        break;
    }
    }

    return 0;
    } catch (...) {
        /* what was being worked on is dropped: kept, it would be fed again
         * with the next call and grow with every call that fails */
        streamer->ts_buffer.clear();
        streamer->tsni_frame_buffer.clear();
        return -1;
    }
}

int dvbdab_streamer_is_ready(dvbdab_streamer_t *streamer)
{
    if (!streamer) return 0;
    return streamer->complete ? 1 : 0;
}

int dvbdab_streamer_is_basic_ready(dvbdab_streamer_t *streamer)
{
    if (!streamer) return 0;
    return streamer->basic_ready ? 1 : 0;
}

dvbdab_ensemble_t *dvbdab_streamer_get_ensemble(dvbdab_streamer_t *streamer)
{
    if (!streamer || streamer->cached_ensemble.services.empty()) return nullptr;

    auto result = static_cast<dvbdab_ensemble_t*>(calloc(1, sizeof(dvbdab_ensemble_t)));
    if (!result) return nullptr;

    try {
    const auto& ens = streamer->cached_ensemble;
    result->eid = ens.eid;
    copy_label(result->label, ens.label);
    result->source_ip = streamer->config.filter_ip;
    result->source_port = streamer->config.filter_port;
    result->source_pid = streamer->config.pid;
    result->service_count = static_cast<int>(ens.services.size());
    result->is_etina = (streamer->config.format == DVBDAB_FORMAT_ETI_NA) ? 1 : 0;
    copy_ensemble_info(*result, ens);
    result->is_gse = 0;  /* the caller knows (IPv4 from GSE or MPE) */

    if (result->service_count > 0) {
        result->services = static_cast<dvbdab_service_t*>(
            calloc(result->service_count, sizeof(dvbdab_service_t)));
        if (!result->services) {
            free(result);
            return nullptr;
        }

        for (int i = 0; i < result->service_count; i++) {
            const auto& svc = ens.services[i];
            auto& out = result->services[i];

            out.sid = svc.sid;
            copy_label(out.label, svc.label);
            out.bitrate = svc.bitrate;
            out.subchannel_id = svc.subchannel_id;
            out.dabplus = svc.dabplus ? 1 : 0;
            copy_service_info(out, svc.language, svc.pty);
        }
    }

    return result;
    } catch (...) {
        dvbdab_streamer_free_ensemble(result);
        return nullptr;
    }
}

void dvbdab_streamer_free_ensemble(dvbdab_ensemble_t *ensemble)
{
    if (!ensemble) return;
    free(ensemble->services);
    free(ensemble);
}

dvbdab_ensemble_t *dvbdab_streamer_get_all_ensembles(dvbdab_streamer_t *streamer,
                                                       int *count)
{
    if (!streamer || !count || !streamer->manager) {
        if (count) *count = 0;
        return nullptr;
    }

    dvbdab_ensemble_t *result = nullptr;

    try {
    auto all_ensembles = streamer->manager->getAllEnsembles();
    *count = static_cast<int>(all_ensembles.size());

    if (*count == 0) return nullptr;

    result = static_cast<dvbdab_ensemble_t*>(
        calloc(*count, sizeof(dvbdab_ensemble_t)));
    if (!result) {
        *count = 0;
        return nullptr;
    }

    int idx = 0;
    for (const auto& [key, ens] : all_ensembles) {
        auto& out = result[idx++];

        out.eid = ens.eid;
        copy_label(out.label, ens.label);
        out.source_ip = key.ip;       /* Actual discovered IP from key */
        out.source_port = key.port;   /* Actual discovered port from key */
        out.source_pid = 0;           /* the caller knows */
        out.service_count = static_cast<int>(ens.services.size());
        out.is_gse = 0;               /* the caller knows (IPv4 from GSE or MPE) */
        out.is_etina = 0;
        copy_ensemble_info(out, ens);

        if (out.service_count > 0) {
            out.services = static_cast<dvbdab_service_t*>(
                calloc(out.service_count, sizeof(dvbdab_service_t)));
            if (!out.services) {
                out.service_count = 0;
                continue;
            }

            for (int j = 0; j < out.service_count; j++) {
                const auto& svc = ens.services[j];
                auto& svc_out = out.services[j];

                svc_out.sid = svc.sid;
                copy_label(svc_out.label, svc.label);
                svc_out.bitrate = svc.bitrate;
                svc_out.subchannel_id = svc.subchannel_id;
                svc_out.dabplus = svc.dabplus ? 1 : 0;
                copy_service_info(svc_out, svc.language, svc.pty);
            }
        }
    }

    return result;
    } catch (...) {
        dvbdab_streamer_free_all_ensembles(result, *count);
        *count = 0;
        return nullptr;
    }
}

void dvbdab_streamer_free_all_ensembles(dvbdab_ensemble_t *ensembles, int count)
{
    if (!ensembles) return;
    for (int i = 0; i < count; i++) {
        free(ensembles[i].services);
    }
    free(ensembles);
}

int dvbdab_streamer_start_service(dvbdab_streamer_t *streamer, uint8_t subchannel_id)
{
    if (!streamer || !streamer->processor) return -1;
    if (!streamer->processor->hasSubchannel(subchannel_id)) return -1;
    try {
        streamer->processor->startService(subchannel_id);
    } catch (...) {
        return -1;
    }
    return 0;
}

int dvbdab_streamer_stop_service(dvbdab_streamer_t *streamer, uint8_t subchannel_id)
{
    if (!streamer || !streamer->processor) return -1;
    try {
        streamer->processor->stopService(subchannel_id);
    } catch (...) {
        return -1;
    }
    return 0;
}

int dvbdab_streamer_set_wanted_pids(dvbdab_streamer_t *streamer,
                                    const uint16_t *pids, int count)
{
    if (!streamer || (count > 0 && !pids)) return -1;
    try {
        streamer->wanted_all = count < 0;
        streamer->wanted_pids.assign(pids, pids + (count > 0 ? count : 0));
        if (streamer->processor)
            streamer->processor->setWantedPids(streamer->wanted_pids.data(),
                                               streamer->wanted_all ? -1 : static_cast<int>(streamer->wanted_pids.size()));
    } catch (...) {
        return -1;
    }
    return 0;
}

} // extern "C" - pause for C++ helper

// Internal function to start all services (called when ensemble is ready)
static int internal_start_all_services(dvbdab_streamer* s) {
    if (!s) return -1;

    int count = 0;
    for (const auto& svc : s->cached_ensemble.services) {
        if (dvbdab_streamer_start_service(s, svc.subchannel_id) == 0) {
            count++;
        }
    }

    return count;
}

extern "C" {

int dvbdab_streamer_start_all(dvbdab_streamer_t *streamer)
{
    if (!streamer) return -1;

    // Set flag to auto-start when ensemble becomes ready
    streamer->auto_start_all = true;

    // If ensemble already ready, start now
    try {
        if (!streamer->cached_ensemble.services.empty()) {
            return internal_start_all_services(streamer);
        }
    } catch (...) {
        return -1;
    }

    return 0;  // Will start later when ensemble is ready
}

} // extern "C"
