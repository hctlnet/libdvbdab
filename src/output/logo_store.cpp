#include "logo_store.hpp"
#include "../logging.h"
#include "../parsers/spi_tlv.hpp"
#include <algorithm>
#include <set>

namespace dvbdab {

static uint32_t fnv1a(const uint8_t* data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) h = (h ^ data[i]) * 16777619u;
    return h;
}

void LogoStore::setEnsemble(uint8_t ecc, uint16_t eid) {
    if (ecc == ecc_ && eid == eid_) return;
    ecc_ = ecc;
    eid_ = eid;
    tellAll();
}

// The images are kept, because the service information that names them may
// come later, and so may a service
void LogoStore::image(uint32_t carousel, const std::string& name, const uint8_t* data, size_t len) {
    int w = 0, h = 0;
    if (!callback_ || name.empty() || len > MAX_FILE || !imageFileInfo(data, len, w, h)) return;
    Carousel& c = touch(carousel);
    const uint32_t hash = fnv1a(data, len);
    auto it = c.images.find(name);
    const bool known = it != c.images.end();
    const size_t before = known ? it->second.data.size() : 0;
    if (known) {
        it->second.seen = clock_;
        if (it->second.hash == hash && before == len) return;   // the carousel came round
    }
    if (!makeRoom(c, name, len > before ? len - before : 0, known ? 0 : 1)) {
        LOG_DEBUG(MOT, "no room for the image \"" << name << "\" of carousel 0x" << std::hex << carousel << std::dec);
        return;   // (an earlier one of this name stays)
    }
    Image& image = c.images[name];
    if (!known) images_++;
    image.data.assign(data, data + len);
    image.hash = hash;
    image.seen = clock_;
    c.bytes += len - before;
    bytes_ += len - before;
    tell(c, name);
}

void LogoStore::serviceInformation(uint32_t carousel, const std::string& name, const uint8_t* data, size_t len) {
    if (!callback_) return;
    Carousel& c = touch(carousel);
    const uint32_t hash = fnv1a(data, len);
    auto it = c.information.find(name);
    if (it != c.information.end() && it->second.hash == hash) {
        it->second.seen = clock_;
        return;
    }
    SpiServiceInfo si;
    if (!parseSpiServiceInformation(data, len, si)) return;

    Information information;
    information.hash = hash;
    information.seen = clock_;
    std::set<std::string> names;
    for (const auto& l : si.logos) {
        if (l.sid > 0xFFFF) continue;   // a data service: none of the TS
        information.logos.emplace(l.url, l);
        names.insert(l.url);
    }
    if (it == c.information.end() && c.information.size() >= MAX_INFORMATION) {
        it = std::min_element(c.information.begin(), c.information.end(),
                              [](const auto& a, const auto& b) { return a.second.seen < b.second.seen; });
    }
    const size_t before = it != c.information.end() ? it->second.logos.size() : 0;
    while (logos_ - before + information.logos.size() > MAX_LOGOS_ALL) {
        if (!dropSilent(c)) return;
    }
    if (it != c.information.end()) c.information.erase(it);
    LOG_DEBUG(MOT, "service information \"" << name << "\" of carousel 0x" << std::hex << carousel << std::dec << ": "
              << information.logos.size() << " logos of services");
    logos_ += information.logos.size() - before;
    c.information[name] = std::move(information);
    for (const auto& n : names) tell(c, n);
}

LogoStore::Carousel& LogoStore::touch(uint32_t carousel) {
    clock_++;
    if (!carousels_.count(carousel) && carousels_.size() >= MAX_CAROUSELS) {
        drop(std::min_element(carousels_.begin(), carousels_.end(),
                              [](const auto& a, const auto& b) { return a.second.seen < b.second.seen; }));
    }
    Carousel& c = carousels_[carousel];
    c.seen = clock_;
    return c;
}

void LogoStore::drop(Carousels::iterator carousel) {
    images_ -= carousel->second.images.size();
    bytes_ -= carousel->second.bytes;
    for (const auto& [name, information] : carousel->second.information) logos_ -= information.logos.size();
    carousels_.erase(carousel);
}

