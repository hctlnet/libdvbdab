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
 * other: each has its images and its service information for itself. Not every
 * image in a carousel is a logo, so when the room is used up, images that no
 * service information names are dropped first.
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

    /// The ensemble the carousels are received in: its extended country code
    /// and its id (0 = not known). Service information also names services of
    /// other ensembles, and in another country the same id is another service.
    void setEnsemble(uint8_t ecc, uint16_t eid);

    /// An image object of a carousel
    void image(uint32_t carousel, const std::string& name, const uint8_t* data, size_t len);

    /// A service information object of a carousel. A carousel can have several;
    /// one with the name of an earlier one replaces it.
    void serviceInformation(uint32_t carousel, const std::string& name, const uint8_t* data, size_t len);

    /// The ensemble has got a new service: its logos may be here already
    void serviceAdded() { tellAll(); }

private:
    struct Image {
        std::vector<uint8_t> data;
        uint32_t hash{0};
        uint64_t seen{0};    // when it came last
    };
    struct Information {
        std::multimap<std::string, SpiLogo> logos;   // by the name of the image
        uint32_t hash{0};
        uint64_t seen{0};
    };
    struct Carousel {
        std::map<std::string, Image> images;
        std::map<std::string, Information> information;
        std::map<std::pair<uint16_t, std::string>, uint32_t> told;   // service and image: the hash of the image
        size_t bytes{0};     // of all images
        uint64_t seen{0};
    };
    using Carousels = std::map<uint32_t, Carousel>;

    Carousel& touch(uint32_t carousel);
    void drop(Carousels::iterator carousel);
    bool dropSilent(const Carousel& keep);
    bool makeRoom(Carousel& c, const std::string& name, size_t bytes, size_t images);
    static bool named(const Carousel& c, const std::string& name);
    void tell(Carousel& c, const std::string& name);
    void tellAll();

    static constexpr size_t MAX_FILE = 1024 * 1024;
    static constexpr size_t MAX_IMAGES = 512;                    // of a carousel
    static constexpr size_t MAX_BYTES = 8 * 1024 * 1024;
    static constexpr size_t MAX_INFORMATION = 8;
    static constexpr size_t MAX_TOLD = 8192;
    static constexpr size_t MAX_CAROUSELS = 64;                  // and of all of them together
    static constexpr size_t MAX_IMAGES_ALL = 4096;
    static constexpr size_t MAX_BYTES_ALL = 32 * 1024 * 1024;
    static constexpr size_t MAX_LOGOS_ALL = 16384;               // pairs of a service and an image
    static constexpr uint64_t SILENT = 2048;                     // after this many objects of others, a carousel is silent

    std::function<bool(uint16_t)> has_service_;
    std::function<void(const Logo&)> callback_;
    uint8_t ecc_{0};
    uint16_t eid_{0};
    Carousels carousels_;
    size_t images_{0};       // in all carousels
    size_t bytes_{0};        // of all images
    size_t logos_{0};        // in all service information
    uint64_t clock_{0};      // counts the objects
};

} // namespace dvbdab
