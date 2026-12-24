//
// Created by Giuseppe Francione on 11/06/26.
//

#include "../../include/gz_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/zopfli_compressor.hpp"
#include <libdeflate.h>
#include <algorithm>
#include <fstream>
#include <memory>
#include <numeric>
#include <vector>
#include <stdexcept>
#include <cstring>
#include <cstdint>
#include <string>

/**
 * @file gz_processor.cpp
 * @brief DEFLATE recompressor and header stripper for gzip files.
 *
 * Gzip file format (RFC 1952):
 *
 *   Member header:
 *     uint8   ID1      = 0x1F
 *     uint8   ID2      = 0x8B
 *     uint8   CM       = 8 (DEFLATE)
 *     uint8   FLG      bits:
 *                        0x02 FHCRC   — 2-byte CRC16 of header
 *                        0x04 FEXTRA  — extra data block follows
 *                        0x08 FNAME   — NUL-terminated original filename
 *                        0x10 FCOMMENT — NUL-terminated comment
 *     uint32  MTIME    — modification time (Unix epoch), can be 0
 *     uint8   XFL      — extra flags (2 = max compression, 4 = fastest)
 *     uint8   OS       — 0xFF = unknown
 *
 *   If FEXTRA set:
 *     uint16  XLEN     — extra data length
 *     uint8[XLEN]      — extra data
 *
 *   If FNAME set:
 *     char[]  NUL-terminated original filename
 *
 *   If FCOMMENT set:
 *     char[]  NUL-terminated comment
 *
 *   If FHCRC set:
 *     uint16  CRC16 of header bytes
 *
 *   Raw DEFLATE stream (RFC 1951, no zlib wrapper)
 *
 *   Member trailer:
 *     uint32  CRC32   — CRC-32 of uncompressed data
 *     uint32  ISIZE   — uncompressed size mod 2^32
 *
 * A gzip file may contain multiple concatenated members.
 * We handle each member independently.
 *
 * Strategy:
 *   For each member:
 *     1. Parse the member header, recording all optional fields.
 *     2. Decompress with libdeflate_deflate_decompress_ex, which reports back
 *        how many compressed bytes it actually consumed for this member alone
 *        (needed since a multi-member file has further members following).
 *     3. Recompress the raw bytes with libdeflate at level 12 and, where that shrinks them by a tenth or
 *        more, with zopfli; the smaller stream wins.
 *     4. Emit a minimal header (10 bytes, FLG=0x00 if !preserve_metadata,
 *        else keep FNAME/FCOMMENT/MTIME), the new DEFLATE stream,
 *        then the original CRC32 and ISIZE trailer.
 */

namespace chisel {

namespace {

// ─── constants ────────────────────────────────────────────────────────────────
constexpr uint8_t kGzId1 = 0x1F;
constexpr uint8_t kGzId2 = 0x8B;
constexpr uint8_t kGzCm  = 8;    // DEFLATE

constexpr uint8_t kFlgFhcrc   = 0x02;
constexpr uint8_t kFlgFextra  = 0x04;
constexpr uint8_t kFlgFname   = 0x08;
constexpr uint8_t kFlgFcomment = 0x10;

constexpr int     kGzDeflateLevel = 12; // libdeflate max

// a stream that doesn't decode, a checksum that doesn't match: the input is left as it is
class DamagedGzip final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// ─── safe span reader ─────────────────────────────────────────────────────────

struct Reader {
    const uint8_t* data;
    std::size_t         size;
    std::size_t         pos = 0;

    uint8_t u8() {
        if (pos >= size) throw DamagedGzip("unexpected end of file");
        return data[pos++];
    }

    uint16_t u16_le() {
        return read_le16(take(2));
    }

    uint32_t u32_le() {
        return read_le32(take(4));
    }

    const uint8_t* take(const std::size_t n) {
        if (n > size - pos) throw DamagedGzip("unexpected end of file");
        pos += n;
        return data + pos - n;
    }

    void skip(const std::size_t n) {
        if (pos + n > size) throw DamagedGzip("unexpected end of file");
        pos += n;
    }

