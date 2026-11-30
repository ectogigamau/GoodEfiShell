#!/usr/bin/env python3
"""ppm2png.py - convert a QEMU `screendump` PPM (P6) to PNG, stdlib only."""

import struct
import sys
import zlib


def read_p6(path):
    with open(path, "rb") as f:
        data = f.read()
    # header: P6 <w> <h> <max> then one whitespace, then w*h*3 bytes
    toks = []
    pos = 0
    while len(toks) < 4:
        while pos < len(data) and data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            pos = data.index(b"\n", pos) + 1
            continue
        end = pos
        while end < len(data) and not data[end:end + 1].isspace():
            end += 1
        toks.append(data[pos:end])
        pos = end
    assert toks[0] == b"P6", "not a binary PPM"
    w, h, mx = int(toks[1]), int(toks[2]), int(toks[3])
    pos += 1  # single whitespace after maxval
    return w, h, data[pos:pos + w * h * 3]


def png_chunk(tag, payload):
    c = struct.pack(">I", len(payload)) + tag + payload
    return c + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF)


def write_png(path, w, h, rgb):
    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)  # filter: none
        raw += rgb[y * stride:(y + 1) * stride]
    out = b"\x89PNG\r\n\x1a\n"
    out += png_chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    out += png_chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    out += png_chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(out)


if __name__ == "__main__":
    src, dst = sys.argv[1], sys.argv[2]
    w, h, rgb = read_p6(src)
    write_png(dst, w, h, rgb)
    print("%s -> %s (%dx%d)" % (src, dst, w, h))
