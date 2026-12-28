#include "ts_muxer.hpp"
#include "rds_uecp.hpp"
#include "../dab_tables.hpp"
#include <algorithm>
#include <ctime>
#include <iterator>

namespace dvbdab {

// The language of the texts of a schedule: the one the programme guide says
// for itself, else the one of the audio of the service; "" when neither is said
static std::string eitLanguage(const EpgSchedule& schedule, const TsService& svc) {
    std::string own = iso639ForDvb(schedule.language);
    return own.empty() ? svc.language : own;
}

TsMuxer::TsMuxer() = default;

void TsMuxer::setEnsemble(uint16_t tsid, const std::string& name, const std::string& provider) {
    // a new label of the ensemble is the provider of its services
    if (provider != provider_name_) {
        bool changed = false;
        for (auto& s : services_) {
            if (s.provider == provider_name_ && s.provider != provider) {
                s.provider = provider;
                changed = true;
            }
        }
        if (changed) sdt_version_ = (sdt_version_ + 1) & 0x1F;
    }
    tsid_ = tsid;
    ensemble_name_ = name;
    provider_name_ = provider;
    onid_ = tsid;  // Use same as TSID for simplicity
}

void TsMuxer::removeService(uint16_t sid) {
    auto it = sid_to_index_.find(sid);
    if (it == sid_to_index_.end()) return;
    const TsService gone = services_[it->second];
    services_.erase(services_.begin() + static_cast<std::ptrdiff_t>(it->second));
    sid_to_index_.clear();
    subch_to_sid_.clear();
    for (size_t i = 0; i < services_.size(); i++) {
        sid_to_index_[services_[i].sid] = i;
        subch_to_sid_[services_[i].subchannel_id] = services_[i].sid;
    }
    // (another service on its subchannel goes on with its streams)
    for (uint16_t pid : {gone.audio_pid, gone.latm_pid, gone.rds_pid}) {
        if (!pid || usesPid(pid)) continue;
        audio_streams_.erase(pid);
        radio_text_.erase(pid);
        slides_.erase(pid);
    }
    eit_pf_.erase(sid);
    service_schedules_.erase(sid);
    schedule_changed_.erase(sid);
    // the PAT and SDT no longer list it
    pat_version_ = (pat_version_ + 1) & 0x1F;
    sdt_version_ = (sdt_version_ + 1) & 0x1F;
}

void TsMuxer::addService(const TsService& service) {
    services_.push_back(service);
    sid_to_index_[service.sid] = services_.size() - 1;
    subch_to_sid_[service.subchannel_id] = service.sid;
    // (the counters of its PIDs go on when they were there before, with this
    // service or with another one on its subchannel)

    // The PAT and SDT that went out earlier do not list this service: a new
    // version makes receivers read them again
    if (psi_sent_ >= 0) {
        pat_version_ = (pat_version_ + 1) & 0x1F;
        sdt_version_ = (sdt_version_ + 1) & 0x1F;
    }
}

bool TsMuxer::usesPid(uint16_t pid) const {
    return std::any_of(services_.begin(), services_.end(), [pid](const TsService& s) {
        return s.audio_pid == pid || (pid && (s.latm_pid == pid || s.rds_pid == pid));
    });
}

const TsService* TsMuxer::rdsOwner(uint16_t rds_pid) const {
    auto it = std::find_if(services_.begin(), services_.end(),
                           [rds_pid](const TsService& s) { return rds_pid && s.rds_pid == rds_pid; });
    return it == services_.end() ? nullptr : &*it;
}

uint16_t TsMuxer::rdsPid(uint16_t sid) const {
    auto it = sid_to_index_.find(sid);
    return it == sid_to_index_.end() ? 0 : services_[it->second].rds_pid;
}

bool TsMuxer::ownsRds(uint16_t sid) const {
    const TsService* owner = rdsOwner(rdsPid(sid));
    return owner && owner->sid == sid;
}

// The time of the audio of a service: that of its last frame put out, as the services
// of an ensemble need not be on one time line; if it has none yet, the time that came last
int64_t TsMuxer::ownTime(const TsService& svc) const {
    auto it = audio_streams_.find(svc.audio_pid);
    return it != audio_streams_.end() && it->second.out_pts >= 0 ? it->second.out_pts : pts_;
}

void TsMuxer::updateServiceLabel(uint16_t sid, const std::string& name) {
    auto it = sid_to_index_.find(sid);
    if (it != sid_to_index_.end() && services_[it->second].name != name) {
        services_[it->second].name = name;
        sdt_version_ = (sdt_version_ + 1) & 0x1F;
    }
}

void TsMuxer::updateServiceInfo(uint16_t sid, const std::string& language, uint8_t content) {
    auto it = sid_to_index_.find(sid);
    if (it == sid_to_index_.end()) return;
    TsService& s = services_[it->second];
    if (s.language == language && s.content == content) return;
    if (s.language != language) s.pmt_version = (s.pmt_version + 1) & 0x1F;
    s.language = language;
    s.content = content;
    // its events say both
    if (service_schedules_.count(sid)) {
        schedule_changed_[sid] = true;
        eit_carousel_pending_ = true;
    }
}

void TsMuxer::updateAudioInfo(uint16_t sid, uint8_t aac_profile, uint8_t aac_type) {
    auto it = sid_to_index_.find(sid);
    if (it == sid_to_index_.end()) return;
    TsService& s = services_[it->second];
    if (s.aac_profile == aac_profile && s.aac_type == aac_type) return;
    s.aac_profile = aac_profile;
    s.aac_type = aac_type;
    s.pmt_version = (s.pmt_version + 1) & 0x1F;
}

// the part of a label that is on: its RadioText and the RT+ tags that are in it
void TsMuxer::showRadioTextPart(RadioText& rt, size_t part) {
    rt.part = part;
    rt.text = rt.parts[part].text;
    rt.fresh = true;
    rt.frame = uecpRadioTextFrame(rt.text, true);
    rt.plus_frame = uecpRtPlusFrame(rtPlusTags(rt.parts[part], rt.tags), rt.item_toggle, rt.item_running);
    rt.sent = -1;
}

void TsMuxer::setRadioText(uint16_t sid, const std::string& text) {
    const uint16_t pid = rdsPid(sid);
    if (!pid) return;
    std::vector<RdsText> parts = rdsRadioTextParts(text);
    auto& rt = radio_text_[pid];
    bool same = parts.size() == rt.parts.size() && !rt.frame.empty();
    for (size_t i = 0; same && i < parts.size(); i++) same = parts[i].text == rt.parts[i].text;
    std::vector<uint8_t> label = uecpLabelFrame(text);
    std::vector<uint8_t> dab = uecpDabLabelFrame(text);
    if (same) {
        if (label != rt.label_frame) {   // (the same in the RDS character set, not as it is)
            rt.label_frame = std::move(label);
            rt.dab_frames = std::move(dab);   // (its tags were about the other text)
            rt.sent = -1;
        }
        return;
    }
    rt.parts = std::move(parts);
    rt.label_frame = std::move(label);
    rt.dab_frames = std::move(dab);
    rt.tags.clear();  // the tags were about the old text
    rt.part_since = -1;
    if (rt.parts.empty()) {
        // no text: an empty RadioText
        rt.part = 0;
        rt.text.clear();
        rt.fresh = true;
        rt.frame = uecpRadioTextFrame(rt.text, true);
        rt.plus_frame.clear();
        rt.sent = -1;
        return;
    }
    showRadioTextPart(rt, 0);
}

void TsMuxer::setRadioTextPlus(uint16_t sid, const std::string& text, const std::vector<std::array<uint8_t, 3>>& tags,
                               bool item_toggle, bool item_running) {
    auto it = radio_text_.find(rdsPid(sid));
    if (it == radio_text_.end()) return;
    RadioText& rt = it->second;
    std::vector<RdsText> parts = rdsRadioTextParts(text);
    bool same = parts.size() == rt.parts.size() && !parts.empty();
    for (size_t i = 0; same && i < parts.size(); i++) same = parts[i].text == rt.parts[i].text;
    if (!same) return;  // not the text that is on
    rt.tags = tags;
    rt.item_toggle = item_toggle;
    rt.item_running = item_running;
    std::vector<RtPlusTag> own = rtPlusTags(rt.parts[rt.part], tags);
    // The tags were withdrawn while the text stays. Receivers would show the
    // ones they have until the next text; an empty tag tells them to stop
    if (own.empty() && !rt.plus_frame.empty()) own.push_back({});
    std::vector<uint8_t> frame = uecpRtPlusFrame(own, item_toggle, item_running);
    // the label again, and the tags as they are behind it
    std::vector<uint8_t> dab = uecpDabLabelFrame(text);
    std::vector<uint8_t> command = uecpDlPlusFrame(tags, item_toggle, item_running);
    dab.insert(dab.end(), command.begin(), command.end());
    if (frame == rt.plus_frame && dab == rt.dab_frames) return;
    rt.plus_frame = std::move(frame);
    rt.dab_frames = std::move(dab);
    rt.sent = -1;
}

void TsMuxer::setSlide(uint16_t sid, const uint8_t* data, size_t len) {
    const uint16_t pid = rdsPid(sid);
    if (!pid) return;
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < len; i++) hash = (hash ^ data[i]) * 16777619u;
    auto& s = slides_[pid];
    if (!s.frames.empty() && s.hash == hash) return;   // the slide that is on, again
    uint8_t id = static_cast<uint8_t>(s.id + 1);
    std::vector<std::vector<uint8_t>> frames = uecpSlideFrames(id, data, len);
    // in the RDS2 slideshow the next slide, its image of the next version
    uint8_t slide = static_cast<uint8_t>((s.rds2_slide + 1) % 16);
    uint8_t version = (s.rds2_used >> slide & 1) ? static_cast<uint8_t>((s.rds2_version[slide] + 1) % 8) : 0;
    std::vector<std::vector<uint8_t>> file =
        uecpRftFileFrames(RDS2_AID_SLIDESHOW, static_cast<uint8_t>(4 * slide), version, data, len);
    if (frames.empty() || file.empty()) return;   // none, or too large: the one that is on stays
    s.id = id;
    s.hash = hash;
    s.frames = std::move(frames);
    s.frames.insert(s.frames.end(), std::make_move_iterator(file.begin()), std::make_move_iterator(file.end()));
    s.next = 0;
    s.sent = -1;
    s.rds2_slide = slide;
    s.rds2_used = static_cast<uint16_t>(s.rds2_used | 1u << slide);
    s.rds2_version[slide] = version;
    s.rds2_toggle = !s.rds2_toggle;
    s.rds2_pending = uecpRftAssignFrame(RDS2_AID_SLIDESHOW, 0);
    std::vector<uint8_t> directory = uecpSlideshowDirectoryFrame(slide, version, s.rds2_toggle);
    s.rds2_pending.insert(s.rds2_pending.end(), directory.begin(), directory.end());
}

