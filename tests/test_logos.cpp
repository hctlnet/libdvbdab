// Tests for the logos of the services: the service information file of the
// programme guide (ETSI TS 102 371, built here as the standard says and as
// a real one looks), what an image file is, and the stream processor that
// puts the two together. Synthetic data, no capture needed.

#include "../src/output/dab_stream_processor.hpp"
#include "../src/output/logo_store.hpp"
#include "../src/parsers/spi_si_parser.hpp"
#include "support/guide_files.hpp"
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

using namespace dvbdab;
using namespace dvbdab::test;

static int failures = 0;

static void check(bool ok, const char* what) {
    printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

// The bearer of a service in an ensemble with the country code E0
static Bytes bearer(uint16_t eid, uint32_t sid, bool long_sid = false) { return test::bearer(serviceId(0xE0, eid, sid, long_sid)); }

static Bytes service_info(const Bytes& services) {
    Bytes ensemble = cat({item(0x80, {0xE0, 0x10, 0xEC}), name(0x10, "ENS"), name(0x11, "Ensemble"), services});
    return item(0x03, cat({item(0x06, text("de")), item(0x26, ensemble)}));
}

static Bytes png(int w, int h, uint8_t fill = 0) {
    Bytes b{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13, 'I', 'H', 'D', 'R',
            static_cast<uint8_t>(w >> 24), static_cast<uint8_t>(w >> 16), static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w),
            static_cast<uint8_t>(h >> 24), static_cast<uint8_t>(h >> 16), static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h),
            8, 2, 0, 0, 0};
    b.resize(200, fill);
    return b;
}

static Bytes jpeg(int w, int h) {
    Bytes b{0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0,   // APP0
            0xFF, 0xDB, 0x00, 0x04, 0x00, 0x00,                                                    // (a short DQT)
            0xFF, 0xC2, 0x00, 0x11, 0x08, static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h),
            static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w), 0x03};
    b.resize(120, 0);
    return b;
}

struct Told {
    uint16_t sid;
    std::string mime;
    int w, h;
    size_t len;
};

static void mot(DabStreamProcessor& p, uint16_t tid, int type, int subtype, const std::string& name_, const Bytes& data) {
    MOTHeaderInfo hdr;
    hdr.content_type = static_cast<uint8_t>(type);
    hdr.content_subtype = static_cast<uint16_t>(subtype);
    hdr.content_name = name_;
    hdr.body_size = static_cast<uint32_t>(data.size());
    hdr.valid = true;
    p.onMotObject(tid, hdr, data.data(), data.size());
}

static void add(DabStreamProcessor& p, uint16_t sid, uint8_t subch) {
    TsService s{};
    s.sid = sid;
    s.pmt_pid = static_cast<uint16_t>(0x100 + subch);
    s.audio_pid = static_cast<uint16_t>(0x1000 + subch);
    s.name = "Service";
    s.dabplus = true;
    s.subchannel_id = subch;
    s.bitrate = 64;
    p.addService(s);
}

