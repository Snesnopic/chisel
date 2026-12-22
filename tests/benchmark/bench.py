#!/usr/bin/env python3
# compares chsl with other optimizers on a pinned public corpus: fetch, run, check, report
import argparse
import csv
import hashlib
import importlib.util
import io
import json
import os
import platform
import shutil
import struct
import subprocess
import sys
import time
import urllib.request
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "public-corpus"))
import check  # noqa: E402

# entries of the corpus's archives that are XML under another extension
check.XML_EXTS |= {"html", "htm", "build", "vcproj", "vcxproj", "csproj", "filters", "qpg"}

ECT_EXTS = (".png", ".jpg", ".zip", ".gz")
TITLES = {"01_png": "PNG", "02_jpeg": "JPEG", "03_zip_office": "ZIP / Office / EPUB", "04_gzip": "GZip", "05_pdf": "PDF",
          "06_gif": "GIF", "07_webp": "WebP", "08_icons": "ICO / ICNS", "09_tiff_jxl": "TIFF / JPEG XL",
          "10_svg_json": "SVG / JSON", "11_audio": "FLAC / MP3", "12_misc": "XZ / SQLite / WOFF / WOFF2"}

# leanify's last windows release (0.4.3) has no -p and uses one thread
LEANIFY = ("Leanify 0.4.3 (1 thread)", ["-q", "{dir}"]) if os.name == "nt" else ("Leanify -p", ["-p", "-q", "{dir}"])

# id, tool, label, metadata, arguments, fox's archive.recurse
CONFIGS = [
    ("chisel", "chsl", "chisel (default)", "keep", ["-r", "--threads", "{t}", "--quiet", "{dir}"], None),
    ("chisel-no-meta", "chsl", "chisel --no-meta", "strip", ["-r", "--no-meta", "--threads", "{t}", "--quiet", "{dir}"], None),
    ("fox-keep", "fox", "fox -keep-metadata (recurse)", "keep", ["-no-cache", "-keep-metadata", "-j", "{t}", "{dir}"], True),
    ("fox", "fox", "fox (default)", "strip", ["-no-cache", "-j", "{t}", "{dir}"], False),
    ("fox-recurse", "fox", "fox (recurse)", "strip", ["-no-cache", "-j", "{t}", "{dir}"], True),
    ("leanify", "leanify", LEANIFY[0], "strip", LEANIFY[1], None),
    ("ect-3", "ect", "ECT -3 -progressive", "keep", ["-3", "-progressive", "--strict", "--mt-file={t}", "-quiet"], None),
    ("ect-9", "ect", "ECT -9 -strip -progressive", "strip",
     ["-9", "-strip", "-progressive", "--strict", "--mt-file={t}", "-quiet"], None),
]


def manifest():
    with open(os.path.join(HERE, "manifest.tsv"), encoding="utf-8") as f:
        return [(r[0], int(r[1]), r[2], r[3]) for r in csv.reader(f, delimiter="\t")]


def fetch(args):
    for rel, size, sha, url in manifest():
        path = os.path.join(args.corpus, *rel.split("/"))
        if not os.path.exists(path):
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with urllib.request.urlopen(url, timeout=60) as r, open(path, "wb") as f:
                shutil.copyfileobj(r, f)
        data = open(path, "rb").read()
        if len(data) != size or hashlib.sha256(data).hexdigest() != sha:
            sys.exit(f"{rel}: not the expected file, delete it and fetch again")
    print(f"{len(manifest())} files ready in {args.corpus}")


def compare_json(a, b):
    pairs = {"object_pairs_hook": lambda p: ("object", p), "parse_float": str, "parse_int": str}
    if json.loads(a, **pairs) != json.loads(b, **pairs):
        raise check.Mismatch("JSON values differ")


def compare_icns(a, b):
    def entries(d):
        pos, out = 8, []
        while pos + 8 <= len(d):
            kind, size = struct.unpack(">4sI", d[pos:pos + 8])
            if size < 8:
                raise ValueError("bad entry size")
            out.append((kind, d[pos + 8:pos + size]))
            pos += size
        return out
    ea, eb = entries(a), entries(b)
    if [k for k, _ in ea] != [k for k, _ in eb]:
        raise check.Mismatch("icon entries differ")
    for (kind, x), (_, y) in zip(ea, eb):
        name = "x.png" if x.startswith(b"\x89PNG") else "x.jp2" if x[4:8] == b"jP  " else kind.decode("latin-1")
        check.compare(name, x, y, 1)


