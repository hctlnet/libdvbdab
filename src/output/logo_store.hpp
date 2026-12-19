#pragma once

#include "../parsers/spi_si_parser.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace dvbdab {

/**
 * @brief The logos of the services from the carousels of the programme guide
 *
 * The service information of a carousel names the images that are logos of
 * services (by their ContentName); both come in either order and again with
 * each round. An ensemble can have several carousels - a data service, the
 * X-PAD of each audio service - whose names have nothing to do with each
 * other: each has its images and its service information for itself.
 */
class LogoStore {
public:
    /// A logo of a service: an image file (PNG or JPEG)
    struct Logo {
        uint16_t sid;
        const char* mime_type;   ///< "image/png" or "image/jpeg"
        int width, height;       ///< pixels, as the image says (else as the service information says); 0 = not known
        const uint8_t* data;
        size_t len;
    };

    /// has_service: whether the ensemble has that service
    explicit LogoStore(std::function<bool(uint16_t)> has_service) : has_service_(std::move(has_service)) {}

    /// Each logo of each service is told once, and again when its image
    /// changed. Without a callback nothing is kept.
    void setCallback(std::function<void(const Logo&)> cb) { callback_ = std::move(cb); }

    /// An image object of a carousel
    void image(uint32_t carousel, const std::string& name, const uint8_t* data, size_t len);
    /// The service information of a carousel
    void serviceInformation(uint32_t carousel, const uint8_t* data, size_t len);
    /// A service that came after its logos
    void serviceAdded(uint16_t sid);

private:
    struct Image {
        std::vector<uint8_t> data;
        uint32_t hash;
    };
    struct Carousel {
        std::map<std::string, Image> images;        // by their ContentName
        std::multimap<std::string, SpiLogo> logos;  // what its service information says, by the name of the image
        bool si_seen{false};
        uint32_t si_hash{0};
        std::map<std::pair<uint16_t, std::string>, uint32_t> told;  // service and name: the hash of the image
    };
    void tell(Carousel& c, const std::string& name);

    static constexpr size_t MAX_IMAGES = 512;                // of all carousels
    static constexpr size_t MAX_BYTES = 16 * 1024 * 1024;
    static constexpr size_t MAX_FILE = 1024 * 1024;
    static constexpr size_t MAX_TOLD = 8192;                 // of one

    std::function<bool(uint16_t)> has_service_;
    std::function<void(const Logo&)> callback_;
    std::map<uint32_t, Carousel> carousels_;
    size_t images_{0};
    size_t bytes_{0};
};

} // namespace dvbdab