// What the store keeps: images that are not logos do not crowd out those that are, and
// there is a limit to everything
static void testStore() {
    struct Store {
        std::set<uint16_t> services;
        LogoStore store{[this](uint16_t sid) { return services.count(sid) != 0; }};
        std::vector<std::pair<uint16_t, Bytes>> told;

        Store() {
            store.setEnsemble(0xE0, 0x10EC);
            store.setCallback([this](const LogoStore::Logo& l) { told.push_back({l.sid, Bytes(l.data, l.data + l.len)}); });
        }
        void image(uint32_t carousel, const std::string& name_, const Bytes& data) { store.image(carousel, name_, data.data(), data.size()); }
        void information(uint32_t carousel, const std::string& name_, const Bytes& data) { store.serviceInformation(carousel, name_, data.data(), data.size()); }
        void add(uint16_t sid) {
            services.insert(sid);
            store.serviceAdded();
        }
    };
    const auto large = [](size_t size, uint8_t fill) {
        Bytes b = png(128, 128, fill);
        b.resize(size, fill);
        return b;
    };
    // An element for a service with these logos
    const auto service = [](uint16_t sid, const std::vector<std::string>& images) {
        Bytes b = bearer(0x10EC, sid);
        for (const auto& i : images) append(b, logo(i, 2, 128, 128));
        return item(0x28, b);
    };
    const uint16_t SID = 0xD391;

    for (uint32_t other : {2, 1}) {
        // Slides of another carousel (the X-PAD of a service), or more images in the same one
        Store s;
        s.image(1, "logo.png", png(128, 128, 0x11));
        s.information(1, "si", service_info(service(SID, {"logo.png"})));
        for (int i = 0; i < 2000; i++) s.image(other, "slide" + std::to_string(i), png(320, 240, static_cast<uint8_t>(i)));
        s.add(SID);
        check(s.told.size() == 1 && s.told[0].second == png(128, 128, 0x11),
              other == 2 ? "a logo is still there after 2000 slides of another carousel" : "and after as many images beside it that are no logos");
    }
    {
        // The image came first, and its carousel has as many others as it may
        Store s;
        s.add(SID);
        s.image(1, "logo.png", png(128, 128, 0x11));
        for (int i = 0; i < 600; i++) s.image(2, "slide" + std::to_string(i), png(320, 240));
        s.information(1, "si", service_info(service(SID, {"logo.png"})));
        check(s.told.size() == 1, "an image waits for the service information of its own carousel");
    }
    {
        // Service information in several objects, for example one for each language
        Store s;
        s.add(SID);
        s.add(0xD592);
        s.image(1, "a.png", png(128, 128, 1));
        s.image(1, "b.png", png(128, 128, 2));
        s.image(1, "c.png", png(128, 128, 3));
        for (int round = 0; round < 3; round++) {
            s.information(1, "one", service_info(service(SID, {"a.png"})));
            s.information(1, "two", service_info(service(0xD592, {"b.png"})));
        }
        check(s.told.size() == 2 && s.told[0].first == SID && s.told[1].first == 0xD592, "two service information objects in a carousel do not replace each other");
        s.information(1, "one", service_info(service(SID, {"c.png"})));
        s.image(1, "a.png", png(128, 128, 9));
        check(s.told.size() == 3 && s.told[2].first == SID && s.told[2].second == png(128, 128, 3), "a new version of one does, with all it said");
    }
    {
        // Services of other ensembles are in it as well
        const auto elsewhere = [&](uint8_t ecc, uint16_t eid) {
            return service_info(item(0x28, cat({test::bearer(serviceId(ecc, eid, SID)), logo("logo.png", 2, 128, 128)})));
        };
        Store s;
        s.add(SID);
        s.image(1, "logo.png", png(128, 128));
        s.information(1, "abroad", elsewhere(0xE4, 0x4321));
        const bool none = s.told.empty();
        s.information(1, "neighbour", elsewhere(0xE0, 0x10FA));
        check(none && s.told.size() == 1, "a service with the same id in another country does not give its logo to this one, one in another ensemble of the country does");
    }
    {
        // A carousel holds 8 MB. A logo that no longer fits leaves the previous one in place.
        std::vector<std::string> names;
        for (int i = 0; i < 9; i++) names.push_back("image" + std::to_string(i));
        Store s;
        s.information(1, "si", service_info(service(SID, names)));
        for (size_t i = 0; i < 7; i++) s.image(1, names[i], large(1024 * 1024, static_cast<uint8_t>(i)));
        s.image(1, names[7], large(900 * 1024, 7));
        s.image(1, names[8], large(1024, 8));
        s.image(1, names[7], large(1024 * 1024, 0x77));   // (this would be 1 KB more than there is room for)
        s.image(1, names[8], large(2048, 0x88));
        s.image(1, "other", large(1024 * 1024 + 1, 0x99));
        s.add(SID);
        check(s.told.size() == 9 && s.told[7].second == large(900 * 1024, 7) && s.told[8].second == large(2048, 0x88),
              "with a full carousel a logo stays as it is when the new one does not fit");
    }
    {
        // All carousels together: 32 MB, and 64 of them
        Store s;
        for (uint32_t c = 0; c < 12; c++) {
            s.information(c, "si", service_info(service(SID, {"a", "b", "c", "d"})));
            for (const char* n : {"a", "b", "c", "d"}) s.image(c, n, large(1024 * 1024, static_cast<uint8_t>(c)));
        }
        s.add(SID);
        check(s.told.size() == 32, "all carousels together hold 32 MB");
        // Their ensemble is gone, and the carousels of another one come: the old ones make room
        s.told.clear();
        s.image(100, "logo.png", large(1024 * 1024, 0x55));
        const bool full = s.told.empty();
        for (int round = 0; round < 3000 && s.told.empty(); round++) {
            s.information(100, "si", service_info(service(SID, {"logo.png"})));
            s.image(100, "logo.png", large(1024 * 1024, 0x55));
        }
        check(full && s.told.size() == 1, "carousels that have been silent for a while make room");
    }
    {
        Store s;
        for (uint32_t c = 0; c < 100; c++) {
            s.information(c, "si", service_info(service(SID, {"a"})));
            s.image(c, "a", png(128, 128, static_cast<uint8_t>(c)));
        }
        s.add(SID);
        check(s.told.size() == 64 && s.told[0].second == png(128, 128, 36), "of 100 carousels the last 64 are kept");
    }
    {
        // 5120 small images in ten carousels, more than all of them together may have
        Store s;
        s.add(SID);
        s.image(0, "logo.png", png(128, 128, 0x11));
        s.information(0, "si", service_info(service(SID, {"logo.png"})));
        for (uint32_t c = 0; c < 10; c++) {
            for (int i = 0; i < 511; i++) s.image(c, "image" + std::to_string(i), png(320, 240, static_cast<uint8_t>(c)));
        }
        s.told.clear();
        s.information(1, "si", service_info(service(SID, {"image0"})));
        const bool oldest_gone = s.told.empty();
        s.information(9, "si", service_info(service(SID, {"image0"})));
        check(oldest_gone && s.told.size() == 1 && s.told[0].second == png(320, 240, 9), "of 5120 images in all carousels the oldest are dropped");
        s.add(0xD592);
        s.information(0, "more", service_info(service(0xD592, {"logo.png"})));
        check(s.told.size() == 2 && s.told[1].first == 0xD592 && s.told[1].second == png(128, 128, 0x11), "but not the logos");
    }
}

