// Tests for the limits of the readers of data services: neither bytes that are not
// packets, such as the audio of a subchannel, nor files that are not what they claim
// to be may make them use memory or time without end. No capture needed.

#include "../src/parsers/packet_decoder.hpp"
#include "../src/parsers/ehb_parser.hpp"
#include "support/mot_streams.hpp"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

using namespace dvbdab;

static int failures = 0;

static void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

static size_t g_largest = 0, g_total = 0;
void* operator new(std::size_t n) {
    if (n > g_largest) g_largest = n;
    g_total += n;
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
// (std::stable_sort asks for its buffer like this)
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    if (n > g_largest) g_largest = n;
    g_total += n;
    return std::malloc(n ? n : 1);
}
// (GCC sees the free() of what its own operator new gave and warns: this pair is the match)
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 11
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#define DVBDAB_TEST_DIAGNOSTIC_POP
#endif
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
#ifdef DVBDAB_TEST_DIAGNOSTIC_POP
#pragma GCC diagnostic pop
#endif

static uint64_t seed = 0x9E3779B97F4A7C15ull;
static uint64_t rnd() {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

int main() {
    {
        // 6 hours of a 96 kbit/s subchannel of random bytes
        PacketDecoder dec;
        std::vector<uint8_t> buf(288);
        g_largest = 0;
        for (size_t f = 0; f < 6 * 3600 * 1000 / 24; f++) {
            for (size_t i = 0; i < buf.size(); i += 8) {
                uint64_t r = rnd();
                for (int k = 0; k < 8; k++) buf[i + k] = static_cast<uint8_t>(r >> (8 * k));
            }
            dec.feedSubchannelData(buf.data(), buf.size());
        }
        std::printf("-- random bytes: %zu packets by chance, largest request %zu bytes\n", dec.getPacketCount(), g_largest);
        check(dec.getPacketCount() > 0 && g_largest < 64 * 1024, "random bytes make the decoder take next to no memory");
    }
    {
        // a data group that never ends: first packet, then continuations for ever
        PacketDecoder dec;
        const auto d = std::vector<uint8_t>(19, 0x33);
        g_largest = 0;
        for (int i = 0; i < 20000; i++) {
            const auto p = test::packet(5, i, i == 0, false, d);
            dec.feedSubchannelData(p.data(), p.size());
        }
        check(dec.getPacketCount() == 20000 && g_largest <= 32 * 1024, "a data group without an end is not collected for ever");
    }
    {
        // A header that is far longer than its own size field can say, and then a body in
        // tiny segments: every segment that made the decoder read the header again would
        // make it copy the header, too
        const std::vector<uint8_t> part(1000, 0x00);
        std::vector<uint8_t> core(1000, 0x00);
        core[2] = 0x10;   // a body of 256 bytes, a header of 7
        core[5] = 0x80;
        core[4] = 0x03;
        MotDecoder mot(8 * 1024 * 1024);
        size_t files = 0;
        mot.setCallback([&](uint16_t, const MOTHeaderInfo&, const uint8_t*, size_t len) { files += len == 256; });
        for (uint16_t i = 0; i < 400; i++) mot.addSegment(1, MotDecoder::Part::HEADER, 7, i, i == 399, (i ? part : core).data(), part.size());
        g_total = 0;
        for (int round = 0; round < 10; round++) {
            for (uint16_t i = 0; i < 255; i++) mot.addSegment(1, MotDecoder::Part::BODY, 7, i, false, part.data(), 1);
            mot.addSegment(1, MotDecoder::Part::HEADER, 7, 399, true, part.data(), part.size());
        }
        std::printf("-- a long header: %zu bytes requested for 2550 segments of the body\n", g_total);
        check(files == 0 && g_total < 1024 * 1024, "a header is not read again with each segment of the body");
        mot.addSegment(1, MotDecoder::Part::BODY, 7, 255, true, part.data(), 1);
        check(files == 1 && mot.objects() == 0, "and the file still comes out when its last segment is there");
    }
    {
        // Thousands of files that never end, and a new directory again and again, which lists
        // only one file. If it went through all the others, it would sort them in anew.
        const std::vector<uint8_t> one(1, 0x00);
        MotDecoder mot(8 * 1024 * 1024);
        for (int i = 0; i < 65000; i++) mot.addSegment(1, MotDecoder::Part::BODY, static_cast<uint16_t>(i), 0, false, one.data(), one.size());
        const size_t files = mot.objects();
        g_total = 0;
        for (uint16_t i = 0; i < 200; i++) {
            const auto d = test::motDirectory({{static_cast<uint16_t>(65001 + i % 2), 2, 3, "x", one, {}}});
            mot.addSegment(1, MotDecoder::Part::DIRECTORY, i, 0, true, d.data(), d.size());
        }
        std::printf("-- %zu files being collected: %zu bytes requested for 200 directories\n", files, g_total);
        check(files > 10000 && mot.objects() == files && g_total < 1024 * 1024, "a new directory does not go through the files it does not list");
    }
    {
        EhbParser ehb;
        std::vector<uint8_t> big(2 * 1024 * 1024, 0x02);
        check(!ehb.parse("w20261118d1234.EHB", big.data(), big.size()), "an EHB file of 2 MB is not parsed");
        // garbage of all lengths: survived, and never much memory
        g_largest = 0;
        for (int i = 0; i < 20000; i++) {
            std::vector<uint8_t> junk(rnd() % 2000);
            for (auto& b : junk) b = static_cast<uint8_t>(rnd());
            if (junk.size() > 4 && rnd() % 2) {
                junk[0] = 0x02;  // an EPG element, its length the rest
                junk[1] = 0xFE;
                junk[2] = static_cast<uint8_t>((junk.size() - 4) >> 8);
                junk[3] = static_cast<uint8_t>(junk.size() - 4);
                if (junk.size() > 8) junk[4] = 0x04;  // then a token table
            }
            ehb.parse("w20261118d1234.EHB", junk.data(), junk.size());
        }
        check(g_largest < 8u * 1024 * 1024, "garbage as an EHB file is survived without a large request");
    }

    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