void TsMuxer::dropSlide(uint16_t sid) {
    auto it = slides_.find(rdsPid(sid));
    if (it == slides_.end()) return;
    // (its numbers go on: a receiver may still have the slide)
    Slide& s = it->second;
    s.frames.clear();
    s.next = 0;
    s.sent = -1;
    s.rds2_directory.clear();
    s.rds2_pending.clear();
    s.rds2_directory_sent = -1;
}

void TsMuxer::outputSlides() {
    for (auto& [pid, s] : slides_) {
        if (s.next >= s.frames.size() && !s.frames.empty() && clock_ - s.sent >= SLIDE_REPEAT_PTS)
            s.next = 0;   // again, for receivers that were not there
        // a few frames per tick: a slide of 12 kB is out within half a second
        std::vector<uint8_t> pes;
        for (size_t n = 0; n < SLIDE_FRAMES_PER_PES && s.next < s.frames.size(); n++, s.next++) {
            pes.insert(pes.end(), s.frames[s.next].begin(), s.frames[s.next].end());
        }
        if (!pes.empty() && s.next >= s.frames.size()) {
            s.sent = clock_;
            if (!s.rds2_pending.empty()) {   // the file of the new slide is out: it is on now
                s.rds2_directory = std::move(s.rds2_pending);
                s.rds2_pending.clear();
                s.rds2_directory_sent = -1;
            }
        }
        if (!s.rds2_directory.empty() && due(s.rds2_directory_sent, SLIDESHOW_DIRECTORY_PTS)) {
            pes.insert(pes.end(), s.rds2_directory.begin(), s.rds2_directory.end());
        }
        if (pes.empty()) continue;
        const TsService* svc = rdsOwner(pid);
        if (svc) outputPes(pid, pes.data(), pes.size(), ownTime(*svc), false, 0, 0xBD);
    }
}

