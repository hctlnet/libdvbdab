#include "dab_stream_processor.hpp"
#include "pad_decoder.hpp"
#include "../dab_tables.hpp"
#include "../logging.h"
#include <algorithm>
#include <cctype>
#include <sstream>

namespace dvbdab {

DabStreamProcessor::DabStreamProcessor() {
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

    for (const auto& event : schedule.events) {
        EpgProgramme prog;
        prog.short_id = std::to_string(event.event_id);
        prog.name = event.title;
        prog.description = event.description;
        prog.start_time = event.start_time;
        prog.duration_seconds = event.duration_seconds;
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

    EpgSchedule epg_schedule = convertSchedule(schedule);

    if (muxer_configured_) {
        muxer_.updateSchedule(schedule.service_id, epg_schedule);
    } else {
        // Buffer for later - merge events if we already have data for this service
        auto& existing = early_schedules_[schedule.service_id];
        if (existing.programmes.empty()) {
            existing = epg_schedule;
        } else {
            // Append new events
            for (const auto& prog : epg_schedule.programmes) {
                existing.programmes.push_back(prog);
            }
        }
    }
}

void DabStreamProcessor::setEnsemble(uint16_t eid, const std::string& name, const std::string& provider) {
    muxer_.setEnsemble(eid, name, provider);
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

void DabStreamProcessor::setWantedPids(const uint16_t* pids, int count) {
    wanted_all_ = count < 0;
    wanted_pids_.clear();
    for (int i = 0; i < count; i++) wanted_pids_.insert(pids[i]);
    if (aac_output_ != 2) return;
    for (const auto& svc : services_) {
        if (!svc.dabplus || dabplus_decoders_.count(svc.subchannel_id) == 0) continue;
        bool want = isWanted(svc);
        bool has = transcoders_.count(svc.subchannel_id) != 0;
        if (want && !has) {
            makeTranscoder(svc);
        } else if (!want && has) {
            transcoders_.erase(svc.subchannel_id);
            muxer_.dropAudio(svc.sid);  // what waited for a PES is of then, not of the next start
            LOG_DEBUG(DABPLUS, "transcoder of service 0x" << std::hex << svc.sid << std::dec
                      << " stopped: its PIDs are not wanted");
        }
    }
}

bool DabStreamProcessor::isWanted(const TsService& svc) const {
    return wanted_all_ || wanted_pids_.count(svc.pmt_pid) != 0 || wanted_pids_.count(svc.audio_pid) != 0 ||
           (svc.latm_pid && wanted_pids_.count(svc.latm_pid) != 0);
}

// a transcoder for a DAB+ service: its output goes to the muxer
void DabStreamProcessor::makeTranscoder(const TsService& svc) {
    uint8_t subchannel_id = svc.subchannel_id;
    transcoders_[subchannel_id] = std::make_unique<AacTranscoder>(svc.bitrate,
        [this, subchannel_id](const uint8_t* data, size_t len, int64_t pts) {
            auto it = subch_to_sid_.find(subchannel_id);
            if (it != subch_to_sid_.end()) {
                muxer_.feedAudioFrame(it->second, data, len, pts);
            }
        });
}

// What the PMT says of the AAC audio of a subchannel: as its superframes
// say it, or AAC-LC when it is transcoded (how many channels the decoder
// then puts out is not said)
void DabStreamProcessor::noteAacParams(uint8_t subchannel_id, const DabPlusParams& p) {
    AacSignalling a = aac_output_ == 2 ? AacSignalling{AAC_PROFILE_LC_L2, 0}
                                       : dabPlusAacSignalling(p.sbr_flag, p.ps_flag, p.aac_channel_mode);
    uint16_t said = static_cast<uint16_t>((a.profile << 8) | a.type);
    auto known = aac_said_.find(subchannel_id);
    if (known != aac_said_.end() && known->second == said) return;
    auto sid = subch_to_sid_.find(subchannel_id);
    if (sid == subch_to_sid_.end()) return;
    aac_said_[subchannel_id] = said;
    for (auto& s : services_) {
        if (s.sid == sid->second) {
            s.aac_profile = a.profile;
            s.aac_type = a.type;
        }
    }
    muxer_.updateAudioInfo(sid->second, a.profile, a.type);
}

void DabStreamProcessor::addService(const TsService& service) {
    TsService svc = service;
    svc.latm = aac_output_ == 1 && svc.dabplus;
    if (!latm_copy_ || !svc.dabplus) svc.latm_pid = 0;
    services_.push_back(svc);
    subch_to_sid_[svc.subchannel_id] = svc.sid;
    muxer_.addService(svc);
    muxer_.setProgrammeType(svc.sid, svc.rds_pty);
    updateTraffic();
    // its logos, when they came before it
    std::set<std::string> urls;
    for (const auto& r : logo_refs_) {
        if (r.second.sid == svc.sid) urls.insert(r.first);
    }
    for (const auto& url : urls) tellLogos(url);
}

static uint32_t fnv1a(const uint8_t* data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) h = (h ^ data[i]) * 16777619u;
    return h;
}

// An image object of the carousel: kept (the service information that names
// it may come later), and told for the services it is a logo of
void DabStreamProcessor::onLogoImage(const std::string& name, const uint8_t* data, size_t len) {
    int w = 0, h = 0;
    if (!logo_callback_ || name.empty() || len > MAX_LOGO_FILE || !imageFileInfo(data, len, w, h)) return;
    uint32_t hash = fnv1a(data, len);
    auto it = logo_objects_.find(name);
    if (it != logo_objects_.end()) {
        if (it->second.hash == hash && it->second.data.size() == len) return;   // the carousel came round
        logo_bytes_ -= it->second.data.size();
        logo_objects_.erase(it);
    }
    if (logo_objects_.size() >= MAX_LOGO_OBJECTS || logo_bytes_ + len > MAX_LOGO_BYTES) return;
    logo_objects_[name] = LogoObject{std::vector<uint8_t>(data, data + len), hash};
    logo_bytes_ += len;
    tellLogos(name);
}

// The service information of the programme guide: which image is a logo of
// which service
void DabStreamProcessor::onServiceInformation(const uint8_t* data, size_t len) {
    if (!logo_callback_) return;
    uint32_t hash = fnv1a(data, len);
    if (si_seen_ && hash == si_hash_) return;
    SpiServiceInfo si;
    if (!parseSpiServiceInformation(data, len, si)) return;
    si_seen_ = true;
    si_hash_ = hash;
    logo_refs_.clear();
    std::set<std::string> urls;
    for (const auto& l : si.logos) {
        if (l.sid > 0xFFFF) continue;   // a data service: none of the TS
        logo_refs_.emplace(l.url, l);
        urls.insert(l.url);
    }
    LOG_DEBUG(MOT, "service information: " << si.logos.size() << " logos of services");
    for (const auto& url : urls) tellLogos(url);
}

// The image `url` to the services it is a logo of, when it is there and
// was not told to them as it is now
void DabStreamProcessor::tellLogos(const std::string& url) {
    auto obj = logo_objects_.find(url);
    if (obj == logo_objects_.end() || !logo_callback_) return;
    auto range = logo_refs_.equal_range(url);
    for (auto r = range.first; r != range.second; ++r) {
        uint16_t sid = static_cast<uint16_t>(r->second.sid);
        bool ours = false;
        for (const auto& s : services_) ours = ours || s.sid == sid;
        if (!ours) continue;
        auto key = std::make_pair(sid, url);
        auto told = logos_told_.find(key);
        if (told != logos_told_.end() && told->second == obj->second.hash) continue;
        if (logos_told_.size() >= 8192) logos_told_.clear();
        logos_told_[key] = obj->second.hash;
        ServiceLogo logo{};
        logo.sid = sid;
        logo.data = obj->second.data.data();
        logo.len = obj->second.data.size();
        logo.mime_type = imageFileInfo(logo.data, logo.len, logo.width, logo.height);
        if (!logo.width || !logo.height) {
            // not from the image: as the service information says it, or
            // the size its type of logo has
            logo.width = r->second.width;
            logo.height = r->second.height;
            if ((!logo.width || !logo.height) && (r->second.type == 4 || r->second.type == 6)) {
                logo.width = r->second.type == 4 ? 32 : 112;
                logo.height = 32;
            }
        }
        LOG_DEBUG(MOT, "logo of service 0x" << std::hex << sid << std::dec << ": \"" << url << "\", "
                  << logo.width << "x" << logo.height << ", " << logo.len << " bytes");
        logo_callback_(logo);
    }
}

void DabStreamProcessor::removeService(uint16_t sid) {
    for (auto it = services_.begin(); it != services_.end(); ++it) {
        if (it->sid != sid) continue;
        uint8_t subch = it->subchannel_id;
        stopService(subch);
        subch_to_sid_.erase(subch);
        last_dls_.erase(subch);
        last_dlplus_.erase(subch);
        services_.erase(it);
        break;
    }
    muxer_.removeService(sid);
}

bool DabStreamProcessor::isStarted(uint8_t subchannel_id) const {
    return dabplus_decoders_.count(subchannel_id) != 0 || mp2_decoders_.count(subchannel_id) != 0;
}

bool DabStreamProcessor::getServiceStats(uint8_t subchannel_id, ServiceStats& st) const {
    const TsService* svc = nullptr;
    for (const auto& s : services_) {
        if (s.subchannel_id == subchannel_id) svc = &s;
    }
    if (!svc) return false;

    st = ServiceStats{};
    st.dabplus = svc->dabplus;
    st.started = isStarted(subchannel_id);
    st.output = !svc->dabplus ? 0 : aac_output_ == 1 ? 2 : aac_output_ == 2 ? 3 : 1;
    if (svc->dabplus && svc->latm_pid) st.output = aac_output_ == 2 ? 4 : 5;
    if (auto it = dabplus_decoders_.find(subchannel_id); it != dabplus_decoders_.end()) {
        const DabPlusDecoder& d = *it->second;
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
    if (auto it = mp2_decoders_.find(subchannel_id); it != mp2_decoders_.end()) {
        const DabMp2Decoder& d = *it->second;
        st.frames = d.getFrameCount();
        st.audio_units = d.getMp2FrameCount();
        st.sync_losses = d.getSyncErrors();
        st.labels = d.getLabelCount();
        st.pad_crc_errors = d.getPadCrcErrors();
    }
    if (auto it = transcoders_.find(subchannel_id); it != transcoders_.end() && it->second) {
        st.transcoding = true;
        st.transcode_errors = it->second->getDecodeErrors();
        st.silent_units = it->second->getSilentAus();
    }
    return true;
}

void DabStreamProcessor::startService(uint8_t subchannel_id) {
    const TsService* svc = nullptr;
    for (const auto& s : services_) {
        if (s.subchannel_id == subchannel_id) {
            svc = &s;
            break;
        }
    }
    if (!svc) return;

    if (svc->dabplus) {
        if (dabplus_decoders_.find(subchannel_id) == dabplus_decoders_.end()) {
            auto decoder = std::make_unique<DabPlusDecoder>(svc->bitrate);

            decoder->setLatm(aac_output_ == 1);
            DabPlusDecoder* dec = decoder.get();
            if (aac_output_ == 2 && isWanted(*svc)) makeTranscoder(*svc);
            decoder->setTimedCallback([this, subchannel_id, dec](const uint8_t* data, size_t len, int64_t au_slot) {
                audio_frame_count_++;
                if (len < 7) return;
                noteAacParams(subchannel_id, dec->getParams());

                // decoded and encoded again while the service is wanted
                // (its output goes to the muxer); else not put out, but the
                // tables go on with its time line (the real one, that of
                // the transcoders)
                if (aac_output_ == 2) {
                    auto t = transcoders_.find(subchannel_id);
                    if (t != transcoders_.end()) {
                        t->second->feed(data, len, au_slot, dec->getParams());
                    } else {
                        muxer_.tick(90000 + au_slot * dec->getRealAuDuration90k());
                    }
                    return;
                }

                auto it = subch_to_sid_.find(subchannel_id);
                if (it == subch_to_sid_.end()) return;

                // The AU slot on the time line of the subchannel: lost AUs
                // leave a gap. A slot lasts an AU: 960 samples (LATM) or the
                // 1024 the ADTS headers stand for.
                int64_t pts = 90000 + au_slot * dec->getAuDuration90k();

                muxer_.feedAudioFrame(it->second, data, len, pts);
            });

            // the AUs as they came, in LATM, on the second audio PID of the
            // service: always, wanted or not (no transcoding to save there)
            if (svc->latm_pid) {
                decoder->setLatmCallback([this, subchannel_id, dec](const uint8_t* data, size_t len,
                                                                    int64_t au_slot) {
                    auto it = subch_to_sid_.find(subchannel_id);
                    if (it == subch_to_sid_.end()) return;
                    muxer_.feedLatmFrame(it->second, data, len, 90000 + au_slot * dec->getRealAuDuration90k());
                });
            }

            decoder->setDLSCallback([this, subchannel_id](const std::string& text) {
                onLabel(subchannel_id, text);
            });
            decoder->setDLPlusCallback([this, subchannel_id](const std::string& text,
                                                             const std::vector<DLPlusTag>& tags) {
                onDLPlus(subchannel_id, text, tags);
            });

            attachSlides(subchannel_id, [dec](std::function<void(const uint8_t*, size_t)> cb) {
                dec->setMotDataGroupCallback(std::move(cb));
            });
            dabplus_decoders_[subchannel_id] = std::move(decoder);
        }
    } else {
        if (mp2_decoders_.find(subchannel_id) == mp2_decoders_.end()) {
            auto decoder = std::make_unique<DabMp2Decoder>(svc->bitrate);

            decoder->setTimedCallback([this, subchannel_id](const uint8_t* data, size_t len, int64_t time90k) {
                audio_frame_count_++;
                if (len < 4) return;

                auto it = subch_to_sid_.find(subchannel_id);
                if (it == subch_to_sid_.end()) return;

                // The time the frame began at on the time line of the
                // subchannel (as the AU slots of DAB+): lost frames leave a
                // gap, whatever the length of an MPEG frame
                muxer_.feedAudioFrame(it->second, data, len, 90000 + time90k);
            });

            decoder->setDLSCallback([this, subchannel_id](const std::string& text) {
                onLabel(subchannel_id, text);
            });
            decoder->setDLPlusCallback([this, subchannel_id](const std::string& text,
                                                             const std::vector<DLPlusTag>& tags) {
                onDLPlus(subchannel_id, text, tags);
            });

            DabMp2Decoder* mdec = decoder.get();
            attachSlides(subchannel_id, [mdec](std::function<void(const uint8_t*, size_t)> cb) {
                mdec->setMotDataGroupCallback(std::move(cb));
            });
            mp2_decoders_[subchannel_id] = std::move(decoder);
        }
    }
    attachXpadSpi(subchannel_id);

    muxer_configured_ = true;
}

// the dynamic label of a service: as RDS RadioText with its audio
void DabStreamProcessor::onLabel(uint8_t subchannel_id, const std::string& text) {
    auto it = subch_to_sid_.find(subchannel_id);
    if (it == subch_to_sid_.end()) return;
    auto& last = last_dls_[subchannel_id];
    if (text != last) {
        last = text;
        LOG_DEBUG(DABPLUS, "dynamic label of service 0x" << std::hex << it->second << std::dec << ": \""
                  << text << "\"");
    }
    muxer_.setRadioText(it->second, text);
}

void DabStreamProcessor::onDLPlus(uint8_t subchannel_id, const std::string& text,
                                  const std::vector<DLPlusTag>& tags) {
    auto it = subch_to_sid_.find(subchannel_id);
    if (it == subch_to_sid_.end()) return;
    std::ostringstream o;
    for (const auto& t : tags)
        o << " " << dlPlusContentTypeToString(t.content_type) << "=\"" << t.extract(text) << "\"";
    auto& last = last_dlplus_[subchannel_id];
    if (o.str() != last) {
        last = o.str();
        LOG_DEBUG(DABPLUS, "DL Plus of service 0x" << std::hex << it->second << std::dec << ":" << o.str());
    }
    // with the RadioText of the label, as RT+
    std::vector<std::array<uint8_t, 3>> plain;
    for (const auto& t : tags) {
        plain.push_back({static_cast<uint8_t>(t.content_type), t.start_marker, t.length_marker});
    }
    muxer_.setRadioTextPlus(it->second, text, plain, !tags.empty() && tags[0].item_toggle,
                            !tags.empty() && tags[0].item_running);
}

// The slideshow of an audio service: the MOT data groups of its X-PAD go
// through a MOT decoder of their own
void DabStreamProcessor::attachSlides(uint8_t subchannel_id,
                                      const std::function<void(std::function<void(const uint8_t*, size_t)>)>& set) {
    // (the slides go into the RDS stream of the service: without one, and
    // without a callback, their data groups are not collected)
    bool rds = false;
    for (const auto& svc : services_) rds = rds || (svc.subchannel_id == subchannel_id && svc.rds_pid);
    if (!rds && !slide_callback_) return;
    auto mot = std::make_unique<PacketDecoder>();
    mot->setMotCallback([this, subchannel_id](uint16_t tid, const MOTHeaderInfo& hdr, const uint8_t* data, size_t len) {
        onSlide(subchannel_id, tid, hdr, data, len);
    });
    PacketDecoder* m = mot.get();
    set([m](const uint8_t* data, size_t len) { m->feedDataGroup(data, len); });
    slide_decoders_[subchannel_id] = std::move(mot);
}

void DabStreamProcessor::onSlide(uint8_t subchannel_id, uint16_t tid, const MOTHeaderInfo& hdr, const uint8_t* data,
                                 size_t len) {
    auto it = subch_to_sid_.find(subchannel_id);
    if (it == subch_to_sid_.end()) return;
    ServiceSlide slide{};
    slide.sid = it->second;
    slide.name = hdr.content_name.c_str();
    slide.data = data;
    slide.len = len;
    slide.mime_type = imageFileInfo(data, len, slide.width, slide.height);
    if (!slide.mime_type) return;   // a slide is a JPEG or PNG (TS 101 499)
    LOG_DEBUG(MOT, "slide of service 0x" << std::hex << it->second << " (object 0x" << tid << std::dec << "): \""
              << hdr.content_name << "\", " << slide.mime_type << " " << slide.width << "x" << slide.height << ", "
              << len << " bytes");
    // into the RDS stream of the service, when someone takes the service
    for (const auto& svc : services_) {
        if (svc.sid != it->second || !svc.rds_pid) continue;
        if (wanted_all_ || isWanted(svc) || wanted_pids_.count(svc.rds_pid)) muxer_.setSlide(svc.sid, data, len);
    }
    if (slide_callback_) slide_callback_(slide);
}

void DabStreamProcessor::stopService(uint8_t subchannel_id) {
    dabplus_decoders_.erase(subchannel_id);
    transcoders_.erase(subchannel_id);
    aac_said_.erase(subchannel_id);
    mp2_decoders_.erase(subchannel_id);
    slide_decoders_.erase(subchannel_id);
    xpad_spi_decoders_.erase(subchannel_id);
    xpad_spi_attached_.erase(subchannel_id);
    mp2_last_frame_.erase(subchannel_id);
    auto it = subch_to_sid_.find(subchannel_id);
    if (it != subch_to_sid_.end()) muxer_.dropAudio(it->second);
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
    if (changed) updateTraffic();
}

void DabStreamProcessor::setAnnouncements(const std::vector<DABAnnouncement>& list) {
    announcements_ = list;
    updateTraffic();
}

// Traffic announcements (EN 300 401 clause 8.1.6; TS 101 756 table 14: ASu
// and ASw bit 1, road traffic flash) as RDS TP and TA: TP - the service may
// be interrupted by them (FIG 0/18) or carries one now; TA - its audio
// carries one now (FIG 0/19 names its subchannel). A service that one in
// its cluster may interrupt, carried by another service, has the PI of that
// one with TA(ON) (EON, group 14B): a receiver can switch over for it.
void DabStreamProcessor::updateTraffic() {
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
    }
}

void DabStreamProcessor::updateServicePty(uint16_t sid, uint8_t pty) {
    for (auto& s : services_) {
        if (s.sid == sid) s.rds_pty = pty;
    }
    muxer_.setProgrammeType(sid, pty);
}

void DabStreamProcessor::updateServiceXpadSpi(uint16_t sid, uint8_t type) {
    for (auto& s : services_) {
        if (s.sid != sid || s.xpad_spi_type == type) continue;
        s.xpad_spi_type = type;
        attachXpadSpi(s.subchannel_id);
    }
}

// The programme guide in the X-PAD of an audio service that is started: its
// data groups go through a MOT decoder of their own to the programme guide
void DabStreamProcessor::attachXpadSpi(uint8_t subchannel_id) {
    uint8_t type = 0;
    for (const auto& s : services_) {
        if (s.subchannel_id == subchannel_id) type = s.xpad_spi_type;
    }
    auto plus = dabplus_decoders_.find(subchannel_id);
    auto mp2 = mp2_decoders_.find(subchannel_id);
    auto set = [&](uint8_t t, std::function<void(const uint8_t*, size_t)> cb) {
        if (plus != dabplus_decoders_.end()) plus->second->setAppDataGroupCallback(t, std::move(cb));
        else if (mp2 != mp2_decoders_.end()) mp2->second->setAppDataGroupCallback(t, std::move(cb));
    };
    auto had = xpad_spi_attached_.find(subchannel_id);
    if (had != xpad_spi_attached_.end()) {
        if (had->second == type) return;
        set(had->second, nullptr);
        xpad_spi_attached_.erase(had);
    }
    xpad_spi_decoders_.erase(subchannel_id);
    if (!type || (plus == dabplus_decoders_.end() && mp2 == mp2_decoders_.end())) return;
    auto mot = std::make_unique<PacketDecoder>();
    uint32_t source = 0x100u + subchannel_id;
    mot->setMotCallback([this, source](uint16_t tid, const MOTHeaderInfo& hdr, const uint8_t* data, size_t len) {
        onMotObject(source, tid, hdr, data, len);
    });
    PacketDecoder* m = mot.get();
    set(type, [m](const uint8_t* data, size_t len) { m->feedDataGroup(data, len); });
    xpad_spi_decoders_[subchannel_id] = std::move(mot);
    xpad_spi_attached_[subchannel_id] = type;
}

void DabStreamProcessor::startAllServices() {
    for (const auto& svc : services_) {
        startService(svc.subchannel_id);
    }
    // Flush any early schedules now that muxer is configured
    flushEarlySchedules();
}

void DabStreamProcessor::flushEarlySchedules() {
    if (!early_schedules_.empty() && muxer_configured_) {
        for (const auto& [sid, schedule] : early_schedules_) {
            muxer_.updateSchedule(sid, schedule);
        }
        early_schedules_.clear();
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

// A complete object of the MOT carousel of a data service: the files of
// the programme guide (SPI) - schedules (.EHB), its service information and
// the images that names
void DabStreamProcessor::onMotObject(uint16_t tid, const MOTHeaderInfo& hdr, const uint8_t* file_data,
                                     size_t file_len) {
    onMotObject(0, tid, hdr, file_data, file_len);
}

void DabStreamProcessor::onMotObject(uint32_t source, uint16_t tid, const MOTHeaderInfo& hdr,
                                     const uint8_t* file_data, size_t file_len) {
    uint64_t key = static_cast<uint64_t>(source) << 16 | tid;
    // every object once (by its carousel and transport id), to see what a data service carries
    if (mot_objects_seen_.size() < 4096 && mot_objects_seen_.insert(key).second) {
        LOG_DEBUG(MOT, "object 0x" << std::hex << tid << " of carousel 0x" << source << std::dec << ": \""
                  << hdr.content_name
                  << "\", content type " << static_cast<int>(hdr.content_type) << "/"
                  << static_cast<int>(hdr.content_subtype) << ", " << file_len << " bytes"
                  << (file_len >= 2 && file_data[0] == 0x1F && file_data[1] == 0x8B ? " (gzip)" : ""));
    }
    // of the programme guide (SPI): its service information
    // (content type 7/0) and the images it names (type 2)
    if (hdr.content_type == 7 && hdr.content_subtype == 0) onServiceInformation(file_data, file_len);
    else if (hdr.content_type == 2) onLogoImage(hdr.content_name, file_data, file_len);
    if (hdr.content_name.find(".EHB") != std::string::npos) {
        // again only when it is another file: a transport id
        // comes again with new content (the counter wraps)
        uint32_t h = 2166136261u;
        for (unsigned char ch : hdr.content_name) h = (h ^ ch) * 16777619u;
        for (size_t i = 0; i < file_len; i++) h = (h ^ file_data[i]) * 16777619u;
        auto seen = processed_files_.find(key);
        if (seen == processed_files_.end() || seen->second != h) {
            processed_files_[key] = h;
            ehb_parser_.parse(hdr.content_name, file_data, file_len);
        }
    }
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
    // again is the same frame again.
    int fct = eti_ni[4];
    if (fct >= 250) {
        frame_no_++;
    } else if (last_fct_ >= 0) {
        int d = (fct - last_fct_ + 250) % 250;
        if (d == 0) return;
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

        // Not in this frame: lost for its decoder
        if ((invalid_scids >> scid) & 1) {
            stream_offset += stream_size;
            continue;
        }

        bool damaged = (damaged_scids >> scid) & 1;
        if (muxer_configured_) {
            auto dec_it = dabplus_decoders_.find(scid);
            if (dec_it != dabplus_decoders_.end()) {
                dec_it->second->feedFrame(eti_ni + stream_offset, stream_size, frame_no_, damaged);
                stream_offset += stream_size;
                continue;
            }
        }
        // Damaged data, for all but DAB+: as lost
        if (damaged) {
            stream_offset += stream_size;
            continue;
        }
        if (muxer_configured_) {
            auto mp2_it = mp2_decoders_.find(scid);
            if (mp2_it != mp2_decoders_.end()) {
                // Lost frames: what is buffered of an MPEG frame goes; the
                // time of the next one follows from the frame it begins in
                auto last = mp2_last_frame_.find(scid);
                if (last != mp2_last_frame_.end() && frame_no_ - last->second > 1) {
                    mp2_it->second->resync();
                }
                mp2_last_frame_[scid] = frame_no_;
                mp2_it->second->feedFrame(eti_ni + stream_offset, stream_size, frame_no_);
                stream_offset += stream_size;
                continue;
            }
        }

        // The subchannel of an audio service that is not started carries no
        // packets: its bytes would only now and then look like one
        if (subch_to_sid_.count(scid)) {
            if (data_subchannels_.erase(scid)) {
                epg_decoders_.erase(scid);
            }
            stream_offset += stream_size;
            continue;
        }

        // Process data subchannels for EPG accumulation
        if (epg_decoders_.size() < MAX_DATA_SUBCHANNELS && data_subchannels_.insert(scid).second) {
            auto decoder = std::make_unique<PacketDecoder>();

            decoder->setMotCallback([this, scid](uint16_t tid, const MOTHeaderInfo& hdr, const uint8_t* file_data,
                                                 size_t file_len) {
                onMotObject(1u + scid, tid, hdr, file_data, file_len);
            });

            epg_decoders_[scid] = std::move(decoder);
        }

        auto epg_it = epg_decoders_.find(scid);
        if (epg_it != epg_decoders_.end()) {
            epg_it->second->feedSubchannelData(eti_ni + stream_offset, stream_size);
        }

        stream_offset += stream_size;
    }
}

} // namespace dvbdab
