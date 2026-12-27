#!/usr/bin/env python3
# runs chsl over the corpus and checks every changed file with decoders that aren't chisel's own
import argparse
import array
import base64
import bz2
import concurrent.futures
import gzip
import hashlib
import io
import lzma
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile

try:
    from PIL import Image, ImageSequence
    Image.MAX_IMAGE_PIXELS = 400_000_000
except ImportError:
    Image = None
try:
    import png as pypng
except ImportError:
    pypng = None
try:
    import olefile
except ImportError:
    olefile = None

import ole_pictures

IMAGE_EXTS = {"png", "apng", "jpg", "jpeg", "jpe", "jfif", "gif", "bmp", "dib", "tga", "pnm", "ppm", "pgm", "pbm",
              "pcx", "ico", "cur", "tif", "tiff", "webp", "jp2", "j2k", "jpf", "jpx", "psd"}
ZIP_EXTS = {"zip", "docx", "docm", "dotx", "dotm", "xlsx", "xlsm", "xltx", "pptx", "pptm", "potx", "ppsx", "vsdx",
            "odt", "ods", "odp", "odg", "odf", "ott", "epub", "jar", "apk", "xpi", "cbz", "kmz", "xps", "oxps", "3mf"}
OLE_EXTS = {"doc", "xls", "ppt", "msg", "vsd", "pub", "msi", "dot", "xlt", "pps", "pot", "ole2"}
XML_EXTS = {"xml", "fb2", "fodt", "fods", "fodp", "fodg", "rels", "rdf", "xhtml", "svg", "xsd", "xsl", "xslt", "kml", "gpx",
            "vml", "opf", "ncx", "plist"}
AUDIO_EXTS = {"mp3", "ogg", "oga", "opus", "wav", "m4a", "wma", "aif", "aiff", "ape", "wv", "mpc", "tta"}
TOOLS = {t: shutil.which(t) for t in ("flac", "qpdf", "mutool", "djxl", "ffmpeg")}


class Mismatch(Exception):
    pass


class Unchecked(Exception):
    pass


def ext_of(name):
    base = os.path.basename(name).lower()
    return base.rsplit(".", 1)[-1] if "." in base else ""


def run(args, data=None, timeout=300):
    r = subprocess.run(args, input=data, capture_output=True, timeout=timeout)
    return r.returncode, r.stdout, r.stderr


def without_chunk(data, kind):
    out, pos = bytearray(data[:8]), 8
    while pos + 8 <= len(data):
        length = int.from_bytes(data[pos:pos + 4], "big")
        if data[pos + 4:pos + 8] != kind:
            out += data[pos:pos + 12 + length]
        pos += 12 + length
    return bytes(out)


def png_rgba16(data):
    # full bit depth, every color type and tRNS expanded to 16-bit RGBA; pypng would shift every channel by the
    # largest sBIT value, which a new color type may change, so sBIT is left out
    reader = pypng.Reader(bytes=without_chunk(data, b"sBIT"))
    width, height, rows, info = reader.asRGBA()
    scale = 65535 // ((1 << info["bitdepth"]) - 1)
    out = array.array("H")
    for row in rows:
        out.extend(v * scale for v in row)
    return width, height, out.tobytes()


def pillow_frames(data):
    im = Image.open(io.BytesIO(data))
    frames = []
    for frame in ImageSequence.Iterator(im):
        key = [frame.size, frame.convert("RGBA").tobytes()]
        if frame.mode in ("I", "I;16", "I;16B", "I;16L", "F"):
            key.append((frame.mode, frame.tobytes()))
        frames.append(key)
    return frames