void TsMuxer::setNowPlaying(uint16_t sid, const std::string& title, const std::string& artist) {
    setRadioText(sid, artist.empty() ? title : artist + " - " + title);
}

void TsMuxer::setTraffic(uint16_t sid, bool tp, bool ta) {
    if (!ownsRds(sid)) return;
    uint8_t flags = static_cast<uint8_t>((tp ? 0x02 : 0) | (ta ? 0x01 : 0));
    // (a service that never had TP or TA goes on without the frame)
    auto it = radio_text_.find(rdsPid(sid));
    if (!flags && (it == radio_text_.end() || it->second.traffic_frame.empty())) return;
    auto& rt = radio_text_[rdsPid(sid)];
    if (!rt.traffic_frame.empty() && rt.traffic == flags) return;
    rt.traffic = flags;
    rt.traffic_frame = uecpTrafficFrame(tp, ta);
    rt.sent = -1;
}

void TsMuxer::setProgrammeType(uint16_t sid, uint8_t pty) {
    if (!ownsRds(sid)) return;
    // (a service that never had one goes on without the frame)
    auto it = radio_text_.find(rdsPid(sid));
    if (!pty && (it == radio_text_.end() || it->second.pty_frame.empty())) return;
    auto& rt = radio_text_[rdsPid(sid)];
    if (!rt.pty_frame.empty() && rt.pty == pty) return;
    rt.pty = pty;
    rt.pty_frame = uecpPtyFrame(pty);
    rt.sent = -1;
}