// Drops the carousel that has been silent the longest, if any is silent. (After
// a change of the ensemble, its subchannel may be gone.)
bool LogoStore::dropSilent(const Carousel& keep) {
    auto oldest = carousels_.end();
    for (auto it = carousels_.begin(); it != carousels_.end(); ++it) {
        if (&it->second == &keep || clock_ - it->second.seen < SILENT) continue;
        if (oldest == carousels_.end() || it->second.seen < oldest->second.seen) oldest = it;
    }
    if (oldest == carousels_.end()) return false;
    drop(oldest);
    return true;
}

bool LogoStore::named(const Carousel& c, const std::string& name) {
    return std::any_of(c.information.begin(), c.information.end(),
                       [&](const auto& i) { return i.second.logos.count(name) != 0; });
}

// Makes room in a carousel for an image of that name: for this many more bytes,
// and for one more image or none
bool LogoStore::makeRoom(Carousel& c, const std::string& name, size_t bytes, size_t images) {
    for (;;) {
        const bool own = c.images.size() + images > MAX_IMAGES || c.bytes + bytes > MAX_BYTES;
        if (!own && images_ + images <= MAX_IMAGES_ALL && bytes_ + bytes <= MAX_BYTES_ALL) return true;

        // Of the images that are not logos, the one not seen for the longest time
        Carousel* from = nullptr;
        std::map<std::string, Image>::iterator oldest;
        for (auto& [id, other] : carousels_) {
            if (own && &other != &c) continue;
            for (auto it = other.images.begin(); it != other.images.end(); ++it) {
                if ((from && it->second.seen >= oldest->second.seen) || (&other == &c && it->first == name) ||
                    named(other, it->first)) continue;
                from = &other;
                oldest = it;
            }
        }
        if (from) {
            from->bytes -= oldest->second.data.size();
            bytes_ -= oldest->second.data.size();
            images_--;
            from->images.erase(oldest);
        } else if (own || !dropSilent(c)) {
            return false;
        }
    }
}

void LogoStore::tellAll() {
    for (auto& [id, c] : carousels_) {
        for (const auto& [name, image] : c.images) tell(c, name);
    }
}

// Tells the services about an image that is their logo, unless they already
// know it as it is now
void LogoStore::tell(Carousel& c, const std::string& name) {
    const auto img = c.images.find(name);
    if (img == c.images.end() || !callback_) return;
    const SpiEnsemble ensemble{ecc_, eid_};
    for (const auto& [object, information] : c.information) {
        const auto range = information.logos.equal_range(name);
        for (auto r = range.first; r != range.second; ++r) {
            const SpiLogo& l = r->second;
            const uint16_t sid = static_cast<uint16_t>(l.sid);
            if (!has_service_(sid) || !ensemble.means({l.has_ensemble, l.ecc, l.eid, l.sid})) continue;
            const auto key = std::make_pair(sid, name);
            const auto told = c.told.find(key);
            if (told != c.told.end() && told->second == img->second.hash) continue;
            if (c.told.size() >= MAX_TOLD) c.told.clear();
            c.told[key] = img->second.hash;
            Logo logo{};
            logo.sid = sid;
            logo.data = img->second.data.data();
            logo.len = img->second.data.size();
            logo.mime_type = imageFileInfo(logo.data, logo.len, logo.width, logo.height);
            if (!logo.width || !logo.height) {
                // not from the image: as the service information says it, or
                // the size its type of logo has
                logo.width = l.width;
                logo.height = l.height;
                if ((!logo.width || !logo.height) && (l.type == 4 || l.type == 6)) {
                    logo.width = l.type == 4 ? 32 : 112;
                    logo.height = 32;
                }
            }
            LOG_DEBUG(MOT, "logo of service 0x" << std::hex << sid << std::dec << ": \"" << name << "\", "
                      << logo.width << "x" << logo.height << ", " << logo.len << " bytes");
            callback_(logo);
        }
    }
}

} // namespace dvbdab
