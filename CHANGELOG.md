# Changes

What each version changed for a user of the library. The versions are the
tags of the repository.

## 2.14.0

Input
- ETI-NA and TS NI: the continuity counter of the TS packets is watched, and
  zeros take the place of packets that are missing. A lost packet now damages
  only the frame it was part of. Before, it moved everything behind it: every
  loss cost about eight frames of all services in ETI-NA, a longer disturbance
  could leave a stream silent for good, and a single wrong padding byte at the
  start was enough to never find a frame at all. With one packet in a thousand
  lost, about 99.6 % of the frames arrive instead of 59 to 74 %. The statistics
  have the number of missing packets, `ts_packets_missing`
  (`DVBDAB_HAVE_TS_LOSS`).
- The streamer finds the layout of an ETI-NA stream by itself. `eti_padding` is
  a hint that saves it a search; `eti_bit_offset` and `eti_inverted` are no
  longer used.
- The scanner reads ETI-NA and TS NI with the same code as the streamer. It
  finds an ensemble in a stream with losses, too, and a TS NI ensemble whatever
  the value of its frame counter is when the scan begins.
- EDI: the PF fragments of several AF packets may arrive interleaved and in any
  order. A lost fragment costs only the services whose bytes were in it, and
  not the AF packets around it. Two AF packets that arrive in the wrong order
  no longer move all later time stamps by six seconds. When a fragment is
  missing, the frames behind it wait up to about 70 ms for it.
- FIC: labels that belong to another ensemble or to an FM service, and user
  applications of the next configuration, are no longer mixed into the
  ensemble. A label in UCS-2 no longer loses a last character whose second byte
  is 0x20. Announcement support is read with more than seven clusters, too.
- Language, programme type, announcement support and the programme guide in the
  X-PAD are dropped when the ensemble has not repeated them for twelve seconds.
  Before, a subchannel kept the language of the service that had left it, and a
  static programme type hid the dynamic one forever.
- A service whose audio is under access control (CA flag of FIG 0/2) is no
  longer listed: the library cannot decode it.
- A sender that gives its time in hours and minutes only (the short form of FIG
  0/10): the time is taken over when the minute changes. It used to be up to a
  minute slow.
- An ensemble has at most 253 services, as many as fit into a PAT.

Audio
- The Reed-Solomon code of the DAB+ superframes is used whenever something in a
  superframe is wrong, not only for frames whose ETI CRC has failed. A receiver
  that builds ETI frames from what it has decoded itself, such as DAB from an
  antenna, gives them CRCs that match even if bytes are wrong. With one wrong
  byte in each superframe, 38 % of the AUs came out; now all of them do.
- Without SBR, the AUs behind a lost one are put out as well. A superframe with
  a damaged header no longer costs the synchronisation.
- Transcoding: when the decoder refuses a run of AUs, they become silence of
  their length. The time stamps used to run at twice the speed.

Labels, slides and programme guide
- X-PAD fields without a contents indicator list are read in full. They continue
  the last application of the field before, also after a frame without data and
  in short X-PAD. The slides and the guide of stations that leave out the list
  never arrived.
- Labels: the control characters for line and word breaks are understood in
  every character set. A UTF-8 label with a wrong or incomplete character is
  shown as far as it can be read instead of not at all. A new label with the
  toggle bit of the old one is no longer mixed with it and does not take over
  its DL Plus tags. The positions of these tags count the characters as they
  were sent.
- The files of the programme guide are recognised by their MOT content type, and
  they say themselves which services they are for; their names only count when
  nothing else does. A new file replaces everything in the period it covers, so
  programmes that were moved or cancelled disappear. A programme with several
  times appears at each of them. A guide in the X-PAD is also read on
  application type 12.
- MOT: the carousels of several packet addresses on one subchannel are kept
  apart, hundreds of objects may be interleaved, a header may come in several
  segments, and an object whose size is not the one its header names is dropped.
- Logos: images that turn out not to be logos no longer use up the memory for
  those that are, and a service that joins later gets its logos and its guide.