    // read NUL-terminated string, return without NUL
    std::string nul_string() {
        std::string s;
        while (true) {
            const uint8_t c = u8();
            if (c == 0) break;
            s += static_cast<char>(c);
        }
        return s;
    }

    [[nodiscard]] const uint8_t* cur() const { return data + pos; }
    [[nodiscard]] std::size_t remaining() const { return size - pos; }
};

struct Writer {
    std::vector<uint8_t> buf;

    void u8(const uint8_t v) { buf.push_back(v); }

    void u16_le(const uint16_t v) {
        buf.resize(buf.size() + 2);
        write_le16(buf.data() + buf.size() - 2, v);
    }

    void u32_le(const uint32_t v) {
        buf.resize(buf.size() + 4);
        write_le32(buf.data() + buf.size() - 4, v);
    }

    void bytes(const uint8_t* p, const std::size_t n) {
        buf.insert(buf.end(), p, p + n);
    }

    void nul_string(const std::string& s) {
        buf.insert(buf.end(), s.begin(), s.end());
        buf.push_back(0);
    }
};

// ─── CRC32 (needed to validate trailer) ──────────────────────────────────────

/**
 * @brief Compute CRC-32 using libdeflate.
 */
uint32_t crc32_of(const uint8_t* data, const std::size_t size) {
    return libdeflate_crc32(0, data, size);
}

// ─── decompress the DEFLATE stream in a gz member ────────────────────────────

/**
 * @brief Decompress a raw DEFLATE stream of unknown compressed length.
 *
 * Uses libdeflate_deflate_decompress_ex's actual_in_nbytes_ret to find exactly
 * where this member's stream ends, then validates the trailer right after it.
 *
 * @param r     Reader positioned at the start of the DEFLATE stream.
 * @param raw   Output: decompressed bytes.
 * @param crc32_out Output: CRC32 from trailer (to re-emit unchanged).
 * @param isize_out Output: ISIZE from trailer.
 * @returns Number of compressed bytes consumed from the reader.
 */
size_t decompress_member(const Reader& r, std::vector<uint8_t>& raw,
                          uint32_t& crc32_out, uint32_t& isize_out) {
    // "remaining" spans any further members too, so use actual_in_nbytes_ret to find just this one's end
    const std::size_t avail = r.remaining();
    if (avail < 8) throw DamagedGzip("too small for a DEFLATE stream and its trailer");

    const std::size_t upper_bound = avail - 8;

    libdeflate_decompressor* dec = libdeflate_alloc_decompressor();
    if (!dec) throw std::runtime_error("GzProcessor: libdeflate_alloc_decompressor failed");

    raw.resize(65536);
    std::size_t actual_in = 0, actual_out = 0;
    libdeflate_result res;
    do {
        res = libdeflate_deflate_decompress_ex(
            dec, r.cur(), upper_bound, raw.data(), raw.size(), &actual_in, &actual_out);
        if (res == LIBDEFLATE_INSUFFICIENT_SPACE) raw.resize(raw.size() * 2 + 65536);
    } while (res == LIBDEFLATE_INSUFFICIENT_SPACE);

    libdeflate_free_decompressor(dec);

    if (res != LIBDEFLATE_SUCCESS) {
        throw DamagedGzip("DEFLATE stream doesn't decode (libdeflate code " + std::to_string(res) + ")");
    }

    raw.resize(actual_out);

    // trailer immediately follows the bytes libdeflate actually consumed for this member
    const uint8_t* trailer = r.cur() + actual_in;
    uint32_t file_crc32, file_isize;
    std::memcpy(&file_crc32, trailer,     4);
    std::memcpy(&file_isize, trailer + 4, 4);

    // Validate CRC32 (optional but catches corrupted files early)
    const uint32_t computed = crc32_of(raw.data(), raw.size());
    if (computed != file_crc32) throw DamagedGzip("CRC32 mismatch");
    if (static_cast<uint32_t>(raw.size()) != file_isize) throw DamagedGzip("size in the trailer doesn't match");

    crc32_out = file_crc32;
    isize_out = file_isize;

    return actual_in + 8; // consumed: deflate stream + trailer
}

// what libdeflate's fastest level makes of raw: an upper bound for its best one
std::size_t fast_deflate_size(const std::vector<uint8_t>& raw) {
    libdeflate_compressor* fast = libdeflate_alloc_compressor(1);
    if (!fast) throw std::runtime_error("GzProcessor: libdeflate_alloc_compressor failed");
    std::vector<uint8_t> out(libdeflate_deflate_compress_bound(fast, raw.size()));
    const std::size_t size = libdeflate_deflate_compress(fast, raw.data(), raw.size(), out.data(), out.size());
    libdeflate_free_compressor(fast);
    return size;
}

// libdeflate keeps one core busy from start to end and can't be stopped: on big inputs, pieces run first
constexpr std::size_t kPieceSize = std::size_t{8} << 20;
// what a cut costs, with room to spare: about 1 KB on text and executables
constexpr std::size_t kCutCost = 4096;

// the least the best level makes of raw as a whole, judging by its pieces
std::size_t estimate_deflate_size(const std::vector<uint8_t>& raw) {
    const std::size_t pieces = (raw.size() + kPieceSize - 1) / kPieceSize;
    std::vector<std::size_t> sizes(pieces);
    run_parallel(pieces, [&](const std::size_t i) {
        const std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)> best(
            libdeflate_alloc_compressor(kGzDeflateLevel), libdeflate_free_compressor);
        if (!best) throw std::runtime_error("GzProcessor: libdeflate_alloc_compressor failed");
        const std::size_t begin = i * kPieceSize;
        const std::size_t size = std::min(kPieceSize, raw.size() - begin);
        std::vector<uint8_t> out(libdeflate_deflate_compress_bound(best.get(), size));
        sizes[i] = libdeflate_deflate_compress(best.get(), raw.data() + begin, size, out.data(), out.size());
    });
    const std::size_t total = std::accumulate(sizes.begin(), sizes.end(), std::size_t{0});
    return total - std::min(total, (pieces - 1) * kCutCost);
}

// ─── Process a single gz member ──────────────────────────────────────────────

/**
 * @brief Parse one gzip member, recompress its payload, emit optimised member.
 *
 * @param r              Reader positioned at start of a gzip member.
 * @param w              Writer to append the optimised member to.
 * @param options        preserve_metadata keeps FNAME, FCOMMENT and MTIME; iterations go to zopfli.
 * @param comp           libdeflate compressor (caller owns).
 * @returns true if the member was successfully processed.
 */
bool process_member(Reader& r, Writer& w, const ProcessingOptions& options,
                    libdeflate_compressor* comp) {
    const bool preserve_meta = options.preserve_metadata;
    // ── parse header ─────────────────────────────────────────────────────────
    if (r.remaining() < 10) return false;

    const uint8_t id1 = r.u8();
    const uint8_t id2 = r.u8();
    if (id1 != kGzId1 || id2 != kGzId2)
        throw std::runtime_error("GzProcessor: invalid gzip magic");

    const uint8_t cm  = r.u8();
    const uint8_t flg = r.u8();
    const uint32_t mtime = r.u32_le();
    r.skip(1); // xfl, written anew
    const uint8_t  os    = r.u8();

    if (cm != kGzCm) throw DamagedGzip("unsupported compression method " + std::to_string(cm));

    // optional: FEXTRA
    std::vector<uint8_t> extra_data;
    if (flg & kFlgFextra) {
        const uint16_t xlen = r.u16_le();
        extra_data.resize(xlen);
        for (uint16_t i = 0; i < xlen; ++i) extra_data[i] = r.u8();
    }

    // optional: FNAME
    std::string fname;
    if (flg & kFlgFname) {
        fname = r.nul_string();
    }

    // optional: FCOMMENT
    std::string fcomment;
    if (flg & kFlgFcomment) {
        fcomment = r.nul_string();
    }

    // optional: FHCRC (consume, we'll recalculate or drop it)
    if (flg & kFlgFhcrc) {
        r.skip(2);
    }

    // ── decompress DEFLATE payload ────────────────────────────────────────────
    std::vector<uint8_t> raw;
    uint32_t orig_crc32, orig_isize;
    const std::size_t consumed = decompress_member(r, raw, orig_crc32, orig_isize);
    r.skip(consumed);

    // ── recompress with libdeflate and zopfli ─────────────────────────────────
    std::vector<uint8_t> compressed;
    const auto run_libdeflate = [&] {
        compressed.resize(libdeflate_deflate_compress_bound(comp, raw.size()));
        compressed.resize(libdeflate_deflate_compress(comp, raw.data(), raw.size(), compressed.data(), compressed.size()));
        if (compressed.empty()) throw std::runtime_error("GzProcessor: libdeflate_deflate_compress failed");
    };
    std::vector<uint8_t> zopfli;
    const auto run_zopfli = [&] {
        zopfli = ZopfliCompressor::compress(raw, options.zopfli_iterations(raw.size()), ZopfliFormat::DEFLATE);
    };
    // data libdeflate barely shrinks gains little from zopfli at many times the cost, as in zip entries
    const auto worth_zopfli = [&](const std::size_t size) {
        return static_cast<uint64_t>(size) * 100 <= static_cast<uint64_t>(raw.size()) * 90;
    };
    const bool shrinks = worth_zopfli(fast_deflate_size(raw));
    if (shrinks && raw.size() > 2 * kPieceSize) {
        std::size_t estimate = 0;
        run_parallel(2, [&](const std::size_t i) { i == 0 ? void(estimate = estimate_deflate_size(raw)) : run_zopfli(); });
        if (zopfli.size() < estimate) {
            compressed.swap(zopfli);
        } else {
            run_libdeflate();
        }
    } else if (shrinks) {
        run_parallel(2, [&](const std::size_t i) { i == 0 ? run_libdeflate() : run_zopfli(); });
    } else {
        run_libdeflate();
        if (worth_zopfli(compressed.size())) run_zopfli();
    }
    if (worth_zopfli(compressed.size()) && !zopfli.empty() && zopfli.size() < compressed.size()) {
        compressed = std::move(zopfli);
    }

    // ── emit optimised member ─────────────────────────────────────────────────
    uint8_t new_flg = 0x00;
    if (preserve_meta) {
        if (!fname.empty())    new_flg |= kFlgFname;
        if (!fcomment.empty()) new_flg |= kFlgFcomment;
        // FEXTRA: preserve as-is
        if (!extra_data.empty()) new_flg |= kFlgFextra;
    }

    // Fixed 10-byte header
    w.u8(kGzId1);
    w.u8(kGzId2);
    w.u8(kGzCm);
    w.u8(new_flg);
    w.u32_le(preserve_meta ? mtime : 0);
    // XFL: mark as maximum compression (0x02) since we used libdeflate max
    w.u8(0x02);
    w.u8(os);  // preserve original OS byte

    // Optional fields (only when preserve_meta)
    if (preserve_meta) {
        if (new_flg & kFlgFextra) {
            w.u16_le(static_cast<uint16_t>(extra_data.size()));
            w.bytes(extra_data.data(), extra_data.size());
        }
        if (new_flg & kFlgFname)    w.nul_string(fname);
        if (new_flg & kFlgFcomment) w.nul_string(fcomment);
        // We deliberately omit FHCRC even in preserve_meta — it's almost
        // never used and just wastes 2 bytes.
    }

    // DEFLATE stream
    w.bytes(compressed.data(), compressed.size());

    // 8-byte trailer (CRC32 + ISIZE unchanged — the raw data is identical)
    w.u32_le(orig_crc32);
    w.u32_le(orig_isize);

    return true;
}

// ─── full-file decompression for raw_equal ────────────────────────────────────

/**
 * @brief Decompress all members of a gzip file and concatenate the raw data.
 */
std::vector<uint8_t> decompress_all(const std::vector<uint8_t>& gz_data) {
    Reader r{ .data=gz_data.data(), .size=gz_data.size() };
    std::vector<uint8_t> result;

    while (r.remaining() >= 10 && r.data[r.pos] == kGzId1 && r.data[r.pos+1] == kGzId2) {
        // parse header
        r.skip(2); // ID1 ID2
        const uint8_t cm  = r.u8();
        const uint8_t flg = r.u8();
        r.skip(6); // mtime(4) xfl os

        if (cm != kGzCm) break;

        if (flg & kFlgFextra) { const uint16_t xl = r.u16_le(); r.skip(xl); }
        if (flg & kFlgFname)    { while (r.u8() != 0) {} }
        if (flg & kFlgFcomment) { while (r.u8() != 0) {} }
        if (flg & kFlgFhcrc)    { r.skip(2); }

        std::vector<uint8_t> member_raw;
        uint32_t crc32_out, isize_out;
        const std::size_t consumed = decompress_member(r, member_raw, crc32_out, isize_out);
        r.skip(consumed);
        result.insert(result.end(), member_raw.begin(), member_raw.end());
    }

    return result;
}

} // namespace

