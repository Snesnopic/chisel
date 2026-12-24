//
// Created by Giuseppe Francione on 24/12/26.
//

#include "../../include/gcz_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/zopfli_compressor.hpp"
#include <libdeflate.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

/**
 * @file gcz_processor.cpp
 * @brief Block-by-block recompression of GCZ images.
 *
 * A 32-byte header (magic, sub type, size of the block data, size of the image, block size, number of blocks), one
 * 64-bit offset per block from the end of the tables, its high bit set when the block is stored, then the Adler-32 of
 * each block as it is in the file. The others are zlib streams, and every block gives a whole block size.
 * NKit picks the sub type that gives the file the CRC-32 of the disc it was made from, which its header in the image
 * holds at 0x208, so that the file is found in the databases of known dumps: it's picked again for the new blocks.
 */

namespace chisel {

namespace fs = std::filesystem;

namespace gcz_detail {

using bytes = std::vector<uint8_t>;

constexpr uint32_t kMagic = 0xb10bc001u;
constexpr uint32_t kHeaderSize = 32;
constexpr uint32_t kEntrySize = 12;
constexpr uint32_t kSubType = 4;
constexpr uint64_t kStored = uint64_t{1} << 63;

struct Damaged : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Image {
    std::ifstream in;
    uint64_t size = 0;
    uint8_t header[kHeaderSize] = {};
    uint64_t packed = 0;
    uint32_t block = 0;
    uint32_t blocks = 0;
    uint64_t base = 0;
    std::vector<uint64_t> index;
    std::vector<uint32_t> sums;

    [[nodiscard]] bool stored(const uint64_t i) const { return (index[i] & kStored) != 0; }
    [[nodiscard]] uint64_t pos(const uint64_t i) const { return i < blocks ? index[i] & ~kStored : packed; }
    [[nodiscard]] size_t slot(const uint64_t i) const { return static_cast<size_t>(pos(i + 1) - pos(i)); }

