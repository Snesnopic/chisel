#!/usr/bin/env python3
# writes manifest.tsv: every corpus file with its pinned URL, SHA-256, size and license (needs gh, downloads everything once)
import concurrent.futures
import hashlib
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))

REPOS = [
    # name, repository, commit, license, path filter
    ("pngsuite", "lunapaint/pngsuite", "8cd768dd0d0063195174d0d01cacbd5a7d1e5605",
     "PngSuite: free use with the copyright notice kept",
     lambda p, s: p.startswith("png/") and p.endswith(".png")),
    ("jxl-conformance", "libjxl/conformance", "b1d0f990b03e57bf6d137c365cd5dc8b470b9191", "BSD-3-Clause",
     lambda p, s: p.startswith("testcases/") and p.rsplit(".", 1)[-1] in ("jxl", "png", "apng", "gif")),
    ("flac-test-files", "ietf-wg-cellar/flac-test-files", "aa7b0c6cf32994c106ae517a08134c28a96ff5b2", "CC0-1.0",
     lambda p, s: p.endswith(".flac") and (s <= 8 << 20 or not p.startswith("subset/"))),
    ("format-corpus", "openpreserve/format-corpus", "366f068cec399d0cdfd61fa473de3ab6dc858098",
     "CC0-1.0 unless stated per item",
     lambda p, s: s <= 5 << 20 and p.lower().rsplit(".", 1)[-1] in (
         "pdf", "zip", "tif", "tiff", "jpg", "jpeg", "jp2", "png", "gif", "bmp", "docx", "xlsx", "pptx", "odt", "ods",
         "odp", "epub", "doc", "xls", "ppt", "gz", "svg", "webp", "ico", "psd", "swf", "xps", "msg", "eml", "mp3",
         "flac", "ogg", "wav")),
    ("pdfjs", "mozilla/pdf.js", "d141fc19c9c7b02e103eb650be1cd15842270afe", "Apache-2.0",
     lambda p, s: p.startswith("test/pdfs/") and p.endswith(".pdf") and s <= 1 << 20),
    ("poi", "apache/poi", "66ae6d81a7a0a36baeadff8f32e33728c661344e", "Apache-2.0",
     lambda p, s: p.startswith("test-data/") and s <= 1 << 20 and p.lower().rsplit(".", 1)[-1] in (
         "docx", "xlsx", "pptx", "doc", "xls", "ppt", "msg", "vsd", "vsdx", "pub", "xlsm", "dotx", "potx", "emf",
         "wmf", "png", "jpg", "gif", "tif")),
]

ARCHIVES = [
    # name, url, license, member suffix to keep
    ("bmpsuite", "https://entropymine.com/jason/bmpsuite/releases/bmpsuite-2.8.zip", "BMP Suite images: public domain",
     ".bmp"),
]


def sha256_of(data):
    return hashlib.sha256(data).hexdigest()


TOKEN = os.environ.get("GITHUB_TOKEN") or subprocess.run(["gh", "auth", "token"], capture_output=True,
                                                           text=True).stdout.strip()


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


def main():
    rows = []
    jobs = []
    for name, repo, commit, license_, keep in REPOS:
        tree = json.loads(subprocess.check_output(["gh", "api", f"repos/{repo}/git/trees/{commit}?recursive=1"]))
        if tree.get("truncated"):
            sys.exit(f"tree of {repo} is truncated")
        for blob in tree["tree"]:
            # a symlink is a blob too (mode 120000), whose content is the path it points to
            if blob["type"] == "blob" and blob.get("mode") != "120000" and keep(blob["path"], blob.get("size", 0)):
                url = f"https://raw.githubusercontent.com/{repo}/{commit}/{urllib.parse.quote(blob['path'])}"
                jobs.append((f"{name}/{blob['path']}", url, license_, blob["size"]))
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        for (dest, url, license_, size), data in zip(jobs, pool.map(lambda j: fetch(j[1]), jobs)):
            if len(data) != size:
                sys.exit(f"{url}: {len(data)} bytes, the tree says {size} (Git LFS?)")
            rows.append((dest, url, sha256_of(data), str(len(data)), license_))
    for name, url, license_, suffix in ARCHIVES:
        data = fetch(url)
        rows.append((f"{name}/", url, sha256_of(data), str(len(data)), f"{license_}; keep *{suffix}"))
    rows.sort()
    with open(os.path.join(HERE, "manifest.tsv"), "w", newline="\n") as out:
        out.write("# path\turl\tsha256\tsize\tlicense\n")
        for row in rows:
            out.write("\t".join(row) + "\n")
    print(f"{len(rows)} entries, {sum(int(r[3]) for r in rows) / 1048576:.0f} MB")


if __name__ == "__main__":
    main()
