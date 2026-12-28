// Tests for the packets of a data subchannel (ETSI EN 300 401, clause 5.3) and
// the files that come in them with MOT (ETSI EN 301 234): whole ones in every
// way they can be sent, and nothing wrong when something gets lost, is damaged
// or changes. Synthetic data, no capture needed.

#include "../src/parsers/packet_decoder.hpp"
#include "support/mot_streams.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace dvbdab;
using namespace dvbdab::test;

static int failures = 0;

static void check(bool ok, const std::string& what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) failures++;
}

// Bytes that are different for every seed and in every place
static Bytes contents(size_t size, unsigned seed) {
    std::mt19937 rng(seed);
    Bytes b(size);
    for (auto& v : b) v = static_cast<uint8_t>(rng());
    return b;
}

struct Receiver {
    struct File {
        uint16_t id;
        MOTHeaderInfo header;
        Bytes body;
    };
    PacketDecoder decoder;
    std::vector<File> files;

    Receiver() {
        decoder.setMotCallback([this](uint16_t id, const MOTHeaderInfo& h, const uint8_t* data, size_t len) {
            files.push_back({id, h, Bytes(data, data + len)});
        });
    }
    // One after the other, each in a frame of its own
    void feed(const std::vector<Bytes>& packets) {
        for (const auto& p : packets) decoder.feedSubchannelData(p.data(), p.size());
    }
    bool has(const MotFile& f) const {
        return std::any_of(files.begin(), files.end(), [&](const File& got) {
            return got.id == f.id && got.header.content_name == f.name && got.body == f.body;
        });
    }
};

// ---------------------------------------------------------------------------
// Packets
// ---------------------------------------------------------------------------