- The guide of services that are not in the TS is not kept, and there is a
  limit to everything that is collected from a stream.

Output
- Tables and RDS go on when a service leaves whose time line was ahead of the
  others (DAB+ in ADTS next to DAB). They used to stop for as long as it was
  ahead.
- Services that share a subchannel share its RDS stream. The programme type and
  the traffic information in it are those of the first service. When that one
  leaves, the stream goes on; it used to end with it.
- EIT: a long guide is divided into as many sections as it needs, each of them
  with a number of its own. "Now" and "next" are right after a change.

Tools and tests
- `edi_info` and `edi_extract` read EDI with the checked reader of the library
  and recognise DAB+ by its Fire code.
- The fuzz harnesses reach the ETI-NA and TS NI input, MOT carousels and the
  programme guide, with seeds made by `fuzz/make_seeds.py`.

C++ API
- Removed: `etina_pipeline.hpp`; `DABParser::get_epg_subchannels()` and
  `DABStreamParser::get_epg_subchannels()`, which were always empty;
  `DabStreamProcessor::flushEarlySchedules()`; from `PacketDecoder` the
  callback and the entries of the MOT directory, `prbs_descramble()` and the
  packet structures.
- New: `parsers/mot_decoder.hpp`, which has `MOTHeaderInfo` and the reassembly
  of MOT objects. `PacketDecoder::feedSubchannelData()` takes the data of
  exactly one frame.

## 2.13.1

Output
- Services that share a subchannel (the variants of a station between their
  regional programmes): when one of them left it or moved to another, the
  other one had no sound until the streamer was made anew. It goes on now,
  and the continuity counters of the shared PIDs with it, also when a
  service comes to a subchannel that runs; the PMT of each of them tells the
  AAC profile.
- A service that is taken again (`dvbdab_streamer_set_wanted_pids()`) no
  longer shows the slide it had when it was left, until the station sends
  the next one.
- Logos: the images and the service information of each carousel are kept
  apart. Two programme guides whose images have the same name gave each
  other's services the wrong logo, with every round of the carousel.
- Transcoding: an AU the decoder takes without giving sound is silence of its
  length. The audio after it came early, by one AU each.
- C API: `dvbdab_streamer_get_ensemble()` sets `is_tsni`.
- C++ API: `LogoStore` (`output/logo_store.hpp`);
  `DabStreamProcessor::ServiceLogo` is its `Logo`. The header
  `parsers/spi_si_parser.hpp`, which `output/dab_stream_processor.hpp`
  includes, is installed.

## 2.13.0

Output
- The RDS of a service has its programme type (FIG 0/17) in the PTY message
  of UECP (MEC 0x07), with the RadioText and at once when it changes: the
  static type of the service, else the dynamic one, and only with the RDS
  table of FIG 0/9 (international table 1), whose codes are those of RDS
  (IEC 62106-2 annex D). A receiver shows it like the PTY of an FM station
  (TVF, Kodi). `DVBDAB_HAVE_PTY`.

## 2.12.0

Input
- The Reed-Solomon code of the DAB+ superframes (RS(120, 110), ETSI TS
  102 563 clause 6) corrects up to 5 wrong bytes in each code word. An ETI
  frame from ETI-NA or TS NI with a right header and a wrong data CRC was
  lost for all its subchannels; DAB+ subchannels now take its data marked as
  damaged, the RS code corrects it once the superframe is whole (its header
  too, which keeps the alignment), and the AU CRC drops what is left. MP2 and
  data subchannels treat such a frame as lost, as before. Measured on 90 s of
  an ensemble in TS NI: one byte changed in every 211th TS packet lost 29 %
  of the AUs before, none now; one TS packet in 97 lost 63 % before, 6 % in
  the first subchannel now (the subchannels before the gap of a shortened
  frame are whole).
- The service statistics count it: `rs_corrected`, `rs_failed`,
  `headers_repaired` (`DVBDAB_HAVE_RS`); `EtiFrameCheckedCallback` of the C++
  API tells damaged subchannels next to lost ones.
