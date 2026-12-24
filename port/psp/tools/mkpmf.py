#!/usr/bin/env python3
"""Wraps an H.264 elementary stream (Main profile, 144x80, one access unit per frame, each starting with an access
unit delimiter, no B-frames) in a PSMF (.PMF) file laid out like Sony's ICON1.PMF files: a 0x800-byte PSMF header,
then 2048-byte MPEG-2 program stream packs (pack header, video PES 0xE0; the first pack also has the system header
and the private stream 2 table of the first access units' sizes; padding stream 0xBE to fill the last pack).

The stream should look like Sony's too (the XMB crashed on one with x264's defaults): Main profile level 2.1, one
reference frame, no weighted prediction, HRD timing SEI on every frame, and no x264 settings SEI. For example:
  ffmpeg -i in -an -vf scale=144:80,fps=30000/1001,format=yuvj420p -c:v libx264 -profile:v main -level 2.1 \
    -b:v 165k -maxrate 384k -bufsize 768k -x264-params bframes=0:ref=1:weightp=0:aud=1:keyint=48:scenecut=0:\
    repeat-headers=1:nal-hrd=vbr:force-cfr=1:8x8dct=0 -f h264 icon.h264
then this drops the settings SEI (NAL type 6 with payload type 5) before muxing.

usage: mkpmf.py in.h264 out.pmf [template.pmf]
The template (a Sony PMF of the same size) gives the header and system header bytes the encoder does not decide."""
import struct, sys

FRAME = 3003            # 29.97 fps in 90 kHz ticks
FIRST_PTS = 90000       # as Sony's: one second
PACK = 2048
MUX_RATE = 25000        # units of 50 bytes/s
PACK_TICKS = PACK * 90000.0 / (MUX_RATE * 50)
SCR_LEAD = 76850        # the sample's first SCR is this far ahead of its first DTS

SYSTEM_HEADER = bytes.fromhex("000001bb000c80c35180f07fb9e055bde008")


def split_aus(es):
    """Access units, split at the access unit delimiters (00 00 00 01 09)."""
    starts = []
    i = 0
    while True:
        i = es.find(b"\x00\x00\x00\x01\x09", i)
        if i < 0:
            break
        starts.append(i)
        i += 5
    if not starts or starts[0] != 0:
        raise SystemExit("the stream must start with an access unit delimiter (x264 aud=1)")
    starts.append(len(es))
    return [es[starts[k]:starts[k + 1]] for k in range(len(starts) - 1)]


def strip_user_sei(es):
    """Without SEI NAL units of user data (x264's settings text): Sony's streams carry only timing SEI."""
    import re
    starts = [m.start() for m in re.finditer(b"\x00\x00\x01", es)]
    out = bytearray(es[:max(0, starts[0] - 1)] if starts else es)
    for i, s in enumerate(starts):
        b = s - 1 if s > 0 and es[s - 1] == 0 else s
        if i + 1 < len(starts):
            n = starts[i + 1]
            e = n - 1 if es[n - 1] == 0 else n
        else:
            e = len(es)
        if (es[s + 3] & 0x1F) == 6 and es[s + 4] == 5:
            continue
        out += es[b:e]
    return bytes(out)


def ts_bytes(prefix, t):
    return bytes([(prefix << 4) | (((t >> 30) & 7) << 1) | 1,
                  (t >> 22) & 0xFF, (((t >> 15) & 0x7F) << 1) | 1,
                  (t >> 7) & 0xFF, ((t & 0x7F) << 1) | 1])


def pack_header(scr):
    base, ext = int(scr), 0
    b = bytearray(10)
    b[0] = 0x40 | (((base >> 30) & 7) << 3) | 0x04 | ((base >> 28) & 3)
    b[1] = (base >> 20) & 0xFF
    b[2] = (((base >> 15) & 0x1F) << 3) | 0x04 | ((base >> 13) & 3)
    b[3] = (base >> 5) & 0xFF
    b[4] = ((base & 0x1F) << 3) | 0x04 | ((ext >> 7) & 3)
    b[5] = ((ext & 0x7F) << 1) | 1
    r = (MUX_RATE << 2) | 3
    b[6], b[7], b[8] = (r >> 16) & 0xFF, (r >> 8) & 0xFF, r & 0xFF
    b[9] = 0xF8  # no stuffing
    return b"\x00\x00\x01\xba" + bytes(b)


