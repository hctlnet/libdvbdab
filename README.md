# libdvbdab

C/C++ library for receiving DAB/DAB+ (Digital Audio Broadcasting) from DVB satellite streams. Supports multiple encapsulation formats and provides a C API for integration with applications like tvheadend.

## Features

- **DAB/DAB+ Audio Decoding**
  - DAB+ (HE-AAC v2) superframe decoding: Fire code sync, Reed-Solomon
    correction of superframes with wrong bytes (2.12 on), AU CRC check
  - DAB (MPEG-1 Layer II) frame extraction
  - Dynamic labels (DLS) from the PAD of DAB+ and DAB (MPEG Layer II) audio:
    data groups checked by their CRC, a label only when all its segments
    came; EBU Latin, UCS-2 and UTF-8 labels. Their DL Plus tags (title,
    artist, ...) go out with the RadioText as RadioText Plus.

- **Lost frames**
  - The frame counter of the ETI frames (FCT) tells lost frames. A DAB+
    superframe keeps its frames at their place. If some of them are lost, the
    AUs that came whole are still put out (with their CRC). With SBR these are
    only the ones before the first lost AU: SBR codes its envelopes relative to
    the AU before, so the rest waits for the next superframe. A superframe
    without its first frame (the header) is lost.
  - The PTS keep the time line: lost AUs and MP2 frames leave a gap.
  - Wrong bytes: each DAB+ superframe carries a Reed-Solomon code,
    RS(120, 110), that corrects up to 5 wrong bytes in each of its code words
    (ETSI TS 102 563 clause 6). When the header of a whole superframe or an AU in
    it fails its check, the code corrects it, and the CRC of each AU drops what
    is still wrong. A superframe without errors costs nothing. Since 2.14 this
    no longer depends on where the frames come from: a receiver that builds ETI
    frames from what it has decoded itself (DAB from an antenna) gives them CRCs
    that match even if its Viterbi decoder has left wrong bytes. An ETI frame
    from ETI-NA or TS NI whose header CRC matches but whose data CRC does not
    goes to the DAB+ and the data subchannels as well, because they have checks
    of their own; for an MP2 subchannel it is lost.
  - Lost TS packets of ETI-NA and TS NI (2.14 on): the continuity counter
    tells how many packets are missing, and zeros take their place. A lost
    packet therefore only damages the frame it was part of, and everything
    behind it stays where it belongs. After a longer outage the frames are
    found again without any help from outside.
  - EDI without PFT FEC: of an AF packet with lost PF fragments the
    subchannels whose bytes came are still taken (the TAG items of the last
    complete AF packet locate them); the others are marked
    (`EtiFrameExCallback`), the C API streamer uses it. The fragments may
    arrive in any order, and those of several AF packets may be interleaved.
    When one is missing, the frames behind it wait up to about 70 ms for it
    (2.14 on).

- **DAB+ output** (`aac_output` of the streamer config, 2.2 on)
  - DAB+ AUs are 960-sample frames. ADTS cannot say so: decoders take 1024
    samples per AU, and the audio plays 6.7 % slow and about a semitone low.
  - `DVBDAB_AAC_ADTS` (the default): the AUs in ADTS, the PTS on that 1024
    time line.
  - `DVBDAB_AAC_LATM`: the AUs as they came, in LATM/LOAS (stream type 0x11)
    with the AudioSpecificConfig of the subchannel (frameLengthFlag, SBR and
    PS signalled explicitly), PTS in real time. Few decoders do SBR with 960
    samples; FFmpeg before 9.0 does not (24 kHz core only).
  - `DVBDAB_AAC_TRANSCODE`: decoded (960 with SBR and PS) - with the AAC
    decoder of FFmpeg 9 or later, or with faad2 (`DVBDAB_AAC_DECODER`) - and
    encoded again with libavcodec as AAC-LC in ADTS, 128 kbit/s per channel:
    plays right with any decoder; lost AUs become silence of their length.
    After lost AUs, or one that did not decode, the decoder starts anew: SBR
    and PS code their envelopes as differences to the frame before, and an AU
    decoded on the state of a frame before the gap gives levels far beyond
    full scale (2.12 on; before, a stream with losses had loud bursts).
    It costs about a tenth of a CPU core per service, so only the services
    whose PMT or audio PID is wanted are transcoded
    (`dvbdab_streamer_set_wanted_pids()`; all until it is called).
    `dvbdab_aac_transcode()` says whether the library was built with it.
  - `DVBDAB_AAC_LC_AND_LATM` (2.11 on): the audio as with
    `DVBDAB_AAC_TRANSCODE`, and the AUs as they came, as with
    `DVBDAB_AAC_LATM`, in a second audio stream of the service (PID 0x1200 +
    subchannel ID, PES stream 0xC1, no PCR), after the first one in the PMT
    and with the same language. A player that takes the first audio stream
    plays AAC-LC; a host that decodes DAB+ itself (into a lossless format
    for its clients, say) takes the AUs without the loss of the transcoding.
    The second stream goes out for every DAB+ service, wanted or not.