- The programme guide in the X-PAD of an audio service (FIG 0/13: the SPI
  user application in data groups on an X-PAD application type) goes into
  the programme guide like that of a data service. Antenne Bayern (7°E,
  ensemble Bayern) sends its service information and its logos (PNG,
  32x32 to 320x240) this way, about every 2.5 minutes; no schedules.
- The X-PAD: a data group length indicator no longer drops the MOT data
  group of the slideshow that is open - it is for the data group that
  starts next, which may be one of another application. A user application
  in data groups is continued with the next application type (EN 300 401
  clause 7.4.3), in a frame without contents indicator as well.
- The MOT objects of the programme guide are told apart by their carousel
  (a packet subchannel or the X-PAD of a service) and transport id; two
  carousels with the same transport id parsed each other's file anew.
- C++ API: `DABService` has `announcement_support`,
  `announcement_clusters` and `xpad_spi_type`; `DABAnnouncement` is an
  announcement on air.

Output
- Transcoding: after lost AUs, or one that did not decode, the decoder of
  the transcoder starts anew. It decoded on, and SBR and PS, which code
  their envelopes as differences to the frame before, made the first AUs
  after a gap many times louder than full scale: a stream with losses had
  loud bursts (with faad2 up to 32 dB, with FFmpeg up to 68 dB above full
  scale). The time line stays: what the decoder held back is silence.
- A short PES with the PCR in its only TS packet (after a gap in the audio)
  had 0xFF bytes in the payload after it; they are stuffing in the
  adaptation field now.
- Traffic announcements as RDS TP and TA (`DVBDAB_HAVE_TRAFFIC`): TP for a
  service that road traffic announcements may interrupt (FIG 0/18), TP and
  TA for the one whose audio carries one that is on (FIG 0/19), as the
  TA/TP message of UECP (MEC 0x03) in its RDS stream - with the RadioText,
  at once when it changes. Kodi and TVF read it. Measured on 7°E: in 20
  minutes switchings on all four ensembles watched (BR, hr, NDR, SWR);
  live through tvh-decap the hr services that carried an announcement had
  TA for its 20 to 41 s.
- A traffic announcement that another service of the cluster carries: the
  RDS of the service has the group 14B of EON with the PI (SId) of the
  carrier and TA(ON), as a free-format group of UECP (MEC 0x24) - a
  receiver can switch over for it. Kodi passes it by (it reads TA/TP of
  other services as its own, so the TA/TP message with their programme
  service number would not do).

Build
- `DVBDAB_AAC_DECODER`: the decoder of DAB+ for transcoding - `FFMPEG`, the
  AAC decoder of libavcodec 63 (FFmpeg 9) or later, which does HE-AAC with
  960-sample frames; `FAAD2`; `AUTO` (the default) takes FFmpeg when the
  libavcodec found is 63 or later, else faad2. On two DAB+ services the two
  decoders give the same level, SBR band and stereo.

## 2.11.0

Output
- A new DAB+ output, `DVBDAB_AAC_LC_AND_LATM` (`DVBDAB_HAVE_AAC_LC_AND_LATM`):
  the audio as with `DVBDAB_AAC_TRANSCODE`, and the AUs as they came in LATM
  in a second audio stream of the service (PID 0x1200 + subchannel ID, after
  the first one in the PMT, with the same language). A host can pass the
  DAB+ audio on without loss (decoded once, into FLAC say) while players
  that take the first audio stream get AAC-LC. Its statistics say
  `DVBDAB_OUT_AAC_LC_AND_LATM` (or `DVBDAB_OUT_ADTS_AND_LATM` where the
  library cannot transcode).

Deprecated
- The manufacturer's commands `dl` 0x01 (the label) and 0x02 (the pieces of
  a slide) in the RDS stream of a service. A later version no longer sends
  them, and each slide then goes out once instead of twice. A receiver reads
  the label from the DAB dynamic label message (MEC 0xAA) with its DL Plus
  tags (MEC 0x48) and takes the slides from the slideshow of RDS2 (MEC 0x55,
  0x51, 0x56), which 2.10.0 sends.

