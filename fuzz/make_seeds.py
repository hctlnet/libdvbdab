#!/usr/bin/env python3
"""Writes the seed inputs of the fuzz harnesses to fuzz/seeds/<harness>/.

All of them are synthetic (no broadcast content): an ensemble with one DAB+
service as EDI, ETI frames with a DAB+, a DAB and a data subchannel, dynamic
label segments as PAD, the files of a programme guide alone and in packets, and
the ensemble again in a transport stream, as ETI(NA) and as ETI(NI). Run it
again after a change; the files are in the repository.
"""
import os
import struct

HERE = os.path.dirname(os.path.abspath(__file__))


def crc16(data, final_xor=0xFFFF):
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc ^ final_xor


FIRE_POLY = 0x782F


def firecode(data):
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ FIRE_POLY) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def write(harness, name, data):
    d = os.path.join(HERE, "seeds", harness)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, name), "wb") as f:
        f.write(bytes(data))


# ---- DAB+ superframe of a 24 kbit/s subchannel: 5 frames of 72 bytes, 3 AUs ----

def superframe(fill):
    fs, audio = 72, 72 * 5 - 3 * 10
    sf = bytearray(fs * 5)
    sf[2] = 0x60  # dac_rate, sbr_flag
    start = [6, 114, 222, audio]
    sf[3] = start[1] >> 4
    sf[4] = ((start[1] & 0x0F) << 4) | (start[2] >> 8)
    sf[5] = start[2] & 0xFF
    for i in range(3):
        n = start[i + 1] - start[i]
        for k in range(n - 2):
            sf[start[i] + k] = fill
        c = crc16(sf[start[i]:start[i] + n - 2])
        sf[start[i] + n - 2] = c >> 8
        sf[start[i] + n - 1] = c & 0xFF
    c = firecode(sf[2:11])
    sf[0], sf[1] = c >> 8, c & 0xFF
    return sf


# ---- FIC of an ensemble with one DAB+ service on subchannel 1 ----

def fib(figs):
    body = bytearray(figs)
    assert len(body) <= 30
    if len(body) < 30:
        body.append(0xFF)
    body += bytes(30 - len(body))
    return body + struct.pack(">H", crc16(body))


def label(text):
    return text.encode("ascii").ljust(16)[:16]


def fic():
    fig00 = bytes([0x05, 0x00, 0x12, 0x34, 0x00, 0x00])
    fig01 = bytes([0x05, 0x01, 0x04, 0x00, 0x88, 0x12])      # subchannel 1, EEP 3-A, 18 CU
    fig02 = bytes([0x06, 0x02, 0x10, 0x01, 0x01, 0x3F, 0x06])  # service 0x1001, DAB+, primary
    fig10 = bytes([0x35, 0x00, 0x12, 0x34]) + label("Fuzz Ensemble") + b"\xFF\x00"
    fig11 = bytes([0x35, 0x01, 0x10, 0x01]) + label("Fuzz Service") + b"\xFF\x00"
    return fib(fig00 + fig01 + fig02) + fib(fig10) + fib(fig11)


# ---- EDI ----

def tag(name, value):
    return name + struct.pack(">I", len(value) * 8) + bytes(value)