def gif_timeline(data):
    # what a browser shows: colors under full transparency don't count, delays of 0 or 10 ms last 100 ms, and
    # identical consecutive frames are one frame shown for their delays added up
    im = Image.open(io.BytesIO(data))
    timeline = []
    for frame in ImageSequence.Iterator(im):
        rgba = frame.convert("RGBA")
        clear = Image.new("RGBA", rgba.size, (0, 0, 0, 0))
        visible = Image.composite(rgba, clear, rgba.getchannel("A").point(lambda v: 255 if v else 0))
        key = (rgba.size, visible.tobytes())
        delay = frame.info.get("duration", 0) or 0
        delay = 100 if delay <= 10 else delay
        if timeline and timeline[-1][0] == key:
            timeline[-1][1] += delay
        else:
            timeline.append([key, delay])
    return im.info.get("loop"), timeline


def compare_gif(a, b):
    try:
        ref = gif_timeline(a)
    except Exception as e:
        raise Unchecked(f"Pillow can't read the original: {type(e).__name__}")
    try:
        got = gif_timeline(b)
    except Exception as e:
        raise Mismatch(f"Pillow reads the original but not the output: {e}")
    if ref[0] != got[0]:
        raise Mismatch(f"loop count {ref[0]} became {got[0]}")
    if len(ref[1]) != len(got[1]):
        raise Mismatch(f"{len(ref[1])} distinct frames on screen became {len(got[1])}")
    for i, (x, y) in enumerate(zip(ref[1], got[1])):
        if x[0] != y[0]:
            raise Mismatch(f"frame {i} looks different")
        if x[1] != y[1]:
            raise Mismatch(f"frame {i} is shown for {y[1]} ms instead of {x[1]}")


def without_files(text):
    # the files in the elements of some formats, by what they decode to
    def digest(m):
        try:
            data = base64.b64decode("".join(m[2].split()))
            if data[:2] == b"\x1f\x8b":
                data = gzip.decompress(data)
            elif Image is not None:
                try:
                    data = repr([(f[0], hashlib.sha256(f[1]).digest()) for f in pillow_frames(data)]).encode()
                except Exception:
                    pass
        except Exception:
            return m[0]
        return m[1] + hashlib.sha256(data).hexdigest() + m[3]
    return re.sub(r"(<(?:binary|office:binary-data|w:binData|pkg:binaryData)(?:\s[^>]*)?>)([^<]+)(</)", digest, text)


def compare_xml(a, b):
    from xml.etree.ElementTree import canonicalize
    try:
        ref = canonicalize(xml_data=a)
    except Exception as e:
        raise Unchecked(f"the original isn't well-formed XML: {type(e).__name__}")
    try:
        got = canonicalize(xml_data=b)
    except Exception as e:
        raise Mismatch(f"the output isn't well-formed XML: {e}")
    if ref != got and without_files(ref) != without_files(got):
        raise Mismatch("canonical XML (C14N 2.0) differs")


def compare_image(ext, a, b):
    if Image is None:
        raise Unchecked("Pillow missing")
    if ext == "gif":
        return compare_gif(a, b)
    if ext in ("png", "apng") and pypng is not None:
        try:
            ref = png_rgba16(a)
        except Exception:
            ref = None
        if ref is not None:
            try:
                got = png_rgba16(b)
            except Exception as e:
                raise Mismatch(f"pypng reads the original but not the output: {e}")
            if ref != got:
                raise Mismatch("pixels differ (pypng, 16-bit RGBA)")
            # pypng reads every sample at full depth; Pillow clips 16-bit gray to 8 bits, so it only checks APNG frames
            if b"acTL" not in a:
                return
    try:
        ref = pillow_frames(a)
    except Exception as e:
        raise Unchecked(f"Pillow can't read the original: {type(e).__name__}")
    try:
        got = pillow_frames(b)
    except Exception as e:
        raise Mismatch(f"Pillow reads the original but not the output: {e}")
    if len(ref) != len(got):
        raise Mismatch(f"{len(ref)} frames became {len(got)}")
    for i, (x, y) in enumerate(zip(ref, got)):
        if x[0] != y[0]:
            raise Mismatch(f"frame {i}: size {x[0]} became {y[0]}")
        if x[1] != y[1]:
            raise Mismatch(f"frame {i}: pixels differ (Pillow RGBA)")
        if len(x) == 3 and len(y) == 3 and x[2][0] == y[2][0] and x[2] != y[2]:
            raise Mismatch(f"frame {i}: {x[2][0]} samples differ")


