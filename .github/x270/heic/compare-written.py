#!/usr/bin/env python3
# Test images only: checks the HEIC files RenkuOS wrote (from the CI disk).
# libheif decodes each; it must match the source within the loss of the
# coding (quality 60; max 32 for the sharp alpha dots of the samples), and
# what RenkuOS read back must match libheif's.
# Usage: compare-written.py <samples-dir> <ci-dir>
import os
import struct
import subprocess
import sys

from PIL import Image

samples, ci = sys.argv[1:3]
failed = 0


def bitmap(path):
    data = open(path, "rb").read()
    magic, left, top, right, bottom, row_bytes, colors, size = \
        struct.unpack(">I4fIII", data[:32])
    width, height = int(right - left + 1), int(bottom - top + 1)
    pixels = bytearray()
    for y in range(height):
        row = data[32 + y * row_bytes:32 + y * row_bytes + width * 4]
        for x in range(width):
            b, g, r, a = row[x * 4:x * 4 + 4]
            pixels += bytes((r, g, b, a))
    return (width, height), bytes(pixels)


def differ(a, b):
    d = [abs(p - q) for p, q in zip(a, b)]
    return max(d), sum(d) / len(d)


for name in open(os.path.join(samples, "written.txt")).read().split():
    try:
        heic = os.path.join(ci, name + ".heic")
        png = os.path.join(ci, name + "-libheif.png")
        subprocess.run(["heif-convert", heic, png], check=True,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        source = Image.open(os.path.join(samples, name + ".png")).convert("RGBA")
        decoded = Image.open(png).convert("RGBA")
        if decoded.size != source.size:
            raise ValueError("size %dx%d, source %dx%d" % (*decoded.size,
                *source.size))
        worst, mean = differ(source.tobytes(), decoded.tobytes())
        size, back = bitmap(os.path.join(ci, name + ".bits"))
        if size != source.size:
            raise ValueError("read back at %dx%d" % size)
        backWorst, backMean = differ(back, decoded.tobytes())
        ok = worst <= 32 and mean <= 3 and backWorst <= 8 and backMean <= 2
        detail = ("%d bytes, libheif vs source max %d mean %.2f, read back vs "
            "libheif max %d mean %.2f" % (os.path.getsize(heic), worst, mean,
            backWorst, backMean))
    except Exception as error:
        ok, detail = False, str(error)
    print("%s %s written (%s)" % ("OK" if ok else "FAIL", name, detail))
    failed |= not ok
sys.exit(failed)