    void read_at(const uint64_t off, uint8_t* dst, const size_t n) {
        in.clear();
        in.seekg(static_cast<std::streamoff>(off));
        in.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(n));
        if (static_cast<size_t>(in.gcount()) != n) throw Damaged("file cut off");
    }
};

void open_image(const fs::path& path, Image& img) {
    img.in.open(path, std::ios::binary);
    if (!img.in) throw std::runtime_error("cannot open " + path.string());
    img.size = fs::file_size(path);
    if (img.size < kHeaderSize) throw Damaged("not a gcz file");
    img.read_at(0, img.header, kHeaderSize);
    if (read_le32(img.header) != kMagic) throw Damaged("not a gcz file");
    img.packed = read_le64(img.header + 8);
    const uint64_t total = read_le64(img.header + 16);
    img.block = read_le32(img.header + 24);
    img.blocks = read_le32(img.header + 28);
    if (img.block == 0 || img.block > (1u << 24)) throw Damaged("bad block size");
    if (total == 0 || img.blocks != (total - 1) / img.block + 1) throw Damaged("bad number of blocks");
    if (img.blocks > (img.size - kHeaderSize) / kEntrySize) throw Damaged("block table cut off");
    img.base = kHeaderSize + uint64_t{kEntrySize} * img.blocks;
    if (img.packed > img.size - img.base) throw Damaged("file cut off");
    bytes raw(static_cast<size_t>(img.base - kHeaderSize));
    img.read_at(kHeaderSize, raw.data(), raw.size());
    img.index.resize(img.blocks);
    img.sums.resize(img.blocks);
    for (size_t i = 0; i < img.blocks; ++i) {
        img.index[i] = read_le64(raw.data() + 8 * i);
        img.sums[i] = read_le32(raw.data() + 8 * size_t{img.blocks} + 4 * i);
    }
    if (img.pos(0) != 0) throw Damaged("bad block table");
    for (uint64_t i = 0; i < img.blocks; ++i) {
        const uint64_t from = img.pos(i), to = img.pos(i + 1);
        if (to < from || to > img.packed || (img.stored(i) && to - from != img.block)) throw Damaged("bad block table");
    }
}

struct Coders {
    libdeflate_compressor* c = libdeflate_alloc_compressor(12);
    libdeflate_decompressor* d = libdeflate_alloc_decompressor();
    Coders() { if (!c || !d) throw std::bad_alloc(); }
    ~Coders() {
        libdeflate_free_compressor(c);
        libdeflate_free_decompressor(d);
    }
    Coders(const Coders&) = delete;
    Coders& operator=(const Coders&) = delete;
};

Coders& coders() {
    thread_local Coders c;
    return c;
}

uint32_t adler(const uint8_t* p, const size_t n) {
    return libdeflate_adler32(1, p, n);
}

// what a reader gets from a block, always a whole block size
bool decode(const Image& img, const bool stored, const uint8_t* src, const size_t n, bytes& out) {
    if (stored) {
        out.assign(src, src + n);
        return n == img.block;
    }
    out.resize(img.block);
    size_t used = 0, got = 0;
    return libdeflate_zlib_decompress_ex(coders().d, src, n, out.data(), out.size(), &used, &got) == LIBDEFLATE_SUCCESS && got == img.block;
}

bytes libdeflate12(const bytes& in) {
    bytes out(libdeflate_zlib_compress_bound(coders().c, in.size()));
    out.resize(libdeflate_zlib_compress(coders().c, in.data(), in.size(), out.data(), out.size()));
    return out;
}

struct Counters {
    std::atomic<uint64_t> rewritten{0}, saved{0}, failures{0};
};

// the smaller of libdeflate's and zopfli's streams when it takes less room than the slot, or nothing
bytes recompress_block(const Image& img, const uint8_t* src, const uint64_t i, const unsigned iterations, Counters& count) {
    const size_t slot = img.slot(i);
    if (adler(src, slot) != img.sums[i]) throw Damaged("a block's checksum doesn't match");
    bytes content, best;
    if (!decode(img, img.stored(i), src, slot, content)) throw Damaged("a block doesn't decode");
    auto consider = [&](bytes&& c) {
        if (c.empty() || c.size() >= std::min<size_t>(best.empty() ? slot : best.size(), img.block)) return;
        bytes chk;
        if (decode(img, false, c.data(), c.size(), chk) && chk == content) best = std::move(c);
        else ++count.failures;
    };
    bytes d = libdeflate12(content);
    // zopfli where it can win: on every compressed block, on a stored one only where libdeflate didn't store it
    const bool try_zopfli = !img.stored(i) || (!d.empty() && d.size() < content.size());
    consider(std::move(d));
    if (try_zopfli) consider(ZopfliCompressor::compress(content, iterations, ZopfliFormat::ZLIB));
    if (!best.empty()) {
        ++count.rewritten;
        count.saved += slot - best.size();
    }
    return best;
}

// blocks per batch, so that a multi-gigabyte image never sits in memory at once
uint64_t batch_size(const uint32_t block) {
    return std::max<uint64_t>(1, (uint64_t{64} << 20) / block);
}

// product of two polynomials modulo crc-32's, the high bit being x^0
uint32_t crc_mul(const uint32_t a, uint32_t b) {
    uint32_t p = 0;
    for (uint32_t m = 1u << 31; m != 0; m >>= 1) {
        if ((a & m) != 0) p ^= b;
        b = (b >> 1) ^ ((b & 1) != 0 ? 0xedb88320u : 0u);
    }
    return p;
}

// x to the given power, which only counts modulo 2^32 - 1
uint32_t crc_shift(uint64_t bits) {
    uint32_t r = 1u << 31, sq = 1u << 30;
    for (; bits != 0; bits >>= 1) {
        if ((bits & 1) != 0) r = crc_mul(r, sq);
        sq = crc_mul(sq, sq);
    }
    return r;
}

uint32_t crc_join(const uint32_t a, const uint32_t b, const uint64_t b_size) {
    return crc_mul(crc_shift(8 * b_size), a) ^ b;
}

// the sub type that takes a file of this size from the crc it has with a sub type of zero to another one
uint32_t sub_type_for(const uint32_t from, const uint32_t to, const uint64_t size) {
    constexpr uint64_t kOrder = 0xffffffffu;
    return crc_mul(from ^ to, crc_shift(kOrder - 8 * (size - kSubType) % kOrder));
}

// the crc of the source disc that nkit writes in the image
bool nkit_crc(const bytes& first, uint32_t& crc) {
    if (first.size() < 0x20c || std::memcmp(first.data() + 0x200, "NKIT", 4) != 0) return false;
    crc = read_be32(first.data() + 0x208);
    return true;
}

bytes head_of(const Image& img, const uint64_t packed, const std::vector<uint64_t>& index, const std::vector<uint32_t>& sums) {
    bytes head(static_cast<size_t>(img.base));
    std::memcpy(head.data(), img.header, kHeaderSize);
    write_le64(head.data() + 8, packed);
    for (size_t i = 0; i < index.size(); ++i) {
        write_le64(head.data() + kHeaderSize + 8 * i, index[i]);
        write_le32(head.data() + kHeaderSize + 8 * index.size() + 4 * i, sums[i]);
    }
    return head;
}

uint32_t file_crc(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + path.string());
    bytes buf(size_t{1} << 20);
    uint32_t crc = 0;
    while (in) {
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        crc = libdeflate_crc32(crc, buf.data(), static_cast<size_t>(in.gcount()));
    }
    if (in.bad()) throw std::runtime_error("cannot read " + path.string());
    return crc;
}

} // namespace gcz_detail

