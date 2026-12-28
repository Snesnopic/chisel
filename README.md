# chisel

**chisel** is a tool that losslessly optimizes files.

It recursively explores folders, files inside ZIPs or **cover arts inside music files** (ID3, APE tags etc.), and supports **more than 90 file formats (280+ extensions)** by integrating many specialized encoders.
It does NOT change the format of files, checks that each result decodes to the same content before it replaces the original, and doesn't discard metadata or break signatures by default.

It is by default statically linked into a single binary, and it doesn't call any external binaries or use scripts.

It is available as a CLI for Windows, Linux, macOS and FreeBSD (x64 and arm64; x86 on Windows and Linux) or as a GUI for macOS (with support for Shortcuts to use in Finder) and on Windows.

## Why?

Chisel exists because I've been inspired by larger and more mature projects that have had something missing.
Specifically, I've always needed a compact, cross-platform utility that didn't require an interpreter or a terminal script to use it, and that could automatically handle tags and cover arts inside music files, though it has grown far beyond that.
These are the tools that I have used, both personally and for research for this project.

- https://nikkhokkho.sourceforge.io/?page=FileOptimizer
- https://github.com/JayXon/Leanify
- https://github.com/T-3B/rhefo
- https://github.com/MartinEesmaa/awesome-compopt
- https://github.com/ajslater/picopt
- https://github.com/Wdavery/minuimus.pl
- https://papas-best.com/optimizer_en


## Quick install

