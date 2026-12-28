// EDI packets to ETI frames, for the tests that read captures: the parser of
// the library behind one callback.

#pragma once

#include "../../src/dab_stream_parser.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>

namespace dvbdab::test {

class EdiParser {
public:
    using Callback = std::function<void(const uint8_t* eti, size_t len, uint16_t dflc)>;

    explicit EdiParser(Callback cb) : parser_(0, 0) {
        parser_.setEtiCallback([cb = std::move(cb)](const StreamKey&, const uint8_t* eti, size_t len, uint16_t dflc) {
            cb(eti, len, dflc);
        });
    }

    // the payload of a UDP packet: PF or AF
    void feed(const uint8_t* data, size_t len) { parser_.process_edi_packet(data, len); }

private:
    DABStreamParser parser_;
};

} // namespace dvbdab::test