def with_temp(data, suffix, fn):
    fd, path = tempfile.mkstemp(suffix=suffix)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        return fn(path)
    finally:
        os.remove(path)


def compare_flac(a, b):
    if not TOOLS["flac"]:
        raise Unchecked("flac missing")
    decode = [TOOLS["flac"], "-d", "-c", "-s", "--force-raw-format", "--endian=little", "--sign=signed", "-"]
    ra, pa, _ = run(decode, a)
    if ra != 0:
        raise Unchecked("flac can't decode the original")
    rb, pb, err = run(decode, b)
    if rb != 0:
        raise Mismatch(f"flac can't decode the output: {err.decode(errors='replace').strip()[:200]}")
    if pa != pb:
        raise Mismatch("decoded PCM differs")
    rt, _, err = run([TOOLS["flac"], "-t", "-s", "-"], b)
    if rt != 0:
        raise Mismatch(f"flac -t fails on the output: {err.decode(errors='replace').strip()[:200]}")


def compare_audio(a, b, ext):
    if not TOOLS["ffmpeg"]:
        raise Unchecked("ffmpeg missing")

    def pcm(data):
        return with_temp(data, "." + ext, lambda p: run([TOOLS["ffmpeg"], "-v", "error", "-i", p, "-map", "0:a",
                                                         "-f", "f32le", "-c:a", "pcm_f32le", "-"]))
    ra, pa, _ = pcm(a)
    if ra != 0:
        raise Unchecked("ffmpeg can't decode the original")
    rb, pb, err = pcm(b)
    if rb != 0:
        raise Mismatch(f"ffmpeg can't decode the output: {err.decode(errors='replace').strip()[:200]}")
    if pa != pb:
        raise Mismatch("decoded audio differs (ffmpeg)")


def compare_pdf(a, b):
    if not TOOLS["qpdf"]:
        raise Unchecked("qpdf missing")

    def check(path):
        code, out, err = run([TOOLS["qpdf"], "--check", path])
        # each qpdf version checks hint tables against its own way of linearizing (12.3 and 12.4 differ on
        # outlines), so warnings about them alone say nothing about the file
        warnings = [w for w in (out + err).decode(errors="replace").splitlines() if w.startswith("WARNING")]
        if code == 3 and warnings and all(re.search(r"hint table|\(/E\) mismatch", w) for w in warnings):
            code = 0
        pages = run([TOOLS["qpdf"], "--show-npages", path])
        return code, pages[1].strip() if pages[0] in (0, 3) else None

    ca, pa = with_temp(a, ".pdf", check)
    cb, pb = with_temp(b, ".pdf", check)
    if ca == 2 or pa is None:
        raise Unchecked("qpdf can't read the original")
    if cb == 2 or pb is None:
        raise Mismatch("qpdf reads the original but not the output")
    if pa != pb:
        raise Mismatch(f"{pa.decode()} pages became {pb.decode()}")
    if ca == 0 and cb != 0:
        raise Mismatch("qpdf --check passes on the original but not on the output")
    if ca != 0 or not TOOLS["mutool"]:
        return

    def render(dpi, pages=None):
        def go(path):
            with tempfile.TemporaryDirectory() as d:
                cmd = [TOOLS["mutool"], "draw", "-q", "-r", str(dpi), "-F", "pnm", "-o", os.path.join(d, "p%d.pnm"), path]
                code, _, _ = run(cmd + ([",".join(map(str, pages))] if pages else []), timeout=600)
                if code != 0:
                    return None
                return {int(n[1:-4]): hashlib.sha256(open(os.path.join(d, n), "rb").read()).hexdigest()
                        for n in os.listdir(d)}
        return go

    ra = with_temp(a, ".pdf", render(12))
    if ra is None:
        return
    rb = with_temp(b, ".pdf", render(12))
    if ra == rb:
        return
    if rb is None or ra.keys() != rb.keys():
        raise Mismatch("pages render differently (mutool, 12 dpi)")
    # at 12 dpi mutool 1.27 draws an image used twice slightly differently from two identical images, so
    # pages that differ there are drawn again at 72 dpi before they count as a mismatch
    pages = sorted(p for p in ra if ra[p] != rb[p])
    if with_temp(a, ".pdf", render(72, pages)) != with_temp(b, ".pdf", render(72, pages)):
        raise Mismatch(f"pages render differently (mutool, 12 and 72 dpi), pages {pages[:10]}")


