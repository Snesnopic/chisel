# compares the streams of two Office 97-2003 files whose pictures may be compressed differently
# it knows less than chisel about these formats on purpose: pictures are found by their signature, and every other
# byte that changed has to be explained by a picture that got shorter or by one that moved
import itertools
import re
import struct
import zlib

INSTANCES = {0xF01A: (0x3D4, 0x3D5), 0xF01B: (0x216, 0x217), 0xF01C: (0x542, 0x543), 0xF01D: (0x46A, 0x46B, 0x6E2, 0x6E3),
             0xF02A: (0x46A, 0x46B, 0x6E2, 0x6E3), 0xF01E: (0x6E0, 0x6E1), 0xF01F: (0x7A8, 0x7A9), 0xF029: (0x6E4, 0x6E5)}
METAFILES = (0xF01A, 0xF01B, 0xF01C)
KINDS = {0xF01E: "png", 0xF01D: "jpg", 0xF02A: "jpg", 0xF01F: "dib", 0xF029: "tif"}


class Different(Exception):
    pass


def u16(d, at):
    return struct.unpack_from("<H", d, at)[0]


def u32(d, at):
    return struct.unpack_from("<I", d, at)[0]


def decoded(decode, old, new, what):
    # an original that doesn't decode can't be told about, a result that doesn't is wrong
    ref = decode(old)
    try:
        got = decode(new)
    except Exception as e:
        raise Different(f"{what} doesn't decode: {e}")
    if ref != got:
        raise Different(f"{what} differs")


def blips(d):
    # start of the record, start of the picture, end, type
    found, end = [], 0
    for m in re.finditer(rb"[\x1a-\x1f\x29\x2a]\xf0", d):
        at = m.start() - 2
        if at < end or at + 8 > len(d):
            continue
        head, kind, size = u16(d, at), u16(d, at + 2), u32(d, at + 4)
        if head & 15 or head >> 4 not in INSTANCES[kind] or size > len(d) - at - 8:
            continue
        start = at + 8 + (32 if head >> 4 & 1 else 16) + (34 if kind in METAFILES else 1)
        if start >= at + 8 + size:
            continue
        end = at + 8 + size
        found.append((at, start, end, kind))
    return found


class Pair:
    # one stream before and after, with its pictures matched in order
    def __init__(self, name, x, y, same_image):
        self.name, self.x, self.y = name, x, y
        self.a, self.b = blips(x), blips(y)
        if len(self.a) != len(self.b) or any(p[3] != q[3] for p, q in zip(self.a, self.b)):
            raise Different(f"stream {name}: {len(self.a)} pictures became {len(self.b)}")
        for i, (p, q) in enumerate(zip(self.a, self.b)):
            old, new = x[p[1]:p[2]], y[q[1]:q[2]]
            if old == new:
                continue
            if p[3] in METAFILES:
                decoded(zlib.decompress, old, new, f"stream {name}: metafile {i}")
                if u32(y, q[1] - 6) != len(new):
                    raise Different(f"stream {name}: metafile {i} has the wrong length")
            else:
                same_image(KINDS[p[3]], old, new)

    def skeleton(self, new):
        d, list_ = (self.y, self.b) if new else (self.x, self.a)
        out, at = [], 0
        for _, start, end, _ in list_:
            out.append(d[at:start])
            at = end
        return b"".join(out + [d[at:]])

    def moved(self, at):
        shift = 0
        for p, q in zip(self.a, self.b):
            if at >= p[2]:
                shift = q[2] - p[2]
        return at + shift

    def shorter(self):
        # what one picture lost, or several in a row
        sums = [0] + list(itertools.accumulate((p[2] - p[1]) - (q[2] - q[1]) for p, q in zip(self.a, self.b)))
        return {b - a for i, a in enumerate(sums) for b in sums[i:]}


def explain(pairs, skipped=frozenset()):
    shorter = set().union(*(p.shorter() for p in pairs))
    for pair in pairs:
        x, y = pair.skeleton(False), pair.skeleton(True)
        if len(x) != len(y):
            raise Different(f"stream {pair.name}: {len(x)} bytes around the pictures became {len(y)}")
        at = 0
        while x[at:] != y[at:]:
            step = 1 << 16
            while x[at:at + step] == y[at:at + step]:
                at += step
            while x[at] == y[at]:
                at += 1
            for start in range(max(at - 3, 0), at + 1):
                if start + 4 > len(x):
                    continue
                old, new = u32(x, start), u32(y, start)
                if old - new in shorter or any(new == p.moved(old) for p in pairs):
                    at = start + 4
                    break
            else:
                raise Different(f"stream {pair.name}: byte {at} around the pictures differs")


def entries_point_well(index, pictures):
    # the entries of the picture store point to the same picture as before
    old = {p[0]: i for i, p in enumerate(pictures.a)}
    checked = 0
    for m in re.finditer(rb"\x07\xf0", index.x):
        at = m.start() - 2
        if at < 0 or at + 44 > len(index.x) or u16(index.x, at) & 15 != 2:
            continue
        size, where = u32(index.x, at + 28), u32(index.x, at + 36)
        i = old.get(where)
        if i is None or size != pictures.a[i][2] - pictures.a[i][0]:
            continue
        q = pictures.b[i]
        if (u32(index.y, at + 28), u32(index.y, at + 36)) != (q[2] - q[0], q[0]):
            raise Different(f"stream {index.name}: the entry of picture {i} doesn't point to it any more")
        checked += 1
    return checked


