//
// Created by Giuseppe Francione on 11/06/26.
//

#include "../../include/cab_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/zopfli_compressor.hpp"
#include <zlib.h>
#include <algorithm>
#include <fstream>
#include <span>
#include <vector>
#include <stdexcept>
#include <cstring>
#include <cstdint>

/**
 * @file cab_processor.cpp
 * @brief MSZIP block recompressor for Microsoft Cabinet (.cab) files.
 *
 * CAB binary layout (all integers little-endian):
 *
 *   CFHEADER (36 bytes unless flags & 0x0004):
 *     uint8[4]  signature   "MSCF"
 *     uint8     reserved1   (0)
 *     uint32    cbCabinet   total file size
 *     uint32    reserved2   (0)
 *     uint32    coffFiles   offset to first CFFILE
 *     uint32    reserved3   (0)
 *     uint8     versionMinor
 *     uint8     versionMajor
 *     uint16    cFolders    number of CFFOLDER entries
 *     uint16    cFiles      number of CFFILE entries
 *     uint16    flags
 *     uint16    setID
 *     uint16    iCabinet    cabinet index in set
 *
 *   If flags & 0x0004 (RESERVE_PRESENT), CFHEADER_EXTENDED follows:
 *     uint16    cbCFHeader  extra bytes after CFHEADER
 *     uint8     cbCFFolder  extra bytes per CFFOLDER
 *     uint8     cbCFData    extra bytes per CFDATA
 *   Followed by cbCFHeader extra bytes.
 *
 *   CFFOLDER[cFolders] (8 + cbCFFolder bytes each):
 *     uint32    coffCabStart  offset of first CFDATA block
 *     uint16    cCFDATA       number of CFDATA blocks
 *     uint16    typeCompress  compression type (0=none, 1=MSZIP, 2=Quantum, 3=LZX)
 *
 *   CFFILE[cFiles] (variable, starts at coffFiles):
 *     uint32    cbFile        uncompressed size
 *     uint32    cbFolderStart offset within uncompressed folder data
 *     uint16    iFolder       folder index
 *     uint16    date, time, attribs
 *     char[]    szName        NUL-terminated filename
 *
 *   CFDATA blocks (referenced by each CFFOLDER):
 *     uint32    csum          XOR of the block's 32-bit words (or 0)
 *     uint16    cbData        compressed data size
 *     uint16    cbUncomp      uncompressed data size
 *     uint8[cbData] ab        compressed payload
 *
 *   For MSZIP (typeCompress == 0x0001), each CFDATA block's payload starts
 *   with the two-byte magic "CK" followed by a raw DEFLATE stream
 *   (i.e. zlib without the zlib wrapper, just raw deflate bytes).  Each
 *   stream is complete, but its matches reach back into the 32 KB of the
 *   folder's data before it: a block can't be read without the ones before.
 *
 * Strategy:
 *   1. Parse header, extended header (if any), folders, files.
 *   2. Decode each MSZIP folder in order, then compress its blocks again
 *      with zopfli, each with the data before it as history, and keep a
 *      block's old payload when the new one isn't smaller.
 *   3. Rebuild the CAB: recompute offsets, update cbCabinet, strip any
 *      reserved extension in the header (they indicated unsigned / empty
 *      signing space — we already skip signed files), clear flags & 0x0004.
 *   4. The CFFILE table is copied verbatim (file metadata is preserved).
 *   5. CFDATA checksums are checked first, then computed for the new
 *      payloads; a block that had none (0) stays without.
 */

