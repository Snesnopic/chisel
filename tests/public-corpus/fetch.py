#!/usr/bin/env python3
# downloads the files of manifest.tsv into DEST, checks their SHA-256 and builds the generated archives
import bz2
import concurrent.futures
import gzip
import hashlib
import io
import lzma
import os
import sys
import tarfile
import time
import urllib.error
import urllib.request
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOKEN = os.environ.get("GITHUB_TOKEN", "")


def fetch(url):
    headers = {"Authorization": f"Bearer {TOKEN}"} if TOKEN and "githubusercontent.com" in url else {}
    for attempt in range(6):
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers=headers), timeout=120) as r:
                return r.read()
        except urllib.error.HTTPError as e:
            if e.code not in (429, 500, 502, 503, 504) or attempt == 5:
                raise
        except urllib.error.URLError:
            if attempt == 5:
                raise
        time.sleep(2 ** attempt)


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def get(entry, dest):
    path, url, sha, size = entry[:4]
    if path.endswith("/"):
        stamp = os.path.join(dest, path, ".sha256")
        if os.path.exists(stamp) and open(stamp).read() == sha:
            return "cached"
        data = fetch(url)
        if hashlib.sha256(data).hexdigest() != sha:
            raise RuntimeError(f"{url}: SHA-256 mismatch")
        suffix = entry[4].rsplit("keep *", 1)[-1]
        with zipfile.ZipFile(io.BytesIO(data)) as z:
            for member in z.namelist():
                if member.lower().endswith(suffix) and not member.startswith("__MACOSX"):
                    target = os.path.join(dest, path, *member.split("/"))
                    os.makedirs(os.path.dirname(target), exist_ok=True)
                    with open(target, "wb") as out:
                        out.write(z.read(member))
        with open(stamp, "w") as out:
            out.write(sha)
        return "downloaded"
    target = os.path.join(dest, *path.split("/"))
    if os.path.exists(target) and os.path.getsize(target) == int(size) and sha256_file(target) == sha:
        return "cached"
    data = fetch(url)
    if hashlib.sha256(data).hexdigest() != sha:
        raise RuntimeError(f"{url}: SHA-256 mismatch")
    os.makedirs(os.path.dirname(target), exist_ok=True)
    with open(target, "wb") as out:
        out.write(data)
    return "downloaded"


def generate(dest):
    # streams and archives built here, so their decoded content is known; their bytes depend on the local zlib/lzma
    out = os.path.join(dest, "generated")
    os.makedirs(out, exist_ok=True)
    pngs = sorted(os.path.join(dest, "pngsuite", "png", n) for n in os.listdir(os.path.join(dest, "pngsuite", "png")))
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for p in pngs:
            info = tar.gettarinfo(p, arcname="pngsuite/" + os.path.basename(p))
            info.mtime, info.uid, info.gid, info.uname, info.gname = 0, 0, 0, "", ""
            with open(p, "rb") as f:
                tar.addfile(info, f)
    tar_bytes = buf.getvalue()
    with open(os.path.join(out, "pngsuite.tar.gz"), "wb") as f:
        f.write(gzip.compress(tar_bytes, compresslevel=6, mtime=0))
    with open(os.path.join(out, "pngsuite.tar.xz"), "wb") as f:
        f.write(lzma.compress(tar_bytes, preset=6))
    sources = sorted(os.path.join(root, n) for root, _, names in os.walk(os.path.join(dest, "poi"))
                     for n in names if n.endswith(".xls"))[:12]
    for i, p in enumerate(sources):
        data = open(p, "rb").read()
        base = os.path.join(out, f"poi-{i:02d}.xls")
        if i % 3 == 0:
            open(base + ".gz", "wb").write(gzip.compress(data, compresslevel=6, mtime=0))
        elif i % 3 == 1:
            open(base + ".bz2", "wb").write(bz2.compress(data, 9))
        else:
            open(base + ".xz", "wb").write(lzma.compress(data, preset=6))


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: fetch.py DEST")
    dest = sys.argv[1]
    entries = [line.rstrip("\n").split("\t") for line in open(os.path.join(HERE, "manifest.tsv"), encoding="utf-8")
               if line.strip() and not line.startswith("#")]
    counts = {}
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        for result in pool.map(lambda e: get(e, dest), entries):
            counts[result] = counts.get(result, 0) + 1
    generate(dest)
    print(f"{len(entries)} entries: {counts}")


if __name__ == "__main__":
    main()