void TsMuxer::setOtherTraffic(uint16_t sid, const std::set<uint16_t>& on) {
    if (!ownsRds(sid)) return;
    auto it = radio_text_.find(rdsPid(sid));
    if (on.empty() && (it == radio_text_.end() || it->second.other_traffic.empty())) return;
    auto& rt = radio_text_[rdsPid(sid)];
    bool changed = false;
    for (auto& [pi, now] : rt.other_traffic) {
        if (now && !on.count(pi)) {
            now = false;
            changed = true;
        }
    }
    for (uint16_t pi : on) {
        auto o = rt.other_traffic.find(pi);
        if (o == rt.other_traffic.end() || !o->second) {
            rt.other_traffic[pi] = true;
            changed = true;
        }
    }
    if (changed) rt.sent = -1;
}

void TsMuxer::outputRadioTexts() {
    for (auto& [pid, rt] : radio_text_) {
        // a long label: its next part when this one was on long enough
        if (rt.parts.size() > 1 && rt.part_since >= 0 && clock_ - rt.part_since >= RADIO_TEXT_PART_PTS) {
            showRadioTextPart(rt, (rt.part + 1) % rt.parts.size());
            rt.part_since = -1;
        }
        const TsService* svc = rdsOwner(pid);
        if (!svc || !due(rt.sent, RADIO_TEXT_REPEAT_PTS)) continue;
        if (rt.part_since < 0) rt.part_since = clock_;
        // stamped with the time of its own audio; the clock only decides when to send
        std::vector<uint8_t> frames = rt.traffic_frame;
        frames.insert(frames.end(), rt.pty_frame.begin(), rt.pty_frame.end());
        for (auto o = rt.other_traffic.begin(); o != rt.other_traffic.end();) {
            std::vector<uint8_t> f = uecpEonTrafficFrame(svc->sid, o->first, true, o->second);
            frames.insert(frames.end(), f.begin(), f.end());
            o = o->second ? std::next(o) : rt.other_traffic.erase(o);   // an ended one once
        }
        frames.insert(frames.end(), rt.frame.begin(), rt.frame.end());
        frames.insert(frames.end(), rt.plus_frame.begin(), rt.plus_frame.end());
        frames.insert(frames.end(), rt.label_frame.begin(), rt.label_frame.end());
        frames.insert(frames.end(), rt.dab_frames.begin(), rt.dab_frames.end());
        outputPes(pid, frames.data(), frames.size(), ownTime(*svc), false, 0, 0xBD);
        if (rt.fresh) {
            // from now on it is a repetition of the same text
            rt.fresh = false;
            rt.frame = uecpRadioTextFrame(rt.text, false);
        }
    }
}

void TsMuxer::writePacket(const uint8_t* packet) {
    if (output_) {
        output_(packet, TS_MUXER_PACKET_SIZE);
        packet_count_++;
    }
}

void TsMuxer::outputSection(uint16_t pid, const std::vector<uint8_t>& section, bool set_discontinuity) {
    if (section.empty()) return;

    size_t offset = 0;
    bool first = true;

    while (offset < section.size()) {
        uint8_t packet[TS_MUXER_PACKET_SIZE];
        std::fill(packet, packet + TS_MUXER_PACKET_SIZE, 0xFF);

        // TS header
        packet[0] = 0x47;  // Sync byte
        packet[1] = (first ? 0x40 : 0x00) | ((pid >> 8) & 0x1F);
        packet[2] = pid & 0xFF;

        uint8_t& cc = cc_[pid];

        size_t payload_start;
        if (first && set_discontinuity) {
            // Add adaptation field with discontinuity_indicator for EIT version changes
            packet[3] = 0x30 | (cc & 0x0F);  // Adaptation + payload
            packet[4] = 1;  // Adaptation field length
            packet[5] = 0x80;  // discontinuity_indicator=1
            packet[6] = 0x00;  // Pointer field
            payload_start = 7;
            set_discontinuity = false;  // Only on first packet
        } else {
            packet[3] = 0x10 | (cc & 0x0F);  // Payload only, no adaptation
            payload_start = 4;
            if (first) {
                packet[4] = 0x00;  // Pointer field
                payload_start = 5;
            }
        }
        cc = (cc + 1) & 0x0F;

        if (first) first = false;

        size_t payload_len = TS_MUXER_PACKET_SIZE - payload_start;
        size_t to_copy = std::min(payload_len, section.size() - offset);
        std::copy(section.data() + offset, section.data() + offset + to_copy, packet + payload_start);
        offset += to_copy;

        writePacket(packet);
    }
}

void TsMuxer::outputPat() {
    outputSection(PID_PAT, buildPatSection(tsid_, pat_version_, services_));
}

void TsMuxer::outputPmt(const TsService& service) {
    outputSection(service.pmt_pid, buildPmtSection(service));
}

void TsMuxer::outputSdt() {
    for (const auto& section : buildSdtSections(tsid_, onid_, sdt_version_, services_, provider_name_)) {
        outputSection(PID_SDT, section);
    }
}