def compare_zip(a, b, depth):
    try:
        za = zipfile.ZipFile(io.BytesIO(a))
        names_a = za.namelist()
    except Exception:
        raise Unchecked("zipfile can't read the original")
    try:
        zb = zipfile.ZipFile(io.BytesIO(b))
        names_b = zb.namelist()
    except Exception as e:
        raise Mismatch(f"zipfile reads the original but not the output: {e}")
    if names_a != names_b:
        raise Mismatch("entry names or order differ")
    unchecked = []
    for name in names_a:
        if name.endswith("/"):
            continue
        try:
            da = za.read(name)
        except Exception:
            raise Unchecked(f"zipfile can't read entry {name} of the original")
        try:
            db = zb.read(name)
        except Exception as e:
            raise Mismatch(f"entry {name}: {e}")
        try:
            compare(name, da, db, depth + 1)
        except Mismatch as e:
            raise Mismatch(f"{name}: {e}")
        except Unchecked as e:
            unchecked.append(f"{name}: {e}")
    if unchecked:
        raise Unchecked(f"{len(unchecked)} entries unchecked, first {unchecked[0]}")


def compare_tar(a, b, depth):
    def members(data):
        with tarfile.open(fileobj=io.BytesIO(data)) as t:
            return [(m.name, m.type, t.extractfile(m).read() if m.isfile() else b"") for m in t.getmembers()]
    try:
        ma = members(a)
    except Exception:
        raise Unchecked("tarfile can't read the original")
    try:
        mb = members(b)
    except Exception as e:
        raise Mismatch(f"tarfile reads the original but not the output: {e}")
    if [m[:2] for m in ma] != [m[:2] for m in mb]:
        raise Mismatch("member names or types differ")
    for (name, _, da), (_, _, db) in zip(ma, mb):
        try:
            compare(name, da, db, depth + 1)
        except Mismatch as e:
            raise Mismatch(f"{name}: {e}")


def compare_stream(name, a, b, depth, decode):
    try:
        da = decode(a)
    except Exception:
        raise Unchecked("the original doesn't decode")
    try:
        db = decode(b)
    except Exception as e:
        raise Mismatch(f"the output doesn't decode: {e}")
    inner = name.rsplit(".", 1)[0]
    if inner.lower().endswith(".tgz"):
        inner = inner[:-4] + ".tar"
    compare(inner, da, db, depth + 1)


def compare_ole(a, b, depth):
    if olefile is None:
        raise Unchecked("olefile missing")

    def streams(data):
        ole = olefile.OleFileIO(io.BytesIO(data))
        return {"/".join(p): ole.openstream(p).read() for p in ole.listdir(streams=True, storages=False)}
    try:
        sa = streams(a)
    except Exception:
        raise Unchecked("olefile can't read the original")
    try:
        sb = streams(b)
    except Exception as e:
        raise Mismatch(f"olefile reads the original but not the output: {e}")
    if sa.keys() != sb.keys():
        only_a, only_b = sorted(sa.keys() - sb.keys()), sorted(sb.keys() - sa.keys())
        raise Mismatch(f"stream names differ: only in the original {only_a!r:.150}, only in the output {only_b!r:.150}")
    try:
        ole_pictures.compare_streams(sa, sb, compare_image, lambda x, y: compare_zip(x, y, depth + 1))
    except ole_pictures.Different as e:
        raise Mismatch(str(e))


