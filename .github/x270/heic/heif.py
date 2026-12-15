# Test images only: reads the items of a simple HEIF file (as heif-enc
# writes it) and writes new HEIF files from such items, to make the grids,
# rotations, mirrors and crops the HEIC translator test needs.
import struct


def boxes(data, start=0, end=None):
    end = len(data) if end is None else end
    pos = start
    while pos + 8 <= end:
        size, kind = struct.unpack(">I4s", data[pos:pos + 8])
        header = 8
        if size == 1:
            size = struct.unpack(">Q", data[pos + 8:pos + 16])[0]
            header = 16
        elif size == 0:
            size = end - pos
        yield kind, pos + header, pos + size
        pos += size


def read(path):
    """Returns {item_id: {"type", "data", "props": [(type, payload)], ...}}
    and the primary item id."""
    data = open(path, "rb").read()
    meta = next((s, e) for k, s, e in boxes(data) if k == b"meta")
    items, props, assoc, locs, refs, idat = {}, [], {}, {}, [], b""
    primary = None
    for kind, s, e in boxes(data, meta[0] + 4, meta[1]):
        if kind == b"pitm":
            primary = struct.unpack(">H", data[s + 4:s + 6])[0]
        elif kind == b"iinf":
            for k2, s2, e2 in boxes(data, s + 6, e):
                v = data[s2]
                iid, = struct.unpack(">H", data[s2 + 4:s2 + 6])
                items[iid] = {"type": data[s2 + 8:s2 + 12],
                    "hidden": data[s2 + 3] & 1}
        elif kind == b"iloc":
            v = data[s]
            sizes, = struct.unpack(">H", data[s + 4:s + 6])
            osz, lsz, bsz = sizes >> 12, (sizes >> 8) & 15, (sizes >> 4) & 15
            isz = sizes & 15 if v in (1, 2) else 0
            p = s + 6
            count, = struct.unpack(">H", data[p:p + 2]); p += 2

            def num(n):
                nonlocal p
                value = int.from_bytes(data[p:p + n], "big") if n else 0
                p += n
                return value
            for _ in range(count):
                iid = num(2)
                method = num(2) & 15 if v in (1, 2) else 0
                num(2)
                base = num(bsz)
                extents = []
                for _ in range(num(2)):
                    num(isz)
                    extents.append((base + num(osz), num(lsz)))
                locs[iid] = (method, extents)
        elif kind == b"iref":
            for k2, s2, e2 in boxes(data, s + 4, e):
                frm, n = struct.unpack(">HH", data[s2:s2 + 4])
                to = struct.unpack(">%dH" % n, data[s2 + 4:s2 + 4 + 2 * n])
                refs.append((k2, frm, list(to)))
        elif kind == b"iprp":
            for k2, s2, e2 in boxes(data, s, e):
                if k2 == b"ipco":
                    props = [(k3, data[s3:e3]) for k3, s3, e3
                        in boxes(data, s2, e2)]
                elif k2 == b"ipma":
                    flags = int.from_bytes(data[s2 + 1:s2 + 4], "big")
                    p = s2 + 4
                    count, = struct.unpack(">I", data[p:p + 4]); p += 4
                    for _ in range(count):
                        iid, n = struct.unpack(">HB", data[p:p + 3]); p += 3
                        indices = []
                        for _ in range(n):
                            if flags & 1:
                                value, = struct.unpack(">H", data[p:p + 2]); p += 2
                                indices.append(value & 0x7fff)
                            else:
                                indices.append(data[p] & 0x7f); p += 1
                        assoc[iid] = indices
        elif kind == b"idat":
            idat = data[s:e]
    for iid, item in items.items():
        method, extents = locs.get(iid, (0, []))
        source = data if method == 0 else idat
        item["data"] = b"".join(source[o:o + (l or len(source) - o)]
            for o, l in extents)
        item["props"] = [props[i - 1] for i in assoc.get(iid, []) if i]
        item["refs"] = [(k, to) for k, frm, to in refs if frm == iid]
    return items, primary


def prop(items, iid, kind):
    return next(p for k, p in items[iid]["props"] if k == kind)


def box(kind, payload):
    return struct.pack(">I", 8 + len(payload)) + kind + payload


def full(kind, version, flags, payload):
    return box(kind, bytes([version]) + flags.to_bytes(3, "big") + payload)


def write(path, items, primary, split_extents=()):
    """items: list of dicts with id, type, hidden, data, props
    [(type, payload)], refs [(type, [ids])], idat (bool). Data of items in
    split_extents is stored as two extents."""
    ipco, index = [], {}
    for item in items:
        for kind, payload in item["props"]:
            key = (kind, payload)
            if key not in index:
                ipco.append(box(kind, payload))
                index[key] = len(ipco)
    infe = b"".join(full(b"infe", 2, 1 if it.get("hidden") else 0,
        struct.pack(">HH4s", it["id"], 0, it["type"]) + b"\0")
        for it in items)
    iref = b"".join(box(kind, struct.pack(">HH", it["id"], len(to))
        + b"".join(struct.pack(">H", t) for t in to))
        for it in items for kind, to in it.get("refs", []))
    ipma = struct.pack(">I", len(items)) + b"".join(
        struct.pack(">HB", it["id"], len(it["props"]))
        + bytes(0x80 | index[p] for p in it["props"]) for it in items)
    idat = b"".join(it["data"] for it in items if it.get("idat"))

    def build(mdat_start):
        locs, offset, idat_offset = [], mdat_start + 8, 0
        for it in items:
            size = len(it["data"])
            if it.get("idat"):
                extents = [(idat_offset, size)]
                idat_offset += size
            else:
                if it["id"] in split_extents:
                    extents = [(offset, size // 2),
                        (offset + size // 2, size - size // 2)]
                else:
                    extents = [(offset, size)]
                offset += size
            locs.append(struct.pack(">HHHH", it["id"],
                1 if it.get("idat") else 0, 0, len(extents))
                + b"".join(struct.pack(">II", o, l) for o, l in extents))
        iloc = full(b"iloc", 1, 0, struct.pack(">HH", 0x4400, len(items))
            + b"".join(locs))
        meta = full(b"meta", 0, 0,
            full(b"hdlr", 0, 0, b"\0" * 4 + b"pict" + b"\0" * 13)
            + full(b"pitm", 0, 0, struct.pack(">H", primary))
            + full(b"iinf", 0, 0, struct.pack(">H", len(items)) + infe)
            + (full(b"iref", 0, 0, iref) if iref else b"")
            + box(b"iprp", box(b"ipco", b"".join(ipco))
                + full(b"ipma", 0, 0, ipma))
            + iloc + (box(b"idat", idat) if idat else b""))
        return meta

    ftyp = box(b"ftyp", b"heic" + b"\0\0\0\0" + b"mif1heic")
    meta = build(0)
    meta = build(len(ftyp) + len(meta))
    mdat = box(b"mdat", b"".join(it["data"] for it in items
        if not it.get("idat")))
    open(path, "wb").write(ftyp + meta + mdat)