def compare_sqlite(a, b):
    import sqlite3

    def dump(data):
        def read(path):
            db = sqlite3.connect(path)
            try:
                rows = list(db.iterdump())
                pragmas = [db.execute(f"PRAGMA {p}").fetchone() for p in ("user_version", "application_id", "encoding")]
                return db.execute("PRAGMA integrity_check").fetchone()[0], rows, pragmas
            finally:
                db.close()
        return check.with_temp(data, ".sqlite", read)
    if dump(a) != dump(b):
        raise check.Mismatch("SQL dump, pragmas or integrity check differ")


def compare_font(a, b):
    try:
        from fontTools.ttLib import TTFont
    except ImportError:
        raise check.Unchecked("fontTools missing")

    def tables(data):
        f = TTFont(io.BytesIO(data), lazy=True)
        out = {t: f.reader[t] for t in f.reader.keys()}
        out["head"] = out["head"][:8] + out["head"][12:]  # without the whole file's checksum
        return f.flavor, out
    (fa, ta), (fb, tb) = tables(a), tables(b)
    if fa != fb or ta.keys() != tb.keys():
        raise check.Mismatch("font format or table list differs")
    bad = [t for t in ta if ta[t] != tb[t]]
    if bad:
        raise check.Mismatch(f"font tables differ: {' '.join(bad)}")


def compare_jxl(a, b):
    def decode(data):
        def read(path):
            out = path + ".pam"
            try:
                code, _, _ = check.run([check.TOOLS["djxl"], path, out, "--bits_per_sample=16", "--quiet"])
                return open(out, "rb").read() if code == 0 else None
            finally:
                if os.path.exists(out):
                    os.remove(out)
        return check.with_temp(data, ".jxl", read)
    pa, pb = decode(a), decode(b)
    if pa is None:
        raise check.Unchecked("djxl can't decode the original")
    if pa != pb:
        raise check.Mismatch("pixels differ (djxl, 16 bits)")


EXTRA = {"jxl": compare_jxl, "json": compare_json, "icns": compare_icns, "sqlite": compare_sqlite, "woff": compare_font, "woff2": compare_font}


def check_one(job):
    rel, corpus, out = job
    parts = rel.split("/")
    a = open(os.path.join(corpus, *parts), "rb").read()
    path = os.path.join(out, *parts)
    if not os.path.exists(path):
        return rel, len(a), 0, "missing", ""
    b = open(path, "rb").read()
    if a == b:
        return rel, len(a), len(b), "unchanged", ""
    try:
        extra = EXTRA.get(check.ext_of(rel))
        if extra:
            extra(a, b)
        else:
            check.compare(rel, a, b)
        return rel, len(a), len(b), "verified", ""
    except check.Mismatch as e:
        return rel, len(a), len(b), "different", str(e)
    except check.Unchecked as e:
        return rel, len(a), len(b), "unchecked", str(e)
    except Exception as e:
        return rel, len(a), len(b), "unchecked", f"checker error: {type(e).__name__}: {e}"


def need_checkers(allow):
    missing = [m for m in ("PIL", "fontTools", "brotli") if importlib.util.find_spec(m) is None]
    missing += [t for t, path in check.TOOLS.items() if path is None]
    if missing and allow:
        print("not installed, some files stay unchecked:", ", ".join(missing))
    elif missing:
        sys.exit("missing for the checks: " + ", ".join(missing) +
                 "\n(python: pillow fonttools brotli; tools: flac qpdf mutool djxl ffmpeg)")


def check_dir(corpus, out, files):
    with ThreadPoolExecutor(4) as ex:
        return list(ex.map(check_one, [(rel, corpus, out) for rel in files]))