void GczProcessor::recompress(const fs::path& input_path, const fs::path& output_path, const ProcessingOptions& options) {
    using namespace gcz_detail;
    Logger::log(LogLevel::Info, "Recompressing GCZ blocks: " + input_path.string(), get_name());
    auto leave = [&](const std::string& why) {
        Logger::log(LogLevel::Warning, "Damaged GCZ (" + why + "), left as is: " + input_path.filename().string(), get_name());
        fs::copy_file(input_path, output_path, fs::copy_options::overwrite_existing);
    };
    Image img;
    try {
        open_image(input_path, img);
    } catch (const Damaged& e) {
        leave(e.what());
        return;
    }
    const auto iterations = static_cast<unsigned>(options.iterations);
    std::vector<uint64_t> index(img.blocks);
    std::vector<uint32_t> sums(img.blocks);
    Counters count;
    bytes head(static_cast<size_t>(img.base));
    {
        std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("cannot create " + output_path.string());
        // room for the header and the tables, written at the end
        out.write(reinterpret_cast<const char*>(head.data()), static_cast<std::streamsize>(head.size()));
        uint64_t cur = 0;
        uint32_t crc_in = 0, crc_out = 0, wanted = 0;
        bool nkit = false;
        auto put = [&](const uint8_t* p, const size_t n) {
            out.write(reinterpret_cast<const char*>(p), static_cast<std::streamsize>(n));
            crc_out = libdeflate_crc32(crc_out, p, n);
        };
        const uint64_t step = batch_size(img.block);
        try {
            bytes chunk;
            for (uint64_t first = 0; first < img.blocks; first += step) {
                check_stop();
                const uint64_t n = std::min<uint64_t>(step, img.blocks - first);
                const uint64_t from = img.pos(first);
                chunk.resize(static_cast<size_t>(img.pos(first + n) - from));
                img.read_at(img.base + from, chunk.data(), chunk.size());
                crc_in = libdeflate_crc32(crc_in, chunk.data(), chunk.size());
                std::vector<bytes> results(static_cast<size_t>(n));
                run_parallel(static_cast<size_t>(n), [&](const size_t k) {
                    const uint64_t i = first + k;
                    results[k] = recompress_block(img, chunk.data() + (img.pos(i) - from), i, iterations, count);
                });
                if (first == 0) {
                    bytes start;
                    nkit = decode(img, img.stored(0), chunk.data(), img.slot(0), start) && nkit_crc(start, wanted);
                }
                for (size_t k = 0; k < n; ++k) {
                    const uint64_t i = first + k;
                    const bool kept = results[k].empty();
                    const uint8_t* p = kept ? chunk.data() + (img.pos(i) - from) : results[k].data();
                    const size_t size = kept ? img.slot(i) : results[k].size();
                    index[i] = cur | (kept ? img.index[i] & kStored : 0);
                    sums[i] = kept ? img.sums[i] : adler(p, size);
                    put(p, size);
                    cur += size;
                }
                if (!out) throw std::runtime_error("cannot write " + output_path.string());
            }
        } catch (const Damaged& e) {
            out.close();
            leave(e.what());
            return;
        }
        // anything after the last block, as it is
        bytes tail(static_cast<size_t>(img.size - img.base - img.packed));
        if (!tail.empty()) {
            img.read_at(img.base + img.packed, tail.data(), tail.size());
            crc_in = libdeflate_crc32(crc_in, tail.data(), tail.size());
            put(tail.data(), tail.size());
        }
        const uint64_t rest = cur + tail.size();
        auto whole = [](const bytes& h, const uint32_t crc, const uint64_t size) {
            return crc_join(libdeflate_crc32(0, h.data(), h.size()), crc, size);
        };
        nkit = nkit && whole(head_of(img, img.packed, img.index, img.sums), crc_in, img.size - img.base) == wanted;
        head = head_of(img, cur, index, sums);
        if (nkit) {
            write_le32(head.data() + kSubType, 0);
            write_le32(head.data() + kSubType, sub_type_for(whole(head, crc_out, rest), wanted, img.base + rest));
            if (whole(head, crc_out, rest) != wanted) throw std::runtime_error("cannot keep the CRC-32 of " + input_path.string());
        }
        out.seekp(0);
        out.write(reinterpret_cast<const char*>(head.data()), static_cast<std::streamsize>(head.size()));
        out.close();
        if (!out) throw std::runtime_error("cannot write " + output_path.string());
    }
    if (count.failures) {
        Logger::log(LogLevel::Error, std::to_string(count.failures.load()) + " recompressed blocks didn't decode back and were left out: " +
                    input_path.filename().string(), get_name());
    }

    // read the written tables back: every entry must be the one meant
    Image check;
    try {
        open_image(output_path, check);
    } catch (const Damaged& e) {
        throw std::runtime_error("rewritten GCZ doesn't read back (" + std::string(e.what()) + "): " + output_path.string());
    }
    if (check.index != index || check.sums != sums || std::memcmp(check.header, head.data(), kHeaderSize) != 0) {
        throw std::runtime_error("rewritten GCZ tables don't read back: " + output_path.string());
    }
    Logger::log(LogLevel::Info, std::to_string(count.rewritten.load()) + " of " + std::to_string(img.blocks) + " blocks rewritten, " +
                std::to_string(count.saved.load()) + " bytes saved: " + input_path.filename().string(), get_name());
}