static void testPackets() {
    const MotFile file{0x10, 2, 1, "picture.jpg", contents(1000, 1), {}};
    const auto groups = [](const MotFile& f) {
        std::vector<Bytes> g = motSegments(MOT_HEADER, f.id, motHeader(f));
        for (auto& b : motSegments(MOT_BODY, f.id, f.body)) g.push_back(b);
        return g;
    };

    for (size_t size : {24, 48, 72, 96}) {
        Receiver r;
        PacketSender tx;
        tx.size = size;
        for (const auto& g : groups(file)) r.feed(tx.packets(5, g));
        check(r.files.size() == 1 && r.has(file) && r.files[0].header.packet_address == 5 && r.decoder.getCrcErrors() == 0,
              "a file in packets of " + std::to_string(size) + " bytes");
    }

    {
        // A frame holds several packets, and padding where there is nothing to
        // send. With error protection, nine packets without a checksum follow
        // every 94 of 24 bytes.
        Receiver r;
        PacketSender tx;
        for (const auto& g : groups(file)) tx.send(5, g);
        Bytes stream;
        for (int set = 0; set < 3; set++) {
            append(stream, tx.frame(2256));
            for (int i = 0; i < 9; i++) append(stream, fecPacket(i));
        }
        for (size_t at = 0; at + 288 <= stream.size(); at += 288) r.decoder.feedSubchannelData(stream.data() + at, 288);
        check(r.files.size() == 1 && r.has(file) && r.decoder.getCrcErrors() == 0 && r.decoder.getPacketCount() < 100,
              "padding and the packets of the error protection are passed over, and are no errors");
    }

    for (auto between : {PacketSender::Between::EMPTY, PacketSender::Between::COMMAND}) {
        Receiver r;
        PacketSender tx;
        for (const auto& g : groups(file)) r.feed(tx.packets(5, g, between));
        check(r.files.size() == 1 && r.has(file),
              between == PacketSender::Between::COMMAND ? "a command between the packets of a data group is no part of it"
                                                        : "a packet without data between them does no harm");
    }

    {
        // One packet after the other lost, damaged, or sent twice: the file comes with
        // the next round, and never a wrong one
        PacketSender tx;
        std::vector<Bytes> one_round;
        for (const auto& g : groups(file)) {
            for (auto& p : tx.packets(5, g)) one_round.push_back(std::move(p));
        }
        bool lost = true, damaged = true, twice = true, burst = true;
        for (size_t at = 0; at < one_round.size(); at++) {
            Receiver a, b, c, d;
            for (size_t i = 0; i < one_round.size(); i++) {
                Bytes p = one_round[i];
                if (i != at) a.feed({p});
                if (i < at || i >= at + 4) d.feed({p});   // four in a row, so that the index seems to go on
                c.feed({p});
                if (i == at) c.feed({p});
                if (i == at) p[i % 24] ^= 0x10;
                b.feed({p});
            }
            lost = lost && a.files.empty();
            damaged = damaged && b.files.empty() && b.decoder.getCrcErrors() >= 1;
            burst = burst && d.files.empty();
            // (the second round goes on with other index numbers)
            Receiver* const all[] = {&a, &b, &c, &d};
            for (Receiver* r : all) {
                PacketSender again;
                for (const auto& g : groups(file)) r->feed(again.packets(5, g));
            }
            lost = lost && a.files.size() == 1 && a.has(file);
            damaged = damaged && b.files.size() == 1 && b.has(file);
            burst = burst && d.files.size() == 1 && d.has(file);
            twice = twice && !c.files.empty() && c.has(file);
        }
        check(lost, "whichever packet is lost: no file from the rest, and the whole one from the next round");
        check(burst, "the same with four packets in a row, after which the index seems right");
        check(damaged, "the same with a packet damaged, which is counted");
        check(twice, "a packet that comes twice costs no more than its data group");
    }

    {
        // A damaged packet of 96 bytes: the three steps behind it are no packets either,
        // and that is one error
        Receiver r;
        PacketSender tx;
        tx.size = 96;
        std::vector<Bytes> sent;
        for (const auto& g : groups(file)) {
            for (auto& p : tx.packets(5, g)) sent.push_back(std::move(p));
        }
        sent[2][50] ^= 0x01;
        Bytes frame;
        for (const auto& p : sent) append(frame, p);
        r.decoder.feedSubchannelData(frame.data(), frame.size());
        r.decoder.feedSubchannelData(frame.data(), frame.size());
        check(r.decoder.getCrcErrors() == 2 && r.files.empty() && r.decoder.getPacketCount() == 2 * (sent.size() - 1),
              "a damaged packet of 96 bytes is one error, and the packets behind it are read");
    }

    {
        // Two services whose packets alternate
        const MotFile other{0x11, 2, 3, "other.png", contents(900, 2), {}};
        Receiver r;
        PacketSender tx;
        std::vector<Bytes> a, b;
        for (const auto& g : groups(file)) {
            for (auto& p : tx.packets(5, g)) a.push_back(std::move(p));
        }
        for (const auto& g : groups(other)) {
            for (auto& p : tx.packets(1023, g)) b.push_back(std::move(p));
        }
        for (size_t i = 0; i < std::max(a.size(), b.size()); i++) {
            if (i < a.size()) r.feed({a[i]});
            if (i < b.size()) r.feed({b[i]});
        }
        check(r.files.size() == 2 && r.has(file) && r.has(other), "the packets of two services in turn give both files");
    }

    {
        // As many addresses as there are, each with the beginning of a data group: the
        // decoder keeps only some of them, and goes on with new ones
        Receiver r;
        for (unsigned address = 1; address < 1022; address++) r.feed({packet(address, 0, true, false, Bytes(19, 1))});
        PacketSender tx;
        for (const auto& g : groups(file)) r.feed(tx.packets(700, g));
        check(r.files.size() == 1 && r.has(file), "beginnings of data groups on 1021 addresses leave room for a file");
    }

    {
        // What a data group says about itself
        PacketDecoder d;
        std::vector<std::pair<uint16_t, DataGroupHeader>> seen;
        Bytes last;
        d.setDataGroupCallback([&](uint16_t address, const DataGroupHeader& h, const uint8_t* data, size_t len) {
            seen.emplace_back(address, h);
            last.assign(data, data + len);
        });
        PacketSender tx;
        for (const auto& p : tx.packets(300, motSegment(MOT_BODY, 7, true, 0xBEEF, {9, 8, 7}))) d.feedSubchannelData(p.data(), p.size());
        // without a checksum, a segment number or a transport id, but with an extension field
        const Bytes plain = {0x80 | 5, 0x00, 0x11, 0x22, 'd', 'a', 't', 'a'};
        d.feedDataGroup(plain.data(), plain.size());
        check(seen.size() == 2 && seen[0].first == 300 && seen[0].second.type == MOT_BODY && seen[0].second.segment_number == 7 &&
                  seen[0].second.last_segment && seen[0].second.transport_id == 0xBEEF && seen[1].first == 0 &&
                  seen[1].second.type == 5 && !seen[1].second.crc_flag && !seen[1].second.transport_id_flag &&
                  last == Bytes({'d', 'a', 't', 'a'}) && d.getDataGroupCount() == 2,
              "the header of a data group: address, type, segment number and transport id");
        const Bytes cut = {0x70 | MOT_BODY, 0x00, 0x80};
        d.feedDataGroup(cut.data(), cut.size());
        d.feedDataGroup(cut.data(), 0);
        check(seen.size() == 2, "one that ends inside its header is none");
    }
}

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------