- **Multiple Input Formats**
  | Format | Description | Source |
  |--------|-------------|--------|
  | IPv4 | DAB over IP (EDI in UDP) | IPv4 packets the caller took out of MPE or GSE |
  | ETI-NA | ETI Network Adapted | Direct ETI in TS |
  | TSNI | TS NI V.11 | ETI-NI with section headers |

  Since 2.0 the library takes no MPE, GSE or BBFrames: the receiver takes the
  IPv4 packets out of them (tvheadend does) and feeds them one by one
  (`DVBDAB_FORMAT_IPV4`). Up to 1.x the formats `DVBDAB_FORMAT_MPE`, `_GSE`
  and `_BBF_TS` did it in the library; their numbers 1-3 stay unused.

- **Ensembles without FIC**
  - A feed to transmitters that make the FIC themselves (EDI or ETI frames
    with FICF 0) has no ensemble id, no services and no labels. Its audio
    streams are told by how their frames start (MPEG Layer II header, DAB+
    superframe) and become its services: "Service <SubChId>" with the id
    `DVBDAB_SID_NO_FIC_BASE` + SubChId, in an ensemble with the id
    `DVBDAB_EID_NO_FIC` and no label; streams without audio are none

- **Service information from the FIC**
  - Language of each service (FIG 0/5), programme type (FIG 0/17), country,
    local time offset and international table (FIG 0/9), date and time
    (FIG 0/10): in the structures of the API
    (`dvbdab_streamer_get_time()` for the time) and in the TS
  - What the ensemble no longer says about a service is dropped after twelve
    seconds; it is repeated about once a second (2.14 on)
  - A service whose audio is under access control (the CA flag of FIG 0/2) is
    not listed, since the library cannot decode it (2.14 on)