The easiest way to install `chisel` is via your package manager.
Chisel is available on [homebrew](https://brew.sh):
```bash
brew update
brew tap snesnopic/tools
brew install chsl
```

On macOS, the native app ([ChiselSwift](https://github.com/Snesnopic/ChiselSwift), macOS 14 or later) is available as a cask, which installs the app and `chsl` together:
```bash
brew install --cask snesnopic/tools/chisel
```
`brew install chsl` installs only the command-line tool and its manual (`man chsl`), and shows this command when it's done.

It is also available on [winget](https://github.com/microsoft/winget-cli):
```powershell
winget update
winget install Snesnopic.Chisel
```

On Windows (10 1903 or later), this installs the desktop app as well: Chisel appears in the Start menu, and `chisel` or `chsl` in a terminal runs the command-line tool. The releases page has the same installer (`chisel-setup-windows-<arch>.exe`) and zips holding `chsl.exe` and `Chisel.exe` for a portable copy.

On Linux (x64, arm64, x86) and FreeBSD (x64, arm64), the [releases page](https://github.com/Snesnopic/chisel/releases/latest) has prebuilt binaries too. For example, on Linux x64:
```bash
curl -L https://github.com/Snesnopic/chisel/releases/latest/download/chsl-linux-x64-gcc.tar.gz | tar xz
sudo install chsl /usr/local/bin
```
The Linux binaries, Homebrew's included, need glibc 2.38 or later (Ubuntu 24.04, Debian 13, Fedora 39); the x64 and x86 ones of 2.2.0 and earlier need 2.43 (Ubuntu 26.04). On older distributions, [build chisel from source](#building-from-source).

> The executable name is 'chsl' because 'chisel' already exists in brew. On Windows, `chisel` works too.


## Benchmarks

47 public files (39.88 MiB) in 12 categories, compressed by chisel 2.4.0 (development build of 28 December 2026) and other optimizers with 4 threads each, on a Mac and on a Windows PC (Leanify on Windows has only one thread). Times are the fastest of three runs. Every output was decoded and compared with its original: "altered files" counts those whose content isn't exactly the same any more (see the notes).

| Tool | Metadata | Final size | Saved | Altered files | Time (Apple M2 Pro, macOS) | Time (Intel Core i5-13600KF, Windows 11) |
|---|---|---:|---:|---:|---:|---:|
| `chisel (default)` | keep | 36,025,001 B | 13.84% | **0** | 163.9 s (2.3.0) | 95.3 s |
| `chisel --no-meta` | strip | **35,847,514 B** | **14.27%** | **0** | 162.8 s (2.3.0) | 94.7 s |
| `fox -keep-metadata (recurse)` | keep | 40,618,955 B | 2.85% | 3 | **25.2 s** | **62.9 s** |
| `fox (default)` | strip | 38,808,604 B | 7.18% | 3 | 188.7 s | 183.8 s |
| `fox (recurse)` | strip | 38,196,096 B | 8.65% | 9 | 189.0 s | 183.2 s |
| `Leanify -p` | strip | 39,149,861 B | 6.37% | 7 | 105.5 s | 312.2 s |

<details>
<summary>Space saved by category</summary>

| Category (files) | `chisel (default)` | `chisel --no-meta` | `fox -keep-metadata (recurse)` | `fox (default)` | `fox (recurse)` | `Leanify -p` |
|---|---:|---:|---:|---:|---:|---:|
| PNG (7) | 7.72% | 7.73% | 7.82% | **7.83%** | **7.83%** | 7.21% |
| JPEG (5) | 3.74% | **5.21%** | 2.39% | 2.91% | 2.91% | 3.89% |
| ZIP / Office / EPUB (6) | 19.45% | **19.88%** | 0.15% | 13.99% | 19.26% | 18.03% |
| GZip (2) | 4.26% | 4.26% | 3.77% | 4.05% | **4.30%** | 4.01% |
| PDF (3) | 16.62% | **16.63%** | 0.80% | 0.80% | 0.80% | 0.00% |
| GIF (2) | 41.29% | **41.30%** | 39.73% | 39.73% | 39.73% | 0.00% |
| WebP (2) | **12.54%** | **12.54%** | 0.12% | 0.12% | 0.12% | 0.00% |
| ICO / ICNS (2) | 16.16% | **16.17%** | 0.00% | 0.00% | 0.00% | 0.00% |
| TIFF / JPEG XL (4) | **6.79%** | **6.79%** | 0.00% | 5.62% | 5.62% | 0.00% |
| SVG / JSON (3) | **34.53%** | **34.53%** | 0.01% | 0.01% | 0.01% | 0.00% |
| FLAC / MP3 (6) | 17.57% | **18.52%** | 17.11% | 17.11% | 17.11% | 0.00% |
| XZ / SQLite / WOFF / WOFF2 (5) | **2.45%** | **2.45%** | 2.34% | 2.34% | 2.34% | 0.00% |

The 15 files ECT reads:

| Tool | Saved |
|---|---:|
| `ECT -3 -progressive` | 3.40% |
| `ECT -9 -strip -progressive` | 4.85% |
| `chisel (default)` | 5.19% |
| `chisel --no-meta` | **5.94%** |
| `fox -keep-metadata (recurse)` | 3.68% |
| `fox (default)` | 4.37% |
| `fox (recurse)` | 4.45% |
| `Leanify -p` | 4.75% |

</details>

<details>
<summary>Notes and how to repeat it</summary>

Most of the altered content can't be seen: fox and Leanify change the color of fully transparent pixels and remove blank text and comments from XML, and fox rewrites numbers in SVG files, which render the same. Some of it is lost data: fox (recurse), and Leanify on the Mac, cut two C# source files in both `zlib-1.3.1` archives down to their XML comments; Leanify on Windows (8 altered files instead of 7) emptied a spreadsheet cell that held a space.

`keep` leaves metadata in place, `strip` removes it.

chisel's times on the Mac are still those of 2.3.0, which took 185.3 s (184.0 with `--no-meta`) on Windows. fox and Leanify come out slightly different, since their versions or helper programs do: the tables have the better of the two runs (fox's on Windows, Leanify's on the Mac); the other saves at most 0.14 points less overall.

**ECT** reads PNG, JPEG, ZIP and GZip only, so it has its own table. It ran with `--strict`: 2.6 s with `-3` and 31.1 s with `-9` on the Mac, 2.4 s and 29.3 s on Windows.

On the Mac: fox 1.0.0 with the external tools available there, Leanify `dc557c4`, ECT `70cd650`, built from source. On Windows, their latest releases: fox 1.0.0 with the tools it brings, Leanify 0.4.3, which uses one thread, ECT 0.9.5.

[`tests/benchmark`](tests/benchmark) holds the list of files, with their addresses and SHA-256, and the script that downloads them, runs the tools and checks the results.

</details>

## Usage

`chsl <file-or-directory>... [options]`

**Arguments:**
-   `inputs...`
    One or more files or directories to process.
    Use `-` to read from `stdin`.

**Options:**
-   `-h, --help`
    Show the help message and exit. Running `chsl` with no arguments does the same.

-   `--version`
    Display program version information and exit.

-   `-o, --output <PATH>`
    Write optimized files to PATH instead of modifying them in-place.
    If the input is `stdin` (-) or a single file, PATH is the output file (unless it's an existing directory).
    Otherwise, PATH is a directory mirroring the inputs' folder structure.
    Files that can't be improved are copied unchanged, unless `--only-improved` is given.

-   `--only-improved`
    With `-o`, write only the files that got smaller, without copying the others.

-   `--report <FILE>`
    Export a final CSV report to the specified file.

-   `--trace <FILE>`
    Write a timeline of every analysis, recompression and finalization task (which thread ran it, when,
    for how long) to FILE as Chrome trace JSON, viewable in [Perfetto](https://ui.perfetto.dev) or `chrome://tracing`.

-   `-r, --recursive`
    Recursively scan input folders. Version control folders (`.git`, `.svn`, `.hg`, `.bzr`) and package caches
    whose files are checked against hashes or shared through hard links (`.yarn`, `.pnpm-store`, `_cacache`,
    `__pycache__`, `node_modules/.cache`, `node_modules/.pnpm`) are skipped; a folder given as an input is always processed.

-   `-q, --quiet`
    Suppress non-error console output (progress bar, results).

-   `--dry-run`
    Use chisel without replacing original files.

-   `--no-meta`
    Don't preserve files metadata. (Metadata is preserved by default).
    PDF/A files keep their XMP metadata, which declares their conformance. Images keep what changes how
    they look: color profiles, the shape of pixels that aren't square, and from EXIF only the orientation,
    the Adobe RGB marking of cameras and Apple's HDR values.

-   `--no-verify-checksums`
    Don't check the results. By default, each result has to decode to the same content as its original before it replaces it;
    otherwise the original is kept and an error is reported.

-   `--keep-mtime`
    Give every replaced input, and every file written to the output, its original's modification time.
    By default a file whose content changed gets the time it was written.

-   `--break-signatures`
    Optimize digitally signed files too (signed PDFs, Office/ODF documents, legacy Office and MSI files,
    APK/JAR/XPI/APPX/MSIX/NuGet packages, Authenticode executables, S/MIME emails, XML signatures,
    images, videos and audio with a C2PA manifest), invalidating their signatures.
    APPX/MSIX packages count as signed even without a signature, as their block map breaks too.
    By default they are left untouched and reported as skipped.
    DKIM signatures don't count: nearly every received email has one, and it stops verifying once
    the email's attachments are optimized.

-   `--no-progressive`
    Keep each JPEG baseline or progressive as it was. By default a JPEG becomes whichever of the two is smaller.

-   `--flac-exhaustive`
    Search FLAC encodings exhaustively, encoding every block size and predictor exactly (flacout's `-e`).
    Smaller files, at many times the time.

-   `--gpu`
    Hand work to the GPU where there is one (Metal on Apple platforms, OpenCL elsewhere): today the exhaustive FLAC search.
    The GPU works next to the threads, and the output is the same with or without it.
    With several OpenCL devices the fastest discrete GPU is used; `CHISEL_OPENCL_DEVICE=<text>` picks the first device whose platform or device name contains that text.

-   `--threads <N>`
    Number of worker threads to use (default: half of available cores).

-   `--log-level <LEVEL>`
    Set logging verbosity (ALL, DEBUG, INFO, WARNING, ERROR, OFF). Default is ERROR.

-   `--log-file <FILE>`
    Write logs to the specified file (default: no file logging).

-   `--include <PATTERN>`
    Process only files matching regex PATTERN. (Can be used multiple times).

-   `--exclude <PATTERN>`
    Do not process files matching regex PATTERN. (Can be used multiple times).

-   `--iterations <N>`
    Number of iterations for Zopfli based compression (default: 15).

-   `--iterations-large <N>`
    Number of iterations for Zopfli on large images (default: 5).

-   `--iterations-for <FORMAT=N[,LARGE]>`
    Iterations of one format, in place of the two options above: `pdf=150`, or `png=35,12` with the second number for large data (a third of the first when it's left out). Can be used multiple times.
    Formats: cab, chd, cso, dmg, gcz, gzip, mkv, mng, pdf, png, swf, tiff, woff, zip (every zip-based format, such as Office documents). An image inside a container goes by its own format.


**Examples:**
-   `chsl file.jpg dir/ --recursive --threads 4`
-   `chsl archive.zip`
-   `chsl dir/ --report report.csv`
-   `cat file.png | chsl - -o out.png` (with `-`, `-o` is required; the result also goes to standard output)


## How it works

`chisel` scans the input files to understand their format. If a `Processor` is found for the input, the file goes through a pipeline with 3 phases. Files don't wait for each other: the first ones are recompressed, and rebuilt, while others are still to be opened, and few archives are extracted at the same time.

**Phase 1: Extraction and discovery**
The system identifies files whose compatible `Processor`s are flagged as containers. This includes traditional archives (like ZIP or Tar), PDF documents, and even audio files (like MP3 or FLAC) that contain embedded cover art within their ID3/APE tags. These internal files are extracted to a temporary location and exposed to the pipeline recursively. This means `chisel` is perfectly capable of compressing an image inside a ZIP archive, inside another ZIP archive.

**Phase 2: Recompression**
All discovered and extracted files are delegated to a thread pool. The worker thread will invoke the `recompress` function of the file's designated `Processor` (if available; not all formats are compressible, just like not all formats are containers).

If multiple processors are registered for the same file type, they are chained: the optimized output of the first processor becomes the input for the next one, in the exact order they are registered in `processor_registry.cpp`.

If, at the end of this phase, the recompressed file is not strictly smaller than its original counterpart, the new file is discarded and the original is preserved.

**Phase 3: Finalization**
All files that were originally classified as containers, and whose contents were extracted in Phase 1, are rebuilt. The `Processor` will repack the container using the newly optimized internal files, preserving the original structure. Each container is rebuilt as soon as everything found inside it has been processed. In a PDF, streams that are byte for byte the same, like the fonts and images repeated in documents put together from several files, are kept once. A rebuilt PDF, zip-based file or archive is read back and compared with its source before it replaces the original; if they differ, the original is kept and the error is logged.


## Building from source

If you prefer to compile chisel manually, you can follow the build instructions below.

### Requirements

All libraries come as Git submodules and are built with chisel. Only these tools are needed:

-   `git`
-   CMake ≥ 3.22
-   a C++20 compiler: GCC ≥ 13 or a recent Clang on Linux, the Xcode Command Line Tools on macOS, Visual Studio 2022 or later with the "Desktop development with C++" workload on Windows
-   Rust ≥ 1.98 (from [rustup.rs](https://rustup.rs)), unless you [leave OptiVorbis and lastpng out](#opting-out-of-specific-encoders)
-   `nasm`, optional and only on x86 and x64: without it mozjpeg is built without its SIMD code and JPEGs take longer

### Installing the tools

#### Linux (Debian, Ubuntu)

```bash
sudo apt-get install build-essential cmake git nasm
curl https://sh.rustup.rs -sSf | sh
```

#### macOS (Homebrew)

```bash
brew install cmake          # on an Intel Mac: cmake nasm
curl https://sh.rustup.rs -sSf | sh
```

#### Windows

```powershell
winget install Git.Git Kitware.CMake Rustlang.Rustup NASM.NASM
winget install Microsoft.VisualStudio.2022.Community --override "--passive --wait --add Microsoft.VisualStudio.Workload.NativeDesktop --includeRecommended"
```

### Building chisel

#### Clone the repository with its submodules:
```bash
git clone --recurse-submodules --shallow-submodules https://github.com/Snesnopic/chisel.git
cd chisel
```

#### Configure and build with CMake:
```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel 4
```
The program is `bin/Release/chsl` (`chsl.exe` on Windows). If you have Ninja, you can add `-G Ninja` to the first command.

#### Opting out of specific encoders

You can also opt out of OptiVorbis and lastpng (which require Rust) with `-DENABLE_OPTIVORBIS=OFF`.


## Adding a new Processor

Extending `chisel` with a new encoder or format requires just a few operations:

1. **Define the Processor**
   Create a new header in `libchisel/include/`, inheriting from `IProcessor`. You must meaningfully implement the required metadata methods:
   * `get_name()`
   * `get_supported_mime_types()`
   * `get_supported_extensions()`
   * `can_recompress()`
   * `can_extract_contents()`
   * `get_category()`

2. **Implement it**
   Write the implementation in `libchisel/src/processors/`.
   * Implement `recompress()`, making sure to respect the `options.preserve_metadata` flag if applicable for your format.
   * If your processor is a container, you must override `prepare_extraction()` and `finalize_extraction()`, ensuring the exact structure of the container is restored during finalization.
   * *Note:* `raw_equal()` says whether two files hold the same content. chisel calls it on every result before replacing the original, so compare what the files decode to, not their bytes. Pure containers derive from `ContainerProcessor`, which doesn't need it.

3. **Register it**
   The final step is to instantiate and register your new class inside the constructor of `ProcessorRegistry` in `libchisel/src/utils/processor_registry.cpp`.

---

## Supported formats

| Category      | Format                            | Extensions                                                                                                                                                                                              | Libraries                                      |
|---------------|-----------------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|------------------------------------------------|
| Images        | JPEG                              | .jpg, .jpeg, .jpe, .jif, .jfif, .jfi, .thm                                                                                                                                                              | mozjpeg, jpegultrascancpp                      |
| Images        | GIF                               | .gif                                                                                                                                                                                                    | optigif                                        |
| Images        | JPEG XL                           | .jxl                                                                                                                                                                                                    | libjxl                                         |
| Images        | WebP                              | .webp                                                                                                                                                                                                   | libwebp                                        |
| Images        | PNG / Android 9-Patch             | .png, .apng                                                                                                                                                                                             | zopflipng, lastpng                             |
| Images        | TIFF                              | .tif, .tiff                                                                                                                                                                                             | libtiff, Zopfli                                |
| Images        | TrueVision TGA                    | .tga, .targa, .icb, .vda, .vst                                                                                                                                                                          | stb                                            |
| Images        | Windows Bitmap                    | .bmp, .dib                                                                                                                                                                                              | bmplib                                         |
| Images        | Windows Icon / Cursor             | .ico, .cur                                                                                                                                                                                              | Internal, bmplib, zopflipng                    |
| Images        | Apple Icon Image                  | .icns                                                                                                                                                                                                   | Internal, zopflipng                            |
| Images        | Tencent Image Container           | .gft                                                                                                                                                                                                    | Internal                                       |
| Images        | Portable Anymap                   | .pnm, .ppm, .pgm, .pbm                                                                                                                                                                                  | stb (read P5/P6), internal (read P1-P4, write) |
| Images        | JPEG 2000                         | .jp2, .j2k, .j2c                                                                                                                                                                                        | OpenJPEG                                       |
| Images        | MNG / JNG                         | .mng, .jng                                                                                                                                                                                              | Internal (Zopfli, mozjpeg, jpegultrascancpp)   |
| Images        | PCX / DCX                         | .pcx, .dcx, .pcc                                                                                                                                                                                        | Internal (RLE)                                 |
| Images        | Photoshop (PSD / PSB)             | .psd, .psb                                                                                                                                                                                              | Internal                                       |
| Images        | OpenRaster / Krita                | .ora, .kra                                                                                                                                                                                              | Internal (zlib, libdeflate, Zopfli)            |
| Images        | SVG                               | .svg                                                                                                                                                                                                    | pugixml                                        |
| Documents     | XML Data                          | .xml, .xhtml, .kml, .gpx, .dae, .rss, .atom, .xmp, .xsl, .xslt                                                                                                                                          | pugixml                                        |
| Documents     | JSON Data                         | .json                                                                                                                                                                                                   | yyjson                                         |
| Documents     | HTML / CSS / Markdown             | .html, .htm, .css, .md, .markdown                                                                                                                                                                       | Internal (base64 data URIs)                    |
| Documents     | Microsoft Office OOXML            | .docx, .docm, .dotm, .dotx, .xlsx, .xlsm, .xltm, .xltx, .pptx, .pptm, .potm, .potx, .ppsm, .ppsx                                                                                                        | Internal (zlib, libdeflate, Zopfli)            |
| Documents     | Office XLSB, Visio, themes        | .xlsb, .xlam, .ppam, .sldx, .sldm, .vsdx, .vsdm, .vssx, .vssm, .vstx, .vstm, .thmx                                                                                                                      | Internal (zlib, libdeflate, Zopfli)            |
| Documents     | PDF                               | .pdf                                                                                                                                                                                                    | qpdf                                           |
| Documents     | CFBF (Legacy Office / MSI)        | .doc, .xls, .ppt, .msi, .msp, .mst, .pub, .vsd, .vss, .vst, .adp, .mdt, .mpd, .mpp, .mpt, .rvt, .sldasm, .slddrw, .sldprt, .snt, .thumbs.db, .spl, .dot, .xlt, .pps, .fla, .one, .ost, .rfa, .rte, .wps | Internal (zlib, libdeflate, Zopfli)            |
| Documents     | OpenDocument                      | .odt, .ods, .odp, .odg, .odf, .odb                                                                                                                                                                      | Internal (zlib, libdeflate, Zopfli)            |
| Documents     | Flat OpenDocument                 | .fodt, .fods, .fodp, .fodg                                                                                                                                                                              | pugixml                                        |
| Documents     | EPUB                              | .epub                                                                                                                                                                                                   | Internal (zlib, libdeflate, Zopfli)            |
| Documents     | GeoGebra                          | .ggb                                                                                                                                                                                                    | Internal (zlib, libdeflate, Zopfli)            |
| Documents     | FictionBook                       | .fb2                                                                                                                                                                                                    | pugixml                                        |
| Documents     | Comic Book                        | .cbz, .cbt                                                                                                                                                                                              | Internal (Zopfli); libarchive for CBT          |
| Documents     | vCard (Photo only)                | .vcf, .vcard                                                                                                                                                                                            | TagLib (base64)                                |
| Documents     | MIME Emails / Archives            | .eml, .emlx, .msg, .mht, .mhtml, .mbx                                                                                                                                                                   | Internal                                       |
| Documents     | XPS                               | .xps, .oxps                                                                                                                                                                                             | Internal (zlib, libdeflate, Zopfli)            |
| Documents     | Portable Executable (PE)          | .exe, .dll, .ocx, .scr, .cpl, .sys, .drv, .bpl, .icl, .rll, .vbx                                                                                                                                        | Internal                                       |
| Documents     | DWFX                              | .dwfx                                                                                                                                                                                                   | Internal (zlib, libdeflate, Zopfli)            |
| Documents     | 3MF (3D)                          | .3mf                                                                                                                                                                                                    | Internal (zlib, libdeflate, Zopfli)            |
| Documents     | KMZ (Google Earth)                | .kmz                                                                                                                                                                                                    | Internal (zlib, libdeflate, Zopfli)            |
| Audio         | FLAC                              | .flac                                                                                                                                                                                                   | flacoutcpp, TagLib                             |
| Audio         | Ogg (FLAC stream)                 | .ogg, .oga                                                                                                                                                                                              | libFLAC, libogg                                |
| Audio         | Ogg Vorbis                        | .ogg                                                                                                                                                                                                    | OptiVorbis, TagLib (covers)                    |
| Audio         | Opus                              | .ogg, .opus                                                                                                                                                                                             | Internal (Ogg pages), TagLib (covers) |
| Audio         | MP3                               | .mp3                                                                                                                                                                                                    | mp3packercpp, vbrfix, TagLib (covers)          |
| Audio         | AAC (ADTS)                        | .aac, .adts                                                                                                                                                                                             | aacpacker, TagLib (covers)                     |
| Audio         | M4A/MP4 (Video framing, AAC, ALAC, MP3, FLAC, Cover Art, Container) | .m4a, .mp4, .m4b, .m4v, .mov, .qt, .3gp, .3g2                                                                                                                                                           | vidclean, cavlc2cabac, aacpacker, alacout, mp3packercpp, flacoutcpp, TagLib (covers), internal (padding) |
| Audio         | Core Audio Format (ALAC)          | .caf                                                                                                                                                                                                    | alacout                                        |
| Audio         | WAV (Cover Art only)              | .wav                                                                                                                                                                                                    | TagLib (covers)                                |
| Audio         | AIFF (Cover Art only)             | .aif, .aiff, .aifc                                                                                                                                                                                      | TagLib (covers)                                |
| Audio         | Monkey's Audio                    | .ape                                                                                                                                                                                                    | MACLib, TagLib                                 |
| Audio         | WavPack                           | .wv, .wvp, .wvc                                                                                                                                                                                         | wavpack                                        |
| Audio         | DSF (DSD Stream File)             | .dsf                                                                                                                                                                                                    | TagLib (covers)                                |
| Audio         | DSDIFF                            | .dff                                                                                                                                                                                                    | TagLib (covers)                                |
| Audio         | Musepack                          | .mpc, .mp+, .mpp                                                                                                                                                                                        | TagLib (covers)                                |
| Audio         | TrueAudio                         | .tta                                                                                                                                                                                                    | TagLib (covers)                                |
| Video / Audio | Matroska / WebM                   | .mkv, .mka, .webm                                                                                                                                                                                       | Internal, flacoutcpp, alacout, aacpacker, mp3packercpp, OptiVorbis, TagLib (attachments) |
| Video         | MPEG-TS, raw H.264 and HEVC       | .ts, .tp, .m2t, .h264, .264, .avc, .h265, .265, .hevc                                                                                                                                                   | vidclean, cavlc2cabac                                                        |
| Video / Audio | ASF / WMA / WMV                   | .wma, .wmv, .asf                                                                                                                                                                                        | TagLib (covers), internal (padding)            |
| Video / Audio | AVI                               | .avi                                                                                                                                                                                                    | Internal (padding)                             |
| Video / Audio | Ogg Theora                        | .ogv, .ogx                                                                                                                                                                                              | rehuff_theora                                  |
| Video / Audio | Shockwave Flash                   | .swf                                                                                                                                                                                                    | Internal (Zopfli, liblzma), mp3packercpp       |
| Archives      | Brotli                            | .br                                                                                                                                                                                                     | brotli                                         |
| Archives      | Zip                               | .zip, .air, .bsz, .gallery, .gallerycollection, .galleryitem, .grs, .ita, .itz, .nbk, .notebook, .oex, .osk, .pk3, .stz, .vlt, .wba, .wmz, .wsz, .xap, .xl, .xmz, .appx, .bar, .rmskin, .zipx           | Internal (zlib, libdeflate, Zopfli)            |
| Archives      | Tar                               | .tar                                                                                                                                                                                                    | libarchive                                     |
| Archives      | GZip                              | .gz, .tgz, .svgz, .emz, .wmz                                                                                                                                                                            | libdeflate, zopfli                             |
| Archives      | BZip2                             | .bz2                                                                                                                                                                                                    | bzip2                                          |
| Archives      | Xz                                | .xz                                                                                                                                                                                                     | liblzma                                        |
| Archives      | LZMA                              | .lzma                                                                                                                                                                                                   | liblzma                                        |
| Archives      | LZ4                               | .lz4                                                                                                                                                                                                    | liblz4                                         |
| Archives      | Zstandard                         | .zst, .tzst, .tar.zst                                                                                                                                                                                   | libzstd, libarchive                            |
| Archives      | ISO                               | .iso                                                                                                                                                                                                    | libarchive                                     |
| Archives      | ZArchive (Wii U, Xbox 360)        | .wua, .zar                                                                                                                                                                                              | libzstd                                        |
| Archives      | CPIO                              | .cpio                                                                                                                                                                                                   | libarchive                                     |
| Archives      | AR (static libraries, .deb, .ipk) | .a, .ar, .lib, .deb, .ipk                                                                                                                                                                               | libarchive                                     |
| Archives      | JAR                               | .jar                                                                                                                                                                                                    | Internal (zlib, libdeflate, Zopfli)            |
| Archives      | XPI                               | .xpi                                                                                                                                                                                                    | Internal (zlib, libdeflate, Zopfli)            |
| Archives      | APK                               | .apk, .ipa, .ipsw                                                                                                                                                                                       | Internal (zlib, libdeflate, Zopfli)            |
| Archives      | VSIX / NuGet                      | .vsix, .nupkg                                                                                                                                                                                           | Internal (zlib, libdeflate, Zopfli)            |
| Archives      | Java EE                           | .war, .ear                                                                                                                                                                                              | Internal (zlib, libdeflate, Zopfli)            |
| Archives      | Android Bundle                    | .aab                                                                                                                                                                                                    | Internal (zlib, libdeflate, Zopfli)            |
| Archives      | Tencent Resource DB               | .rdb                                                                                                                                                                                                    | Internal                                       |
| Archives      | Kanzi                             | .knz                                                                                                                                                                                                    | kanzi                                          |
| Archives      | Cabinet (MSZIP)                   | .cab, .xsn                                                                                                                                                                                              | zopfli                                         |
| Archives      | 7-Zip                             | .7z, .cb7                                                                                                                                                                                               | libarchive (LZMA2)                             |
| Disc images   | MAME CHD (v5)                     | .chd                                                                                                                                                                                                    | liblzma, libdeflate, zopfli, libFLAC           |
| Disc images   | CSO / ZSO                         | .cso, .zso                                                                                                                                                                                              | libdeflate, zopfli, liblz4                     |
| Disc images   | GCZ                               | .gcz                                                                                                                                                                                                    | libdeflate, zopfli                             |
| Disc images   | RVZ / WIA                         | .rvz, .wia                                                                                                                                                                                              | zstd, liblzma, bzip2                           |
| Disc images   | Apple DMG (UDZO, UDBZ)            | .dmg                                                                                                                                                                                                    | libdeflate, zopfli, bzip2                      |
| Fonts         | WOFF                              | .woff                                                                                                                                                                                                   | zlib, zopfli                                   |
| Fonts         | WOFF2                             | .woff2                                                                                                                                                                                                  | woff2                                          |
| Scientific    | MSEED                             | .mseed, .mseed2, .mseed3                                                                                                                                                                                | libmseed, mseedout                             |
| Databases     | SQLite                            | .sqlite, .db, .sqlite3                                                                                                                                                                                  | sqlite3                                        |
| 3D Models     | STL                               | .stl                                                                                                                                                                                                    | Internal                                       |
| Scripting     | Lua Bytecode                      | .lua, .luac                                                                                                                                                                                             | Internal                                       |

## Third-party libraries

Chisel works because it makes use of so many libraries. Here is a list of the incredible open-source projects that power its processors:

- **[TagLib](https://github.com/taglib/taglib)**: Audio metadata and cover art extraction.
- **[libdeflate](https://github.com/ebiggers/libdeflate)** and **[zlib](https://github.com/madler/zlib)**: DEFLATE compression and decompression.
- **[libarchive](https://github.com/libarchive/libarchive)**: Multi-format archive reading and writing (ZIP, Tar, GZip, etc.).
- **[mozjpeg](https://github.com/mozilla/mozjpeg)**: High-performance JPEG recompression.
- **[libwebp](https://github.com/webmproject/libwebp)**: WebP image encoding and decoding.
- **[libpng](http://www.libpng.org/pub/png/libpng.html)**: PNG image handling.
- **[bmplib](https://github.com/Snesnopic/bmplib)**: BMP image handling, fork of [bmplib](https://github.com/rupertwh/bmplib).
- **[zopfli](https://github.com/google/zopfli)**: Deflate/PNG optimization.
- **[libflac](https://github.com/xiph/flac)**: Free Lossless Audio Codec handling.
- **[libogg](https://github.com/xiph/ogg)**: Ogg container support.
- **[libjxl](https://github.com/libjxl/libjxl)**: JPEG XL support.
- **[wavpack](https://github.com/dbry/WavPack)**: WavPack lossless audio compressor.
- **[qpdf](https://github.com/qpdf/qpdf)**: PDF transformation and optimization.
- **[zstd](https://github.com/facebook/zstd)**: ZSTD compression.
- **[xz](https://tukaani.org/xz/)**: LZMA compression.
- **[lz4](https://lz4.org/)**: LZ4 frame compression.
- **[bzip2](https://github.com/libarchive/bzip2)**: bzip2 compression.
- **[brotli](https://github.com/google/brotli)**: Generic-purpose lossless compression.
- **[woff2](https://github.com/google/woff2)**: WOFF 2.0 fonts.
- **[sqlite3](https://www.sqlite.org/)**: SQLite database engine.
- **[OptiVorbis](https://github.com/OptiVorbis/OptiVorbis)**: Ogg Vorbis recompression (Rust-based).
- **[lastpng](https://github.com/homm/lastpng)**: PNG recompression (Rust-based).
- **[libmseed](https://github.com/EarthScope/libmseed)**: miniSEED data format library.
- **[pugixml](https://github.com/zeux/pugixml)**: Light-weight, simple and fast XML parser.
- **[yyjson](https://github.com/ibireme/yyjson)**: High-performance JSON library.
- **[libtiff](http://www.simplesystems.org/libtiff/)**: TIFF image support.
- **[stb](https://github.com/nothings/stb)**: Single-file public domain libraries for images.
- **[OpenJPEG](https://github.com/uclouvain/openjpeg)**: Open-source JPEG 2000 codec.
- **[kanzi-cpp](https://github.com/flanglet/kanzi-cpp)**: Lossless data compressor port.
- **[MAME](https://github.com/mamedev/mame)**: CHD v5 format; the CHD processor follows its map, Huffman, CD ECC and codec code (BSD-3-Clause, Aaron Giles, R. Belmont).
- **[maxcso](https://github.com/unknownbrackets/maxcso)**: CSO v1/v2 and ZSO format documentation; the CSO processor reads blocks the way its reader does (ISC, Unknown W. Brackets).
- **[Dolphin](https://github.com/dolphin-emu/dolphin)** and NKit: GCZ, RVZ and WIA formats, and the way NKit sets its files' CRC-32; no code taken from either.
- **[ZArchive](https://github.com/Exzap/ZArchive)**: ZArchive format; the ZArchive processor follows its writer's layout and integrity hash (MIT-0, Exzap).
- **[corrosion](https://github.com/corrosion-rs/corrosion)**: CMake integration for Rust.
- **[flacoutcpp](https://github.com/Snesnopic/flacoutcpp)**, flac compression utility, originally a C++ port of [flacout](https://advsys.net/Ken/utils.htm).
- **[aacpacker](https://github.com/Snesnopic/aacpacker)**: Lossless AAC repacking utility.
- **[alacout](https://github.com/Snesnopic/alacout)**: Lossless ALAC recompression utility.
- **[vidclean](https://github.com/Snesnopic/vidclean)**: Lossless video framing and container cleaner.
- **[cavlc2cabac](https://github.com/Snesnopic/cavlc2cabac)**: Lossless H.264 CAVLC to CABAC transcoder.
- **[rehuff_theora](https://github.com/Snesnopic/rehuff_theora)**: OGG theora compression utility, originally a C++ port of [rehuff_theora](https://wiki.xiph.org/Rehuff).
- **[mp3packercpp](https://github.com/Snesnopic/mp3packercpp)**: mp3 compression utility, originally a C++ port of [mp3packer](https://github.com/Snesnopic/mp3packer/tree/main).
- **[jpegultrascancpp](https://github.com/Snesnopic/jpegultrascancpp)**: jpeg compression utility, originally a C++ port of [jpegultrascan](https://github.com/MegaByte/jpegultrascan).
- **[optigif](https://github.com/Snesnopic/optigif)**: Lossless GIF optimization.
- **[mseedout](https://github.com/Snesnopic/mseedout)**: mseed file compression utility, finds the optimal packing of samples.
- **[qadmimes](https://github.com/Snesnopic/qadmimes)**: File sniffing utility.
- **[MACLib](https://github.com/Snesnopic/MACLib)**: Library for handling Monkey's Audio files.