void TsMuxer::updateSchedule(uint16_t service_id, const EpgSchedule& schedule) {
    // A guide may also be about services of other ensembles
    if (!sid_to_index_.count(service_id)) return;

    // The period the schedule is for. If it does not name one, that is the period of its
    // programmes.
    time_t from = schedule.scope_start, until = schedule.scope_end;
    if (!from || until <= from) {
        time_t first = 0, last = 0;
        for (const auto& p : schedule.programmes) {
            if (p.start_time <= 0) continue;
            if (!first || p.start_time < first) first = p.start_time;
            last = std::max<time_t>(last, p.start_time + (p.open_end ? 1 : std::max(p.duration_seconds, 1)));
        }
        if (!from) from = first;
        if (until <= from) until = last;
    }

    // The schedule is complete for this period, so everything that is there now goes: a
    // programme that was moved or cancelled is simply missing from it. The texts are
    // kept as far as the EIT has room for them. (By start time, because only one
    // programme can begin at a time.)
    EpgSchedule& held = service_schedules_[service_id];
    held.service_id = service_id;
    std::map<time_t, EpgProgramme> list;
    for (const auto& p : held.programmes) {
        if (p.start_time < from || p.start_time >= until) list.emplace(p.start_time, p);
    }
    constexpr int LONGEST = 99 * 3600 + 59 * 60 + 59;   // the EIT has two digits for the hours
    for (const auto& p : schedule.programmes) {
        if (p.start_time <= 0) continue;
        EpgProgramme kept;
        kept.name = eitText(p.name);
        kept.description = eitText(p.description);
        kept.start_time = p.start_time;
        kept.duration_seconds = std::clamp(p.duration_seconds, 0, LONGEST);
        kept.open_end = p.open_end;
        list[p.start_time] = std::move(kept);
    }

    // A programme that the guide only calls very long ends where the next one begins
    for (auto it = list.begin(); it != list.end(); ++it) {
        if (!it->second.open_end) continue;
        constexpr time_t DAY = 86400;
        const auto next = std::next(it);
        it->second.duration_seconds = static_cast<int>(next == list.end() ? DAY : std::min(DAY, next->first - it->first));
    }

    // Programmes that are over are dropped, or the schedule (and the EIT, which is
    // sent every few seconds) would grow as long as the stream runs. This goes by
    // the system clock only if the schedule is a current one, not when a recording
    // of last year is played. If there are still too many, those furthest in the
    // future go, or the oldest ones of a recording.
    const time_t past = time(nullptr) - SCHEDULE_PAST_SECONDS;
    const bool of_now = !list.empty() && list.rbegin()->first > past;
    while (of_now && list.begin()->first + list.begin()->second.duration_seconds < past) list.erase(list.begin());
    while (list.size() > MAX_PROGRAMMES) list.erase(of_now ? std::prev(list.end()) : list.begin());

    // The table only gets a new version if its contents have changed. That version
    // begins with the next round of the EIT
    std::vector<EpgProgramme> programmes;
    programmes.reserve(list.size());
    for (auto& [start, p] : list) programmes.push_back(std::move(p));
    bool changed = !std::equal(programmes.begin(), programmes.end(), held.programmes.begin(), held.programmes.end(),
                               [](const EpgProgramme& a, const EpgProgramme& b) {
                                   return a.start_time == b.start_time && a.duration_seconds == b.duration_seconds &&
                                          a.name == b.name && a.description == b.description;
                               });
    held.programmes = std::move(programmes);
    // the language its texts are in, when the guide says it
    if (!schedule.language.empty() && held.language != schedule.language) {
        held.language = schedule.language;
        changed = true;
    }
    if (changed) {
        schedule_changed_[service_id] = true;
        eit_carousel_pending_ = true;
    }
}

void TsMuxer::outputEitScheduleCarousel() {
    if (!output_ || service_schedules_.empty()) return;

    // First, apply any pending changes and increment versions
    if (eit_carousel_pending_) {
        for (auto& [service_id, changed] : schedule_changed_) {
            if (changed) {
                eit_schedule_version_[service_id] = (eit_schedule_version_[service_id] + 1) & 0x1F;
                changed = false;
            }
        }
        eit_carousel_pending_ = false;
    }

    // Output complete EIT table for ALL services
    // This ensures decoders see complete table before any version change
    for (const auto& [service_id, schedule] : service_schedules_) {
        if (schedule.programmes.empty() || !sid_to_index_.count(service_id)) continue;
        const TsService& svc = services_[sid_to_index_[service_id]];
        for (const auto& section : buildEitScheduleSections(service_id, tsid_, onid_,
                                                            eit_schedule_version_[service_id],
                                                            schedule.programmes, eitLanguage(schedule, svc),
                                                            svc.content)) {
            outputSection(PID_EIT, section);
        }
    }
}