namespace chisel {

namespace {

// ─── CAB constants ────────────────────────────────────────────────────────────
constexpr uint8_t  kMscfSig[4]    = { 'M', 'S', 'C', 'F' };
constexpr uint16_t kFlagReserve   = 0x0004; ///< RESERVE_PRESENT
constexpr uint16_t kFlagPrevCab   = 0x0001; ///< PREV_CABINET
constexpr uint16_t kFlagNextCab   = 0x0002; ///< NEXT_CABINET
constexpr uint16_t kCompNone      = 0x0000;
constexpr uint16_t kCompMszip     = 0x0001;
constexpr uint8_t  kMszipMagic[2] = { 'C', 'K' };
constexpr std::size_t kMszipWindow = 32768; ///< how far back a block may reach

// ─── layout structs ──────────────────────────────────────────────────────────

#pragma pack(push, 1)
struct CfHeader {
    uint8_t  signature[4];
    uint32_t reserved1;
    uint32_t cbCabinet;
    uint32_t reserved2;
    uint32_t coffFiles;
    uint32_t reserved3;
    uint8_t  versionMinor;
    uint8_t  versionMajor;
    uint16_t cFolders;
    uint16_t cFiles;
    uint16_t flags;
    uint16_t setID;
    uint16_t iCabinet;
};

struct CfHeaderExt {
    uint16_t cbCFHeader;
    uint8_t  cbCFFolder;
    uint8_t  cbCFData;
};

struct CfFolder {
    uint32_t coffCabStart;
    uint16_t cCFDATA;
    uint16_t typeCompress;
};

struct CfData {
    uint32_t csum;
    uint16_t cbData;
    uint16_t cbUncomp;
};
#pragma pack(pop)

// ─── safe reader ─────────────────────────────────────────────────────────────

// a cabinet whose structures don't fit inside it: left as it is with a warning
class DamagedCab final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// not a Microsoft cabinet: InstallShield and other formats share the extension
class NotMscf final : public std::exception {};

void recompress_cab(const std::vector<uint8_t>& in_data, const std::filesystem::path& input_path,
                    const std::filesystem::path& output_path, const ProcessingOptions& options);

struct Span {
    const uint8_t* data;
    std::size_t size;
    std::size_t pos = 0;

    void read(void* dst, const std::size_t n) {
        if (n > size - pos) throw DamagedCab("unexpected end of data");
        std::memcpy(dst, data + pos, n);
        pos += n;
    }

    void skip(const std::size_t n) {
        if (n > size - pos) throw DamagedCab("unexpected end of data");
        pos += n;
    }

