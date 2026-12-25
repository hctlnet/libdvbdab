#pragma once
/**
 * @file spi_tlv.hpp
 * @brief The building blocks of the binary files of the DAB programme guide
 *        (SPI, ETSI TS 102 371, clause 4)
 *
 * Internal: shared by the parsers of the service information and of the
 * programme information.
 */

#include <cstddef>
#include <cstdint>

namespace dvbdab {

/// An element or an attribute: its tag and its contents
struct SpiItem {
    uint8_t tag{0};
    const uint8_t* data{nullptr};
    size_t len{0};
    bool whole{true};   ///< false if it claims to be longer than its parent; then it ends where the parent does
};

/// Walks through the attributes and elements that follow each other inside an
/// element, or at the top of a file
class SpiItems {
public:
    SpiItems(const uint8_t* data, size_t len) : data_(data), len_(len) {}
    explicit SpiItems(const SpiItem& parent) : SpiItems(parent.data, parent.len) {}

    /// Gets the next one; false when there is none left
    bool next(SpiItem& item) {
        // The length has one byte, or two or three more after 0xFE and 0xFF
        if (len_ < 2) return false;
        size_t head = 2;
        size_t size = data_[1];
        if (size >= 0xFE) {
            head = size == 0xFE ? 4 : 5;
            if (len_ < head) return false;
            size = 0;
            for (size_t i = 2; i < head; i++) size = size << 8 | data_[i];
        }
        item.tag = data_[0];
        item.whole = size <= len_ - head;
        item.len = item.whole ? size : len_ - head;
        item.data = data_ + head;
        data_ += head + item.len;
        len_ -= head + item.len;
        return true;
    }

private:
    const uint8_t* data_;
    size_t len_;
};

/// A service, the way these files name it (a bearerURI of the "dab:" domain, clause 4.7.6)
struct SpiBearer {
    bool has_ensemble{false};   ///< false: a service of the ensemble that sends the file
    uint8_t ecc{0};
    uint16_t eid{0};
    uint32_t sid{0};
};

/// Reads such a name and returns how many bytes it takes, or 0 if it is not
/// complete. The first byte says what follows: the ensemble (ECC and EId, bit
/// 6), a service id of 32 instead of 16 bits (bit 4) and, at the end, the type
/// of an X-PAD application (bit 5). Version 2 and later always write the
/// ensemble and never the X-PAD type; the files of older encoders may differ.
inline size_t readSpiBearer(const uint8_t* data, size_t len, SpiBearer& out) {
    if (len < 1) return 0;
    const bool ensemble = data[0] & 0x40, xpad = data[0] & 0x20, long_sid = data[0] & 0x10;
    const size_t size = 1u + (ensemble ? 3 : 0) + (long_sid ? 4 : 2) + (xpad ? 1 : 0);
    if (len < size) return 0;
    const uint8_t* p = data + 1;
    out = SpiBearer{};
    if (ensemble) {
        out.has_ensemble = true;
        out.ecc = p[0];
        out.eid = static_cast<uint16_t>(p[1] << 8 | p[2]);
        p += 3;
    }
    for (int i = 0; i < (long_sid ? 4 : 2); i++) out.sid = out.sid << 8 | p[i];
    return size;
}

/// The ensemble a carousel is received in, as far as it is known (0 = not yet)
struct SpiEnsemble {
    uint8_t ecc{0};
    uint16_t eid{0};

    /// Whether a service id means the same service here as in the ensemble the
    /// file names. Files often list a station for every ensemble that has it.
    /// Service ids are unique within a country, so another ensemble of the same
    /// country is as good as this one.
    bool means(const SpiBearer& bearer) const {
        if (!bearer.has_ensemble) return true;
        const bool other_country = ecc && bearer.ecc != ecc;
        const bool other_ensemble = eid && bearer.eid != eid;
        return !(other_country && other_ensemble);
    }
};

} // namespace dvbdab