static void feedAll(Receiver& r, const std::vector<Bytes>& groups) {
    for (const auto& g : groups) r.decoder.feedDataGroup(g.data(), g.size());
}

// Header mode, the way slideshows are sent: one file after the other
static void testHeaderMode() {
    MotFile file{0x20, 2, 3, "picture.png", contents(600, 3), motParameter(0x26, Bytes(100, 0x55))};
    const std::vector<Bytes> header = motSegments(MOT_HEADER, file.id, motHeader(file), 50), body = motSegments(MOT_BODY, file.id, file.body);
    check(header.size() == 3, "(the header has three segments)");
    {
        Receiver r;
        feedAll(r, header);
        feedAll(r, body);
        check(r.files.size() == 1 && r.has(file) && r.files[0].header.content_type == 2 && r.files[0].header.content_subtype == 3 &&
                  r.files[0].header.body_size == 600,
              "a header in several segments: the name at its end is there");
    }
    {
        // in whatever order
        std::vector<Bytes> all = header;
        all.insert(all.end(), body.begin(), body.end());
        std::mt19937 rng(4);
        bool right = true;
        for (int i = 0; i < 200; i++) {
            std::shuffle(all.begin(), all.end(), rng);
            Receiver r;
            feedAll(r, all);
            right = right && r.files.size() == 1 && r.has(file);
        }
        check(right, "its segments and those of the body in any order");
    }
    {
        // The next picture has the same id, and even the same size. Its header makes
        // worthless what is there of the first one, whatever was lost of the two bodies.
        const MotFile next{file.id, 2, 3, "next.png", contents(600, 5), {}};
        const std::vector<Bytes> next_header = motSegments(MOT_HEADER, next.id, motHeader(next)), next_body = motSegments(MOT_BODY, next.id, next.body);
        std::mt19937 rng(7);
        bool right = true;
        size_t firsts = 0, seconds = 0;
        for (int i = 0; i < 2000; i++) {
            Receiver r;
            const auto lossy = [&](const std::vector<Bytes>& groups) {
                for (const auto& g : groups) {
                    if (rng() % 4) feedAll(r, {g});
                }
            };
            feedAll(r, header);
            lossy(body);
            feedAll(r, next_header);
            lossy(next_body);
            firsts += r.has(file);
            seconds += r.has(next);
            right = right && r.files.size() == static_cast<size_t>(r.has(file)) + static_cast<size_t>(r.has(next));
        }
        check(right && firsts > 500 && seconds > 500, "an id that stands for another file now: never parts of both");

        MotFile changed = file;   // the same header, only the contents are new
        changed.body = contents(600, 6);
        Receiver r;
        for (const MotFile& f : {file, changed, file}) {
            feedAll(r, motSegments(MOT_HEADER, f.id, motHeader(f)));
            feedAll(r, motSegments(MOT_BODY, f.id, f.body));
        }
        check(r.files.size() == 3 && r.files[1].body == changed.body && r.files[2].body == file.body, "one that comes again with other contents");
    }
    {
        Receiver r;
        MotFile zero = file;
        zero.id = 0;
        feedAll(r, motSegments(MOT_HEADER, 0, motHeader(zero)));
        feedAll(r, motSegments(MOT_BODY, 0, zero.body));
        check(r.files.size() == 1 && r.has(zero), "the transport id 0 is one like any other");
    }
    {
        // "Show that picture now": a header without a body, for a file sent earlier
        Receiver r;
        MotFile trigger{file.id, 5, 0, "picture.png", {}, motParameter(0x25, {0, 0, 0, 0})};
        feedAll(r, header);
        feedAll(r, body);
        feedAll(r, motSegments(MOT_HEADER, trigger.id, motHeader(trigger)));
        const bool quiet = r.files.size() == 1;
        feedAll(r, header);
        feedAll(r, body);
        check(quiet && r.files.size() == 2 && r.has(file), "a header that only updates one sent earlier is no file, and is not in the way");
    }
    {
        // The header says how long the body is
        for (int difference : {-100, 100}) {
            Receiver r;
            MotFile wrong = file;
            wrong.body.resize(file.body.size() + static_cast<size_t>(difference), 0x77);
            feedAll(r, motSegments(MOT_HEADER, file.id, motHeader(file)));
            feedAll(r, motSegments(MOT_BODY, file.id, wrong.body));
            const bool none = r.files.empty();
            feedAll(r, motSegments(MOT_HEADER, file.id, motHeader(file)));
            feedAll(r, body);
            check(none && r.files.size() == 1 && r.has(file),
                  difference < 0 ? "a body that is shorter than its header says is dropped, the next one is not"
                                 : "the same with a body that is longer");
        }
    }
}