def commands(config, tools, threads, folder, files):
    base = [tools[config[1]]] + [a.replace("{t}", str(threads)).replace("{dir}", folder) for a in config[4]]
    if config[1] != "ect":
        return [base]
    # ect takes images, zips and gzips in separate runs
    paths = [os.path.join(folder, *f.split("/")) for f in files]
    groups = [([], [f for f in paths if not f.endswith((".zip", ".gz"))]), (["-zip"], [f for f in paths if f.endswith(".zip")]),
              (["-gzip"], [f for f in paths if f.endswith(".gz")])]
    return [base + option + group for option, group in groups if group]


def full_speed(process):
    # windows slows down programs without a visible window (EcoQoS)
    if os.name != "nt":
        return
    import ctypes

    class State(ctypes.Structure):
        _fields_ = [("version", ctypes.c_ulong), ("control", ctypes.c_ulong), ("state", ctypes.c_ulong)]
    state = State(1, 1, 0)
    ctypes.windll.kernel32.SetProcessInformation(ctypes.c_void_p(int(process._handle)), 4, ctypes.byref(state),
                                                 ctypes.sizeof(state))


def run(args):
    need_checkers(args.allow_missing)
    tools = dict(t.split("=", 1) for t in args.tool)
    files = [rel for rel, *_ in manifest() if not args.category or rel.split("/")[0] in args.category]
    os.makedirs(args.work, exist_ok=True)
    result = {"machine": args.machine or platform.platform(), "threads": args.threads, "runs": []}
    for config in CONFIGS:
        if config[1] not in tools or (args.only and config[0] not in args.only):
            continue
        out, times = os.path.join(os.path.abspath(args.work), config[0]), []
        mine = [f for f in files if config[1] != "ect" or f.endswith(ECT_EXTS)]
        env = dict(os.environ)
        if config[5] is not None:
            home = os.path.join(os.path.abspath(args.work), "home-" + config[0])
            os.makedirs(os.path.join(home, ".fox"), exist_ok=True)
            with open(os.path.join(home, ".fox", "config.json"), "w") as f:
                # fox.exe brings its own tools
                paths = {} if os.name == "nt" else {"toolPaths": {"gzip": ["libdeflate-gzip"]}}
                json.dump({**paths, "archive": {"recurse": config[5]}}, f)
            env["HOME"] = env["USERPROFILE"] = home
        for _ in range(args.repeat):
            shutil.rmtree(out, ignore_errors=True)
            for rel in mine:
                dst = os.path.join(out, *rel.split("/"))
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                shutil.copyfile(os.path.join(args.corpus, *rel.split("/")), dst)
            with open(os.path.join(args.work, config[0] + ".txt"), "wb") as log:
                start = time.perf_counter()
                code = 0
                for line in commands(config, tools, args.threads, out, mine):
                    p = subprocess.Popen(line, env=env, stdout=log, stderr=log)
                    full_speed(p)
                    code = p.wait() or code
                times.append(round(time.perf_counter() - start, 2))
        rows = check_dir(args.corpus, out, mine)
        before, after = sum(r[1] for r in rows), sum(r[2] for r in rows)
        print(f"{config[2]:32} {min(times):8.2f} s  {before} -> {after}  {100 * (1 - after / before):.2f}%  exit {code}")
        for r in rows:
            if r[3] not in ("verified", "unchanged"):
                print(f"    {r[3]} {r[0]}: {r[4]}")
        result["runs"].append({"id": config[0], "label": config[2], "metadata": config[3], "times": times, "exit": code,
                               "files": rows})
        with open(os.path.join(args.work, "results.json"), "w", encoding="utf-8") as f:
            json.dump(result, f, indent=1)


def check_only(args):
    need_checkers(args.allow_missing)
    files = [rel for rel, *_ in manifest() if os.path.isdir(os.path.join(args.out, rel.split("/")[0]))]
    rows = check_dir(args.corpus, args.out, files)
    count = {}
    for r in rows:
        count[r[3]] = count.get(r[3], 0) + 1
    print(os.path.basename(os.path.normpath(args.out)), count)
    for r in rows:
        if r[3] not in ("verified", "unchanged"):
            print(f"    {r[3]} {r[0]} {r[1]} -> {r[2]}: {r[4][:200]}")


