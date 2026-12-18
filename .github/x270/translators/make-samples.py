#!/usr/bin/env python3
# Test images only: makes the QOI and JPEG XL samples for test-translators.sh
# and the list of what each one must decode to. Needs Pillow and cjxl.
# Usage: make-samples.py <out-dir>
import hashlib
import io
import os
import struct
import subprocess
import sys

from PIL import Image

out = sys.argv[1]
os.makedirs(out, exist_ok=True)


def picture(mode, width, height):
    image = Image.new(mode, (width, height))
    for y in range(height):
        for x in range(width):
            r = (x * 255) // max(width - 1, 1)
            g = (y * 255) // max(height - 1, 1)
            b = (x * 7 + y * 13) & 0xff
            # no fully transparent pixels: an encoder may drop their colour
            a = 255 if (x + y) % 5 else 16 + (x * 9 + y * 3) % 224
            if mode == "RGBA":
                image.putpixel((x, y), (r, g, b, a))
            elif mode == "RGB":
                image.putpixel((x, y), (r, g, b))
            else:
                image.putpixel((x, y), (r + g) // 2)
    return image


def qoi_encode(image):
    # the QOI reference encoder, as specified on qoiformat.org
    channels = 4 if image.mode == "RGBA" else 3
    pixels = list(image.convert("RGBA").getdata())
    data = bytearray(b"qoif" + struct.pack(">IIBB", image.width,
        image.height, channels, 0))
    index = [(0, 0, 0, 0)] * 64
    previous = (0, 0, 0, 255)
    run = 0
    for i, pixel in enumerate(pixels):
        if pixel == previous:
            run += 1
            if run == 62 or i == len(pixels) - 1:
                data.append(0xc0 | (run - 1))
                run = 0
            continue
        if run:
            data.append(0xc0 | (run - 1))
            run = 0
        r, g, b, a = pixel
        slot = (r * 3 + g * 5 + b * 7 + a * 11) % 64
        if index[slot] == pixel:
            data.append(slot)
        else:
            index[slot] = pixel
            if a == previous[3]:
                dr = (r - previous[0] + 128) % 256 - 128
                dg = (g - previous[1] + 128) % 256 - 128
                db = (b - previous[2] + 128) % 256 - 128
                if -2 <= dr <= 1 and -2 <= dg <= 1 and -2 <= db <= 1:
                    data.append(0x40 | (dr + 2) << 4 | (dg + 2) << 2 | (db + 2))
                elif -32 <= dg <= 31 and -8 <= dr - dg <= 7 \
                        and -8 <= db - dg <= 7:
                    data += bytes([0x80 | (dg + 32),
                        (dr - dg + 8) << 4 | (db - dg + 8)])
                else:
                    data += bytes([0xfe, r, g, b])
            else:
                data += bytes([0xff, r, g, b, a])
        previous = pixel
    return bytes(data + b"\0" * 7 + b"\1")


def be_bitmap(image):
    # what a translator must write: a TranslatorBitmap header (big endian)
    # and B_RGBA32 rows, which are blue, green, red, alpha in memory
    rgba = image.convert("RGBA")
    width, height = rgba.size
    body = bytearray()
    for r, g, b, a in rgba.getdata():
        body += bytes([b, g, r, a])
    header = struct.pack(">I4fIII", 0x62697473, 0, 0, width - 1, height - 1,
        width * 4, 0x2008, len(body))
    return header + body


expected = []


def expect(name, image):
    expected.append("%s %s" % (name, hashlib.sha256(be_bitmap(image))
        .hexdigest()))


rgba = picture("RGBA", 37, 23)
rgb = picture("RGB", 41, 19)
grey = picture("L", 29, 17)
for name, image in ("rgba", rgba), ("rgb", rgb), ("grey", grey):
    image.save(os.path.join(out, "ref-%s.png" % name))

# QOI: four and three channels, a single pixel, one cut short
for name, image in ("rgba", rgba), ("rgb", rgb):
    with open(os.path.join(out, "%s.qoi" % name), "wb") as f:
        f.write(qoi_encode(image))
    expect("%s.qoi" % name, image)
dot = Image.new("RGBA", (1, 1), (254, 255, 0, 255))
with open(os.path.join(out, "dot.qoi"), "wb") as f:
    f.write(qoi_encode(dot))
expect("dot.qoi", dot)
# the widest image the translator accepts (TranslatorBitmap bounds are floats)
wide = picture("RGBA", 65536, 2)
with open(os.path.join(out, "wide.qoi"), "wb") as f:
    f.write(qoi_encode(wide))
expect("wide.qoi", wide)
# a B_GRAY8 bitmap, which QOI cannot store
with open(os.path.join(out, "grey8.bits"), "wb") as f:
    f.write(struct.pack(">I4fIII", 0x62697473, 0, 0, 3, 3, 4, 0x0002, 16)
        + bytes(range(16)))
# B_RGBA32 bitmaps to write as QOI: one with 12 bytes of padding per row,
# and a 1 x 1 one whose header claims rowBytes and dataSize of 4 GiB - 1
def bits_rgba(image, row_bytes, data_size):
    width, height = image.size
    body = bytearray()
    for y in range(height):
        row = bytearray()
        for x in range(width):
            r, g, b, a = image.getpixel((x, y))
            row += bytes([b, g, r, a])
        body += row + b"\x5a" * (row_bytes - len(row))
    return struct.pack(">I4fIII", 0x62697473, 0, 0, width - 1, height - 1,
        row_bytes, 0x2008, data_size) + bytes(body[:data_size])
padded = picture("RGBA", 5, 3)
with open(os.path.join(out, "padded.bits"), "wb") as f:
    f.write(bits_rgba(padded, 5 * 4 + 12, (5 * 4 + 12) * 3))
expect("padded.bits", padded)
huge = picture("RGBA", 1, 1)
with open(os.path.join(out, "huge-rows.bits"), "wb") as f:
    f.write(bits_rgba(huge, 4, 4)[:20]
        + struct.pack(">III", 0xffffffff, 0x2008, 0xffffffff)
        + bits_rgba(huge, 4, 4)[32:])
expect("huge-rows.bits", huge)
with open(os.path.join(out, "rgba.qoi"), "rb") as f:
    whole = f.read()
with open(os.path.join(out, "cut.qoi"), "wb") as f:
    f.write(whole[:len(whole) // 2])

# JPEG XL from cjxl: lossless codestreams, the container, a lossy one
def cjxl(source, target, *arguments):
    subprocess.run(["cjxl", os.path.join(out, source),
        os.path.join(out, target), *arguments], check=True,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


for name, image in ("rgba", rgba), ("rgb", rgb), ("grey", grey):
    cjxl("ref-%s.png" % name, "%s.jxl" % name, "-d", "0")
    expect("%s.jxl" % name, image)
cjxl("ref-rgb.png", "box.jxl", "-d", "0", "--container=1")
expect("box.jxl", rgb)
cjxl("ref-rgb.png", "lossy.jxl", "-d", "1")
# a lossy file with an ICC profile libjxl cannot turn into a colour
# encoding (tone curves as tables), and the PNG converted to sRGB by
# LittleCMS, which RenkuOS's decoding must come close to


def icc_profile():
    def s15(value):
        return struct.pack(">i", int(round(value * 65536)))

    def xyz(x, y, z):
        return b"XYZ \0\0\0\0" + s15(x) + s15(y) + s15(z)

    curve = b"curv\0\0\0\0" + struct.pack(">I", 256) + b"".join(
        struct.pack(">H", int(round((i / 255) ** 2.2 * 65535)))
        for i in range(256))
    name = b"table gamma 2.2\0"
    tags = [(b"desc", b"desc\0\0\0\0" + struct.pack(">I", len(name)) + name
            + b"\0" * 81),
        (b"cprt", b"text\0\0\0\0test only\0"),
        (b"wtpt", xyz(0.9642, 1.0, 0.8249)),
        (b"rXYZ", xyz(0.4361, 0.2225, 0.0139)),
        (b"gXYZ", xyz(0.3851, 0.7169, 0.0971)),
        (b"bXYZ", xyz(0.1431, 0.0606, 0.7141)),
        (b"rTRC", curve), (b"gTRC", curve), (b"bTRC", curve)]
    offset = 128 + 4 + 12 * len(tags)
    table, data = b"", b""
    for signature, body in tags:
        data += b"\0" * (-(offset + len(data)) % 4)
        table += signature + struct.pack(">II", offset + len(data), len(body))
        data += body
    body = struct.pack(">I", len(tags)) + table + data
    header = (struct.pack(">I", 128 + len(body)) + b"none"
        + bytes([2, 0x10, 0, 0]) + b"mntrRGB XYZ " + b"\0" * 12 + b"acsp"
        + b"\0" * 28 + struct.pack(">iii", 63190, 65536, 54061)
        + b"\0" * 48)
    return header + body


from PIL import ImageCms
icc = icc_profile()
rgb.save(os.path.join(out, "icc.png"), icc_profile=icc)
cjxl("icc.png", "icc-lossy.jxl", "-d", "1")
ImageCms.profileToProfile(rgb, ImageCms.ImageCmsProfile(io.BytesIO(icc)),
    ImageCms.createProfile("sRGB"), renderingIntent=1).save(
    os.path.join(out, "icc-ref.png"))

with open(os.path.join(out, "rgba.jxl"), "rb") as f:
    whole = f.read()
with open(os.path.join(out, "cut.jxl"), "wb") as f:
    f.write(whole[:len(whole) // 2])

# fuzz: damaged QOI files for the stress run, packed in one tar file
import random
import tarfile

random.seed(1482)
seeds = []
for name in "rgba.qoi", "rgb.qoi", "dot.qoi":
    with open(os.path.join(out, name), "rb") as f:
        seeds.append(f.read())
end = b"\0" * 7 + b"\1"


def mutate(data):
    data = bytearray(data)
    kind = random.random()
    if kind < 0.55:
        for _ in range(random.randint(1, 8)):
            data[random.randrange(len(data))] = random.randrange(256)
    elif kind < 0.65:
        data = data[:random.randrange(1, len(data))]
    elif kind < 0.80:
        # any size in the header, also huge ones, with the old pixel data
        data[4:12] = random.choice([random.getrandbits(32),
            random.randint(0, 70000)]).to_bytes(4, "big") \
            + random.choice([random.getrandbits(32),
            random.randint(0, 70000)]).to_bytes(4, "big")
    elif kind < 0.90:
        data[12] = random.randrange(256)
        data[13] = random.randrange(256)
    else:
        data = data[:14] + bytes(random.getrandbits(8)
            for _ in range(random.randint(0, 3000))) + end
    return bytes(data)


def header(width, height):
    return b"qoif" + struct.pack(">IIBB", width, height, 4, 0)


fuzz = [
    # 22 bytes that ask for the largest image qoi.h accepts
    header(20000, 20000) + end,
    header(8193, 8192) + end,
    header(0xffffffff, 0xffffffff) + end,
    header(0, 0) + end,
    header(1, 0) + end,
    # within the pixel limit, but wider or higher than a bitmap can be
    header(1 << 25, 1) + end,
    header(65537, 1) + end,
    header(1, 65537) + end,
    # just within the limit, no pixel data: decoded, bounded (not checked)
    header(8192, 8192) + end,
]
while len(fuzz) < 2000:
    fuzz.append(mutate(random.choice(seeds)))
with tarfile.open(os.path.join(out, "fuzz-qoi.tar"), "w") as tar:
    for i, data in enumerate(fuzz):
        info = tarfile.TarInfo("fuzz-%04d.qoi" % i)
        info.size = len(data)
        tar.addfile(info, io.BytesIO(data))

# fuzz: damaged JPEG XL files, and codestreams whose size header asks for
# huge images (the rest of the stream is left as it was)
def jxl_resize(data, width, height):
    bits = [(byte >> i) & 1 for byte in data[2:] for i in range(8)]
    pos = 0

    def u(n):
        nonlocal pos
        value = sum(bits[pos + i] << i for i in range(n))
        pos += n
        return value

    def u32():
        return u((9, 13, 18, 30)[u(2)])

    small = u(1)
    u(5) if small else u32()
    if u(3) == 0:
        u(5) if small else u32()
    out = []

    def w(value, n):
        out.extend((value >> i) & 1 for i in range(n))

    def w32(value):
        for selector, n in enumerate((9, 13, 18, 30)):
            if value < 1 << n:
                w(selector, 2)
                w(value, n)
                return
        raise ValueError(value)

    w(0, 1)
    w32(height - 1)
    w(0, 3)
    w32(width - 1)
    out += bits[pos:]
    out += [0] * (-len(out) % 8)
    return data[:2] + bytes(sum(out[i + j] << j for j in range(8))
        for i in range(0, len(out), 8))


jxl_seeds = []
for name in "rgba.jxl", "rgb.jxl", "grey.jxl", "box.jxl", "lossy.jxl":
    with open(os.path.join(out, name), "rb") as f:
        jxl_seeds.append(f.read())
with open(os.path.join(out, "rgb.jxl"), "rb") as f:
    rgb = f.read()
assert jxl_resize(rgb, 41, 19) == rgb
fuzz = [jxl_resize(rgb, 20000, 20000), jxl_resize(rgb, 65536, 65536),
    jxl_resize(rgb, 8193, 8192)]
while len(fuzz) < 1000:
    data = bytearray(random.choice(jxl_seeds))
    if random.random() < 0.8:
        for _ in range(random.randint(1, 8)):
            data[random.randrange(len(data))] = random.randrange(256)
    else:
        data = data[:random.randrange(1, len(data))]
    fuzz.append(bytes(data))
with tarfile.open(os.path.join(out, "fuzz-jxl.tar"), "w") as tar:
    for i, data in enumerate(fuzz):
        info = tarfile.TarInfo("fuzz-%04d.jxl" % i)
        info.size = len(data)
        tar.addfile(info, io.BytesIO(data))

with open(os.path.join(out, "expected.txt"), "w") as f:
    f.write("\n".join(expected) + "\n")
print("\n".join(expected))


# premultiplied and straight alpha: lossy 12-bit RGBA files from the JPEG XL
# conformance suite (BSD-3-Clause), with their reference PNGs (straight alpha,
# sRGB) for the runner to compare against
import urllib.request
conformance = ("https://raw.githubusercontent.com/libjxl/conformance/"
    "b1d0f990b03e57bf6d137c365cd5dc8b470b9191/testcases/")
for case, name in (("alpha_premultiplied", "premul"),
        ("alpha_nonpremultiplied", "straight")):
    for source, target in (("input.jxl", name + ".jxl"),
            ("ref.png", "ref-" + name + ".png")):
        with urllib.request.urlopen(conformance + case + "/" + source) as f:
            data = f.read()
        with open(os.path.join(out, target), "wb") as f:
            f.write(data)
