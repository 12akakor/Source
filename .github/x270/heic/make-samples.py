#!/usr/bin/env python3
# Test images only: makes the HEIC samples for test-heic.sh with heif-enc
# (libheif, x265) and composes grids, rotations, mirrors and crops from
# them with heif.py. libheif's heif-convert decodes every sample to a PNG,
# the reference the runner compares RenkuOS's result with.
# Usage: make-samples.py <out-dir>
import os
import struct
import subprocess
import sys
import zlib

from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import heif

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
work = os.path.join(out, "work")
os.makedirs(work, exist_ok=True)


def run(*args):
    subprocess.run(args, check=True, stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL)


def picture(mode, width, height, dx=0, dy=0, fw=None, fh=None):
    # smooth gradients, so that chroma filters agree within a few levels
    fw = fw or width
    fh = fh or height
    image = Image.new(mode, (width, height))
    for y in range(height):
        for x in range(width):
            gx, gy = x + dx, y + dy
            r = gx * 255 // max(fw - 1, 1)
            g = gy * 255 // max(fh - 1, 1)
            b = (gx + gy) * 255 // max(fw + fh - 2, 1)
            a = 255 if (gx + gy) % 5 else 40 + (gx * 3 + gy * 2) % 200
            image.putpixel((x, y), {"RGBA": (r, g, b, a), "RGB": (r, g, b),
                "L": (r + g) // 2}[mode])
    return image


def png16(path, width, height):
    rows = b"".join(b"\0" + b"".join(struct.pack(">HHH",
        x * 65535 // (width - 1), y * 65535 // (height - 1),
        min((x + y) * 65535 // (width + height - 2), 65535))
        for x in range(width)) for y in range(height))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data \
            + struct.pack(">I", zlib.crc32(kind + data) & 0xffffffff)
    open(path, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR",
        struct.pack(">IIBBBBB", width, height, 16, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def encode(png, target, *options):
    run("heif-enc", "-q", "90", *options, png, "-o", target)


def w(name):
    return os.path.join(work, name)


# --- made by heif-enc -------------------------------------------------------
picture("RGB", 64, 48).save(w("rgb.png"))
picture("RGBA", 64, 48).save(w("rgba.png"))
picture("RGB", 61, 37).save(w("odd.png"))
picture("L", 40, 30).save(w("grey.png"))
png16(w("rgb16.png"), 64, 48)
samples = {
    "rgb.heic": ("rgb.png",),
    "rgba.heic": ("rgba.png",),
    "odd.heic": ("odd.png",),
    "grey.heic": ("grey.png",),
    "bt709.heic": ("rgb.png", "--matrix_coefficients=1",
        "--full_range_flag=0"),
    "c444.heic": ("rgb.png", "-p", "chroma=444"),
    "ten.heic": ("rgb16.png", "-b", "10"),
    "c422.heic": ("rgb.png", "-p", "chroma=422"),
    "twelve.heic": ("rgb16.png", "-b", "12"),
    "lossless.heic": ("rgb.png", "-L", "-p", "chroma=444",
        "--matrix_coefficients=0"),
}
for name, (png, *options) in samples.items():
    encode(w(png), os.path.join(out, name), *options)

# --- composed ---------------------------------------------------------------
items, primary = heif.read(os.path.join(out, "rgb.heic"))
base = dict(items[primary], id=1)


def single(name, extra_props, **options):
    item = dict(base, props=base["props"] + extra_props)
    heif.write(os.path.join(out, name), [item], 1, **options)


def irot(angle):
    return (b"irot", bytes([angle]))


def imir(axis):
    return (b"imir", bytes([axis]))


def clap(width, height, horizontal, vertical):
    return (b"clap", struct.pack(">IIIIiIiI", width, 1, height, 1,
        horizontal, 1, vertical, 1))


single("irot90.heic", [irot(1)])
single("irot180.heic", [irot(2)])
single("irot270.heic", [irot(3)])
single("imir0.heic", [imir(0)])
single("imir1.heic", [imir(1)])
single("clap.heic", [clap(40, 30, 3, -2)])
single("combo.heic", [clap(50, 36, -4, 2), irot(1), imir(0)])
single("extents.heic", [], split_extents=(1,))

# grids of 2 x 2 tiles of 64 x 64 (a multiple of the CTU size, so the
# tiles have no clean aperture of their own, as in files from cameras):
# cropped to 120 x 100 with the descriptor in idat, rotated, and uncropped
# with an alpha plane
tiles = []
for row in range(2):
    for column in range(2):
        tile = picture("RGB", 64, 64, column * 64, row * 64, 128, 128)
        tile.save(w("tile.png"))
        encode(w("tile.png"), w("tile.heic"))
        tile_items, tile_primary = heif.read(w("tile.heic"))
        tiles.append(dict(tile_items[tile_primary], id=10 + len(tiles),
            hidden=1))
colr = (b"colr", heif.prop(items, primary, b"colr"))


def grid(width, height, extra_props=(), in_idat=True):
    spe = struct.pack(">III", 0, width, height)
    return {"id": 1, "type": b"grid", "idat": in_idat,
        "data": struct.pack(">BBBBHH", 0, 0, 1, 1, width, height),
        "props": [(b"ispe", spe), colr] + list(extra_props),
        "refs": [(b"dimg", [t["id"] for t in tiles])]}


heif.write(os.path.join(out, "grid.heic"), [grid(120, 100)] + tiles, 1)
heif.write(os.path.join(out, "grid-irot.heic"),
    [grid(120, 100, [irot(3)], in_idat=False)] + tiles, 1)
picture("RGBA", 128, 128).save(w("alpha-source.png"))
encode(w("alpha-source.png"), w("alpha-source.heic"))
alpha_items, alpha_primary = heif.read(w("alpha-source.heic"))
alpha = next(dict(item, id=20, hidden=1) for iid, item in alpha_items.items()
    if any(k == b"auxl" for k, to in item["refs"]))
alpha["refs"] = [(b"auxl", [1])]
heif.write(os.path.join(out, "grid-alpha.heic"), [grid(128, 128)] + tiles
    + [alpha], 1)

# a grid of 255 x 255 tiles that all point at one tile, for a 1 x 1 picture
# (review of #1655): 6.6.2.3 lets only the last column and row reach past
# the picture, so it must be refused at once, not decoded 65,025 times
bomb = {"id": 1, "type": b"grid", "idat": True,
    "data": struct.pack(">BBBBHH", 0, 0, 254, 254, 1, 1),
    "props": [(b"ispe", struct.pack(">III", 0, 1, 1)), colr],
    "refs": [(b"dimg", [tiles[0]["id"]] * (255 * 255))]}
heif.write(os.path.join(out, "grid-bomb.heic"), [bomb, tiles[0]], 1)

# --- damaged files for the stress run ----------------------------------------
import io
import random
import tarfile

random.seed(1484)
seeds = [open(os.path.join(out, n), "rb").read() for n in sorted(os.listdir(out))
    if n.endswith(".heic")]
rgb = open(os.path.join(out, "rgb.heic"), "rb").read()
spe = heif.prop(items, primary, b"ispe")
at = rgb.index(spe)
fuzz = [
    # size attacks: a small file whose header asks for a huge image
    rgb[:at + 4] + struct.pack(">II", 100000, 100000) + rgb[at + 12:],
    rgb[:at + 4] + struct.pack(">II", 0xffffffff, 0xffffffff) + rgb[at + 12:],
    rgb[:at + 4] + struct.pack(">II", 8193, 8192) + rgb[at + 12:],
]
while len(fuzz) < 1000:
    data = bytearray(random.choice(seeds))
    kind = random.random()
    if kind < 0.6:
        for _ in range(random.randint(1, 8)):
            data[random.randrange(len(data))] = random.randrange(256)
    elif kind < 0.75:
        data = data[:random.randrange(1, len(data))]
    else:
        position = random.randrange(min(len(data), 1024) - 4)
        data[position:position + 4] = random.choice([0, 1, 0xffffffff,
            0x7fffffff, random.getrandbits(32)]).to_bytes(4, "big")
    fuzz.append(bytes(data))
with tarfile.open(os.path.join(out, "fuzz-heic.tar"), "w") as tar:
    for i, data in enumerate(fuzz):
        info = tarfile.TarInfo("fuzz-%04d.heic" % i)
        info.size = len(data)
        tar.addfile(info, io.BytesIO(data))
whole = open(os.path.join(out, "grid.heic"), "rb").read()
open(os.path.join(out, "cut.heic"), "wb").write(whole[:len(whole) // 2])

# --- inputs for writing: Be bitmaps the translator writes as HEIC ----------
def white(width, height):
    # white, the right half at alpha 128, and a black square: a flat white
    # area once came out grey (RDOQ overflow)
    image = Image.new("RGBA", (width, height), (255, 255, 255, 255))
    for y in range(height):
        for x in range(width // 2, width):
            image.putpixel((x, y), (255, 255, 255, 128))
    for y in range(8, 24):
        for x in range(8, 24):
            image.putpixel((x, y), (0, 0, 0, 255))
    return image


def bits(name, image, alpha):
    width, height = image.size
    rgba = image.convert("RGBA").tobytes()
    pixels = bytearray()
    for i in range(0, len(rgba), 4):
        pixels += bytes((rgba[i + 2], rgba[i + 1], rgba[i],
            rgba[i + 3] if alpha else 255))
    # TranslatorBitmap: 'bits', bounds, rowBytes, B_RGBA32 or B_RGB32
    header = struct.pack(">I4fIII", 0x62697473, 0, 0, width - 1, height - 1,
        width * 4, 0x2008 if alpha else 0x0008, len(pixels))
    open(os.path.join(out, name + ".bits"), "wb").write(header + pixels)
    image.convert("RGBA" if alpha else "RGB").save(
        os.path.join(out, name + ".png"))


# w-wide has several coding tree block rows, for the wavefront
written = ["w-rgb", "w-rgba", "w-odd", "w-white", "w-wide"]
bits("w-rgb", picture("RGB", 64, 48), False)
bits("w-rgba", picture("RGBA", 64, 48), True)
bits("w-odd", picture("RGB", 61, 37), False)
bits("w-white", white(64, 48), True)
bits("w-wide", picture("RGBA", 320, 200), True)
with open(os.path.join(out, "written.txt"), "w") as f:
    f.write("\n".join(written) + "\n")

# --- references from libheif ------------------------------------------------
names = sorted(n for n in os.listdir(out) if n.endswith(".heic")
    and n not in ("cut.heic", "grid-bomb.heic"))
for name in names:
    run("heif-convert", os.path.join(out, name),
        os.path.join(out, name[:-5] + ".png"))
    print(name, Image.open(os.path.join(out, name[:-5] + ".png")).size)
with open(os.path.join(out, "samples.txt"), "w") as f:
    f.write("\n".join(n[:-5] for n in names) + "\n")