- **MPEG-TS Output**
  - Custom TS muxer (no FFmpeg dependency)
  - DVB SI: PAT, PMT, SDT, EIT schedule (from the programme guide) and EIT
    present/following (the programme of the schedule that is on by the time
    of the ensemble, and the next one), TDT. The SDT says for each service
    which EIT it has.
  - The PMT has the language of the audio (ISO 639-2) when the ensemble
    says it. EIT events are in the language the programme guide says for
    itself (its default language), else in that of the audio, else "und";
    they carry the programme type of the service as their content (genre;
    the RDS types of the international table 1, put into the DVB content
    codes).
  - The PMT of a DAB+ service says what its AAC audio is (AAC_descriptor:
    AAC, HE AAC or HE AAC v2 profile, mono or stereo; AAC profile when it is
    transcoded) once its first superframe was read, in a new version of
    that PMT.
  - The TDT has the time of the ensemble, not the clock of the host: none
    when the ensemble sends no time.
  - Deterministic PID allocation based on subchannel ID: PMT 0x100, audio
    0x1000, RDS 0x1100 (each + subchannel ID)
  - The dynamic label of each service as RDS RadioText, as DVB radio carries
    it: UECP frames in a stream of type 0x89 with an ancillary_data_descriptor
    ("RDS via UECP"), on a change and then every 3 s. tvheadend passes it on
    as "RDS", Kodi shows it. RadioText has at most 64 characters: a longer
    label (DAB has up to 128) goes out whole in parts of up to 64, cut at
    words, each on for 6 s in turn as a new RadioText. The programme guide
    (EIT schedule) stays apart.
  - The whole label in a UECP frame of its own after these, as UECP carries
    a dynamic label of DAB (IEC 62106-10: "DAB dynamic label message", MEC
    0xAA): the DAB character set and up to 128 bytes of text, as on DAB
    itself - in EBU Latin when that has all its characters, else UTF-8 or
    UCS-2, so a label that came from DAB goes whole. Its DL Plus tags follow
    as they are, in a "DAB dynamic label command" (MEC 0x48) with the DL Plus
    tags command of ETSI TS 102 980; a label that ended is removed with
    command 1. A receiver that reads these has the label in one piece, with
    characters RDS has none for, and tags RT+ has no room for.
  - The same label once more (UTF-8, up to 250 bytes) as a manufacturer's
    specific command (MEC 0x2D) with the designation `dl` and the command
    0x01, for receivers made before 2.10.0 that read that. Deprecated: a
    later version no longer sends it; a receiver reads the label from the
    DAB dynamic label message above.
  - The slideshow of a service (MOT in the X-PAD of its audio, ETSI TS 101
    499: JPEG or PNG, usually 320x240 - what stations send differs: the cover
    of the title that plays, the programme that is on, news, traffic, their
    logo) in the same stream, for receivers that know it: the image file in
    pieces of 240 bytes, each a manufacturer's specific command (MEC 0x2D,
    `dl`, command 0x02) with the number of the slide, of the piece and of
    the pieces. The slide that is on goes out at once and again every 20 s;
    only for services someone takes (the wanted PIDs). A receiver that reads
    RDS skips these frames. Deprecated: a later version no longer sends
    them; a receiver takes the slides from the slideshow of RDS2 below.
  - The slideshow also as the slideshow of RDS2 (IEC 62106-6:2023, annex F:
    the ODA 0xFF80), the way an RDS2 encoder takes it over UECP (IEC
    62106-10:2021, A.8): the image as a file of the RDS2 file transfer (MEC
    0x55, 246 bytes per frame; slide S of 0..15 is the file 4 * S, a new
    image of a slide has the next version), the assignment of pipe 0 to the
    ODA (MEC 0x51) and the directory trigger group (MEC 0x56) that says
    which slide is on - sent once the file of the slide is out, then every
    2 s. Each new image is the next slide. The images go as DAB sent them:
    one can be larger than the 16 000 bytes that annex has for a slide (DAB
    has up to 50 kB), and the texts of a slide are not used. Until the `dl`
    pieces above go, each slide is sent in both forms.
  - The DL Plus tags of a label as RadioText Plus (RT+, application 0x4BD7):
    a second UECP frame after the RadioText, with the ODA configuration
    (MEC 0x40) and two tags per ODA data message (MEC 0x46), as Kodi reads
    them. The markers are put from the characters of the label to those of
    the RadioText; each part of a long label has the tags that are in it,
    and a tag across the cut, or one that does not fit the fields of RT+,
    is left out.
  - Traffic announcements as TP and TA (2.12 on): a service that road
    traffic announcements may interrupt (FIG 0/18, ETSI EN 300 401 clause
    8.1.6.1; announcement type 1 of ETSI TS 101 756 table 14) has TP, the
    service whose audio carries one that is on now (FIG 0/19 names its
    subchannel) has TP and TA - the TA/TP message of UECP (MEC 0x03) with
    the RadioText, at once when it changes. A switching that is not
    repeated for 5 s is over (it comes at least once a second while it
    lasts; its end may be lost).
  - A traffic announcement for the cluster of a service that another
    service carries (BR, hr and SWR have clusters of several services, one
    of them carrying it): the RDS of the service has the RDS group 14B of
    EON (IEC 62106-2) with the PI of the carrier - its SId - and TA(ON), as
    a free-format group of UECP (MEC 0x24), with the RadioText while the
    announcement lasts and once with TA(ON) off at its end (2.12 on). A
    receiver can switch to the carrier for it, as a car radio does; Kodi
    passes the group by.
  - The programme type of a service (FIG 0/17) as RDS PTY, the PTY message
    of UECP (MEC 0x07), with the RadioText and at once when it changes
    (2.13 on): the static type of the service, else the dynamic one; only
    with the RDS table (FIG 0/9 international table 1), whose codes are those
    of RDS (IEC 62106-2 annex D).