int main() {
    {
        // the service information file
        Bytes si = service_info(cat({
            item(0x28, cat({bearer(0x10EC, 0xD391), name(0x10, "RADIO 1"), name(0x11, "Radio One"),
                            logo("d391-a.png", 2, 128, 128), item(0x14, {0x80, 0x03, 0x03, 0x06, 0x04})})),
            item(0x28, cat({bearer(0x10EC, 0xD592), bearer(0x10FA, 0xD692), name(0x10, "RADIO 2"),
                            logo("d592-a.png", 2, 128, 128), logo("d592-b.png", 6, 112, 32),
                            logo("d592-c.png", 2, 320, 240), logo("d592-d.png", 4, 0, 0)})),
            item(0x28, cat({bearer(0x10EC, 0xE0D01234, true), logo("data.png", 4, 32, 32)})),
            item(0x28, cat({name(0x10, "no bearer"), logo("none.png", 4, 32, 32)})),
        }));
        SpiServiceInfo out;
        bool ok = parseSpiServiceInformation(si.data(), si.size(), out);
        check(ok && out.has_ensemble && out.ecc == 0xE0 && out.eid == 0x10EC && out.logos.size() == 10,
              "service information: the ensemble and a logo per image and bearer of its service");
        check(ok && out.logos.size() == 10 && out.logos[0].sid == 0xD391 && out.logos[0].url == "d391-a.png" &&
                  out.logos[0].type == 2 && out.logos[0].width == 128 && out.logos[0].height == 128 &&
                  out.logos[1].sid == 0xD592 && out.logos[2].url == "d592-b.png" && out.logos[2].type == 6 &&
                  out.logos[2].width == 112 && out.logos[2].height == 32 && out.logos[4].type == 4 &&
                  out.logos[4].width == 0 && out.logos[5].sid == 0xD692 && out.logos[5].eid == 0x10FA &&
                  out.logos[9].sid == 0xE0D01234 && out.logos[9].url == "data.png",
              "url, type and size of the logos; a service with two bearers; a 32-bit SId");

        // a file byte by byte, as an encoder writes it: the default
        // language, short lengths, the names as CDATA
        const uint8_t real[] = {0x03, 0x61, 0x06, 0x02, 0x64, 0x65, 0x26, 0x5B, 0x80, 0x03, 0xE0, 0x10, 0xEC, 0x10, 0x05,
                                0x01, 0x03, 0x45, 0x4E, 0x53, 0x11, 0x05, 0x01, 0x03, 0x45, 0x4E, 0x53, 0x28, 0x46, 0x29,
                                0x08, 0x80, 0x06, 0x40, 0xE0, 0x10, 0xEC, 0xD3, 0x91, 0x10, 0x07, 0x01, 0x05, 0x52, 0x41,
                                0x44, 0x49, 0x4F, 0x11, 0x07, 0x01, 0x05, 0x52, 0x41, 0x44, 0x49, 0x4F, 0x13, 0x28, 0x2B,
                                0x26, 0x82, 0x19, 'd',  '3',  '9',  '1',  '-',  '0',  '1',  '2',  '3',  '4',  '5',  '6',
                                '7',  '8',  '9',  'a',  'b',  'c',  'd',  'e',  'f',  '.',  'p',  'n',  'g',  0x83, 0x01,
                                0x02, 0x84, 0x02, 0x00, 0x80, 0x85, 0x02, 0x00, 0x80};
        SpiServiceInfo r;
        check(parseSpiServiceInformation(real, sizeof(real), r) && r.eid == 0x10EC && r.logos.size() == 1 &&
                  r.logos[0].sid == 0xD391 && r.logos[0].url == "d391-0123456789abcdef.png" && r.logos[0].width == 128,
              "a file as it is sent");

        // not one, and cut ones
        Bytes epg = item(0x02, item(0x21, {}));
        SpiServiceInfo e;
        check(!parseSpiServiceInformation(epg.data(), epg.size(), e) && !parseSpiServiceInformation(si.data(), 3, e) &&
                  !parseSpiServiceInformation(nullptr, 0, e) && !parseSpiServiceInformation(si.data(), si.size() - 1, e),
              "another file, an empty one and one that is cut are refused");
        bool sane = true;
        for (size_t cut = 0; cut < si.size(); cut++) {
            // the top-level length made to fit: what is inside is cut
            Bytes c(si.begin() + 4, si.begin() + static_cast<std::ptrdiff_t>(cut < 4 ? 4 : cut));
            Bytes f = item(0x03, c);
            SpiServiceInfo o;
            parseSpiServiceInformation(f.data(), f.size(), o);
            sane = sane && o.logos.size() <= 10;
        }
        check(sane, "a file cut anywhere inside gives no more than it has");
    }

    {
        // what an image file is
        int w = -1, h = -1;
        Bytes a = png(32, 32), b = jpeg(320, 240), c = text("GIF89a..........................");
        const char* ma = imageFileInfo(a.data(), a.size(), w, h);
        bool ok = ma && std::string(ma) == "image/png" && w == 32 && h == 32;
        const char* mb = imageFileInfo(b.data(), b.size(), w, h);
        ok = ok && mb && std::string(mb) == "image/jpeg" && w == 320 && h == 240;
        ok = ok && !imageFileInfo(c.data(), c.size(), w, h) && w == 0 && h == 0;
        const char* mc = imageFileInfo(a.data(), 12, w, h);
        ok = ok && mc && w == 0 && h == 0 && !imageFileInfo(a.data(), 4, w, h);
        const char* md = imageFileInfo(b.data(), 28, w, h);
        ok = ok && md && w == 0 && h == 0;
        check(ok, "PNG and JPEG with their size in pixels; anything else is none; a cut one has no size");
    }

    {
        // the processor: the image and the service information, in either order
        DabStreamProcessor p;
        std::vector<Told> told;
        p.setLogoCallback([&](const DabStreamProcessor::ServiceLogo& l) {
            told.push_back({l.sid, l.mime_type, l.width, l.height, l.len});
        });
        p.setEnsemble(0x10EC, "Ensemble", "Ensemble");
        add(p, 0xD391, 1);
        add(p, 0xD592, 2);
        Bytes si = service_info(cat({
            item(0x28, cat({bearer(0x10EC, 0xD391), logo("a.png", 2, 128, 128), logo("a.jpg", 2, 320, 240)})),
            item(0x28, cat({bearer(0x10EC, 0xD592), logo("b.png", 4, 0, 0), logo("a.png", 2, 128, 128)})),
            item(0x28, cat({bearer(0x10EC, 0xD999), logo("c.png", 4, 0, 0)})),
            item(0x28, cat({bearer(0x10EC, 0xD777), logo("late.png", 6, 0, 0)})),
        }));
        mot(p, 1, 2, 3, "a.png", png(128, 128));
        mot(p, 2, 2, 3, "c.png", png(32, 32));
        mot(p, 3, 2, 3, "other.png", png(32, 32));
        check(told.empty(), "an image alone is the logo of no service");
        mot(p, 4, 7, 0, "si.EIB", si);
        check(told.size() == 2 && told[0].sid != told[1].sid && told[0].w == 128 && told[0].mime == "image/png" &&
                  told[0].len == 200,
              "with the service information it is told to the services it belongs to, not to a service that is not there");
        mot(p, 5, 2, 1, "a.jpg", jpeg(320, 240));
        mot(p, 6, 2, 3, "b.png", png(32, 32));
        check(told.size() == 4 && told[2].sid == 0xD391 && told[2].mime == "image/jpeg" && told[2].w == 320 &&
                  told[2].h == 240 && told[3].sid == 0xD592 && told[3].w == 32,
              "an image that comes after the service information is told then");
        // the carousel comes round
        mot(p, 1, 2, 3, "a.png", png(128, 128));
        mot(p, 4, 7, 0, "si.EIB", si);
        mot(p, 6, 2, 3, "b.png", png(32, 32));
        check(told.size() == 4, "the same again is not told again");
        mot(p, 7, 2, 3, "b.png", png(32, 32, 0x55));
        check(told.size() == 5 && told[4].sid == 0xD592, "another image under the same name is told");
        // a service that comes after its logo
        mot(p, 8, 2, 3, "late.png", png(112, 32));
        size_t before = told.size();
        add(p, 0xD777, 3);
        check(before == 5 && told.size() == 6 && told[5].sid == 0xD777 && told[5].w == 112 && told[5].h == 32,
              "a service that is added after its logo came gets it then");
        // not an image, and too much
        mot(p, 9, 2, 3, "b.png", text("not an image at all, whatever its name says"));
        check(told.size() == 6, "a file that is no PNG or JPEG is no logo");
    }

    {
        // without a callback nothing is kept: a callback set later starts from nothing
        DabStreamProcessor p;
        add(p, 0xD391, 1);
        Bytes si = service_info(item(0x28, cat({bearer(0x10EC, 0xD391), logo("a.png", 2, 128, 128)})));
        mot(p, 1, 2, 3, "a.png", png(128, 128));
        mot(p, 2, 7, 0, "x.EIB", si);
        int n = 0;
        p.setLogoCallback([&](const DabStreamProcessor::ServiceLogo&) { n++; });
        mot(p, 2, 7, 0, "x.EIB", si);
        bool none = n == 0;
        mot(p, 1, 2, 3, "a.png", png(128, 128));
        check(none && n == 1, "without a callback the images are not kept");
    }

    {
        // two services, each with a programme guide of its own in its X-PAD,
        // and both call their image the same
        DabStreamProcessor p;
        std::vector<std::pair<uint16_t, uint8_t>> told;
        p.setLogoCallback([&](const DabStreamProcessor::ServiceLogo& l) { told.push_back({l.sid, l.data[l.len - 1]}); });
        add(p, 0xD391, 1);
        add(p, 0xD592, 2);
        auto guide = [&](uint32_t source, uint16_t sid, uint8_t mark) {
            auto object = [&](uint16_t tid, int type, int sub, const char* name, const Bytes& d) {
                MOTHeaderInfo h;
                h.content_type = static_cast<uint8_t>(type);
                h.content_subtype = static_cast<uint16_t>(sub);
                h.content_name = name;
                h.body_size = static_cast<uint32_t>(d.size());
                h.valid = true;
                p.onMotObject(source, tid, h, d.data(), d.size());
            };
            object(1, 7, 0, "si.EIB",
                   service_info(item(0x28, cat({bearer(0x10EC, sid), logo("logo.png", 2, 128, 128)}))));
            object(2, 2, 3, "logo.png", png(128, 128, mark));
        };
        for (int round = 0; round < 3; round++) {
            guide(0x101, 0xD391, 0xAA);
            guide(0x102, 0xD592, 0xBB);
        }
        check(told == std::vector<std::pair<uint16_t, uint8_t>>{{0xD391, 0xAA}, {0xD592, 0xBB}},
              "images of the same name in two carousels: each service has its own, once");
    }

    testStore();
    printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