void TsMuxer::outputPes(uint16_t pid, const uint8_t* data, size_t len, int64_t pts, bool insert_pcr, int64_t pcr,
                        uint8_t stream_id) {
    // PES packet length (6 bytes header + 5 PTS + data)
    // 0 = unbounded for large packets
    size_t pes_len = 3 + 5 + len;  // flags(2) + header_len(1) + PTS(5) + data
    if (pes_len > 0xFFFF) pes_len = 0;

    // PTS (33 bits in 5 bytes with markers)
    // Format: '0010' + PTS[32:30] + '1' + PTS[29:15] + '1' + PTS[14:0] + '1'
    int64_t pts33 = pts & 0x1FFFFFFFFLL;

    const uint8_t header[] = {
        0x00, 0x00, 0x01,                       // PES start code prefix
        stream_id,                              // 0xC0 = audio stream 0, 0xBD = private stream 1
        static_cast<uint8_t>(pes_len >> 8), static_cast<uint8_t>(pes_len),
        0x80,   // '10' + scrambling(2) + priority(1) + alignment(1) + copyright(1) + original(1)
        0x80,   // PTS_DTS_flags(2)=10 + other flags
        0x05,   // PES_header_data_length = 5 (PTS only)
        static_cast<uint8_t>(0x21 | ((pts33 >> 29) & 0x0E)),
        static_cast<uint8_t>(pts33 >> 22),
        static_cast<uint8_t>(0x01 | ((pts33 >> 14) & 0xFE)),
        static_cast<uint8_t>(pts33 >> 7),
        static_cast<uint8_t>(0x01 | ((pts33 << 1) & 0xFE)),
    };

    // Build PES packet: header and audio data, in a buffer of its final size
    std::vector<uint8_t> pes(sizeof(header) + len);
    std::copy(header, header + sizeof(header), pes.begin());
    std::copy(data, data + len, pes.begin() + sizeof(header));

    // Packetize into TS packets
    size_t offset = 0;
    bool first = true;

    while (offset < pes.size()) {
        uint8_t packet[TS_MUXER_PACKET_SIZE];
        std::fill(packet, packet + TS_MUXER_PACKET_SIZE, 0xFF);

        packet[0] = 0x47;
        packet[1] = (first ? 0x40 : 0x00) | ((pid >> 8) & 0x1F);
        packet[2] = pid & 0xFF;

        uint8_t& cc = cc_[pid];
        size_t remaining = pes.size() - offset;

        if (first && insert_pcr) {
            // First packet with adaptation field containing PCR
            // Adaptation field: length(1) + flags(1) + PCR(6) = 8 bytes, and
            // stuffing bytes after the PCR when the PES is shorter than the
            // rest of the packet: the payload ends where the PES ends (a short
            // PES comes after a gap in the audio)
            size_t stuffing = remaining < TS_MUXER_PACKET_SIZE - 12 ? TS_MUXER_PACKET_SIZE - 12 - remaining : 0;
            packet[3] = 0x30 | (cc & 0x0F);  // adaptation + payload
            packet[4] = static_cast<uint8_t>(7 + stuffing);  // adaptation_field_length
            packet[5] = 0x10;  // PCR_flag = 1

            // PCR (in 27 MHz units): base (33 bits, 90 kHz) + 6 reserved +
            // extension (9 bits, 0-299); pcr = base * 300 + extension
            int64_t pcr_base = (pcr / 300) & 0x1FFFFFFFFLL;
            uint16_t pcr_ext = static_cast<uint16_t>(pcr % 300);

            packet[6] = (pcr_base >> 25) & 0xFF;
            packet[7] = (pcr_base >> 17) & 0xFF;
            packet[8] = (pcr_base >> 9) & 0xFF;
            packet[9] = (pcr_base >> 1) & 0xFF;
            packet[10] = ((pcr_base & 1) << 7) | 0x7E | ((pcr_ext >> 8) & 0x01);
            packet[11] = pcr_ext & 0xFF;

            // (the stuffing bytes after the PCR are 0xFF already)
            size_t payload_start = 12 + stuffing;
            size_t payload_len = TS_MUXER_PACKET_SIZE - payload_start;
            size_t to_copy = std::min(remaining, payload_len);
            std::copy(pes.data() + offset, pes.data() + offset + to_copy, packet + payload_start);
            offset += to_copy;
        } else if (remaining < TS_MUXER_PACKET_SIZE - 4) {
            // Need stuffing - use adaptation field
            size_t stuff_needed = (TS_MUXER_PACKET_SIZE - 4) - remaining;

            if (stuff_needed == 1) {
                // Just adaptation_field_length = 0
                packet[3] = 0x30 | (cc & 0x0F);
                packet[4] = 0x00;
                std::copy(pes.data() + offset, pes.data() + offset + remaining, packet + 5);
            } else {
                packet[3] = 0x30 | (cc & 0x0F);
                packet[4] = static_cast<uint8_t>(stuff_needed - 1);
                packet[5] = 0x00;  // flags
                if (stuff_needed > 2) {
                    std::fill(packet + 6, packet + 6 + stuff_needed - 2, 0xFF);
                }
                std::copy(pes.data() + offset, pes.data() + offset + remaining, packet + 4 + stuff_needed);
            }
            offset = pes.size();
        } else {
            // Full payload, no adaptation
            packet[3] = 0x10 | (cc & 0x0F);
            std::copy(pes.data() + offset, pes.data() + offset + TS_MUXER_PACKET_SIZE - 4, packet + 4);
            offset += TS_MUXER_PACKET_SIZE - 4;
        }

        cc = (cc + 1) & 0x0F;
        first = false;
        writePacket(packet);
    }
}

