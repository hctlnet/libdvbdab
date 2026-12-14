# Muxes libdvbdab was tested with

The DAB ensembles below come by satellite, and three from the air through a
software defined radio. They were received with
[tvheadend-ng](https://github.com/hctlnet/tvheadend), whose DAB stages
([tvh-decap](https://github.com/hctlnet/tvh-decap)) hand them to libdvbdab,
and scanned there as sub-muxes: libdvbdab read the ensemble from its stream
and made the transport stream of its services, and the scan read its tables
(PAT, SDT, PMTs) to the end.

- **Checked** is the date of the last scan that did so. 2026-12-14 is
  libdvbdab 2.12.0; an earlier date is an earlier version.
- **Chain** is the way from the transponder to the ensemble, as tvheadend-ng
  and `decap-run` write it.
- **Ensemble** is the label the ensemble sends, and **Services** the number
  of services the scan found.
- Frequencies and symbol rates of the satellites are those a TBS 6909X with
  the Neumo driver locked on, rounded.
- The streams of other kinds that tvh-decap was tested with (DVB-NIP, TS in
  UDP, TS piped in a PID, T2-MI, MicroMPX, audio in RTP) are listed in
  [tvh-decap docs/tested-streams.md](https://github.com/hctlnet/tvh-decap/blob/main/docs/tested-streams.md).

## How the ensembles are carried

| Form | Chain | Where |
| --- | --- | --- |
| EDI in UDP, in the MPE sections of a PID | `mpe pid=… / dab-edi <group>:<port>` | 5°W, 7°E, 10°E, 19.2°E, 23.5°E |
| EDI in UDP, in GSE | `gse … / dab-edi <group>:<port>` | 0.8°W, 36°E |
| ETI-NA in a PID | `dab-eti pid=…` | 9°E; 5°W in input streams of a multistream transponder |
| TS NI in a PID | `dab-tsni pid=…` | 9°E, 39°E |
| ETI from the air, as TS NI | `dab-air / dab-tsni pid=256` | DAB Band III, through an RTL-SDR stick |

## 0.8°W

10717 V, 5400 kS/s, DVB-S2 8PSK 3/4, multistream: GSE in input stream 171
(PLS root 1).

| Chain | Ensemble | Services | Checked |
| --- | --- | --- | --- |
| `gse stream=171 / dab-edi 239.199.2.1:1234` | NRK Reg1 OsAkØs | 19 | 2026-12-14 |
| `gse stream=171 / dab-edi 239.199.2.2:1234` | NRK Reg2 BuTeVe | 19 | 2026-12-14 |
| `gse stream=171 / dab-edi 239.199.2.3:1234` | NRK Reg3 SørRog | 19 | 2026-12-14 |
| `gse stream=171 / dab-edi 239.199.2.4:1234` | NRK Reg4 Vest | 19 | 2026-12-14 |
| `gse stream=171 / dab-edi 239.199.2.5:1234` | NRK Reg5 Innland | 19 | 2026-12-14 |
| `gse stream=171 / dab-edi 239.199.2.6:1234` | NRK Reg6 TrøMøRo | 19 | 2026-12-14 |
| `gse stream=171 / dab-edi 239.199.2.7:1234` | NRK Reg7 NoTrFi | 19 | 2026-12-14 |
| `gse stream=171 / dab-edi 239.199.2.8:1234` | Riks | 19 | 2026-12-14 |

## 5°W

11461 H, 5780 kS/s, DVB-S2 QPSK 3/4: EDI in MPE, PID 301.

| Chain | Ensemble | Services | Checked |
| --- | --- | --- | --- |
| `mpe pid=301 / dab-edi 239.0.1.11:5001` | Métropolitain 1 | 13 | 2026-12-14 |
| `mpe pid=301 / dab-edi 239.0.1.12:5002` | Métropolitain 2 | 13 | 2026-12-14 |

12564 V, 35294 kS/s, DVB-S2 8PSK 2/3, multistream (PLS gold 131070):
ETI-NA in input streams 11, 12 and 21. The input streams need a tuner that
delivers BBFrames (the Neumo driver).

| Chain | Ensemble | Services | Checked |
| --- | --- | --- | --- |
| `bbf-ts stream=11 / dab-eti pid=1000;pad=0;bit=0;inv=0` | DAB+ RAI | 12 | 2026-12-14 |
| `bbf-ts stream=12 / dab-eti pid=1001;pad=0;bit=0;inv=0` | DAB+ RAI Test | 31 | 2026-12-14 |
| `bbf-ts stream=21 / dab-eti pid=1002;pad=0;bit=0;inv=0` | MEDIADAB | 20 | 2026-12-14 |

## 7°E

12568 V, 17016 kS/s, DVB-S2 QPSK 2/3: EDI in MPE, all in PID 101.

| Chain | Ensemble | Services | Checked |
| --- | --- | --- | --- |
| `mpe pid=101 / dab-edi 239.128.57.20:50020` | AllgäuDonauIller | 7 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.128.58.20:50020` | Oberbayern Süd | 9 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.132.1.50:5004` | SWR BW S | 10 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.132.1.51:5004` | SWR BW N | 10 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.132.1.52:5004` | SWR RLP | 13 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.16.242.11:60011` | Oberfranken | 13 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.16.242.13:60013` | Unterfranken | 12 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.16.242.14:60014` | Oberpfalz | 14 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.16.242.15:60015` | Oberbay/Schwaben | 7 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.16.242.16:60016` | Niederbayern | 12 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.16.242.17:60017` | Bayern | 10 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.192.254.200:10000` | hr Radio | 12 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.229.96.33:50000` | NDR SH KI | 8 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.229.96.42:50000` | NDR NDS BS | 8 | 2026-12-14 |
| `mpe pid=101 / dab-edi 239.229.96.43:50000` | NDR MV SN | 8 | 2026-12-14 |

The traffic announcements of a cluster that another service carries (RDS
14B, EON) were seen here: in the ensemble Bayern, BAYERN 3 carries them for
Bayern 2, BR Klassik, BR24 and BR Schlager.

## 9°E

| Transponder | Chain | Ensemble | Services | Checked |
| --- | --- | --- | --- | --- |
| 11728 V, 30000 kS/s, DVB-S2 8PSK 3/4 | `dab-tsni pid=7031` | DAB Italia | 19 | 2026-12-14 |
| 11728 V, 30000 kS/s, DVB-S2 8PSK 3/4 | `dab-tsni pid=7131` | #EuroDab Italia | 20 | 2026-12-14 |
| 12092 H, 27500 kS/s, DVB-S2 8PSK 3/4 | `dab-eti pid=1062;pad=12;bit=0;inv=1` | D1 National | 31 | 2026-12-14 |
| 12092 H, 27500 kS/s, DVB-S2 8PSK 3/4 | `dab-eti pid=1063;pad=12;bit=0;inv=1` | SDL National | 30 | 2026-12-14 |
| 12092 H, 27500 kS/s, DVB-S2 8PSK 3/4 | `dab-eti pid=1065;pad=12;bit=0;inv=1` | D1 National (the PID of D1 Scotland) | 31 | 2026-12-14 |

## 10°E

11221 V, 24760 kS/s, DVB-S2 QPSK 5/6: EDI in MPE, PID 701.

| Chain | Ensemble | Services | Checked |
| --- | --- | --- | --- |
| `mpe pid=701 / dab-edi 239.232.1.201:2048` | Salisbury | 21 | 2026-12-14 ¹ |

¹ The sender writes a wrong CRC-32 into every MPE section, while the UDP
checksum of each datagram holds; the `mpe` stage of tvh-decap takes such
sections from 0.7.1 on.

## 19.2°E

| Transponder | Chain | Ensemble | Services | Checked |
| --- | --- | --- | --- | --- |
| 11604 V, 2220 kS/s, DVB-S QPSK 3/4 | `mpe pid=3000 / dab-edi 228.10.1.5:10010` | WDR NRW | 13 | 2026-12-14 |
| 11604 V, 2220 kS/s, DVB-S QPSK 3/4 | `mpe pid=3000 / dab-edi 228.10.2.5:10010` | WDR Regional | 9 | 2026-12-14 |
| 12461 H, 27500 kS/s, DVB-S QPSK 3/4 | `mpe pid=4121 / dab-edi 239.128.43.43:50043` | DR Deutschland | 14 | 2026-12-14 |
| 12461 H, 27500 kS/s, DVB-S QPSK 3/4 | `mpe pid=4122 / dab-edi 239.128.72.10:50010` | Antenne DE | 16 | 2026-12-14 |

On DR Deutschland, Deutschlandfunk was the station for most of the tests of
the dynamic label, DL Plus and the slideshow (MOT, and as RDS2).

## 23.5°E

12168 V, 27500 kS/s, DVB-S QPSK 3/4: the same two ensembles as on 19.2°E.

| Chain | Ensemble | Services | Checked |
| --- | --- | --- | --- |
| `mpe pid=4121 / dab-edi 239.128.43.43:50043` | DR Deutschland | 14 | 2026-12-14 |
| `mpe pid=4122 / dab-edi 239.128.72.10:50010` | Antenne DE | 16 | 2026-12-14 |

## 36°E

12734 H, 2731 kS/s, DVB-S2 QPSK 1/3: a single GSE stream.

| Chain | Ensemble | Services | Checked |
| --- | --- | --- | --- |
| `gse / dab-edi 224.17.101.98:10198` | – (no FIC) | 8 | 2026-12-14 |

The EDI stream has no FIC: no labels, and the services are its audio
streams (MPEG audio), named by the address. See
[ficless-edi-36e.md](ficless-edi-36e.md).

## 39°E

12242 H, 13383 kS/s, DVB-S2 QPSK 3/4.

| Chain | Ensemble | Services | Checked |
| --- | --- | --- | --- |
| `dab-tsni pid=1010` | ERT DAB | 14 | 2026-12-14 |

## From the air

DAB in Band III, received with an RTL-SDR stick (Nooelec NESDR SMArt v5):
the stage `dab-air` of [tvh-decap-air](https://github.com/hctlnet/tvh-decap-air)
gives the ensemble as ETI frames in a TS (TS NI, PID 256), and the DAB
stage hands it to libdvbdab.

| Block | Chain | Ensemble | Services | Checked |
| --- | --- | --- | --- | --- |
| 6D, 187.072 MHz | `dab-air / dab-tsni pid=256` | DAB+ Austria | 16 | 2026-12-14 |
| 8B, 197.648 MHz | `dab-air / dab-tsni pid=256` | DAB+ MUX 3-OS | 15 | 2026-12-14 |
| 12A, 223.936 MHz | `dab-air / dab-tsni pid=256` | DAB+ MUX 2-OS | 8 | 2026-12-14 |