## 2.10.0

Output
- The RDS stream of a service has the whole dynamic label and the slides
  in the forms IEC 62106 has for them, next to the manufacturer's commands
  (`dl` 0x01 and 0x02) of the versions before, which stay.
  - The label as a "DAB dynamic label message" of UECP (MEC 0xAA): the DAB
    character set and up to 128 bytes, as on DAB itself - in EBU Latin when
    that has all the characters, else UTF-8, else UCS-2. Its DL Plus tags
    follow as they are in a "DAB dynamic label command" (MEC 0x48); a label
    that ended is removed with command 1.
  - The slides as the slideshow of RDS2 (IEC 62106-6:2023 annex F, the ODA
    0xFF80) the way UECP carries it: the image as a file of the RDS2 file
    transfer (MEC 0x55), the assignment of pipe 0 (MEC 0x51) and the
    directory trigger group (MEC 0x56) that says which slide is on.
- A slide goes out in both forms: about twice the bytes of its image every
  20 s in the RDS stream of a service someone takes.

## 2.9.3

Build
- No warning of GCC 14 at -O3 in the SDT code any more (a false
  `-Wfree-nonheap-object`); the tables are unchanged.

## 2.9.2

Build
- The headers of libavcodec are no longer put first with `-isystem` when
  they are in `/usr/include` itself (the FFmpeg of Alpine): that moved
  `/usr/include` before the C++ headers and the build stopped with
  "stdlib.h: No such file or directory". Elsewhere they still go first.

## 2.9.1

Input
- ETI-NA: the padding of a packet (the bytes 0xFF before its data) is taken
  from 32 packets, not 5. The data itself begins with 0xFF often - in 43 %
  of the packets of an ensemble measured, up to 12 in a row - and five such
  packets gave a wrong padding: at about every seventh place a stream could
  start, the scanner did not find that ensemble and the streamer gave no
  output for it at all. A scanner that found no sync in a PID tries it
  again, three times, from later packets.
- A scanner without a clock: `dvbdab_scanner_set_timeout(scanner, 0)` takes
  out both its timeout and its early end after a second without DAB. It is
  done when the ensembles it found are read, else it goes on as long as it
  is fed - what a caller needs that reads a capture, faster or slower than
  real time (`DVBDAB_HAVE_SCANNER_NO_CLOCK`). A timeout of 0 ended the scan
  with the first data before.

## 2.9.0

Input
- An ensemble that comes without its FIC (EDI or ETI frames with FICF 0: a
  feed to transmitters that make the FIC themselves) is no longer nothing.
  Its audio streams are told by how their frames start - the header of an
  MPEG Layer II frame of the stream's bitrate (48 kHz, or every second frame
  at 24 kHz), the Fire code of a DAB+ superframe - over 50 frames, and are
  its services: the ensemble has the id `DVBDAB_EID_NO_FIC` (0xFFFF) and no
  label, a service the id `DVBDAB_SID_NO_FIC_BASE` + SubChId and the label
  "Service <SubChId>". Streams that carry no audio are no services. The
  streams are read on: one that comes, goes or carries something else
  changes the ensemble (`DVBDAB_HAVE_NO_FIC`).

## 2.8.0

TS output
- The slideshow of a service (MOT in the X-PAD of its audio) goes out in
  its RDS stream: the image in pieces, each a manufacturer's specific
  command (MEC 0x2D, designation `dl`, command 0x02), at once and again
  every 20 s, for the services someone takes.

## 2.7.0

TS output
- A dynamic label of more than 64 characters is no longer cut: it goes out
  whole, in RadioTexts of up to 64 characters that take turns every 6 s,
  each with the RT+ tags that are in it.
- The whole label (UTF-8) follows the RadioText in a UECP frame of its own,
  a manufacturer's specific command (MEC 0x2D, designation `dl`).

## 2.6.0