bool GczProcessor::raw_equal(const fs::path& a, const fs::path& b) const {
    using namespace gcz_detail;
    try {
        Image x, y;
        // a file chisel doesn't rewrite equals only an identical copy
        try {
            open_image(a, x);
            open_image(b, y);
        } catch (const Damaged&) {
            return same_file_content(a, b);
        }
        // image size, block size and number of blocks
        if (std::memcmp(x.header + 16, y.header + 16, kHeaderSize - 16) != 0) return false;
        // the sub type may differ only to give the file the same crc
        if (read_le32(x.header + kSubType) != read_le32(y.header + kSubType) && file_crc(a) != file_crc(b)) return false;
        const uint64_t end_x = x.base + x.packed, end_y = y.base + y.packed;
        if (x.size - end_x != y.size - end_y) return false;
        bytes tx(static_cast<size_t>(x.size - end_x)), ty(tx.size());
        x.read_at(end_x, tx.data(), tx.size());
        y.read_at(end_y, ty.data(), ty.size());
        if (tx != ty) return false;
        std::atomic<bool> equal{true};
        const uint64_t step = batch_size(x.block);
        bytes cx, cy;
        for (uint64_t first = 0; first < x.blocks && equal; first += step) {
            check_stop();
            const uint64_t n = std::min<uint64_t>(step, x.blocks - first);
            const uint64_t from_x = x.pos(first), from_y = y.pos(first);
            cx.resize(static_cast<size_t>(x.pos(first + n) - from_x));
            cy.resize(static_cast<size_t>(y.pos(first + n) - from_y));
            x.read_at(x.base + from_x, cx.data(), cx.size());
            y.read_at(y.base + from_y, cy.data(), cy.size());
            run_parallel(static_cast<size_t>(n), [&](const size_t k) {
                const uint64_t i = first + k;
                if (!equal) return;
                const uint8_t* px = cx.data() + (x.pos(i) - from_x);
                const uint8_t* py = cy.data() + (y.pos(i) - from_y);
                const size_t sx = x.slot(i), sy = y.slot(i);
                if (sx == sy && x.stored(i) == y.stored(i) && x.sums[i] == y.sums[i] && std::memcmp(px, py, sx) == 0) return;
                bytes dx, dy;
                if (adler(px, sx) != x.sums[i] || adler(py, sy) != y.sums[i] || !decode(x, x.stored(i), px, sx, dx) ||
                    !decode(y, y.stored(i), py, sy, dy) || dx != dy) {
                    equal = false;
                }
            });
        }
        return equal;
    } catch (const Interrupted&) {
        throw;
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Error, "raw_equal comparison failed: " + std::string(e.what()), get_name());
        return false;
    }
}

} // namespace chisel