    const uint8_t* cur() const { return data + pos; }
};

// ─── CFDATA blocks ────────────────────────────────────────────────────────────

struct Block {
    std::span<const uint8_t> payload;
    uint16_t uncompressed;
    bool checksummed;
};

uint32_t xor_words(const std::span<const uint8_t> data, uint32_t sum) {
    std::size_t i = 0;
    for (; i + 4 <= data.size(); i += 4)
        sum ^= uint32_t{data[i]} | uint32_t{data[i + 1]} << 8 | uint32_t{data[i + 2]} << 16 | uint32_t{data[i + 3]} << 24;
    // the last 1-3 bytes go in the other way around
    uint32_t rest = 0;
    for (; i < data.size(); ++i) rest = rest << 8 | data[i];
    return sum ^ rest;
}

// header is what follows csum in a CFDATA: the two sizes and any reserved bytes
uint32_t block_checksum(const std::span<const uint8_t> payload, const std::span<const uint8_t> header) {
    return xor_words(header, xor_words(payload, 0));
}

std::vector<Block> read_blocks(const std::vector<uint8_t>& cab, const CfFolder& folder, const CfHeaderExt& ext) {
    Span in{ cab.data(), cab.size() };
    in.skip(folder.coffCabStart);
    std::vector<Block> blocks;
    blocks.reserve(folder.cCFDATA);
    for (uint16_t i = 0; i < folder.cCFDATA; ++i) {
        const uint8_t* start = in.cur();
        CfData block{};
        in.read(&block, sizeof(block));
        in.skip(ext.cbCFData);
        const std::span header(start + sizeof(uint32_t), in.cur());
        const std::span payload(in.cur(), std::size_t{block.cbData});
        in.skip(block.cbData);
        if (block.csum != 0 && block.csum != block_checksum(payload, header))
            throw DamagedCab("data block with a wrong checksum");
        blocks.push_back({ payload, block.cbUncomp, block.csum != 0 });
    }
    return blocks;
}

// ─── MSZIP ────────────────────────────────────────────────────────────────────

/**
 * @brief Decodes an MSZIP folder: every payload is "CK" and a raw DEFLATE stream that may refer to the data before it.
 */
std::vector<uint8_t> mszip_decompress(const std::vector<Block>& blocks) {
    std::size_t total = 0;
    for (const auto& block : blocks) total += block.uncompressed;
    std::vector<uint8_t> out(total);

    z_stream z{};
    if (inflateInit2(&z, -MAX_WBITS) != Z_OK) throw std::runtime_error("CabProcessor: inflateInit2 failed");
    struct InflateEnd {
        z_stream* z;
        ~InflateEnd() { inflateEnd(z); }
    } const guard{&z};

    std::size_t done = 0;
    for (const auto& block : blocks) {
        check_stop();
        if (block.payload.size() < 2 || block.payload[0] != kMszipMagic[0] || block.payload[1] != kMszipMagic[1])
            throw DamagedCab("MSZIP block without its 'CK' signature");
        const std::size_t history = std::min(done, kMszipWindow);
        if (inflateReset(&z) != Z_OK ||
            (history > 0 && inflateSetDictionary(&z, out.data() + done - history, static_cast<uInt>(history)) != Z_OK))
            throw std::runtime_error("CabProcessor: inflateSetDictionary failed");
        z.next_in = const_cast<Bytef*>(block.payload.data() + 2);
        z.avail_in = static_cast<uInt>(block.payload.size() - 2);
        // zlib refuses a null output pointer, which an empty folder would give
        uint8_t none = 0;
        z.next_out = block.uncompressed > 0 ? out.data() + done : &none;
        z.avail_out = block.uncompressed;
        if (inflate(&z, Z_FINISH) != Z_STREAM_END || z.avail_out != 0)
            throw DamagedCab("MSZIP block that doesn't decode to its declared size");
        done += block.uncompressed;
    }
    return out;
}

/**
 * @brief Compresses size bytes of raw from start into an MSZIP payload, with the data before them as history.
 */
std::vector<uint8_t> mszip_compress(const std::vector<uint8_t>& raw, const std::size_t start, const std::size_t size,
                                    const unsigned iterations) {
    const std::size_t history = std::min(start, kMszipWindow);
    std::vector<uint8_t> out = ZopfliCompressor::compress(std::span(raw).subspan(start - history, history + size),
                                                          iterations, ZopfliFormat::DEFLATE, history);
    if (out.empty()) throw std::runtime_error("CabProcessor: zopfli gave no output");
    out.insert(out.begin(), std::begin(kMszipMagic), std::end(kMszipMagic));
    return out;
}

// ─── CAB safety checks ────────────────────────────────────────────────────────

/**
 * @brief Inspect the CAB header and return false if the file should be skipped.
 *
 * Skips: multi-volume CABs, signed CABs (non-null reserved data), files with
 * per-folder or per-data reserved extensions.
 */
bool is_safe_to_recompress(const CfHeader& hdr, const CfHeaderExt& ext,
                            const uint8_t* reserve_data) {
    // Multi-volume
    if (hdr.flags & (kFlagPrevCab | kFlagNextCab)) return false;

    if (hdr.flags & kFlagReserve) {
        // Per-folder or per-data extensions → leave alone
        if (ext.cbCFFolder != 0 || ext.cbCFData != 0) return false;
        // Non-null reserved header data → likely signed
        if (reserve_data && ext.cbCFHeader > 0) {
            for (uint16_t i = 0; i < ext.cbCFHeader; ++i) {
                if (reserve_data[i] != 0) return false;
            }
        }
    }
    return true;
}

/**
 * @brief Decode the logical (uncompressed) content of every folder in a CAB file.
 *
 * MSZIP blocks are decompressed, stored blocks and unsupported (Quantum/LZX)
 * blocks are taken verbatim, and everything is concatenated in folder/block
 * order. Used by raw_equal() to verify content wasn't altered by recompression.
 */
std::vector<uint8_t> decode_cab_payload(const std::filesystem::path& path) {
    const auto in_data = read_file(path);
    if (in_data.size() < sizeof(CfHeader))
        throw std::runtime_error("CabProcessor: file too small");

    Span r{ in_data.data(), in_data.size() };

    CfHeader hdr{};
    r.read(&hdr, sizeof(hdr));
    if (std::memcmp(hdr.signature, kMscfSig, 4) != 0)
        throw std::runtime_error("CabProcessor: not an MSCF cabinet");

    CfHeaderExt ext{};
    if (hdr.flags & kFlagReserve) {
        r.read(&ext, sizeof(ext));
        if (ext.cbCFHeader > 0) r.skip(ext.cbCFHeader);
    }

    std::vector<CfFolder> folders(hdr.cFolders);
    for (uint16_t i = 0; i < hdr.cFolders; ++i) {
        r.read(&folders[i], sizeof(CfFolder));
        if (ext.cbCFFolder > 0) r.skip(ext.cbCFFolder);
    }

    std::vector<uint8_t> payload;
    for (const auto& folder : folders) {
        const auto blocks = read_blocks(in_data, folder, ext);
        if (folder.typeCompress == kCompMszip) {
            const auto raw = mszip_decompress(blocks);
            payload.insert(payload.end(), raw.begin(), raw.end());
        } else {
            // stored or unsupported (Quantum/LZX) — verbatim payload
            for (const auto& block : blocks) payload.insert(payload.end(), block.payload.begin(), block.payload.end());
        }
    }

    return payload;
}

} // namespace

// ─── IProcessor interface ─────────────────────────────────────────────────────

void CabProcessor::recompress(const std::filesystem::path& input_path,
                               const std::filesystem::path& output_path,
                               const ProcessingOptions& options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input_path.string(), get_name());