def compare_jxl(a, b):
    if not TOOLS["djxl"]:
        raise Unchecked("djxl missing")

    def decode(data):
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, "in.jxl"), os.path.join(d, "out.png")
            open(src, "wb").write(data)
            code, _, _ = run([TOOLS["djxl"], src, dst, "--bits_per_sample=16", "--quiet"])
            return open(dst, "rb").read() if code == 0 and os.path.exists(dst) else None
    pa = decode(a)
    if pa is None:
        raise Unchecked("djxl can't decode the original")
    pb = decode(b)
    if pb is None:
        raise Mismatch("djxl decodes the original but not the output")
    compare_image("png", pa, pb)


def compare(name, a, b, depth=0):
    if a == b:
        return
    if depth > 4:
        raise Unchecked("nested too deep")
    ext = ext_of(name)
    if ext in IMAGE_EXTS:
        return compare_image(ext, a, b)
    if ext == "flac":
        return compare_flac(a, b)
    if ext in AUDIO_EXTS:
        return compare_audio(a, b, ext)
    if ext == "pdf":
        return compare_pdf(a, b)
    if ext in ZIP_EXTS:
        return compare_zip(a, b, depth)
    if ext in ("tar",):
        return compare_tar(a, b, depth)
    if ext in ("gz", "tgz"):
        return compare_stream(name, a, b, depth, gzip.decompress)
    if ext in ("bz2", "tbz2"):
        return compare_stream(name, a, b, depth, bz2.decompress)
    if ext in ("xz", "lzma", "txz"):
        return compare_stream(name, a, b, depth, lzma.decompress)
    if ext in OLE_EXTS:
        return compare_ole(a, b, depth)
    if ext in XML_EXTS:
        return compare_xml(a, b)
    if ext == "jxl":
        return compare_jxl(a, b)
    raise Unchecked(f"no independent check for .{ext}")