def af(dflc, stream):
    deti = struct.pack(">HI", 0x4000 | ((dflc // 250) << 8) | (dflc % 250), 1 << 22) + fic()
    est = bytes([1 << 2, 0, 0]) + bytes(stream)
    tags = tag(b"*ptr", b"DETI\0\0\0\0") + tag(b"deti", deti) + tag(b"est\x01", est)
    pkt = b"AF" + struct.pack(">IHBc", len(tags), dflc & 0xFFFF, 0x90, b"T") + tags
    return pkt + struct.pack(">H", crc16(pkt))


def pf(pseq, findex, fcount, payload):
    hdr = b"PF" + struct.pack(">H", pseq) + findex.to_bytes(3, "big") + fcount.to_bytes(3, "big") + \
        struct.pack(">H", len(payload))
    return hdr + struct.pack(">H", crc16(hdr)) + payload


def records(packets):
    out = bytearray()
    for p in packets:
        out += struct.pack(">H", len(p)) + p
    return out


def edi_seeds():
    frames = []
    for s in range(6):
        sf = superframe(0x40 + s)
        frames += [sf[f * 72:(f + 1) * 72] for f in range(5)]
    afs = [af(i, fr) for i, fr in enumerate(frames)]
    write("edi_stream", "af-adts.seed", bytes([0]) + records(afs))
    write("edi_stream", "af-latm.seed", bytes([1]) + records(afs))
    pfs = []
    for i, a in enumerate(afs):
        h = len(a) // 2
        pfs += [pf(100 + i, 0, 2, a[:h]), pf(100 + i, 1, 2, a[h:])]
    write("edi_stream", "pf.seed", bytes([0]) + records(pfs))
    # with every seventh fragment lost
    write("edi_stream", "pf-loss.seed", bytes([1]) + records([p for i, p in enumerate(pfs) if i % 7 != 3]))


# ---- ETI frames: DAB+ on subchannel 0, DAB on 1, packet mode data on 2 ----

def packet(addr, ci, first, last, data):
    p = bytearray(24)
    p[0] = (ci << 4) | (8 if first else 0) | (4 if last else 0) | (addr >> 8)
    p[1] = addr & 0xFF
    p[2] = len(data)
    p[3:3 + len(data)] = data
    c = crc16(p[:22])
    p[22], p[23] = c >> 8, c & 0xFF
    return p


def data_group(dg_type, seg, last, tid, payload):
    # with CRC, segment field and user access field with a transport id
    dg = bytes([0x70 | dg_type, 0x00]) + struct.pack(">H", (0x8000 if last else 0) | seg) + \
        bytes([0x12]) + struct.pack(">H", tid) + struct.pack(">H", len(payload)) + bytes(payload)
    return dg + struct.pack(">H", crc16(dg))


def packets_of(addr, dg):
    out, ci = bytearray(), 0
    chunks = [dg[i:i + 19] for i in range(0, len(dg), 19)]
    for i, ch in enumerate(chunks):
        out += packet(addr, ci & 3, i == 0, i == len(chunks) - 1, ch)
        ci += 1
    return out


def eti_seeds():
    mp2 = bytearray([0x11]) * 384
    mp2[0:4] = bytes([0xFF, 0xF5, 0x84, 0x00])
    mp2[382:384] = b"\0\0"
    # (the guide in the data subchannel is for service 0x1001, which is the second one here too)
    data = carousel(5, guide_files()[:1]).ljust(20 * 48, b"\0")
    frames = bytearray()
    for s in range(4):
        sf = superframe(0x50 + s)
        for f in range(5):
            n = s * 5 + f
            subs = [sf[f * 72:(f + 1) * 72], mp2[(n % 2) * 192:(n % 2) * 192 + 192], data[n * 48:(n + 1) * 48]]
            fr = bytearray(352)
            fr[5] = len(subs)
            for i, sub in enumerate(subs):
                stl = len(sub) // 8
                fr[8 + i * 4] = i << 2
                fr[8 + i * 4 + 2] = (stl >> 8) & 3
                fr[8 + i * 4 + 3] = stl & 0xFF
            off = 8 + len(subs) * 4 + 4
            for sub in subs:
                fr[off:off + len(sub)] = sub
                off += len(sub)
            frames += fr
    write("eti_frames", "three-subchannels-adts.seed", bytes([0, 12]) + frames)
    write("eti_frames", "three-subchannels-latm.seed", bytes([1, 12]) + frames)


# ---- PAD: dynamic label segments in a variable size X-PAD ----

def segment(toggle, num, last, text):
    first = num == 0
    dg = bytes([(toggle << 7) | (0x40 if first else 0) | (0x20 if last else 0) | (len(text) - 1),
                0 if first else num << 4]) + text
    return dg + struct.pack(">H", crc16(dg))


def pad_frame(dg):
    x = bytes([(5 << 5) | 2, 0]) + dg
    x = x.ljust(26, b"\0")
    return bytes([26]) + x[::-1] + bytes([0x20, 0x02])


def pad_seeds():
    text = b"Artist - Title of a song that is on now"
    segs = [text[i:i + 16] for i in range(0, len(text), 16)]
    out = bytearray()
    for toggle in (0, 1):
        for rep in range(2):
            for i, s in enumerate(segs):
                out += pad_frame(segment(toggle, i, i == len(segs) - 1, s))
        dlplus = bytes([0x12, (toggle << 7) | 3, 0x00, 1, 9, 4])
        out += pad_frame(dlplus + struct.pack(">H", crc16(dlplus)))
    out += bytes([255])  # lost frames
    write("pad", "labels.seed", out)


# ---- MOT files (EN 301 234) and the programme guide (TS 102 371) ----

def mot_parameter(ident, value):
    return bytes([0xC0 | ident, len(value)]) + value


def mot_header(content_type, subtype, name, body, parameters=b""):
    parameters += mot_parameter(0x0C, b"\xF0" + name)
    core = len(body) << 28 | (7 + len(parameters)) << 15 | content_type << 9 | subtype
    return core.to_bytes(7, "big") + parameters


def mot_directory(files):
    entries = b"".join(struct.pack(">H", tid) + header for tid, header, body in files)
    return struct.pack(">IH", 13 + len(entries), len(files)) + bytes(7) + entries


def carousel(addr, files):
    """The packets of a round: the directory, then the files."""
    out = bytearray()
    for group, tid, data in [(6, 1, mot_directory(files))] + [(4, tid, body) for tid, header, body in files]:
        parts = [data[i:i + 200] for i in range(0, len(data), 200)]
        for i, part in enumerate(parts):
            out += packets_of(addr, data_group(group, i, i == len(parts) - 1, tid, part))
    return out


def element(tag, *contents):
    contents = b"".join(contents)
    length = bytes([len(contents)]) if len(contents) < 0xFE else b"\xFE" + struct.pack(">H", len(contents))
    return bytes([tag]) + length + contents


def cdata(tag, text):
    return element(tag, element(0x01, text))


def service_id(sid):
    return bytes([0x40, 0xE0, 0x12, 0x34]) + struct.pack(">H", sid)


def time_point(hour, minute=0):
    # 2025-12-25 UTC: the date (MJD), and hours and minutes in the short form
    return struct.pack(">I", 61034 << 14 | hour << 6 | minute)


def programme(short_id, names, *locations):
    return element(0x1C, element(0x81, short_id.to_bytes(3, "big")), names, *[element(0x19, x) for x in locations])


def on_air(hour, minutes):
    return element(0x2C, element(0x80, time_point(hour)), element(0x81, struct.pack(">H", minutes * 60)))


def guide_files():
    """A programme information file, a service information file and an image, each with its header."""
    scope = element(0x24, element(0x80, time_point(18)), element(0x81, time_point(23)),
                    element(0x25, element(0x80, service_id(0x1001))), element(0x25, element(0x80, service_id(0x1002))))
    schedule = element(
        0x21, scope,
        programme(1, cdata(0x11, b"\x02 at 6") + cdata(0x12, b"\x02 at six o'clock"), on_air(18, 30) + on_air(21, 30)),
        programme(2, cdata(0x11, b"Concert") + element(0x13, cdata(0x1A, b"Short") + cdata(0x1B, b"A long one")), on_air(19, 90)),
        programme(3, cdata(0x11, b"Regional"), on_air(22, 30) + element(0x2D, element(0x80, service_id(0x1002)))))
    guide = element(0x02, element(0x04, b"\x02\x04News"), element(0x06, b"en"), schedule)
    scope_parameters = mot_parameter(0x25, time_point(18)) + mot_parameter(0x26, time_point(23)) + \
        mot_parameter(0x27, service_id(0x1001) + service_id(0x1002))

    logo = element(0x2B, element(0x82, b"logo.png"), element(0x83, b"\x02"), element(0x84, b"\x00\x80"), element(0x85, b"\x00\x80"))
    service = element(0x28, element(0x29, element(0x80, service_id(0x1001))), cdata(0x10, b"RADIO"), element(0x13, logo))
    information = element(0x03, element(0x06, b"en"), element(0x26, element(0x80, b"\xE0\x12\x34"), service))
    png = b"\x89PNG\r\n\x1a\n" + bytes([0, 0, 0, 13]) + b"IHDR" + bytes([0, 0, 0, 32, 0, 0, 0, 32, 8, 2, 0, 0, 0])
    return [(2, mot_header(7, 1, b"guide", guide, scope_parameters), guide),
            (3, mot_header(7, 0, b"services", information), information),
            (4, mot_header(2, 3, b"logo.png", png), png)]


def mot_seeds():
    files = guide_files()
    for name, (tid, header, body) in zip(("guide", "services", "png"), files):
        write("mot_epg", name + ".seed", bytes([1]) + header + body)
    jpg = bytes([0xFF, 0xD8, 0xFF, 0xE0, 0, 4, 0, 0, 0xFF, 0xC0, 0, 11, 8, 0, 128, 0, 128, 1, 1, 0x11, 0])
    write("mot_epg", "jpeg.seed", bytes([1]) + mot_header(2, 1, b"logo.jpg", jpg) + jpg)
    # frames of 96 bytes; at the end a file of another service that comes without a directory
    header = mot_header(2, 1, b"slide.jpg", jpg)
    write("mot_epg", "carousel.seed", bytes([3 << 1]) + carousel(7, files) +
          packets_of(8, data_group(3, 0, True, 9, header)) + packets_of(8, data_group(4, 0, True, 9, jpg)))


# ---- TS for the ETI-NA and TS NI inputs and the scanner ----

def eti_ni(n, stream):
    """Frame n without its unused end: the FIC and one stream on subchannel 1."""
    words = 1 + 1 + 96 // 4 + len(stream) // 4
    head = bytes([n % 250, 0x81, (n % 8) << 5 | 1 << 3 | words >> 8, words & 0xFF,
                  1 << 2, 0, 0x22 << 2, len(stream) // 8, 0xFF, 0xFF])
    head += struct.pack(">H", crc16(head))
    main = fic() + bytes(stream)
    main += struct.pack(">H", crc16(main))
    sync = b"\xFF\xF8\xC5\x49" if n % 2 else b"\xFF\x07\x3A\xB6"
    return sync + head + main + b"\xFF" * 6


def eti_na(frame):
    """The multiframe of E1 frames that carries it (ETS 300 799, variant 5592)."""
    frame = frame.ljust(6144, b"\x55")
    out, pos = bytearray(), 4
    for superblock in range(3):
        rows = [bytearray(240) for _ in range(8)]
        for r in range(8):
            for c in range(235):
                if r < 2 and c % 30 == 0:
                    if r == 0:
                        rows[r][c] = (c // 30) << 5 | superblock << 3
                else:
                    rows[r][c] = frame[pos]
                    pos += 1
        k = 0
        for i in range(2048):
            if i % 32 == 0:
                out.append(0xDF if i // 32 % 2 else 0x9B)
            elif i % 32 == 16:
                out.append(0)
            else:
                out.append(rows[k % 8][k // 8])
                k += 1
    return out


def ts_packet(pid, start, counter, payload):
    return struct.pack(">BHB", 0x47, (0x4000 if start else 0) | pid, 0x10 | (counter & 15)) + payload.ljust(184, b"\xFF")


def ts_seeds():
    frames = []
    for s in range(6):
        sf = superframe(0x60 + s)
        frames += [eti_ni(s * 5 + f, sf[f * 72:(f + 1) * 72]) for f in range(5)]
    e1 = b"".join(bytes(eti_na(f)) for f in frames[:12])
    na = [ts_packet(1000, False, i, b"\xFF" * 12 + e1[at:at + 172]) for i, at in enumerate(range(0, len(e1), 172))]
    ni = []
    for f in frames:
        data = b"\0" + f[4:]      # the pointer field, and the frame without its sync word
        ni += [ts_packet(1000, at == 0, len(ni) + at // 184, data[at:at + 184]) for at in range(0, len(data), 184)]
    # ETI(NI) goes without the unused end of the frames, which makes it two packets for
    # each. ETI(NA) has 36 packets a frame, and it takes 11 frames until there is audio.
    write("ts_inputs", "etina.seed", bytes([0, 12 << 3]) + b"".join(na[:400]))
    write("ts_inputs", "tsni.seed", bytes([1, 0]) + b"".join(ni))
    write("ts_inputs", "scan-etina.seed", bytes([2, 0]) + b"".join(na[:260]))
    write("ts_inputs", "scan-tsni.seed", bytes([2, 0]) + b"".join(ni))


if __name__ == "__main__":
    edi_seeds()
    eti_seeds()
    pad_seeds()
    mot_seeds()
    ts_seeds()