    const auto in_data = read_file(input_path);
    const auto keep_original = [&] {
        if (!write_file(output_path, in_data))
            throw std::runtime_error("CabProcessor: failed to write output");
    };
    try {
        recompress_cab(in_data, input_path, output_path, options);
    } catch (const DamagedCab& e) {
        Logger::log(LogLevel::Warning, "Damaged CAB (" + std::string(e.what()) + "), left as is: " + input_path.string(), get_name());
        keep_original();
    } catch (const NotMscf&) {
        Logger::log(LogLevel::Info, "Not a Microsoft cabinet (MSCF), left as is: " + input_path.string(), get_name());
        keep_original();
    }
}

namespace {

void recompress_cab(const std::vector<uint8_t>& in_data, const std::filesystem::path& input_path,
                    const std::filesystem::path& output_path, const ProcessingOptions& options) {
    if (in_data.size() < sizeof(CfHeader)) {
        if (in_data.size() < 4 || std::memcmp(in_data.data(), kMscfSig, 4) != 0) throw NotMscf();
        throw DamagedCab("shorter than a cabinet header");
    }

    Span r{ in_data.data(), in_data.size() };

    // ── Parse CFHEADER ────────────────────────────────────────────────────────
    CfHeader hdr{};
    r.read(&hdr, sizeof(hdr));

    if (std::memcmp(hdr.signature, kMscfSig, 4) != 0) throw NotMscf();

    CfHeaderExt ext{};
    std::vector<uint8_t> reserve_hdr;
    if (hdr.flags & kFlagReserve) {
        r.read(&ext, sizeof(ext));
        if (ext.cbCFHeader > 0) {
            reserve_hdr.resize(ext.cbCFHeader);
            r.read(reserve_hdr.data(), ext.cbCFHeader);
        }
    }

    if (!is_safe_to_recompress(hdr, ext, reserve_hdr.empty() ? nullptr : reserve_hdr.data())) {
        Logger::log(LogLevel::Info,
            "Skipping " + input_path.filename().string() +
            ": multi-volume, signed, or extended CAB", "CabProcessor");
        // Copy input to output unchanged
        if (!write_file(output_path, in_data))
            throw std::runtime_error("CabProcessor: failed to copy input to output");
        return;
    }

    if (hdr.cbCabinet > in_data.size()) throw DamagedCab("shorter than its header says");
    if (hdr.cbCabinet < in_data.size()) {
        // whoever put data after the cabinet may look for it at a fixed place
        Logger::log(LogLevel::Info, "CAB with data after its end, left as is: " + input_path.string(), "CabProcessor");
        if (!write_file(output_path, in_data)) throw std::runtime_error("CabProcessor: failed to write output");
        return;
    }

    // ── Parse CFFFOLDERs ──────────────────────────────────────────────────────
    std::vector<CfFolder> folders(hdr.cFolders);
    for (uint16_t i = 0; i < hdr.cFolders; ++i) {
        r.read(&folders[i], sizeof(CfFolder));
        if (ext.cbCFFolder > 0) r.skip(ext.cbCFFolder);
    }

    // ── Read CFFILE table verbatim ────────────────────────────────────────────
    // The file table starts at coffFiles and extends to the first folder data.
    // We copy it exactly.
    std::size_t files_offset = hdr.coffFiles;
    std::size_t files_end = in_data.size(); // will be tightened below

    // Find the earliest folder data start to bound the file table
    for (const auto& f : folders) {
        if (f.coffCabStart > 0 && f.coffCabStart < files_end)
            files_end = f.coffCabStart;
    }
    if (files_offset >= in_data.size() || files_end < files_offset)
        throw DamagedCab("file table offset out of range");

    std::vector<uint8_t> file_table(
        in_data.begin() + static_cast<ptrdiff_t>(files_offset),
        in_data.begin() + static_cast<ptrdiff_t>(files_end));

    // ── Recompress MSZIP folders ──────────────────────────────────────────────
    struct NewBlock {
        std::vector<uint8_t> payload;
        uint16_t uncompressed;
        bool checksummed;
    };
    std::vector<std::vector<NewBlock>> result_folders(hdr.cFolders);
    bool any_improvement = false;

    for (uint16_t fi = 0; fi < hdr.cFolders; ++fi) {
        const auto blocks = read_blocks(in_data, folders[fi], ext);
        auto& result = result_folders[fi];
        result.reserve(blocks.size());
        for (const auto& block : blocks)
            result.push_back({ { block.payload.begin(), block.payload.end() }, block.uncompressed, block.checksummed });
        if (folders[fi].typeCompress != kCompMszip) continue; // stored, Quantum or LZX

        const auto raw = mszip_decompress(blocks);
        const auto iterations = options.zopfli_iterations(raw.size());
        std::vector<std::size_t> starts(blocks.size());
        for (std::size_t i = 1; i < blocks.size(); ++i) starts[i] = starts[i - 1] + blocks[i - 1].uncompressed;
        // a block's history is plain data, so each one is compressed on its own
        run_parallel(blocks.size(), [&](const std::size_t i) {
            const auto& old = blocks[i];
            // data that barely shrinks gains little from zopfli at many times the cost, as in zip entries
            if (old.payload.size() * 100 > std::size_t{old.uncompressed} * 90) return;
            auto payload = mszip_compress(raw, starts[i], old.uncompressed, iterations);
            if (payload.size() < old.payload.size()) result[i].payload = std::move(payload);
        });
        for (std::size_t i = 0; i < blocks.size(); ++i)
            any_improvement |= result[i].payload.size() < blocks[i].payload.size();
    }

    if (!any_improvement) {
        Logger::log(LogLevel::Debug, "No improvement from MSZIP recompression, keeping original", "CabProcessor");
        if (!write_file(output_path, in_data))
            throw std::runtime_error("CabProcessor: failed to write output");
        return;
    }

    // ── Rebuild CAB ───────────────────────────────────────────────────────────
    // Layout: CFHEADER + CFFOLDER[n] + CFFILE_table + CFDATA_blocks…
    // (We strip the RESERVE extension to remove any empty signing space.)

    // Step 1: calculate folder coffCabStart offsets
    std::size_t base_hdr_size = sizeof(CfHeader) + hdr.cFolders * sizeof(CfFolder);
    std::size_t files_size = file_table.size();
    std::size_t data_start = base_hdr_size + files_size;

    std::vector<uint32_t> new_folder_offsets(hdr.cFolders);
    std::size_t cur_offset = data_start;
    for (uint16_t fi = 0; fi < hdr.cFolders; ++fi) {
        new_folder_offsets[fi] = static_cast<uint32_t>(cur_offset);
        for (const auto& block : result_folders[fi]) cur_offset += sizeof(CfData) + block.payload.size();
    }
    std::size_t total_size = cur_offset;

    // Step 2: assemble output buffer
    std::vector<uint8_t> out;
    out.reserve(total_size);

    // CFHEADER (with updated fields, RESERVE stripped)
    CfHeader new_hdr = hdr;
    new_hdr.cbCabinet = static_cast<uint32_t>(total_size);
    new_hdr.coffFiles = static_cast<uint32_t>(base_hdr_size);
    new_hdr.flags    = static_cast<uint16_t>(hdr.flags & ~kFlagReserve); // strip RESERVE

    out.insert(out.end(),
        reinterpret_cast<const uint8_t*>(&new_hdr),
        reinterpret_cast<const uint8_t*>(&new_hdr) + sizeof(new_hdr));

    // CFFFOLDERs (updated coffCabStart)
    for (uint16_t fi = 0; fi < hdr.cFolders; ++fi) {
        CfFolder new_folder = folders[fi];
        new_folder.coffCabStart = new_folder_offsets[fi];
        out.insert(out.end(),
            reinterpret_cast<const uint8_t*>(&new_folder),
            reinterpret_cast<const uint8_t*>(&new_folder) + sizeof(new_folder));
    }

    // CFFILE table verbatim
    out.insert(out.end(), file_table.begin(), file_table.end());

    // CFDATA blocks
    for (uint16_t fi = 0; fi < hdr.cFolders; ++fi) {
        for (const auto& block : result_folders[fi]) {
            CfData new_block{};
            new_block.cbData   = static_cast<uint16_t>(block.payload.size());
            new_block.cbUncomp = block.uncompressed;
            const auto* bytes = reinterpret_cast<const uint8_t*>(&new_block);
            if (block.checksummed)
                new_block.csum = block_checksum(block.payload, { bytes + sizeof(uint32_t), bytes + sizeof(new_block) });

            out.insert(out.end(), bytes, bytes + sizeof(new_block));
            out.insert(out.end(), block.payload.begin(), block.payload.end());
        }
    }

    if (!write_file(output_path, out))
        throw std::runtime_error("CabProcessor: failed to write output");

    Logger::log(LogLevel::Debug,
        "CAB recompressed: " + std::to_string(in_data.size()) +
        " → " + std::to_string(out.size()) + " bytes",
        "CabProcessor");
}

} // namespace

bool CabProcessor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    try {
        return decode_cab_payload(a) == decode_cab_payload(b);
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace chisel