def saved(rows):
    before = sum(r[1] for r in rows)
    return f"{100 * (1 - sum(r[2] for r in rows) / before):.2f}%" if before else "-"


def bold(cells, best):
    # ties as printed all win; a row of zeros has no winner
    values = [float(c.replace(",", "").rstrip(" Bs%")) if c != "-" else None for c in cells]
    top = best(v for v in values if v is not None)
    return [f"**{c}**" if v == top and any(values) else c for c, v in zip(cells, values)]


def report(args):
    machines = [json.load(open(path, encoding="utf-8")) for path in args.results]
    runs = []
    for first in machines[0]["runs"]:
        same = [next((r for r in d["runs"] if r["id"] == first["id"]), None) for d in machines]
        # sizes come from the computer where the tool did best, whole run
        best = min((r for r in same if r), key=lambda r: sum(f[2] for f in r["files"]))
        runs.append({**best, "times": [f"{min(r['times']):.1f} s" if r else "-" for r in same]})
    ect = [r for r in runs if r["id"].startswith("ect")]
    runs = [r for r in runs if not r["id"].startswith("ect")]
    files = runs[0]["files"]
    print(f"{len(files)} files, {sum(f[1] for f in files):,} bytes.\n")
    print("| Tool | Metadata | Final size | Saved | Altered files | " + " | ".join(f"Time ({d['machine']})" for d in machines) + " |")
    print("|---|---|---:|---:|---:|" + "---:|" * len(machines))
    columns = [bold([f"{sum(f[2] for f in r['files']):,} B" for r in runs], min), bold([saved(r["files"]) for r in runs], max),
               bold([str(sum(f[3] in ("different", "missing") for f in r["files"])) for r in runs], min)]
    columns += [bold([r["times"][i] for r in runs], min) for i in range(len(machines))]
    for r, cells in zip(runs, zip(*columns)):
        print(f"| `{r['label']}` | {r['metadata']} | " + " | ".join(cells) + " |")
    print("\n<details>\n<summary>Space saved by category</summary>\n")
    print("| Category (files) | " + " | ".join(f"`{r['label']}`" for r in runs) + " |")
    print("|---|" + "---:|" * len(runs))
    for c in sorted({f[0].split("/")[0] for f in files}):
        cells = bold([saved([f for f in r["files"] if f[0].startswith(c + "/")]) for r in runs], max)
        print(f"| {TITLES[c]} ({sum(f[0].startswith(c + '/') for f in files)}) | " + " | ".join(cells) + " |")
    if ect:
        only = {f[0] for f in ect[0]["files"]}
        print(f"\nThe {len(only)} files ECT reads:\n\n| Tool | Saved |\n|---|---:|")
        for r, cell in zip(ect + runs, bold([saved([f for f in r["files"] if f[0] in only]) for r in ect + runs], max)):
            print(f"| `{r['label']}` | {cell} |")
    print("\n</details>")
    for r in ect:
        print(f"\n{r['label']}: {', '.join(r['times'])}")


def main():
    p = argparse.ArgumentParser()
    s = p.add_subparsers(dest="cmd", required=True)
    a = s.add_parser("fetch")
    a.add_argument("--corpus", required=True)
    a = s.add_parser("run")
    a.add_argument("--corpus", required=True)
    a.add_argument("--work", required=True)
    a.add_argument("--tool", action="append", required=True, metavar="NAME=PATH", help="chsl, fox, leanify or ect")
    a.add_argument("--threads", type=int, required=True)
    a.add_argument("--repeat", type=int, default=1, help="the fastest run counts")
    a.add_argument("--machine", help="how the report names this computer")
    a.add_argument("--category", action="append")
    a.add_argument("--only", action="append", metavar="ID")
    a = s.add_parser("check")
    a.add_argument("--corpus", required=True)
    a.add_argument("--out", required=True)
    for a in (s.choices["run"], s.choices["check"]):
        a.add_argument("--allow-missing", action="store_true", help="run without some of the checking tools")
    a = s.add_parser("report")
    a.add_argument("results", nargs="+")
    args = p.parse_args()
    {"fetch": fetch, "run": run, "check": check_only, "report": report}[args.cmd](args)


if __name__ == "__main__":
    main()