static void testParameters() {
    const auto read = [](const Bytes& parameters, MOTHeaderInfo& info) {
        size_t size = 0;
        const Bytes h = motHeader({1, 7, 1, "w.EHB", Bytes(1234, 0), parameters});
        return parseMotHeader(h.data(), h.size(), info, size) && size == h.size() && info.valid;
    };
    MOTHeaderInfo plain, rich;
    const bool ok = read({}, plain) &&
                    read([] {
                        Bytes p = {0x05,                     // PermitOutdatedVersions without a value,
                                   0x40 | 0x0A, 0x01,        // Priority with one byte,
                                   0x80 | 0x09, 1, 2, 3, 4}; // Expiration with four
                        append(p, motParameter(0x21, {1, 2}));
                        append(p, motParameter(0x25, {5, 6, 7}));
                        p.insert(p.end(), {0xC0 | 0x27, 0x80, 0x02, 8, 9});   // a length in two bytes
                        return p;
                    }(), rich);
    check(ok && plain.body_size == 1234 && plain.content_type == 7 && plain.content_subtype == 1 && plain.content_name == "w.EHB" &&
              !plain.compressed && !plain.scrambled && plain.parameters.empty() && plain.isForProfile(1) && plain.isForProfile(2),
          "a header and its name");
    check(ok && rich.content_name == "w.EHB" && rich.isForProfile(1) && rich.isForProfile(2) && !rich.isForProfile(3) &&
              rich.parameters.size() == 2 && rich.parameters[0x25] == Bytes({5, 6, 7}) && rich.parameters[0x27] == Bytes({8, 9}),
          "parameters of every length in front of the name");

    // whatever is cut off, nothing behind the end is read (a sanitizer sees it)
    const Bytes h = motHeader({1, 7, 1, "w20261225d1001c0.EHB", Bytes(10, 0), motParameter(0x27, Bytes(12, 1))});
    bool sane = true;
    for (size_t cut = 0; cut <= h.size(); cut++) {
        const Bytes part(h.begin(), h.begin() + static_cast<std::ptrdiff_t>(cut));
        MOTHeaderInfo info;
        size_t size = 0;
        sane = sane && parseMotHeader(part.data(), part.size(), info, size) == (cut >= 7) &&
               (cut < h.size() ? info.content_name.empty() : info.content_name.size() == 20);
    }
    check(sane, "a header that is cut has no name rather than half of one");

    for (int id : {0x11, 0x23}) {
        Receiver r;
        const MotFile file{3, 7, 1, "w.EHB", contents(300, 8), motParameter(id, {1})};
        feedAll(r, motSegments(MOT_DIRECTORY, 1, motDirectory({file})));
        feedAll(r, motSegments(MOT_BODY, 3, file.body));
        check(r.files.empty(), id == 0x11 ? "a compressed file is passed over" : "and a scrambled one");
    }
}