C API
- `dvbdab_streamer_set_logo_callback()` (`DVBDAB_HAVE_LOGOS`): the logos of
  the services, from the programme guide of the ensemble. Its service
  information file says which image of the carousel is a logo of which
  service; each logo is told once, with its type and size, and again when
  its image changed.

TS output
- The PMT of a DAB+ service has an AAC_descriptor (profile and level, mono
  or stereo) once its first superframe was read. Each PMT has a version of
  its own: a change of one service no longer gives the PMTs of all of them
  a new version.

## 2.5.0

Licence
- The library is under the GNU General Public License, version 3 or later
  (the DAB+ superframe decoder comes from OpenDAB, which is). Versions up to
  2.4.0 were published under the MIT License.

Input
- EDI: a sender that starts anew (its sequence numbers begin again) is
  followed after 8 packets; before, the stream stayed silent until the
  numbers caught up.
- An ensemble that changes while it is received is followed: services and
  subchannels that come or go, labels that change. Stale entries are dropped
  12 s after they were last announced. Announcements of the next
  configuration (C/N = 1) no longer overwrite the current one.
- No service without a label holds back the others: after 6 s the ensemble
  counts as complete with what is there.
- ETI-NA and TS NI: frames are judged by their two CRCs. A frame with a bad
  header is dropped, one with bad data keeps its FIC out and marks its
  subchannels lost. ETI-NA finds its step again after 8 bad frames (lost TS
  packets shifted it for good before).
- MOT: directory and header are read as EN 301 234 has them.
- UEP subchannel sizes for all 64 table indices; EEP-B sizes.

TS output
- EIT: a title or description longer than 120 bytes is cut after a whole
  UTF-8 character (it could end in half of one).

Service information
- The FIC is read for the language of each service (FIG 0/5), its
  programme type (FIG 0/17), country, local time offset and international
  table of the ensemble (FIG 0/9) and date and time (FIG 0/10).
- C API (`DVBDAB_HAVE_SERVICE_INFO`): `language` and `pty` in
  `dvbdab_service_t`; `has_country`, `ecc`, `lto_half_hours` and
  `international_table` in `dvbdab_ensemble_t`;
  `dvbdab_streamer_get_time()`.
- TS: the PMT has the language of the audio. EIT events are in the language
  of the service - "und" when the ensemble does not say it, where every
  event said "ger" before - and have the programme type as their content
  descriptor. A TDT (PID 0x14) with the time of the ensemble every 5 s.
- The default language of a programme guide file is read: its events are
  in that language in the EIT (WDR: "de", so "ger" as before, now from the
  stream), before the language of the audio and "und".
- TS: EIT present/following (table 0x4E) every 2 s for the services with a
  schedule, by the time of the ensemble. The SDT flags say which service
  has an EIT schedule and an EIT present/following; before, every service
  claimed a schedule.

RadioText Plus
- The DL Plus tags of a dynamic label (title, artist and the like) go out
  with its RadioText as RT+: UECP ODA configuration (MEC 0x40) and ODA data
  (MEC 0x46, application 0x4BD7) in a second frame of the same PES. They
  were decoded and only logged before; the item toggle and item running
  bits are kept now, and tags are taken out of a label by characters, not
  bytes.

C API
- Statistics (`DVBDAB_HAVE_STATS`): `dvbdab_streamer_get_stats()` and
  `dvbdab_streamer_get_service_stats()` - frames that came, were lost or
  failed a CRC, audio units, transcoder errors, labels, TS packets.
- `dvbdab_version()`, `dvbdab_version_string()`, `DVBDAB_VERSION_PATCH`.
- Labels in `dvbdab_service_t` and `dvbdab_ensemble_t` have
  `DVBDAB_LABEL_SIZE` (65) bytes instead of 17, which cut labels with
  letters outside ASCII. **Both structures change their size: callers are
  built anew.**
- A streamer whose ensemble changes updates PAT, PMT and SDT: new services
  are added (and started after `dvbdab_streamer_start_all()`), gone ones
  taken out.
- Transcoding that was asked for and cannot be done (not built in, or a
  libavcodec of another major version is linked) is logged as a warning; the
  latter was not noticed at all before.