- **EPG Support**
  - The programme information files of the binary SPI/EPG (ETSI TS 102 371)
    in a MOT carousel: schedules with title, description, and the language
    they are in. The content type of the MOT object tells what a file is, and
    its schedules and its MOT header tell which services it is for. Up to 2.13
    all of this was taken from the file names, which broadcasters are free to
    choose.
  - A file replaces everything the guide had for its services in the period it
    covers: a programme that was moved or cancelled is gone as soon as the new
    file is there. A programme that is broadcast several times appears at each
    of these times (2.14 on).
  - Station logos: the service information file of the guide names the
    images of the carousel that are logos of the services (several sizes
    per service, PNG or JPEG); a callback gets each of them, see
    [Logos](#logos). A TS has no place for them.
  - The programme guide in the X-PAD of an audio service (2.12 on): FIG
    0/13 gives it an X-PAD application type (user application 7, in MSC
    data groups; ETSI EN 300 401 clause 7.4.3), whose data groups go through
    a MOT decoder of their own into the same programme guide, while the
    service is started. Before, only the guide of a data service (packet
    mode) was read. (Seen: a station that sends its service information
    and logos this way, no schedules.)
  - Not used: other MOT objects of the carousel (the log names them at
    level debug); the XML form of SPI (there is a parser for it, nothing
    feeds it)

- **C API** for easy integration with C applications

## Build

### Requirements

- A C++17 compiler (built and tested with GCC 10 to 15 and clang 14 to 18)
- CMake 3.20+
- zlib
- pugixml
- Optional, for `DVBDAB_AAC_TRANSCODE`: libavcodec/libavutil, and as the
  decoder of DAB+ either that libavcodec in version 63 (FFmpeg 9) or later
  (its AAC decoder does HE-AAC with 960-sample frames from FFmpeg 9.0 on) or
  faad2 (found with pkg-config). Another FFmpeg than the one pkg-config
  finds first - FFmpeg 9 built by hand next to an older one of the
  distribution, say: `-DCMAKE_PREFIX_PATH=<its prefix>` (a `PKG_CONFIG_PATH`
  in the environment is searched before it, so it must not name the other
  one), and `-DDVBDAB_AAC_DECODER=FFMPEG` to stop when it is not taken; its
  headers then come before those of any other FFmpeg. A minimal one is
  enough: `./configure --disable-all --enable-avcodec --enable-avutil
  --enable-decoder=aac --enable-encoder=aac --enable-pic` (and
  `--enable-static --disable-shared` for a static one).

### Compile

```bash
cmake -B build
cmake --build build
```

| Option | Default | |
|--------|---------|---|
| `CMAKE_BUILD_TYPE` | `RelWithDebInfo` | |
| `DVBDAB_TRANSCODE` | `AUTO` | DAB+ transcoding: `AUTO` builds it in when libavcodec and a decoder are found (and warns when not), `ON` requires them, `OFF` leaves it out |
| `DVBDAB_AAC_DECODER` | `AUTO` | the decoder of DAB+ for transcoding (2.12 on): `FFMPEG` - the AAC decoder of libavcodec, which must be 63 (FFmpeg 9) or later; `FAAD2` - faad2; `AUTO` - FFmpeg when the libavcodec found is 63 or later, else faad2 |
| `DVBDAB_WARNINGS` | `ON` | `-Wall -Wextra`; everything builds without a warning |
| `DVBDAB_SANITIZE` | `OFF` | ASan and UBSan, for the tests |
| `DVBDAB_FUZZ` | `OFF` | a fuzzing build, see [fuzz/README.md](fuzz/README.md) - never to be installed: checksums are not checked in it |

### Install

```bash
sudo cmake --install build
```

This installs (under `/usr/local` by default):
- the library, `lib/libdvbdab.a`
- `lib/pkgconfig/dvbdab.pc`
- the headers of the API, `include/dvbdab/dvbdab_c.h` (C) and
  `dvbdab.hpp`, `ts_scanner.hpp` (C++)
- headers of the classes inside the library, below `include/dvbdab/`. They
  are no stable interface: they change with any version.

### Link Against Library

The library is static, so its user links what it was built against as well:
pugixml, zlib, the C++ runtime and, with transcoding, libavcodec (and faad2
when it is the decoder).
`dvbdab.pc` lists all of it:

```bash
cc -o myapp myapp.c $(pkg-config --cflags --libs dvbdab)
```

```cmake
find_package(PkgConfig REQUIRED)
pkg_check_modules(DVBDAB REQUIRED IMPORTED_TARGET dvbdab)
target_link_libraries(your_app PkgConfig::DVBDAB)
```

A program that brings its own FFmpeg must link the libavcodec the library
was built with, or one of the same major version: with another one the
library notices at run time, logs an error and does not transcode
(`dvbdab_aac_transcode()` returns 0).

## Usage

Two small programs in [examples/](examples/) are built with the library, so
they are kept working: [streamer.c](examples/streamer.c) (C: a TS with
ETI-NA or TS NI in, the radio services out as a TS) and
[scanner.cpp](examples/scanner.cpp) (C++: the ensembles of a capture).

### C API

```c
#include <dvbdab/dvbdab_c.h>

static void ts_out(void *opaque, const uint8_t *data, size_t len)
{
    fwrite(data, 1, len, (FILE *)opaque);
}

    /* a streamer for the IPv4 packets of one EDI stream (host byte order) */
    dvbdab_streamer_config_t config;
    memset(&config, 0, sizeof(config));
    config.format = DVBDAB_FORMAT_IPV4;
    config.filter_ip = 0xEFC70201;    /* 239.199.2.1 */
    config.filter_port = 1234;

    dvbdab_streamer_t *streamer = dvbdab_streamer_create(&config);
    dvbdab_streamer_set_output(streamer, ts_out, stdout);

    /* the IPv4 packets, one per call, as the MPE or GSE decoder of the
     * receiver gives them */
    while ((len = next_ipv4_packet(packet, sizeof(packet))) > 0) {
        dvbdab_streamer_feed(streamer, packet, len);

        /* services and subchannels are known: start the output */
        if (!started && dvbdab_streamer_is_basic_ready(streamer)) {
            dvbdab_streamer_start_all(streamer);
            started = 1;
        }
    }

    dvbdab_streamer_destroy(streamer);
```

For ETI-NA and TS NI the streamer is fed TS packets instead, and `pid` takes
the place of the address. The streamer finds out by itself how the frames of
an ETI-NA stream are packed; with the `eti_padding` that the scanner has
found it starts a little sooner. Feed it every packet of the PID as it was
received, including those with the transport error indicator, because it
counts them.

An ensemble that changes while the stream runs is followed: services that
come are added (and started, after `dvbdab_streamer_start_all()`), services
that go are taken out of PAT and SDT, new labels get into the SDT.

### Scanner

The scanner finds the ETI-NA and TS NI V.11 ensembles of a TS (DAB over IP
is the caller's: its IPv4 packets go to a `DVBDAB_FORMAT_IPV4` streamer;
with `filter_ip` 0 it lists the ensembles of all the streams it sees,
`dvbdab_streamer_get_all_ensembles()`).

```cpp
#include <dvbdab/ts_scanner.hpp>

dvbdab::TsScanner scanner;
scanner.setTimeout(5000);

while (!scanner.isDone() && more_ts(buf, &len)) {
    scanner.feed(buf, len);
}
for (const auto& ensemble : scanner.getResults()) {
    printf("Ensemble: %s (EID=0x%04x, PID %u)\n",
           ensemble.label.c_str(), ensemble.eid, (unsigned)ensemble.pid);
    for (const auto& service : ensemble.services) {
        printf("  Service: %s (SID=0x%04x, subch=%d)\n",
               service.label.c_str(), (unsigned)service.sid, service.subchannel_id);
    }
}
```

### Logging

```c
static void my_log_handler(int level, const char *tag, const char *message)
{
    printf("[%s] %s\n", tag, message);
}

dvbdab_set_log_callback(my_log_handler);
dvbdab_set_log_level(DVBDAB_LOG_DEBUG);
```

Without a callback the library logs to stderr. Callback and level are one
per process, not per handle.

### Threads and order of calls

- A handle (scanner, streamer) is not thread-safe: all calls on one handle
  come from one thread, or the caller serializes them. Two handles are
  independent of each other.
- The output callback and the log callback are called from inside
  `dvbdab_streamer_feed()`, in the thread that feeds. The streamer must not
  be destroyed from inside them.
- `dvbdab_streamer_set_output()` and `dvbdab_streamer_start_all()` may come
  before or after the ensemble is known: called before, the services start
  when it is.
- What `get_*` functions return belongs to the caller and is freed with the
  `free_*` function next to it; it may be used from any thread.

### Statistics

`dvbdab_streamer_get_stats()` counts what came in and went out: ETI frames,
frames missing by their counter, ETI-NA and TS NI frames with a bad CRC, TS
packets missing by their continuity counter (2.14 on), EDI frames put together
from incomplete packets, TS packets that went out.
`dvbdab_streamer_get_service_stats()` has the same for one service: frames,
audio units (DAB+ AUs, MP2 frames), the ones lost or dropped by their CRC,
what the transcoder could not decode, dynamic labels, what the Reed-Solomon
code of the DAB+ superframes corrected (2.12 on), and what the service is
put out as. Both take the size of the caller's structure, so a program
built with an older header keeps working. [examples/streamer.c](examples/streamer.c)
prints them.

### Logos

`dvbdab_streamer_set_logo_callback()` sets a function that gets the logos of
the services: the image file as it was sent, its type (`image/png` or
`image/jpeg`), its size in pixels and the service it belongs to. A service
usually has several logos of different sizes (32x32, 112x32, 128x128,
320x240, 600x600); each is told once, and again when its image changed. They
come with the programme guide of the ensemble, whose carousel takes minutes
to come round, and only from ensembles that send one. The callback runs
inside `dvbdab_streamer_feed()`. Without a callback the images are not kept.

### Versions

`dvbdab_c.h` has the version it describes (`DVBDAB_VERSION_MAJOR`, `_MINOR`,
`_PATCH`), and `dvbdab_version()` / `dvbdab_version_string()` return the one
of the library that is linked. The structures of the API carry no size:
header and library must be of one version. What a version added can be
asked at compile time:

| Macro | Since | |
|-------|-------|---|
| `DVBDAB_HAVE_FORMAT_IPV4` | 1.1.0 | `DVBDAB_FORMAT_IPV4` |
| `DVBDAB_HAVE_AAC_OUTPUT` | 2.2.0 | `aac_output` of the streamer config |
| `DVBDAB_HAVE_WANTED_PIDS` | 2.2.0 | `dvbdab_streamer_set_wanted_pids()` |
| `DVBDAB_HAVE_RDS` | 2.3.0 | dynamic labels as RDS RadioText in the TS |
| `DVBDAB_LABEL_SIZE` | 2.5.0 | labels of 65 bytes (17 before), `dvbdab_version()` |
| `DVBDAB_HAVE_STATS` | 2.5.0 | `dvbdab_streamer_get_stats()`, `dvbdab_streamer_get_service_stats()` |
| `DVBDAB_HAVE_SERVICE_INFO` | 2.5.0 | language and programme type of a service, country and LTO of the ensemble, `dvbdab_streamer_get_time()` |
| `DVBDAB_HAVE_LOGOS` | 2.6.0 | `dvbdab_streamer_set_logo_callback()` |
| `DVBDAB_HAVE_AAC_LC_AND_LATM` | 2.11.0 | `DVBDAB_AAC_LC_AND_LATM`, `DVBDAB_OUT_AAC_LC_AND_LATM`, `DVBDAB_OUT_ADTS_AND_LATM` |
| `DVBDAB_HAVE_RS` | 2.12.0 | the RS code of the DAB+ superframes; `rs_corrected`, `rs_failed`, `headers_repaired` of the service statistics |
| `DVBDAB_HAVE_TRAFFIC` | 2.12.0 | TP and TA in the RDS of the services; the programme guide in the X-PAD |
| `DVBDAB_HAVE_PTY` | 2.13.0 | the programme type in the RDS of the services |
| `DVBDAB_HAVE_TS_LOSS` | 2.14.0 | lost TS packets of ETI-NA and TS NI; `ts_packets_missing` of the statistics |

[CHANGELOG.md](CHANGELOG.md) has what each version changed.

## Tests

```bash
cmake -S . -B build -DDVBDAB_SANITIZE=ON   # ASan and UBSan; leave it out for a plain build
make -C build
(cd build && ctest)
```

`ctest` runs the tests that check themselves with synthetic input - EDI,
ETI-NA and TS NI with lost, damaged and crafted packets, the DAB+ decoder,
dynamic labels and RDS, MOT carousels, the programme guide and the logos, the
TS that goes out (through a small TS checker) - and each fuzz harness over its
seeds. Fuzzing itself: [fuzz/README.md](fuzz/README.md). The other programs in
`tests/` print what they find in a capture; captures are not in the repository.

The ensembles libdvbdab was tested with, by satellite and from the air, and
how each is carried (EDI in MPE or GSE, ETI-NA, TS NI):
[docs/tested-muxes.md](docs/tested-muxes.md).

## Standalone Tools

`edi_info` and `edi_extract` (sources in `tools/`) are built with the library
and not installed. They read the TAG items of the EDI packets directly and
need no FIC.

The tools and tests read MPE captures (`tests/support/mpe_ip_source.hpp`
takes the IPv4 packets out of one PID); with 2.0 they no longer read GSE or
BBFrame captures.

### edi_info - EDI Stream Analyzer

Analyzes EDI streams in MPE captures. Detects audio codec (MP2 or DAB+) by analyzing the subchannel data directly, without requiring FIC.

```bash
./build/edi_info <format> <input.ts> [pid]
```

Example output:
```
=== EDI Stream Analysis ===
File: dump.ts
Format: mpe
AF packets: 10813
DAB mode: 1
FIC present: NO

=== Subchannels ===
Index SCID  Bitrate   Codec       Frames    Header
----------------------------------------------------------------------
1     18    160 kbps  MP2         10813     ff fc 94 00 80 fe 44 33
2     17    160 kbps  MP2         10813     ff fc 94 00 d0 90 34 34
6     51    32 kbps   unknown     10813     8f 8f f1 ef 6f fb cf ed
10    62    8 kbps    data        10813     c0 00 60 00 f0 12 74 34
```

### edi_extract - Audio Extractor

Extracts raw audio from EDI subchannels without requiring FIC data.

```bash
./build/edi_extract <format> <input.ts> <subchannel> <output> [pid]
```

Arguments:
- `format`: mpe
- `subchannel`: index (1-64) or "all" for all audio channels
- `output`: output file (or prefix for "all")
- `pid`: PID for MPE format (default 3000)

Examples:
```bash
# Extract single subchannel
./build/edi_extract mpe input.ts 1 channel1.mp2 3000

# Extract all subchannels
./build/edi_extract mpe input.ts all output_ 3000
# Creates: output_1.mp2, output_2.mp2, ..., output_6.raw, ...
```

Output format is determined automatically:
- `.mp2` for detected MPEG-1 Layer II audio
- `.raw` for unknown codec (may be DAB+ or data)

## FIC-less Stream Handling

Some EDI streams do not include FIC (Fast Information Channel) data. Without FIC, ensemble and service labels cannot be discovered through normal means. However:

- **edi_info** can still analyze subchannels by parsing est (subchannel) tags directly
- **edi_extract** can extract raw audio data for manual analysis
- Codec detection works by pattern matching:
  - MP2: Look for 0xFFFC sync word (MPEG-1 Layer II)
  - DAB+: Look for the Fire code of the superframe header
  - Data: Low bitrate (<16 kbps) subchannels

What this gave for one such stream: [docs/ficless-edi-36e.md](docs/ficless-edi-36e.md).

## Architecture

```
Input                            Processing                      Output
─────                            ──────────                      ──────
IPv4 (the caller's, from
MPE or GSE) ─────────────────► UdpExtractor ──► EnsembleManager ──┐
                                                     │           │
                                                     ▼           │
ETI-NA, TS NI ───────────────► EtiInput ─────────────┘           │
                                                                 ▼
                                                     DabStreamProcessor
                                                     (audio decode + TS mux)
                                                                 │
                                                                 ▼
                                                         MPEG-TS Output
                                                    (PAT/PMT/SDT/EIT + Audio)
```

## PID Allocation

Deterministic PID allocation based on subchannel_id:
- PAT PID: `0x0000` (standard)
- PMT PID: `0x0100 + subchannel_id`
- Audio PID: `0x1000 + subchannel_id`
- RDS PID (the dynamic label as RadioText): `0x1100 + subchannel_id`
- SDT PID: `0x0011` (standard)
- EIT PID: `0x0012` (standard)
- TDT PID: `0x0014` (standard)

## Log Levels

| Level | Constant | Description |
|-------|----------|-------------|
| 0 | `DVBDAB_LOG_ERROR` | Errors only |
| 1 | `DVBDAB_LOG_WARN` | Warnings |
| 2 | `DVBDAB_LOG_INFO` | Info (default) |
| 3 | `DVBDAB_LOG_DEBUG` | Debug |
| 4 | `DVBDAB_LOG_TRACE` | Verbose trace |

## References

- ETSI EN 300 401 - DAB system specification
- ETSI TS 102 563 - DAB+ audio (HE-AAC)
- ETSI ETS 300 799 - ETI, the interface to the transmitters (ETI-NI, ETI-NA)
- ETSI TS 102 693, TS 102 821 - EDI, the same over IP
- ETSI EN 301 234 - MOT, the protocol of slides and carousels
- ETSI TS 102 980 - Dynamic Label Plus
- ETSI TS 102 371, TS 102 818 - SPI, the programme guide and the logos
- ISO/IEC 13818-1 - MPEG-2 Systems (TS structure)
- ETSI EN 300 468 - DVB SI (Service Information)

## License

Copyright (C) 2024-2026 L-S-D

libdvbdab is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version ([LICENSE](LICENSE)). It comes without any warranty. A program linked
with the library can only be passed on under the GPL as well.

The DAB+ superframe decoder is ported from `ni2out.c` of eti-tools, which
goes back to OpenDAB, Copyright (C) 2008 David Crawley, GPL version 3 or
later.

Versions up to 2.4.0 were published under the MIT License.

A library built with transcoding uses libavcodec (LGPL 2.1 or later, or
GPL, depending on how it was configured) and, with faad2 as its decoder,
contains faad2 (GPL version 2 or later); both go with the licence of the
library.
`-DDVBDAB_TRANSCODE=OFF` builds a library without them.