// Directory mode, the way programme guides are sent: a carousel
static void testCarousels() {
    std::vector<MotFile> files;
    for (int i = 0; i < 12; i++) {
        const auto n = static_cast<unsigned>(i);
        files.push_back({static_cast<uint16_t>(100 + i), 7, 1, "file" + std::to_string(i), contents(300 + 70 * n, 10 + n), {}});
    }
    const auto all_of = [](const Receiver& r, const std::vector<MotFile>& of) {
        return std::all_of(of.begin(), of.end(), [&](const MotFile& f) { return r.has(f); });
    };
    const auto directory = [](uint16_t id, const std::vector<MotFile>& of) { return motSegments(MOT_DIRECTORY, id, motDirectory(of)); };
    const auto body = [](const MotFile& f) { return motSegments(MOT_BODY, f.id, f.body, 100); };

    {
        Receiver r;
        for (const auto& f : files) feedAll(r, body(f));
        const bool waiting = r.files.empty();
        feedAll(r, directory(1, files));
        const bool at_once = r.files.size() == files.size() && all_of(r, files);
        for (const auto& f : files) feedAll(r, body(f));
        check(waiting && at_once, "files that come before their directory wait for it");
        check(r.files.size() == 2 * files.size(), "and come again with every round");
    }
    {
        // Every segment is lost in some round: the next ones bring it
        Receiver r;
        std::vector<Bytes> round = directory(1, files);
        for (const auto& f : files) {
            for (auto& g : body(f)) round.push_back(std::move(g));
        }
        std::mt19937 rng(20);
        size_t rounds = 0;
        for (; rounds < 20 && !all_of(r, files); rounds++) {
            for (const auto& g : round) {
                if (rng() % 10 >= 3) r.decoder.feedDataGroup(g.data(), g.size());
            }
        }
        check(all_of(r, files) && rounds <= 8, "with 30 % of the segments lost all files are there after " + std::to_string(rounds) + " rounds");
    }
    {
        // Many files whose segments take turns
        std::vector<MotFile> many;
        for (int i = 0; i < 300; i++) {
            many.push_back({static_cast<uint16_t>(1000 + i), 2, 3, "logo" + std::to_string(i), contents(1500, static_cast<unsigned>(i)), {}});
        }
        Receiver r;
        feedAll(r, directory(1, many));
        for (size_t segment = 0; segment < 15; segment++) {
            for (const auto& f : many) {
                const Bytes g = body(f)[segment];
                r.decoder.feedDataGroup(g.data(), g.size());
            }
        }
        check(r.files.size() == 300 && all_of(r, many), "300 files whose segments take turns are all there after one round");
    }
    {
        // Two carousels in one subchannel. Each has its own ids.
        std::vector<MotFile> other = files;
        for (size_t i = 0; i < other.size(); i++) {
            other[i].name = "other" + std::to_string(i);
            other[i].body = contents(files[i].body.size(), 100 + static_cast<unsigned>(i));
        }
        Receiver r;
        PacketSender tx;
        const auto send = [&](unsigned address, const Bytes& g) { r.feed(tx.packets(address, g)); };
        for (const auto& g : directory(1, files)) send(1, g);
        for (const auto& g : directory(1, other)) send(2, g);
        for (size_t i = 0; i < files.size(); i++) {
            const auto a = body(files[i]), b = body(other[i]);
            for (size_t k = 0; k < a.size(); k++) {
                send(1, a[k]);
                send(2, b[k]);
            }
        }
        bool right = r.files.size() == 24 && all_of(r, files) && all_of(r, other);
        for (const auto& f : r.files) right = right && f.header.packet_address == (f.header.content_name[0] == 'f' ? 1 : 2);
        check(right, "two carousels with the same ids on two packet addresses do not get mixed up");
    }
    {
        // A new directory: one file is gone, one has new contents under the old id - and
        // of both only a part has come yet -, one is new
        Receiver r;
        std::vector<MotFile> later = files;
        later.erase(later.begin());
        later[0].name = "renamed";
        later[0].body = contents(files[1].body.size(), 200);
        later.push_back({200, 7, 1, "added", contents(500, 201), {}});
        feedAll(r, directory(1, files));
        const auto gone = body(files[0]), old = body(files[1]);
        feedAll(r, {gone.begin(), gone.end() - 1});
        feedAll(r, {old.begin() + 1, old.end()});
        feedAll(r, directory(2, later));
        feedAll(r, {gone.end() - 1, gone.end()});
        const bool quiet = r.files.empty();
        for (const auto& f : later) feedAll(r, body(f));
        check(quiet && r.files.size() == later.size() && all_of(r, later), "a new directory replaces the old one with all that belonged to it");
    }
    {
        // A directory whose entries end in the middle: those in front are good
        Receiver r;
        Bytes d = motDirectory(files);
        const size_t end = d.size() - motHeader(files.back()).size();
        d.resize(end + 3);
        feedAll(r, motSegments(MOT_DIRECTORY, 1, d));
        for (const auto& f : files) feedAll(r, body(f));
        check(r.files.size() == files.size() - 1 && !r.has(files.back()), "a directory that is cut lists what is whole");
    }
    {
        Receiver r;
        feedAll(r, directory(1, files));
        r.decoder.reset();
        for (const auto& f : files) feedAll(r, body(f));
        const bool forgotten = r.files.empty();
        feedAll(r, directory(1, files));
        check(forgotten && r.files.size() == files.size() && r.decoder.getPacketCount() == 0, "a reset forgets the directory");
    }
}

