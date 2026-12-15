#!/usr/bin/env python3
# Test images only: compares the Be bitmaps RenkuOS decoded (from the CI
# disk) with libheif's PNGs. Colour conversion and chroma upsampling differ
# a little between the two, so a small difference is allowed.
# Usage: compare.py <samples-dir> <bits-dir>
import os
import struct
import sys

from PIL import Image

samples, bits = sys.argv[1:3]
failed = 0
for name in open(os.path.join(samples, "samples.txt")).read().split():
    path = os.path.join(bits, name + ".bits")
    reference = Image.open(os.path.join(samples, name + ".png")).convert("RGBA")
    try:
        data = open(path, "rb").read()
        magic, left, top, right, bottom, row_bytes, colors, size = \
            struct.unpack(">I4fIII", data[:32])
        width, height = int(right - left + 1), int(bottom - top + 1)
        body = data[32:]
        pixels = bytearray()
        for y in range(height):
            row = body[y * row_bytes:y * row_bytes + width * 4]
            for x in range(width):
                b, g, r, a = row[x * 4:x * 4 + 4]
                pixels += bytes((r, g, b, a))
        if (width, height) != reference.size:
            raise ValueError("size %dx%d, libheif %dx%d" % (width, height,
                *reference.size))
        diffs = [abs(p - q) for p, q in zip(pixels, reference.tobytes())]
        worst, mean = max(diffs), sum(diffs) / len(diffs)
        alpha = max(diffs[3::4])
        ok = worst <= 8 and mean <= 2 and alpha <= 2
        detail = "%dx%d, max %d, mean %.2f, alpha max %d" % (width, height,
            worst, mean, alpha)
    except Exception as error:
        ok, detail = False, str(error)
    print("%s %s matches libheif (%s)" % ("OK" if ok else "FAIL", name, detail))
    failed |= not ok
sys.exit(failed)