def check_file(rel, corpus, out):
    src, dst = os.path.join(corpus, rel), os.path.join(out, rel)
    if not os.path.exists(dst):
        return rel, os.path.getsize(src), 0, "missing", "no output"
    a, b = open(src, "rb").read(), open(dst, "rb").read()
    if a == b:
        return rel, len(a), len(b), "unchanged", ""
    if len(b) >= len(a):
        return rel, len(a), len(b), "mismatch", "output not smaller"
    try:
        compare(rel, a, b)
        return rel, len(a), len(b), "verified", ""
    except Mismatch as e:
        return rel, len(a), len(b), "mismatch", str(e)
    except Unchecked as e:
        return rel, len(a), len(b), "unchecked", str(e)
    except Exception as e:
        return rel, len(a), len(b), "unchecked", f"checker error: {type(e).__name__}: {e}"


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--chsl", required=True)
    p.add_argument("--corpus", required=True)
    p.add_argument("--work", required=True)
    p.add_argument("--threads", type=int, default=4)
    p.add_argument("--iterations", type=int, default=2)
    p.add_argument("--iterations-large", type=int, default=2)
    p.add_argument("--skip-run", action="store_true", help="check the outputs of an earlier run")
    p.add_argument("--known", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "known-issues.tsv"),
                   help="failed checks and [ERROR] lines that don't fail the run")
    args = p.parse_args()
    corpus, work = os.path.abspath(args.corpus), os.path.abspath(args.work)
    out, log = os.path.join(work, "out"), os.path.join(work, "chisel.log")
    if not args.skip_run:
        shutil.rmtree(out, ignore_errors=True)
        os.makedirs(work, exist_ok=True)
        # libraries print their own diagnostics; they go to a file next to the log
        with open(os.path.join(work, "chsl-output.txt"), "wb") as console:
            code = subprocess.run([args.chsl, corpus, "--recursive", "--verify-checksums", "--threads",
                                   str(args.threads), "--iterations", str(args.iterations), "--iterations-large",
                                   str(args.iterations_large), "--log-level=WARNING", "--log-file", log, "-o", out,
                                   "--quiet"], stdout=console, stderr=subprocess.STDOUT).returncode
        print(f"chsl exit code {code}")
        if code != 0:
            sys.exit(1)
    errors = [line.rstrip() for line in open(log, encoding="utf-8", errors="replace") if "[ERROR]" in line]
    warnings = sum(1 for line in open(log, encoding="utf-8", errors="replace") if "[WARN]" in line)
    # forward slashes on every platform, so the report and known-issues.tsv read the same everywhere
    rels = sorted(os.path.relpath(os.path.join(root, n), corpus).replace(os.sep, "/") for root, _, names in os.walk(corpus)
                  for n in names if not n.startswith("."))
    print("tools:", ", ".join(f"{k} {'yes' if v else 'no'}" for k, v in TOOLS.items()),
          f"| Pillow {'yes' if Image else 'no'}, pypng {'yes' if pypng else 'no'}, olefile {'yes' if olefile else 'no'}")
    with concurrent.futures.ThreadPoolExecutor(args.threads) as pool:
        results = list(pool.map(lambda r: check_file(r, corpus, out), rels))
    with open(os.path.join(work, "report.tsv"), "w", encoding="utf-8") as f:
        f.write("path\tin\tout\tstatus\tdetail\n")
        for r in results:
            f.write("\t".join(map(str, r)) + "\n")
    by_source = {}
    for rel, size_in, size_out, status, _ in results:
        s = by_source.setdefault(rel.split("/")[0], {"files": 0, "in": 0, "out": 0})
        s["files"] += 1
        s["in"] += size_in
        s["out"] += size_out
        s[status] = s.get(status, 0) + 1
    print(f"{'source':18} {'files':>6} {'in MB':>8} {'saved':>7}  statuses")
    for name, s in sorted(by_source.items()):
        statuses = ", ".join(f"{k} {s[k]}" for k in ("verified", "unchecked", "unchanged", "mismatch", "missing")
                             if s.get(k))
        print(f"{name:18} {s['files']:6} {s['in'] / 1048576:8.1f} {100 * (1 - s['out'] / s['in']):6.2f}%  {statuses}")
    # kind (check or error), then the path or a piece of the [ERROR] line, the start of the detail, and a note
    known = []
    if os.path.exists(args.known):
        for line in open(args.known, encoding="utf-8"):
            if line.strip() and not line.startswith("#"):
                kind, what, detail = (line.rstrip("\n").split("\t") + ["", ""])[:3]
                known.append((kind, what, detail))
    seen = set()

    def is_known(kind, what, detail):
        for k in known:
            if k[0] == kind and (what == k[1] if kind == "check" else k[1] in what) and detail.startswith(k[2]):
                seen.add(k)
                return True
        return False
    bad = [r for r in results if r[3] in ("mismatch", "missing")]
    # outputs that failed a check are kept apart, so they can be looked at without rerunning chsl
    shutil.rmtree(os.path.join(work, "mismatch"), ignore_errors=True)
    for r in bad:
        if r[3] == "mismatch":
            dst = os.path.join(work, "mismatch", r[0])
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(os.path.join(out, r[0]), dst)
    new_bad = [r for r in bad if not is_known("check", r[0], r[4])]
    new_errors = [e for e in errors if not is_known("error", e, "")]
    for r in bad:
        print(f"{'FAIL' if r in new_bad else 'known'} {r[0]}: {r[4]}")
    for e in errors:
        print(e if e in new_errors else "known " + e)
    for k in known:
        if k not in seen:
            print(f"known issue not seen any more: {k[0]} {k[1]}")
    print(f"{len(errors)} [ERROR] lines ({len(new_errors)} new), {warnings} warnings, "
          f"{len(bad)} failed checks ({len(new_bad)} new)")
    sys.exit(1 if new_errors or new_bad else 0)


if __name__ == "__main__":
    main()