void TsMuxer::flushAudio(uint16_t pid, AudioStream& st) {
    if (st.data.empty()) return;

    // The PCR of a service is on its own time line (its PCR PID is its audio
    // PID), ahead of the PTS by a fixed time: what a decoder that goes by
    // the PCR has as buffer. Every PES has one.
    int64_t pcr = (st.first_pts > PCR_LEAD_PTS ? st.first_pts - PCR_LEAD_PTS : 0) * 300;

    outputPes(pid, st.data.data(), st.data.size(), st.first_pts, true, pcr);
    st.out_pts = st.last_pts;
    st.data.clear();
}

void TsMuxer::flushLatm(uint16_t pid, AudioStream& st) {
    if (st.data.empty()) return;
    // stream_id 0xC1: the second audio stream of the service
    outputPes(pid, st.data.data(), st.data.size(), st.first_pts, false, 0, 0xC1);
    st.data.clear();
}

void TsMuxer::feedAudioFrame(uint16_t sid, const uint8_t* data, size_t len, int64_t pts) {
    auto it = sid_to_index_.find(sid);
    if (it == sid_to_index_.end() || len == 0) return;
    const uint16_t pid = services_[it->second].audio_pid;
    advance(pid, pts);

    // Buffer audio frames for PES aggregation (reduces overhead like FFmpeg)
    bufferFrame(pid, data, len, pts, &TsMuxer::flushAudio);
}

void TsMuxer::feedLatmFrame(uint16_t sid, const uint8_t* data, size_t len, int64_t pts) {
    auto it = sid_to_index_.find(sid);
    if (it == sid_to_index_.end() || len == 0 || !services_[it->second].latm_pid) return;
    const uint16_t pid = services_[it->second].latm_pid;
    advance(pid, pts);
    bufferFrame(pid, data, len, pts, &TsMuxer::flushLatm);
}

void TsMuxer::bufferFrame(uint16_t pid, const uint8_t* data, size_t len, int64_t pts,
                          void (TsMuxer::*flush)(uint16_t, AudioStream&)) {
    AudioStream& st = audio_streams_[pid];
    // The time from one frame to the next: the smallest seen (lost frames
    // only make it longer)
    if (st.last_pts >= 0 && pts > st.last_pts && (st.step == 0 || pts - st.last_pts < st.step)) {
        st.step = pts - st.last_pts;
    }

    // A PES has the PTS of its first frame only, a receiver counts on from
    // it: frames that do not follow each other (lost ones between them, a
    // time line that starts anew) do not go into one PES
    if (!st.data.empty() &&
        (pts <= st.last_pts || (st.step > 0 && pts - st.last_pts > st.step + st.step / 8))) {
        (this->*flush)(pid, st);
    }

    // Store first PTS for this buffer
    if (st.data.empty()) {
        st.first_pts = pts;
    }

    // Append frame to buffer
    st.data.insert(st.data.end(), data, data + len);
    st.last_pts = pts;

    // A PES goes out when it is long enough in bytes or in time: by bytes
    // alone a service of 16 kbit/s got one a second, and with it its PCR
    // and the first sound after tuning to it
    if (st.data.size() >= PES_TARGET_SIZE || pts + st.step - st.first_pts >= PES_TARGET_PTS) {
        (this->*flush)(pid, st);
    }
}

void TsMuxer::dropAudio(uint16_t sid, bool latm) {
    auto svc = sid_to_index_.find(sid);
    if (svc == sid_to_index_.end()) return;
    const TsService& s = services_[svc->second];
    for (uint16_t pid : {s.audio_pid, latm ? s.latm_pid : s.audio_pid}) {
        auto it = audio_streams_.find(pid);
        if (it == audio_streams_.end()) continue;
        it->second.data.clear();
        it->second.last_pts = -1;
        it->second.out_pts = -1;
    }
}

void TsMuxer::refreshEitFlags() {
    bool changed = false;
    for (auto& s : services_) {
        auto it = service_schedules_.find(s.sid);
        bool schedule = it != service_schedules_.end() && !it->second.programmes.empty();
        bool pf = schedule && utc_ms_ >= 0;
        if (s.eit_schedule != schedule || s.eit_pf != pf) {
            s.eit_schedule = schedule;
            s.eit_pf = pf;
            changed = true;
        }
    }
    if (changed) sdt_version_ = (sdt_version_ + 1) & 0x1F;
}