def au_table(sizes):
    """Private stream 2 in the first pack: the first 59 access units' sizes (the sample's layout)."""
    n = 59
    s = (sizes + [0] * n)[:n]
    body = bytes.fromhex("01e0" "0002" "0002" "0003" "0004" "00000000")
    body += struct.pack(">HH", 2 + 4 * n, n)
    for k, v in enumerate(s):
        body += struct.pack(">BBH", 0, 0x80 if k < n - 1 else 0, v)
    return b"\x00\x00\x01\xbf" + struct.pack(">H", len(body)) + body


def main():
    es = strip_user_sei(open(sys.argv[1], "rb").read())
    out = sys.argv[2]
    template = sys.argv[3] if len(sys.argv) > 3 else None
    aus = split_aus(es)
    sizes = [len(a) for a in aus]
    n = len(aus)
    starts = []  # byte offset of each AU in the ES
    o = 0
    for a in aus:
        starts.append(o)
        o += len(a)

    def au_at(pos):
        """First AU starting at or after pos, and before pos+length."""
        return pos

    packs = []
    pos = 0
    scr = 0.0
    next_au = 0       # the next AU whose start has not been passed yet
    last_ts_frame = -1000
    first = True
    while pos < len(es):
        hdr_extra = b""
        if first:
            hdr_extra = SYSTEM_HEADER + au_table(sizes)
        room = PACK - 14 - len(hdr_extra)        # for the video PES
        # Does an AU start within this PES's payload? (judged with the plainest header first)
        payload_max = room - 6 - 3
        k = next_au
        while k < n and starts[k] < pos:
            k += 1
        starting = k if (k < n and starts[k] < pos + payload_max) else None
        want_ts = starting is not None and (first or starting - last_ts_frame >= 15)
        if want_ts:
            ext = b"\x1e\x60\x55" if first else b""
            pts = FIRST_PTS + starting * FRAME
            dts = pts - FRAME
            opt = ts_bytes(3, pts) + ts_bytes(1, dts) + ext
            flags2 = 0xC1 if first else 0xC0
            last_ts_frame = starting
            dts_for_scr = dts
        else:
            opt = b""
            flags2 = 0x00
            dts_for_scr = None
        payload_max = room - 6 - 3 - len(opt)
        chunk = es[pos:pos + payload_max]
        pes = b"\x00\x00\x01\xe0" + struct.pack(">H", 3 + len(opt) + len(chunk)) + bytes([0x81, flags2, len(opt)]) + opt + chunk
        # The clock: steady at the mux rate, and kept ahead of the decoding times.
        if first:
            scr = (FIRST_PTS - FRAME) - SCR_LEAD
        else:
            scr += PACK_TICKS
            if dts_for_scr is not None:
                scr = max(scr, dts_for_scr - SCR_LEAD)
        body = pack_header(scr) + hdr_extra + pes
        left = PACK - len(body)
        if left:
            if left < 6:
                raise SystemExit("cannot pad %d bytes" % left)
            body += b"\x00\x00\x01\xbe" + struct.pack(">H", left - 6) + b"\xff" * (left - 6)
        assert len(body) == PACK
        packs.append(body)
        pos += len(chunk)
        while next_au < n and starts[next_au] < pos:
            next_au += 1
        first = False

    data = b"".join(packs)
    if template:
        h = bytearray(open(template, "rb").read()[:0x800])
    else:
        h = bytearray(0x800)
        h[0:8] = b"PSMF0014"
        h[0x50:0x54] = struct.pack(">I", 0x3E)
        h[0x60:0x64] = struct.pack(">I", MUX_RATE)
        h[0x64:0x68] = struct.pack(">I", 90000)
        h[0x68:0x6A] = b"\x01\x01"
        h[0x6A:0x6E] = struct.pack(">I", 0x24)
        h[0x7A:0x7C] = b"\x00\x01"
        h[0x7C:0x80] = struct.pack(">I", 0x12)
        h[0x80:0x82] = b"\x00\x01"
        h[0x82:0x92] = bytes.fromhex("e0002055000000000000000009050000")
    h[0x08:0x0C] = struct.pack(">I", 0x800)
    h[0x0C:0x10] = struct.pack(">I", len(data))
    first_ts = FIRST_PTS
    last_ts = FIRST_PTS + n * FRAME
    for off in (0x54, 0x6E):
        h[off:off + 6] = struct.pack(">HI", 0, first_ts)
    for off in (0x5A, 0x74):
        h[off:off + 6] = struct.pack(">HI", 0, last_ts)
    open(out, "wb").write(bytes(h) + data)
    print("%s: %d frames (%.2f s), %d packs, %d bytes" % (out, n, n * FRAME / 90000.0, len(packs), 0x800 + len(data)))


main()