// Everything at once: two carousels whose files change now and then - and get another id
// then, as they have to -, with segments lost, doubled and out of order. Each file that
// comes out must be one that was sent like that.
static void testAnything() {
    std::mt19937 rng(99);
    Receiver r;
    std::set<std::pair<std::string, Bytes>> sent;
    std::map<int, std::vector<MotFile>> carousels;
    unsigned made = 1000;
    size_t whole_rounds = 0;
    bool complete = true;
    const auto make = [&](int address, uint16_t id) {
        const std::string name = "c" + std::to_string(address) + "-" + std::to_string(made);
        MotFile f{id, 7, 1, name, contents(rng() % 900 + 1, made), {}};
        made++;
        sent.insert({f.name, f.body});
        return f;
    };
    for (int address : {1, 2}) {
        for (int i = 0; i < 20; i++) carousels[address].push_back(make(address, static_cast<uint16_t>(i)));
    }
    for (int round = 0; round < 300; round++) {
        const bool losses = round % 3 != 2;
        std::vector<std::pair<int, Bytes>> groups;
        for (auto& [address, files] : carousels) {
            if (round % 3 == 0) files[rng() % files.size()] = make(address, static_cast<uint16_t>(made));
            for (auto& g : motSegments(MOT_DIRECTORY, static_cast<uint16_t>(round / 3), motDirectory(files), 150)) groups.emplace_back(address, std::move(g));
            for (const auto& f : files) {
                for (auto& g : motSegments(MOT_BODY, f.id, f.body, 60)) groups.emplace_back(address, std::move(g));
            }
        }
        if (losses) {
            for (size_t i = 0; i + 1 < groups.size(); i++) std::swap(groups[i], groups[std::min(i + rng() % 8, groups.size() - 1)]);
        }
        r.files.clear();
        PacketSender tx;
        for (const auto& [address, g] : groups) {
            if (losses && rng() % 20 == 0) continue;
            const auto packets = tx.packets(static_cast<unsigned>(address), g);
            r.feed(packets);
            if (losses && rng() % 20 == 0) r.feed(packets);
        }
        for (const auto& f : r.files) complete = complete && sent.count({f.header.content_name, f.body});
        if (!losses) {
            bool all = true;
            for (const auto& [address, files] : carousels) {
                for (const auto& f : files) all = all && r.has(f);
            }
            whole_rounds += all;
        }
    }
    check(complete, "300 rounds with changes and losses: no file that was not sent like that");
    check(whole_rounds == 100, "and each of the 100 rounds without losses brings all files");
}