def word_points_well(streams, data):
    # every property that says where an inline picture is, wherever it's written
    for s in streams:
        x, y = s.skeleton(False), s.skeleton(True)
        for m in re.finditer(rb"\x03\x6a", x):
            at = m.start() + 2
            if at + 4 > len(x):
                continue
            old = u32(x, at)
            if old + 68 <= len(data.x) and u16(data.x, old + 4) == 68 and 68 <= u32(data.x, old) <= len(data.x) - old:
                if u32(y, at) != data.moved(old):
                    raise Different(f"stream {s.name}: a picture at {old} of the data stream isn't pointed to any more")
        for code in (b"\x45\x66", b"\x46\x66", b"\x6b\x64"):
            for m in re.finditer(re.escape(code), x):
                at = m.start() + 2
                if at + 4 <= len(x) and u32(x, at) + 2 < len(data.x) and u32(y, at) not in (u32(x, at), data.moved(u32(x, at))):
                    raise Different(f"stream {s.name}: properties in the data stream aren't pointed to any more")


def workbook(d):
    # the records, with those of the drawing group joined into one
    records, at, group = [], 0, False
    while at + 4 <= len(d) and any(d[at:at + 4]):
        kind, size = u16(d, at), u16(d, at + 2)
        data = d[at + 4:at + 4 + size]
        joined = group and kind in (0xEB, 0x3C)
        group = joined or kind == 0xEB
        if joined:
            records[-1][2].append(data)
        else:
            records.append([at, kind, [data]])
        at += 4 + size
    return [(at, kind, b"".join(data)) for at, kind, data in records], d[at:]


def compare_workbook(x, y, same_image):
    (old, rest), (new, rest_new) = workbook(x), workbook(y)
    if len(old) != len(new) or rest != rest_new:
        raise Different(f"stream Workbook: {len(old)} records became {len(new)}")
    index = {r[0]: i for i, r in enumerate(old)}
    for i, ((_, kind, a), (_, kind_new, b)) in enumerate(zip(old, new)):
        if kind != kind_new:
            raise Different(f"stream Workbook: record {i} changed type")
        if kind == 0xEB:
            explain([Pair("Workbook", a, b, same_image)])
            continue
        fields = {0x85: [(0, 0)], 0x20B: [(at, 0) for at in range(12, len(a) - 3, 4)],
                  0xFF: [(at, u16(a, at + 4)) for at in range(2, len(a) - 7, 8)]}.get(kind, [])
        if len(a) != len(b):
            raise Different(f"stream Workbook: record {i} changed length")
        a, b = bytearray(a), bytearray(b)
        for at, into in fields:
            to = index.get(u32(a, at) - into)
            if to is None and u32(a, at) != u32(b, at):
                raise Different(f"stream Workbook: record {i} pointed to no record")
            if to is not None and new[to][0] + into != u32(b, at):
                raise Different(f"stream Workbook: record {i} points somewhere else")
            a[at:at + 4] = b[at:at + 4] = bytes(4)
        if a != b:
            raise Different(f"stream Workbook: record {i} differs")


def cabinet(d):
    # the folders of a cabinet, decompressed, and everything about them and their files that doesn't depend on that
    files_at, folders, files, flags = u32(d, 16), u16(d, 26), u16(d, 28), u16(d, 30)
    if flags & 3:
        raise ValueError("part of a set")
    at, in_folder, in_data = 36, 0, 0
    if flags & 4:
        size, in_folder, in_data = struct.unpack_from("<HBB", d, 36)
        at = 40 + size
    out = [folders, files, flags]
    for _ in range(folders):
        block, count, method = struct.unpack_from("<IHH", d, at)
        at += 8 + in_folder
        raw = b""
        for _ in range(count):
            packed, size = struct.unpack_from("<HH", d, block + 4)
            data = d[block + 8 + in_data:block + 8 + in_data + packed]
            block += 8 + in_data + packed
            if method & 15 == 1:
                data = zlib.decompressobj(-15, zdict=raw[-32768:]).decompress(data[2:])
                if len(data) != size:
                    raise ValueError("a block of the wrong size")
            raw += data
        out += [method, raw]
    end = files_at
    for _ in range(files):
        end = d.index(b"\0", end + 16) + 1
    return out + [d[files_at:end]]


def compare_streams(a, b, same_image, same_zip):
    # streams by name; only those of Office files that hold pictures, embedded documents and cabinets may differ
    changed = {k for k in a if a[k] != b[k]}
    for k in sorted(changed):
        if k.split("/")[-1] == "Package" and a[k][:4] == b"PK\3\4":
            same_zip(a[k], b[k])
            changed.discard(k)
        elif "/" not in k and a[k][:4] == b"MSCF":
            decoded(cabinet, a[k], b[k], f"cabinet {k}")
            changed.discard(k)
    if "Workbook" in changed:
        compare_workbook(a["Workbook"], b["Workbook"], same_image)
        changed.discard("Workbook")
    allowed = {"PowerPoint Document", "Pictures", "WordDocument", "Data", "0Table", "1Table"}
    if changed - allowed:
        raise Different(f"stream {sorted(changed - allowed)[0]} differs")
    if not changed:
        return
    pairs = {k: Pair(k, a[k], b[k], same_image) for k in allowed if k in a}
    explain(list(pairs.values()))
    if "Pictures" in pairs:
        entries_point_well(pairs["PowerPoint Document"], pairs["Pictures"])
    if "WordDocument" in pairs:
        tables = [pairs[k] for k in ("0Table", "1Table") if k in pairs]
        for t in tables:
            entries_point_well(t, pairs["WordDocument"])
        if "Data" in pairs:
            word_points_well([pairs["WordDocument"], pairs["Data"], *tables], pairs["Data"])