Build
- C++17 instead of C++23. `RelWithDebInfo` when no build type is given
  (nothing was optimized before).
- `DVBDAB_TRANSCODE` is `AUTO`, `ON` or `OFF`; `AUTO` warns when faad2 or
  libavcodec is missing.
- `-Wall -Wextra` by default (`DVBDAB_WARNINGS`), no warnings.
- The version of `dvbdab.pc` comes from the header.
- `examples/` with a C and a C++ program, built with the library.
- Gone from the library and the installed headers, unused: `UdpTsStreamer`
  (`output/ts_streamer.hpp`), `output/metadata_bridge.hpp`,
  `output/ehb_schedule_bridge.hpp`, `utils/log_throttle.hpp`,
  `EnsembleManager::setSubchannelChangeCallback()` (the changed callback
  replaces it). The library no longer makes stderr unbuffered.
- The tools `edi_info` and `edi_extract` moved to `tools/`.
- The sections of PAT, PMT, SDT and EIT are built in `output/ts_tables.hpp`
  (`TsService` and the PID constants moved there; `ts_muxer.hpp` includes
  it).
- The SPI parser logs what it skips (level debug); every MOT object of a
  data service is named once in the log (level debug).

## 2.4.0

- TS output: MP2 time stamps from the frame numbers; a PES closes after
  60 ms or 1400 bytes; a PCR per service 400 ms ahead of the PTS; the EIT is
  sent by stream time; an SDT of many services goes out in sections.
- DAB+: a subchannel that changes its size is followed; an AU of one or two
  bytes is none.
- ETI: the FIC of a mode II frame is 96 bytes.
- RadioText: sharp s; characters RDS does not have by what comes closest.
- Tests that check themselves, run by `ctest`; fuzz harnesses for the five
  ways bytes come in (`DVBDAB_FUZZ`), `DVBDAB_SANITIZE`.

## 2.3.1

Fixes for input that is damaged or made up:
- EDI: the header CRC of PF packets is checked; limits for fragments,
  payload and collectors; lengths in AF packets are checked against what
  came. No packet decides how much memory is taken.
- Packet mode, MOT, EHB: limits for data groups, objects, directories and
  programme data. Compressed MOT bodies are no longer inflated.
- DAB+: only frame sizes a subchannel can have.
- TS output: the programme guide is pruned (6 h past, 1024 programmes per
  service); the EIT goes out every 10 s.

## 2.3.0

- PAD decoder anew: dynamic labels are checked by their CRC and put
  together from all their segments; also from DAB (MPEG Layer II) audio.
- The dynamic label of each service as RDS RadioText in the TS (UECP,
  stream type 0x89, PID 0x1100 + subchannel ID). `DVBDAB_HAVE_RDS`.

## 2.2.0

- DAB+ output modes (`aac_output`): ADTS, LATM with 960-sample frames, or
  transcoded to AAC-LC (faad2 and libavcodec, optional).
  `DVBDAB_HAVE_AAC_OUTPUT`, `dvbdab_aac_transcode()`.
- `dvbdab_streamer_set_wanted_pids()`: only services whose PIDs are taken
  are transcoded. `DVBDAB_HAVE_WANTED_PIDS`.

## 2.1.0

- Lost frames: DAB+ superframes by frame number, the AUs of an incomplete
  superframe up to the first lost frame, time stamps that keep the gaps.
- EDI: frames from AF packets with lost PF fragments; the subchannels whose
  bytes are missing are marked.

## 2.0.0

- The library takes no MPE, GSE or BBFrames any more: the receiver takes
  the IPv4 packets out of them and feeds them (`DVBDAB_FORMAT_IPV4`). The
  formats `DVBDAB_FORMAT_MPE`, `_GSE` and `_BBF_TS` are gone.
- Only UDP datagrams to the configured IPv4 address and port are read.

## 1.1.0

- `DVBDAB_FORMAT_IPV4`. `DVBDAB_HAVE_FORMAT_IPV4`.
