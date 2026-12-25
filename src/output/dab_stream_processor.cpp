#include "dab_stream_processor.hpp"
#include "pad_decoder.hpp"
#include "../dab_tables.hpp"
#include "../logging.h"
#include <algorithm>
#include <cctype>
#include <sstream>

namespace dvbdab {

namespace {

constexpr uint8_t XPAD_MOT = 12;   // the X-PAD application type for MOT (EN 300 401, table 27)

// What the MOT decoders of an X-PAD may hold: a slide has a few hundred KB at
// most, and the guide of a station is much smaller than that of an ensemble
constexpr size_t MAX_SLIDES = 1024 * 1024;
constexpr size_t MAX_XPAD_GUIDE = 2 * 1024 * 1024;

} // namespace

DabStreamProcessor::DabStreamProcessor() : logos_([this](uint16_t sid) { return findService(sid) != nullptr; }) {
    ehb_parser_.setScheduleCallback([this](const ServiceSchedule& schedule) {
        onScheduleParsed(schedule);
    });
}

EpgSchedule DabStreamProcessor::convertSchedule(const ServiceSchedule& schedule) {
    EpgSchedule epg_schedule;
    epg_schedule.service_id = schedule.service_id;
    epg_schedule.service_name = schedule.service_name;
    epg_schedule.last_update = time(nullptr);
    epg_schedule.language = schedule.language;
    epg_schedule.scope_start = schedule.scope_start;
    epg_schedule.scope_end = schedule.scope_end;

    for (const auto& event : schedule.events) {
        EpgProgramme prog;
        prog.short_id = std::to_string(event.event_id);
        prog.name = event.title;
        prog.description = event.description;
        prog.start_time = event.start_time;
        prog.duration_seconds = static_cast<int>(event.duration_seconds);
        prog.open_end = event.duration_seconds >= EpgEvent::OPEN_END;
        epg_schedule.programmes.push_back(prog);
    }
    return epg_schedule;
}

void DabStreamProcessor::onScheduleParsed(const ServiceSchedule& schedule) {
    epg_schedule_count_++;

    // Call external callback if set (for gap tracking etc.)
    if (external_schedule_callback_) {
        external_schedule_callback_(schedule);
    }

    muxer_.updateSchedule(schedule.service_id, convertSchedule(schedule));
}

void DabStreamProcessor::setEnsemble(uint16_t eid, const std::string& name, const std::string& provider) {
    muxer_.setEnsemble(eid, name, provider);
}

void DabStreamProcessor::setEnsembleId(uint8_t ecc, uint16_t eid) {
    if (ecc == ecc_ && eid == eid_) return;
    ecc_ = ecc;
    eid_ = eid;
    ehb_parser_.setEnsemble(ecc, eid);
    files_read_.clear();   // (which services of this ensemble they are about may have changed)
    logos_.setEnsemble(ecc, eid);
}

void DabStreamProcessor::setAacOutput(int mode) {
    latm_copy_ = mode == 3;
    if (mode == 3) mode = 2;   // the audio as with 2, the AUs as they came next to it
    if (mode == 2 && !AacTranscoder::available()) {
        // said once per streamer: the audio then plays too slow on players
        // that take the 960 samples of an AU for 1024
        LOG_WARN(MUXER, "DAB+ transcoding was asked for and is not there (the library was built without it, "
                 "or another libavcodec is linked): the audio goes out as ADTS");
        mode = 0;
    }
    aac_output_ = mode;
}

const uint16_t* DabStreamProcessor::firstService(uint8_t subchannel_id) const {
    auto it = subchannels_.find(subchannel_id);
    return it == subchannels_.end() ? nullptr : &it->second.sids.front();
}

const TsService* DabStreamProcessor::findService(uint16_t sid) const {
    for (const auto& s : services_) {
        if (s.sid == sid) return &s;
    }
    return nullptr;
}

void DabStreamProcessor::setWantedPids(const uint16_t* pids, int count) {
    std::set<uint16_t> had;
    for (const auto& svc : services_) {
        if (isRdsWanted(svc)) had.insert(svc.sid);
    }
    wanted_all_ = count < 0;
    wanted_pids_.clear();
    for (int i = 0; i < count; i++) wanted_pids_.insert(pids[i]);
    // the slides that come while nobody takes a service are not kept: the
    // one of before would be on when someone does again
    for (const auto& svc : services_) {
        if (had.count(svc.sid) && !isRdsWanted(svc)) muxer_.dropSlide(svc.sid);
    }
    if (aac_output_ != 2) return;
    for (auto& [id, sub] : subchannels_) {
        if (!sub.dabplus) continue;
        const TsService& svc = *findService(sub.sids.front());   // (the PIDs are those of the subchannel)
        bool want = isWanted(svc);
        if (want && !sub.transcoder) {
            makeTranscoder(id, svc.bitrate);
        } else if (!want && sub.transcoder) {
            sub.transcoder.reset();
            muxer_.dropAudio(svc.sid, false);  // what waited for a PES is of then, not of the next start
            LOG_DEBUG(DABPLUS, "transcoder of service 0x" << std::hex << svc.sid << std::dec
                      << " stopped: its PIDs are not wanted");
        }
    }
}

bool DabStreamProcessor::isWanted(const TsService& svc) const {
    return wanted_all_ || wanted_pids_.count(svc.pmt_pid) != 0 || wanted_pids_.count(svc.audio_pid) != 0 ||
           (svc.latm_pid && wanted_pids_.count(svc.latm_pid) != 0);
}

bool DabStreamProcessor::isRdsWanted(const TsService& svc) const {
    return isWanted(svc) || (svc.rds_pid && wanted_pids_.count(svc.rds_pid) != 0);
}

// a transcoder for a DAB+ subchannel: its output goes to the muxer
void DabStreamProcessor::makeTranscoder(uint8_t subchannel_id, int bitrate) {
    subchannels_[subchannel_id].transcoder = std::make_unique<AacTranscoder>(bitrate,
        [this, subchannel_id](const uint8_t* data, size_t len, int64_t pts) {
            if (const uint16_t* sid = firstService(subchannel_id)) muxer_.feedAudioFrame(*sid, data, len, pts);
        });
}

// What the PMT says of the AAC audio of a subchannel: as its superframes
// say it, or AAC-LC when it is transcoded (how many channels the decoder
// then puts out is not said)
void DabStreamProcessor::noteAacParams(uint8_t subchannel_id, const DabPlusParams& p) {
    AacSignalling a = aac_output_ == 2 ? AacSignalling{AAC_PROFILE_LC_L2, 0}
                                       : dabPlusAacSignalling(p.sbr_flag, p.ps_flag, p.aac_channel_mode);
    Subchannel& sub = subchannels_[subchannel_id];
    const int told = a.profile << 8 | a.type;
    if (sub.aac_told == told) return;
    sub.aac_told = told;
    for (auto& s : services_) {
        if (s.subchannel_id != subchannel_id) continue;
        s.aac_profile = a.profile;
        s.aac_type = a.type;
        muxer_.updateAudioInfo(s.sid, a.profile, a.type);
    }
}

void DabStreamProcessor::addService(const TsService& service) {
    TsService svc = service;
    svc.latm = aac_output_ == 1 && svc.dabplus;
    if (!latm_copy_ || !svc.dabplus) svc.latm_pid = 0;
    Subchannel& sub = subchannels_[svc.subchannel_id];
    sub.sids.push_back(svc.sid);
    if (sub.aac_told >= 0) {   // another service on it runs: known already
        svc.aac_profile = static_cast<uint8_t>(sub.aac_told >> 8);
        svc.aac_type = static_cast<uint8_t>(sub.aac_told);
    }
    services_.push_back(svc);
    muxer_.addService(svc);
    updateRds();
    logos_.serviceAdded();
    files_read_.clear();   // (what they say about this service was left out so far)
    data_subchannels_.erase(svc.subchannel_id);
}

void DabStreamProcessor::removeService(uint16_t sid) {
    if (const TsService* svc = findService(sid)) {
        const uint8_t subch = svc->subchannel_id;
        services_.erase(services_.begin() + (svc - services_.data()));
        auto& sids = subchannels_[subch].sids;
        sids.erase(std::find(sids.begin(), sids.end(), sid));
        if (sids.empty()) subchannels_.erase(subch);
        else attachXpadSpi(subch);   // (it goes on for the others)
    }
    muxer_.removeService(sid);
    updateRds();   // (its RDS stream may belong to another service now)
}

bool DabStreamProcessor::isStarted(uint8_t subchannel_id) const {
    auto it = subchannels_.find(subchannel_id);
    return it != subchannels_.end() && it->second.started();
}

bool DabStreamProcessor::getServiceStats(uint8_t subchannel_id, ServiceStats& st) const {
    auto found = subchannels_.find(subchannel_id);
    if (found == subchannels_.end()) return false;
    const Subchannel& sub = found->second;
    const TsService* svc = findService(sub.sids.front());

    st = ServiceStats{};
    st.dabplus = svc->dabplus;
    st.started = sub.started();
    st.output = !svc->dabplus ? 0 : aac_output_ == 1 ? 2 : aac_output_ == 2 ? 3 : 1;
    if (svc->dabplus && svc->latm_pid) st.output = aac_output_ == 2 ? 4 : 5;
    if (sub.dabplus) {
        const DabPlusDecoder& d = *sub.dabplus;
        st.frames = d.getFrameCount();
        st.audio_units = d.getAuCount();
        st.audio_units_lost = d.getAusLost();
        st.crc_errors = d.getCrcErrors();
        st.sync_losses = d.getSyncLosses();
        st.labels = d.getLabelCount();
        st.pad_crc_errors = d.getPadCrcErrors();
        st.rs_corrected = d.getRsCorrected();
        st.rs_failed = d.getRsFailed();
        st.headers_repaired = d.getHeadersRepaired();
    }
    if (sub.mp2) {
        const DabMp2Decoder& d = *sub.mp2;
        st.frames = d.getFrameCount();
        st.audio_units = d.getMp2FrameCount();
        st.sync_losses = d.getSyncErrors();
        st.labels = d.getLabelCount();
        st.pad_crc_errors = d.getPadCrcErrors();
    }
    if (sub.transcoder) {
        st.transcoding = true;
        st.transcode_errors = sub.transcoder->getDecodeErrors();
        st.silent_units = sub.transcoder->getSilentAus();
    }
    return true;
}

void DabStreamProcessor::startService(uint8_t subchannel_id) {
    auto found = subchannels_.find(subchannel_id);
    if (found == subchannels_.end()) return;
    Subchannel& sub = found->second;
    const TsService& svc = *findService(sub.sids.front());

    if (svc.dabplus && !sub.dabplus) startDabPlus(subchannel_id, sub, svc);
    else if (!svc.dabplus && !sub.mp2) startMp2(subchannel_id, sub, svc);
    attachXpadSpi(subchannel_id);
}

void DabStreamProcessor::startDabPlus(uint8_t subchannel_id, Subchannel& sub, const TsService& svc) {
    auto decoder = std::make_unique<DabPlusDecoder>(svc.bitrate);
    DabPlusDecoder* dec = decoder.get();

    dec->setLatm(aac_output_ == 1);
    if (aac_output_ == 2 && isWanted(svc)) makeTranscoder(subchannel_id, svc.bitrate);
    dec->setTimedCallback([this, subchannel_id, dec](const uint8_t* data, size_t len, int64_t au_slot) {
        audio_frame_count_++;
        if (len < 7) return;
        noteAacParams(subchannel_id, dec->getParams());

        // decoded and encoded again while the service is wanted
        // (its output goes to the muxer); else not put out, but the
        // tables go on with its time line (the real one, that of
        // the transcoders)
        if (aac_output_ == 2) {
            AacTranscoder* t = subchannels_[subchannel_id].transcoder.get();
            if (t) t->feed(data, len, au_slot, dec->getParams());
            else if (const uint16_t* sid = firstService(subchannel_id))
                muxer_.tick(*sid, 90000 + au_slot * dec->getRealAuDuration90k());
            return;
        }

        // The AU slot on the time line of the subchannel: lost AUs
        // leave a gap. A slot lasts an AU: 960 samples (LATM) or the
        // 1024 the ADTS headers stand for.
        if (const uint16_t* sid = firstService(subchannel_id))
            muxer_.feedAudioFrame(*sid, data, len, 90000 + au_slot * dec->getAuDuration90k());
    });

    // the AUs as they came, in LATM, on the second audio PID of the
    // service: always, wanted or not (no transcoding to save there)
    if (svc.latm_pid) {
        dec->setLatmCallback([this, subchannel_id, dec](const uint8_t* data, size_t len, int64_t au_slot) {
            if (const uint16_t* sid = firstService(subchannel_id))
                muxer_.feedLatmFrame(*sid, data, len, 90000 + au_slot * dec->getRealAuDuration90k());
        });
    }
    attachPad(subchannel_id, *dec);
    sub.dabplus = std::move(decoder);
}

void DabStreamProcessor::startMp2(uint8_t subchannel_id, Subchannel& sub, const TsService& svc) {
    auto decoder = std::make_unique<DabMp2Decoder>(svc.bitrate);

    decoder->setTimedCallback([this, subchannel_id](const uint8_t* data, size_t len, int64_t time90k) {
        audio_frame_count_++;
        if (len < 4) return;
        // The time the frame began at on the time line of the
        // subchannel (as the AU slots of DAB+): lost frames leave a
        // gap, whatever the length of an MPEG frame
        if (const uint16_t* sid = firstService(subchannel_id))
            muxer_.feedAudioFrame(*sid, data, len, 90000 + time90k);
    });
    attachPad(subchannel_id, *decoder);
    sub.mp2 = std::move(decoder);
}

// The label, its DL Plus tags and the slides from the X-PAD of a subchannel
template <typename Decoder>
void DabStreamProcessor::attachPad(uint8_t subchannel_id, Decoder& dec) {
    dec.setDLSCallback([this, subchannel_id](const std::string& text) { onLabel(subchannel_id, text); });
    dec.setDLPlusCallback([this, subchannel_id](const std::string& text, const std::vector<DLPlusTag>& tags) {
        onDLPlus(subchannel_id, text, tags);
    });
    if (auto cb = makeSlides(subchannel_id)) dec.setMotDataGroupCallback(std::move(cb));
}

// the dynamic label of a service: as RDS RadioText with its audio
void DabStreamProcessor::onLabel(uint8_t subchannel_id, const std::string& text) {
    auto it = subchannels_.find(subchannel_id);
    if (it == subchannels_.end()) return;
    const uint16_t sid = it->second.sids.front();
    if (text != it->second.last_label) {
        it->second.last_label = text;
        LOG_DEBUG(DABPLUS, "dynamic label of service 0x" << std::hex << sid << std::dec << ": \"" << text << "\"");
    }
    muxer_.setRadioText(sid, text);
}

void DabStreamProcessor::onDLPlus(uint8_t subchannel_id, const std::string& text,
                                  const std::vector<DLPlusTag>& tags) {
    auto it = subchannels_.find(subchannel_id);
    if (it == subchannels_.end()) return;
    const uint16_t sid = it->second.sids.front();
    std::ostringstream o;
    for (const auto& t : tags) {
        if (t.content_type == DLPlusContentType::DUMMY) o << " no tags";
        else o << " " << dlPlusContentTypeToString(t.content_type) << "=\"" << t.extract(text) << "\"";
    }
    if (o.str() != it->second.last_dlplus) {
        it->second.last_dlplus = o.str();
        LOG_DEBUG(DABPLUS, "DL Plus of service 0x" << std::hex << sid << std::dec << ":" << o.str());
    }
    // with the RadioText of the label, as RT+
    std::vector<std::array<uint8_t, 3>> plain;
    for (const auto& t : tags) {
        plain.push_back({static_cast<uint8_t>(t.content_type), t.start_marker, t.length_marker});
    }
    muxer_.setRadioTextPlus(sid, text, plain, !tags.empty() && tags[0].item_toggle,
                            !tags.empty() && tags[0].item_running);
}

// The slideshow of an audio service: the MOT data groups of its X-PAD go
// through a MOT decoder of their own, which is what gets them; none: nobody
// wants them (they go into the RDS stream of the service, or to the callback)
std::function<void(const uint8_t*, size_t)> DabStreamProcessor::makeSlides(uint8_t subchannel_id) {
    Subchannel& sub = subchannels_[subchannel_id];
    if (!findService(sub.sids.front())->rds_pid && !slide_callback_) return nullptr;
    sub.slides = std::make_unique<PacketDecoder>(MAX_SLIDES);
    PacketDecoder* m = sub.slides.get();
    m->setMotCallback([this, subchannel_id](uint16_t tid, const MOTHeaderInfo& hdr, const uint8_t* data, size_t len) {
        onSlide(subchannel_id, tid, hdr, data, len);
    });
    return [m](const uint8_t* data, size_t len) { m->feedDataGroup(data, len); };
}

void DabStreamProcessor::onSlide(uint8_t subchannel_id, uint16_t tid, const MOTHeaderInfo& hdr, const uint8_t* data,
                                 size_t len) {
    const uint16_t* sid = firstService(subchannel_id);
    if (!sid) return;
    ServiceSlide slide{};
    slide.sid = *sid;
    slide.name = hdr.content_name.c_str();
    slide.data = data;
    slide.len = len;
    slide.mime_type = imageFileInfo(data, len, slide.width, slide.height);
    if (!slide.mime_type) return;   // a slide is a JPEG or PNG (TS 101 499)
    LOG_DEBUG(MOT, "slide of service 0x" << std::hex << *sid << " (object 0x" << tid << std::dec << "): \""
              << hdr.content_name << "\", " << slide.mime_type << " " << slide.width << "x" << slide.height << ", "
              << len << " bytes");
    // into the RDS stream of the service, when someone takes the service
    const TsService& svc = *findService(*sid);
    if (svc.rds_pid && isRdsWanted(svc)) muxer_.setSlide(svc.sid, data, len);
    if (slide_callback_) slide_callback_(slide);
}

void DabStreamProcessor::stopService(uint8_t subchannel_id) {
    auto it = subchannels_.find(subchannel_id);
    if (it == subchannels_.end()) return;
    Subchannel stopped;
    stopped.sids = it->second.sids;
    it->second = std::move(stopped);
    muxer_.dropAudio(it->second.sids.front(), true);
}

void DabStreamProcessor::updateServiceAnnouncements(uint16_t sid, uint16_t support,
                                                    const std::vector<uint8_t>& clusters) {
    bool changed = false;
    for (auto& s : services_) {
        if (s.sid != sid || (s.announcement_support == support && s.announcement_clusters == clusters)) continue;
        s.announcement_support = support;
        s.announcement_clusters = clusters;
        changed = true;
    }
    if (changed) updateRds();
}

void DabStreamProcessor::setAnnouncements(const std::vector<DABAnnouncement>& list) {
    announcements_ = list;
    updateRds();
}

// What RDS can only say once per programme: the programme type, and the traffic
// announcements. (The muxer sends those of the first of the services that share
// a subchannel, and only when they are new.)
//
// Traffic announcements (EN 300 401 clause 8.1.6; TS 101 756 table 14: ASu
// and ASw bit 1, road traffic flash) as RDS TP and TA: TP - the service may
// be interrupted by them (FIG 0/18) or carries one now; TA - its audio
// carries one now (FIG 0/19 names its subchannel). A service that one in
// its cluster may interrupt, carried by another service, has the PI of that
// one with TA(ON) (EON, group 14B): a receiver can switch over for it.
void DabStreamProcessor::updateRds() {
    constexpr uint16_t ROAD_TRAFFIC = 1u << 1;
    for (const auto& svc : services_) {
        bool ta = false;
        std::set<uint16_t> other;
        for (const auto& a : announcements_) {
            if (!(a.types & ROAD_TRAFFIC)) continue;
            if (a.subchannel_id == svc.subchannel_id) {
                ta = true;
                continue;
            }
            if (!(svc.announcement_support & ROAD_TRAFFIC)) continue;
            const auto& cl = svc.announcement_clusters;
            if (std::find(cl.begin(), cl.end(), a.cluster) == cl.end()) continue;
            for (const auto& carrier : services_) {
                if (carrier.subchannel_id == a.subchannel_id) other.insert(carrier.sid);
            }
        }
        bool tp = (svc.announcement_support & ROAD_TRAFFIC) || ta;
        muxer_.setTraffic(svc.sid, tp, ta);
        if (ta) other.clear();   // (it carries one itself)
        muxer_.setOtherTraffic(svc.sid, other);
        muxer_.setProgrammeType(svc.sid, svc.rds_pty);
    }
}

void DabStreamProcessor::updateServicePty(uint16_t sid, uint8_t pty) {
    bool changed = false;
    for (auto& s : services_) {
        if (s.sid != sid || s.rds_pty == pty) continue;
        s.rds_pty = pty;
        changed = true;
    }
    if (changed) updateRds();
}

void DabStreamProcessor::updateServiceXpadSpi(uint16_t sid, uint8_t type) {
    for (auto& s : services_) {
        if (s.sid != sid || s.xpad_spi_type == type) continue;
        s.xpad_spi_type = type;
        attachXpadSpi(s.subchannel_id);
    }
}

// The programme guide in the X-PAD of an audio service that is started: its
// data groups go through a MOT decoder of their own to the programme guide. If
// it uses the application type for MOT, there is no slideshow: its slides
// would be the logos of the guide.
void DabStreamProcessor::attachXpadSpi(uint8_t subchannel_id) {
    auto it = subchannels_.find(subchannel_id);
    if (it == subchannels_.end() || !it->second.started()) return;
    Subchannel& sub = it->second;
    uint8_t type = 0;   // of the first of its services that has one
    for (uint16_t sid : sub.sids) {
        if (!type) type = findService(sid)->xpad_spi_type;
    }
    if (type == sub.guide_type) return;
    auto set = [&](uint8_t t, std::function<void(const uint8_t*, size_t)> cb) {
        if (t == XPAD_MOT) {
            if (sub.dabplus) sub.dabplus->setMotDataGroupCallback(std::move(cb));
            else sub.mp2->setMotDataGroupCallback(std::move(cb));
        } else {
            if (sub.dabplus) sub.dabplus->setAppDataGroupCallback(t, std::move(cb));
            else sub.mp2->setAppDataGroupCallback(t, std::move(cb));
        }
    };
    if (sub.guide_type) set(sub.guide_type, sub.guide_type == XPAD_MOT ? makeSlides(subchannel_id) : nullptr);
    sub.guide.reset();
    sub.guide_type = type;
    if (!type) return;
    sub.guide = std::make_unique<PacketDecoder>(MAX_XPAD_GUIDE);
    uint32_t source = 0x100u + subchannel_id;
    sub.guide->setMotCallback([this, source](uint16_t tid, const MOTHeaderInfo& hdr, const uint8_t* data, size_t len) {
        onMotObject(source, tid, hdr, data, len);
    });
    PacketDecoder* m = sub.guide.get();
    set(type, [m](const uint8_t* data, size_t len) { m->feedDataGroup(data, len); });
    if (type == XPAD_MOT) sub.slides.reset();
}

void DabStreamProcessor::startAllServices() {
    for (const auto& svc : services_) {
        startService(svc.subchannel_id);   // (once for services that share it)
    }
}

void DabStreamProcessor::updateServiceLabel(uint16_t sid, const std::string& name) {
    muxer_.updateServiceLabel(sid, name);
}

void DabStreamProcessor::updateServiceInfo(uint16_t sid, const std::string& language, uint8_t content) {
    for (auto& s : services_) {
        if (s.sid == sid) {
            s.language = language;
            s.content = content;
        }
    }
    muxer_.updateServiceInfo(sid, language, content);
}

// A complete object of a MOT carousel: a file of the programme guide, or an
// image, which may be the logo of a service
void DabStreamProcessor::onMotObject(uint16_t tid, const MOTHeaderInfo& hdr, const uint8_t* file_data,
                                     size_t file_len) {
    onMotObject(0, tid, hdr, file_data, file_len);
}

void DabStreamProcessor::onMotObject(uint32_t source, uint16_t tid, const MOTHeaderInfo& hdr,
                                     const uint8_t* file_data, size_t file_len) {
    const uint32_t carousel = source << 10 | hdr.packet_address;
    const uint64_t key = static_cast<uint64_t>(carousel) << 16 | tid;
    // every object once (by its carousel and transport id), to see what a data service carries
    if (mot_objects_seen_.size() < 4096 && mot_objects_seen_.insert(key).second) {
        LOG_DEBUG(MOT, "object 0x" << std::hex << tid << " of carousel 0x" << carousel << std::dec << ": \""
                  << hdr.content_name
                  << "\", content type " << static_cast<int>(hdr.content_type) << "/"
                  << static_cast<int>(hdr.content_subtype) << ", " << file_len << " bytes");
    }

    // The files of the programme guide (SPI, ETSI TS 102 371) have a content type
    // of their own, with subtype 0 for service information and subtype 1 for
    // programme information. Objects for the advanced profile only add details to
    // those of the basic profile, and make no sense without them.
    constexpr uint8_t IMAGE = 2, GUIDE = 7, BASIC_PROFILE = 1;
    if (hdr.content_type == GUIDE && !hdr.isForProfile(BASIC_PROFILE)) return;
    if (hdr.content_type == IMAGE) {
        logos_.image(carousel, hdr.content_name, file_data, file_len);
    } else if (hdr.content_type == GUIDE && hdr.content_subtype == 0) {
        logos_.serviceInformation(carousel, hdr.content_name.empty() ? std::to_string(tid) : hdr.content_name,
                                  file_data, file_len);
    } else if (hdr.content_type == GUIDE ? hdr.content_subtype == 1 : hdr.content_name.find(".EHB") != std::string::npos) {
        // The carousel repeats each file all the time. It is only read again if it has
        // changed, because the same transport id may come with new contents.
        uint32_t h = 2166136261u;
        for (unsigned char ch : hdr.content_name) h = (h ^ ch) * 16777619u;
        for (size_t i = 0; i < file_len; i++) h = (h ^ file_data[i]) * 16777619u;
        if (files_read_.size() >= 4096) files_read_.clear();
        const auto [seen, is_new] = files_read_.emplace(key, h);
        if (!is_new && seen->second == h) return;
        seen->second = h;
        ehb_parser_.parse(hdr, file_data, file_len);
    }
}

// The decoder of a data subchannel, or nullptr if there are too many of them
DabStreamProcessor::DataSubchannel* DabStreamProcessor::dataSubchannel(uint8_t scid) {
    auto it = data_subchannels_.find(scid);
    if (it == data_subchannels_.end()) {
        if (data_subchannels_.size() >= MAX_DATA_SUBCHANNELS) {
            for (auto other = data_subchannels_.begin(); other != data_subchannels_.end();) {
                if (frame_no_ - other->second.last_frame > DATA_GONE_FRAMES) other = data_subchannels_.erase(other);
                else ++other;
            }
            if (data_subchannels_.size() >= MAX_DATA_SUBCHANNELS) return nullptr;
        }
        it = data_subchannels_.emplace(std::piecewise_construct, std::forward_as_tuple(scid), std::forward_as_tuple()).first;
        it->second.decoder.setMotCallback([this, scid](uint16_t tid, const MOTHeaderInfo& hdr, const uint8_t* file_data,
                                                       size_t file_len) {
            onMotObject(1u + scid, tid, hdr, file_data, file_len);
        });
    }
    it->second.last_frame = frame_no_;
    return &it->second;
}

void DabStreamProcessor::feedEtiFrame(const uint8_t* eti_ni, size_t len) {
    feedEtiFrame(eti_ni, len, 0);
}

void DabStreamProcessor::feedEtiFrame(const uint8_t* eti_ni, size_t len, uint64_t invalid_scids) {
    feedEtiFrame(eti_ni, len, invalid_scids, 0);
}

void DabStreamProcessor::feedEtiFrame(const uint8_t* eti_ni, size_t len, uint64_t invalid_scids,
                                      uint64_t damaged_scids) {
    if (len < 12) return;

    // FCT (0..249): the frame number, a gap is a lost frame. The same FCT
    // again is the same frame again, and one a few numbers back is a frame that
    // comes late because the network changed the order of the AF packets: the
    // audio has gone on without it. A larger step back is taken for a gap of up
    // to six seconds, because after a loss of that length it looks the same.
    constexpr int LATE_FRAMES = 8;
    int fct = eti_ni[4];
    if (fct >= 250) {
        frame_no_++;
    } else if (last_fct_ >= 0) {
        int d = (fct - last_fct_ + 250) % 250;
        if (d == 0 || d >= 250 - LATE_FRAMES) return;
        frame_no_ += d;
        eti_frames_lost_ += static_cast<size_t>(d - 1);
    }
    if (fct < 250) last_fct_ = fct;
    eti_frame_count_++;

    // Parse ETI frame header
    uint8_t nst = eti_ni[5] & 0x7F;
    uint8_t ficf = (eti_ni[5] >> 7) & 0x01;
    uint16_t fp_mid_fl = (eti_ni[6] << 8) | eti_ni[7];
    uint8_t mid = (fp_mid_fl >> 11) & 0x03;

    size_t header_size = 4 + 4 + nst * 4 + 4;
    size_t fic_size = 0;
    if (ficf) {
        // EN 300 799: the FIC of a frame is 24 words, in mode III 32
        fic_size = mid == 3 ? 128 : 96;
    }

    size_t stream_offset = header_size + fic_size;

    for (uint8_t i = 0; i < nst && i < 64; i++) {
        size_t stc_pos = 8 + i * 4;
        if (stc_pos + 4 > len) break;

        uint8_t scid = (eti_ni[stc_pos] >> 2) & 0x3F;
        uint16_t stl = ((eti_ni[stc_pos + 2] & 0x03) << 8) | eti_ni[stc_pos + 3];
        size_t stream_size = stl * 8;

        if (stream_offset + stream_size > len) break;

        const uint8_t* stream = eti_ni + stream_offset;
        stream_offset += stream_size;

        // Not in this frame: lost for its decoder
        if ((invalid_scids >> scid) & 1) continue;

        auto found = subchannels_.find(scid);
        if (found == subchannels_.end()) {
            // A subchannel that no audio service uses may carry the packets of a
            // data service. Each has a checksum, so it does not matter if others
            // are damaged.
            if (DataSubchannel* d = dataSubchannel(scid)) d->decoder.feedSubchannelData(stream, stream_size);
            continue;
        }
        Subchannel& sub = found->second;
        if (sub.dabplus) {
            // (this decoder checks its superframes and corrects wrong bytes by itself)
            sub.dabplus->feedFrame(stream, stream_size, frame_no_);
        } else if (sub.mp2 && !((damaged_scids >> scid) & 1)) {
            // Nothing would reveal a wrong byte in it, so damaged data counts as
            // lost. After lost frames, the part of an MPEG frame that is buffered
            // is dropped; the time of the next one follows from the frame it begins
            // in.
            if (sub.mp2_last_frame >= 0 && frame_no_ - sub.mp2_last_frame > 1) sub.mp2->resync();
            sub.mp2_last_frame = frame_no_;
            sub.mp2->feedFrame(stream, stream_size, frame_no_);
        }
    }
}

} // namespace dvbdab