void TsMuxer::outputEitPresentFollowing() {
    if (utc_ms_ < 0) return;
    const time_t now = static_cast<time_t>(utc_ms_ / 1000);

    for (const auto& [service_id, schedule] : service_schedules_) {
        auto idx = sid_to_index_.find(service_id);
        if (schedule.programmes.empty() || idx == sid_to_index_.end()) continue;

        // the programmes are in the order of their start
        const EpgProgramme* present = nullptr;
        const EpgProgramme* following = nullptr;
        for (const auto& p : schedule.programmes) {
            if (p.start_time <= now && now < p.start_time + p.duration_seconds) {
                present = &p;
            } else if (p.start_time > now) {
                following = &p;
                break;
            }
        }

        // a new version when another programme is on, or the schedule said something new
        PresentFollowing& pf = eit_pf_[service_id];
        int64_t p_id = present ? static_cast<int64_t>(present->start_time) : 0;
        int64_t f_id = following ? static_cast<int64_t>(following->start_time) : 0;
        uint8_t sv = eit_schedule_version_[service_id];
        if (pf.sent && (pf.present != p_id || pf.following != f_id || pf.schedule_version != sv)) {
            pf.version = (pf.version + 1) & 0x1F;
        }
        pf.present = p_id;
        pf.following = f_id;
        pf.schedule_version = sv;
        pf.sent = true;

        const TsService& svc = services_[idx->second];
        for (const auto& section : buildEitPresentFollowingSections(service_id, tsid_, onid_, pf.version, present,
                                                                    following, eitLanguage(schedule, svc),
                                                                    svc.content)) {
            outputSection(PID_EIT, section);
        }
    }
}

void TsMuxer::tick(uint16_t sid, int64_t pts) {
    const auto it = sid_to_index_.find(sid);
    if (it != sid_to_index_.end()) advance(services_[it->second].audio_pid, pts);
}

void TsMuxer::tick(int64_t pts) {
    advance(0, pts);
}

bool TsMuxer::due(int64_t& sent, int64_t interval) const {
    if (sent >= 0 && clock_ - sent < interval) return false;
    sent = clock_;
    return true;
}

void TsMuxer::advance(uint16_t pid, int64_t pts) {
    pts_ = pts;
    int64_t step = 0;
    bool leads = true;
    if (clock_ < 0) {
        clock_ = 0;
    } else if (pid == leader_) {
        step = pts - leader_pts_;
    } else {
        int64_t& from = followers_.try_emplace(pid, pts).first->second;
        from = std::min(from, pts);
        step = pts - from;
        leads = step > SILENT_PTS;
    }
    if (leads) {
        // (when a time line leaps or starts anew, that is not how much time has passed)
        clock_ += std::clamp<int64_t>(step, 0, SILENT_PTS);
        leader_ = pid;
        leader_pts_ = pts;
        followers_.clear();
    }

    outputRadioTexts();
    outputSlides();
    refreshEitFlags();

    // (DVB asks for the PAT and the PMTs every 500 ms, for the SDT every 2 s)
    if (due(psi_sent_, PSI_INTERVAL_PTS)) {
        outputPat();
        for (const auto& s : services_) outputPmt(s);
        if (due(sdt_sent_, SDT_INTERVAL_PTS)) outputSdt();
    }

    // The time of the ensemble, as long as it sends one
    if (utc_ms_ >= 0 && due(tdt_sent_, TDT_INTERVAL_PTS)) outputSection(PID_TDT, buildTdtSection(utc_ms_ / 1000));

    // What is on now and next
    if (due(pf_sent_, EIT_PF_INTERVAL_PTS)) outputEitPresentFollowing();

    // The whole EIT schedule: by the time of the stream, however many services there are
    if (due(eit_sent_, EIT_INTERVAL_PTS)) outputEitScheduleCarousel();
}

// FfmpegTsMuxer compatibility: feed by subchannel_id
void TsMuxer::feedAudioFrame(uint8_t subchannel_id, const uint8_t* data, size_t len, int64_t pts) {
    auto it = subch_to_sid_.find(subchannel_id);
    if (it != subch_to_sid_.end()) {
        feedAudioFrame(it->second, data, len, pts);
    }
}

// FfmpegTsMuxer compatibility: set now-playing by subchannel_id
void TsMuxer::setNowPlayingBySubch(uint8_t subchannel_id, const std::string& title, const std::string& artist) {
    auto it = subch_to_sid_.find(subchannel_id);
    if (it != subch_to_sid_.end()) {
        setNowPlaying(it->second, title, artist);
    }
}

// FfmpegTsMuxer compatibility: update service label by subchannel_id
void TsMuxer::updateServiceLabelBySubch(uint8_t subchannel_id, const std::string& name) {
    auto it = subch_to_sid_.find(subchannel_id);
    if (it != subch_to_sid_.end()) {
        updateServiceLabel(it->second, name);
    }
}

} // namespace dvbdab