// ─── IProcessor interface ─────────────────────────────────────────────────────

void GzProcessor::recompress(const std::filesystem::path& input_path,
                              const std::filesystem::path& output_path,
                              const ProcessingOptions& options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input_path.string(), get_name());

    const auto in_data = read_file(input_path);

    if (in_data.size() < 18 ||
        in_data[0] != kGzId1 || in_data[1] != kGzId2) {
        Logger::log(LogLevel::Warning, "Damaged gzip data (no gzip header), leaving " + input_path.filename().string() +
                    " unchanged", get_name());
        if (!write_file(output_path, in_data))
            throw std::runtime_error("GzProcessor: failed to write output to " + output_path.string());
        return;
    }

    libdeflate_compressor* comp = libdeflate_alloc_compressor(kGzDeflateLevel);
    if (!comp) throw std::runtime_error("GzProcessor: libdeflate_alloc_compressor failed");

    Reader r{ .data=in_data.data(), .size=in_data.size() };
    Writer w;
    w.buf.reserve(in_data.size());

    bool keep_as_is = false;
    std::string damaged;

    try {
        while (r.remaining() >= 10 &&
               r.data[r.pos]     == kGzId1 &&
               r.data[r.pos + 1] == kGzId2) {
            // BGZF (htslib), dictzip and the like keep block sizes in the extra field, and indexes point into the blocks
            if (r.data[r.pos + 3] & kFlgFextra) {
                keep_as_is = true;
                break;
            }
            process_member(r, w, options, comp);
        }
    } catch (const DamagedGzip& e) {
        damaged = e.what();
    } catch (...) {
        libdeflate_free_compressor(comp);
        throw;
    }

    libdeflate_free_compressor(comp);

    if (!damaged.empty()) {
        Logger::log(LogLevel::Warning, "Damaged gzip data (" + damaged + "), leaving " +
                    input_path.filename().string() + " unchanged", get_name());
        if (!write_file(output_path, in_data))
            throw std::runtime_error("GzProcessor: failed to write output to " + output_path.string());
        return;
    }

    if (keep_as_is) {
        Logger::log(LogLevel::Info, "Skipping " + input_path.filename().string() +
                    ": gzip with an extra field (BGZF, dictzip...), whose block sizes and indexes recompression would break",
                    get_name());
        if (!write_file(output_path, in_data))
            throw std::runtime_error("GzProcessor: failed to write output to " + output_path.string());
        return;
    }

    // whatever follows the last member (padding, appended data) stays as it is
    if (r.remaining() > 0) w.bytes(r.cur(), r.remaining());

    if (w.buf.empty()) {
        throw std::runtime_error("GzProcessor: produced empty output");
    }

    if (!write_file(output_path, w.buf))
        throw std::runtime_error("GzProcessor: failed to write output to " + output_path.string());

    Logger::log(LogLevel::Debug,
        "GZ recompressed: " + std::to_string(in_data.size()) +
        " → " + std::to_string(w.buf.size()) + " bytes",
        get_name());
}

bool GzProcessor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    try {
        const auto da = read_file(a);
        const auto db = read_file(b);
        return decompress_all(da) == decompress_all(db);
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Error, std::string("raw_equal failed: ") + e.what(), get_name());
        return false;
    }
}

} // namespace chisel
