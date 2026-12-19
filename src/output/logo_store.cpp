#include "logo_store.hpp"
#include "../logging.h"
#include <set>

namespace dvbdab {

static uint32_t fnv1a(const uint8_t* data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) h = (h ^ data[i]) * 16777619u;
    return h;
}

// kept (the service information that names it may come later), and told for
// the services it is a logo of
void LogoStore::image(uint32_t carousel, const std::string& name, const uint8_t* data, size_t len) {
    int w = 0, h = 0;
    if (!callback_ || name.empty() || len > MAX_FILE || !imageFileInfo(data, len, w, h)) return;
    Carousel& c = carousels_[carousel];
    const uint32_t hash = fnv1a(data, len);
    auto it = c.images.find(name);
    if (it != c.images.end()) {
        if (it->second.hash == hash && it->second.data.size() == len) return;   // the carousel came round
        bytes_ -= it->second.data.size();
        images_--;
        c.images.erase(it);
    }
    if (images_ >= MAX_IMAGES || bytes_ + len > MAX_BYTES) return;
    c.images[name] = Image{std::vector<uint8_t>(data, data + len), hash};
    images_++;
    bytes_ += len;
    tell(c, name);
}

void LogoStore::serviceInformation(uint32_t carousel, const uint8_t* data, size_t len) {
    if (!callback_) return;
    Carousel& c = carousels_[carousel];
    const uint32_t hash = fnv1a(data, len);
    if (c.si_seen && hash == c.si_hash) return;
    SpiServiceInfo si;
    if (!parseSpiServiceInformation(data, len, si)) return;
    c.si_seen = true;
    c.si_hash = hash;
    c.logos.clear();
    std::set<std::string> names;
    for (const auto& l : si.logos) {
        if (l.sid > 0xFFFF) continue;   // a data service: none of the TS
        c.logos.emplace(l.url, l);
        names.insert(l.url);
    }
    LOG_DEBUG(MOT, "service information of carousel 0x" << std::hex << carousel << std::dec << ": "
              << si.logos.size() << " logos of services");
    for (const auto& name : names) tell(c, name);
}

void LogoStore::serviceAdded(uint16_t sid) {
    for (auto& [id, c] : carousels_) {
        std::set<std::string> names;
        for (const auto& [name, logo] : c.logos) {
            if (logo.sid == sid) names.insert(name);
        }
        for (const auto& name : names) tell(c, name);
    }
}

// the image `name` to the services it is a logo of, when it is there and
// was not told to them as it is now
void LogoStore::tell(Carousel& c, const std::string& name) {
    auto img = c.images.find(name);
    if (img == c.images.end() || !callback_) return;
    auto range = c.logos.equal_range(name);
    for (auto r = range.first; r != range.second; ++r) {
        const uint16_t sid = static_cast<uint16_t>(r->second.sid);
        if (!has_service_(sid)) continue;
        auto key = std::make_pair(sid, name);
        auto told = c.told.find(key);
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
            logo.width = r->second.width;
            logo.height = r->second.height;
            if ((!logo.width || !logo.height) && (r->second.type == 4 || r->second.type == 6)) {
                logo.width = r->second.type == 4 ? 32 : 112;
                logo.height = 32;
            }
        }
        LOG_DEBUG(MOT, "logo of service 0x" << std::hex << sid << std::dec << ": \"" << name << "\", "
                  << logo.width << "x" << logo.height << ", " << logo.len << " bytes");
        callback_(logo);
    }
}

} // namespace dvbdab