// How much a sender can make the decoder keep
static void testLimits() {
    constexpr size_t LIMIT = 256 * 1024;
    MotDecoder mot(LIMIT);
    std::map<uint16_t, size_t> got;
    mot.setCallback([&](uint16_t id, const MOTHeaderInfo&, const uint8_t*, size_t len) { got[id] = len; });
    const auto add = [&](MotDecoder::Part part, uint16_t id, uint16_t number, bool last, const Bytes& data, uint16_t address = 1) {
        mot.addSegment(address, part, id, number, last, data.data(), data.size());
    };
    const MotFile wanted{7, 2, 3, "wanted.png", contents(5000, 30), {}};
    const Bytes directory = motDirectory({wanted});
    add(MotDecoder::Part::DIRECTORY, 1, 0, true, directory);

    // files that no directory lists, and that never end
    size_t most = 0;
    for (int i = 0; i < 20000; i++) {
        add(MotDecoder::Part::BODY, static_cast<uint16_t>(100 + i), 0, false, contents(500, static_cast<unsigned>(i)));
        most = std::max(most, mot.bytes());
        if (i % 1000 == 0 && i / 1000 < 5) {
            const auto from = wanted.body.begin() + i;
            add(MotDecoder::Part::BODY, 7, static_cast<uint16_t>(i / 1000), i / 1000 == 4, Bytes(from, from + 1000));
        }
    }
    check(most <= LIMIT && most > LIMIT / 2, "20000 beginnings of files take no more than the limit");
    check(got.size() == 1 && got[7] == 5000, "and a file the directory lists is still put together in between");

    // one that is larger than anything a receiver keeps
    for (int i = 0; i < 3000; i++) add(MotDecoder::Part::BODY, 9, static_cast<uint16_t>(i), false, Bytes(1000, 0x11));
    check(mot.bytes() <= LIMIT, "nor does one file without an end");

    // directories without an end, on many addresses
    for (int a = 0; a < 1000; a++) {
        for (int i = 0; i < 20; i++) {
            add(MotDecoder::Part::DIRECTORY, 5, static_cast<uint16_t>(i), false, Bytes(1000, 0x22), static_cast<uint16_t>(10 + a));
        }
    }
    got.clear();
    add(MotDecoder::Part::DIRECTORY, 1, 0, true, directory);
    for (uint16_t i = 0; i < 5; i++) add(MotDecoder::Part::BODY, 7, i, i == 4, Bytes(wanted.body.begin() + i * 1000, wanted.body.begin() + i * 1000 + 1000));
    check(got.size() == 1 && got[7] == 5000 && mot.bytes() <= LIMIT, "and directories without an end on 1000 addresses do not stop a file");
    mot.reset();
    check(mot.bytes() == 0 && mot.objects() == 0, "after a reset nothing is kept");
}

int main() {
    testPackets();
    testHeaderMode();
    testParameters();
    testCarousels();
    testAnything();
    testLimits();
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
