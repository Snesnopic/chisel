//
// Created by Giuseppe Francione on 29/11/26.
//

#include "../../include/cso_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/zopfli_compressor.hpp"
#include <libdeflate.h>
#include <lz4.h>
#include <lz4hc.h>
#include <algorithm>
#include <atomic>
#include <climits>
#include <cstring>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

/**
 * @file cso_processor.cpp
 * @brief Block-by-block recompression of CSO and ZSO images.
 *
 * A 24-byte header (magic, header size, uncompressed size, block size, version, index shift), then one 32-bit
 * index entry per block plus one, each a file offset shifted right by the index shift, its high bit a flag. CSO v1
 * blocks are raw deflate, or stored when the flag is set; ZSO blocks are LZ4, or stored when the flag is set; in
 * CSO v2 a block taking a whole block size or more is stored, a smaller one is LZ4 when the flag is set and deflate
 * otherwise. Reading follows maxcso's input.cpp and README_CSO.md (license: ISC, author: Unknown W. Brackets).
 */

namespace chisel {

namespace fs = std::filesystem;

namespace cso_detail {

using bytes = std::vector<uint8_t>;

constexpr uint32_t kHeaderSize = 24;
constexpr uint32_t kFlag = 0x80000000u;

enum class Format { kCso1, kCso2, kZso };
enum class Method { kStored, kDeflate, kLz4 };

struct Damaged : std::runtime_error {
    using std::runtime_error::runtime_error;
};

uint64_t get_le(const uint8_t* p, const int n) {
    uint64_t v = 0;
    for (int i = n - 1; i >= 0; --i) v = v << 8 | p[i];
    return v;
}

void put_le(uint8_t* p, uint64_t v, const int n) {
    for (int i = 0; i < n; ++i, v >>= 8) p[i] = static_cast<uint8_t>(v);
}

struct Image {
    std::ifstream in;
    uint64_t size = 0;
    uint8_t header[kHeaderSize] = {};
    Format format = Format::kCso1;
    uint64_t total = 0;
    uint32_t block = 0;
    int shift = 0;
    uint64_t blocks = 0;
    std::vector<uint32_t> index;

    [[nodiscard]] uint64_t pos(const uint64_t i) const { return static_cast<uint64_t>(index[i] & ~kFlag) << shift; }
    [[nodiscard]] uint64_t padded(const uint64_t n) const {
        const uint64_t a = uint64_t{1} << shift;
        return (n + a - 1) / a * a;
    }
    // bytes a reader needs from block i: a whole block, or what is left of the image
    [[nodiscard]] uint64_t needed(const uint64_t i) const { return std::min<uint64_t>(block, total - i * block); }

    [[nodiscard]] Method method(const uint64_t i, const uint64_t slot) const {
        const bool flag = (index[i] & kFlag) != 0;
        switch (format) {
            case Format::kCso1: return flag ? Method::kStored : Method::kDeflate;
            case Format::kZso: return flag ? Method::kStored : Method::kLz4;
            case Format::kCso2: break;
        }
        if (slot >= block) return Method::kStored;
        return flag ? Method::kLz4 : Method::kDeflate;
    }

    void read_at(const uint64_t off, uint8_t* dst, const size_t n) {
        in.clear();
        in.seekg(static_cast<std::streamoff>(off));
        in.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(n));
        if (static_cast<size_t>(in.gcount()) != n) throw Damaged("file cut off");
    }
};

// opens a cso or zso and reads its header and index; an empty string means it can be rewritten, otherwise why not
std::string open_image(const fs::path& path, Image& img) {
    img.in.open(path, std::ios::binary);
    if (!img.in) throw std::runtime_error("cannot open " + path.string());
    img.size = fs::file_size(path);
    if (img.size < kHeaderSize) throw Damaged("not a cso file");
    img.read_at(0, img.header, kHeaderSize);
    const uint8_t version = img.header[20];
    if (std::memcmp(img.header, "CISO", 4) == 0) {
        if (version > 2) return "unknown CSO version";
        img.format = version == 2 ? Format::kCso2 : Format::kCso1;
    } else if (std::memcmp(img.header, "ZISO", 4) == 0) {
        if (version > 1) return "unknown ZSO version";
        img.format = Format::kZso;
    } else {
        throw Damaged("not a cso file");
    }
    img.total = get_le(img.header + 8, 8);
    img.block = static_cast<uint32_t>(get_le(img.header + 16, 4));
    img.shift = img.header[21];
    if (img.block == 0 || img.block > (1u << 24)) throw Damaged("bad block size");
    if (img.shift > 31) throw Damaged("bad index shift");
    if (img.total == 0) return "empty image";
    img.blocks = (img.total - 1) / img.block + 1;
    if (img.blocks + 1 > (img.size - kHeaderSize) / 4) throw Damaged("index cut off");
    bytes raw(4 * (img.blocks + 1));
    img.read_at(kHeaderSize, raw.data(), raw.size());
    img.index.resize(img.blocks + 1);
    for (uint64_t i = 0; i <= img.blocks; ++i) img.index[i] = static_cast<uint32_t>(get_le(raw.data() + 4 * i, 4));
    if (img.pos(0) < kHeaderSize + raw.size() || img.pos(img.blocks) > img.size) throw Damaged("bad block index");
    for (uint64_t i = 0; i < img.blocks; ++i)
        if (img.pos(i + 1) < img.pos(i)) throw Damaged("bad block index");
    return {};
}

struct DeflateCoders {
    libdeflate_compressor* c = libdeflate_alloc_compressor(12);
    libdeflate_decompressor* d = libdeflate_alloc_decompressor();
    DeflateCoders() { if (!c || !d) throw std::bad_alloc(); }
    ~DeflateCoders() {
        libdeflate_free_compressor(c);
        libdeflate_free_decompressor(d);
    }
    DeflateCoders(const DeflateCoders&) = delete;
    DeflateCoders& operator=(const DeflateCoders&) = delete;
};

DeflateCoders& deflate_coders() {
    thread_local DeflateCoders coders;
    return coders;
}

// what a reader gets from block i: the stored bytes up to a block, or what the codec gives, at most a block
bool decode_block(const Image& img, const Method m, const uint8_t* src, const size_t slot, const uint64_t i, bytes& out) {
    if (m == Method::kStored) {
        const size_t n = std::min<size_t>(slot, img.block);
        out.assign(src, src + n);
        return n >= img.needed(i);
    }
    out.resize(img.block);
    size_t got = 0;
    if (m == Method::kDeflate) {
        if (libdeflate_deflate_decompress(deflate_coders().d, src, slot, out.data(), out.size(), &got) != LIBDEFLATE_SUCCESS) return false;
    } else {
        if (slot > INT_MAX) return false;
        // with an index shift the slot may end in padding, which maxcso's reader handles with a partial decode
        const auto* s = reinterpret_cast<const char*>(src);
        auto* d = reinterpret_cast<char*>(out.data());
        const int n = static_cast<int>(slot), cap = static_cast<int>(img.block);
        const int r = img.shift == 0 ? LZ4_decompress_safe(s, d, n, cap) : LZ4_decompress_safe_partial(s, d, n, cap, cap);
        if (r < 0) return false;
        got = static_cast<size_t>(r);
    }
    out.resize(got);
    return got >= img.needed(i);
}

bytes libdeflate12(const bytes& in) {
    bytes out(libdeflate_deflate_compress_bound(deflate_coders().c, in.size()));
    out.resize(libdeflate_deflate_compress(deflate_coders().c, in.data(), in.size(), out.data(), out.size()));
    return out;
}

bytes lz4hc(const bytes& in) {
    bytes out(static_cast<size_t>(LZ4_compressBound(static_cast<int>(in.size()))));
    const int n = LZ4_compress_HC(reinterpret_cast<const char*>(in.data()), reinterpret_cast<char*>(out.data()), static_cast<int>(in.size()),
                                  static_cast<int>(out.size()), LZ4HC_CLEVEL_MAX);
    if (n <= 0) return {};
    out.resize(static_cast<size_t>(n));
    return out;
}

// deflate's size for data kept in stored blocks
size_t stored_size(const size_t n) {
    return n + 5 * std::max<size_t>(1, (n + 65534) / 65535);
}

struct Counters {
    std::atomic<uint64_t> rewritten{0}, saved{0}, failures{0};
};

struct Result {
    bytes data;
    Method method = Method::kStored;
};

// the smallest candidate that takes less room than the block's slot and than a block (so cso v2 reads it as
// compressed), or nothing
Result recompress_block(const Image& img, const uint8_t* src, const size_t slot, const uint64_t i, const unsigned iterations, Counters& count) {
    const Method m = img.method(i, slot);
    // a padded lz4 block shorter than a block can't be told from its padding by a partial decode
    if (m == Method::kLz4 && img.shift > 0 && img.needed(i) < img.block) return {};
    bytes content;
    if (!decode_block(img, m, src, slot, i, content)) throw Damaged("a block doesn't decode");
    Result best;
    uint64_t bar = std::min<uint64_t>(slot, img.block);
    auto consider = [&](bytes&& c, const Method cm) {
        if (c.empty() || img.padded(c.size()) >= bar) return;
        bytes padded = c, chk;
        padded.resize(img.padded(c.size()), 0);
        if (!decode_block(img, cm, padded.data(), padded.size(), i, chk) || chk != content) {
            ++count.failures;
            return;
        }
        bar = img.padded(c.size());
        best.data = std::move(c);
        best.method = cm;
    };
    // a cso v2 block keeps its codec, since lz4 is chosen there for decoding speed; a stored block may take either
    const bool deflate = img.format == Format::kCso1 || (img.format == Format::kCso2 && m != Method::kLz4);
    const bool lz4 = img.format == Format::kZso || (img.format == Format::kCso2 && m != Method::kDeflate);
    if (deflate) {
        bytes d = libdeflate12(content);
        // zopfli where it can win: on every compressed block, on a stored one only where libdeflate didn't store it
        const bool try_zopfli = m != Method::kStored || (!d.empty() && d.size() < stored_size(content.size()));
        consider(std::move(d), Method::kDeflate);
        if (try_zopfli) consider(ZopfliCompressor::compress(content, iterations, ZopfliFormat::DEFLATE), Method::kDeflate);
    }
    if (lz4 && (img.shift == 0 || content.size() == img.block)) consider(lz4hc(content), Method::kLz4);
    if (!best.data.empty()) {
        ++count.rewritten;
        count.saved += slot - img.padded(best.data.size());
    }
    return best;
}

uint32_t flag_of(const Format format, const Method m) {
    return format == Format::kCso2 && m == Method::kLz4 ? kFlag : 0;
}

void run_parallel(const size_t n, const std::function<void(size_t)>& body) {
    if (ThreadPool* pool = ThreadPool::current()) {
        pool->parallel_for(n, body);
    } else {
        for (size_t i = 0; i < n; ++i) body(i);
    }
}

void check_stop() {
    if (const ThreadPool* pool = ThreadPool::current(); pool && pool->stop_requested()) throw Interrupted{};
}

// blocks per batch, so that a multi-gigabyte image never sits in memory at once
uint64_t batch_size(const uint32_t block) {
    return std::max<uint64_t>(1, (uint64_t{64} << 20) / block);
}

} // namespace cso_detail

void CsoProcessor::recompress(const fs::path& input_path, const fs::path& output_path, const ProcessingOptions& options) {
    using namespace cso_detail;
    Logger::log(LogLevel::Info, "Recompressing CSO blocks: " + input_path.string(), get_name());
    auto leave = [&](const LogLevel level, const std::string& why) {
        Logger::log(level, why + ", left as is: " + input_path.filename().string(), get_name());
        fs::copy_file(input_path, output_path, fs::copy_options::overwrite_existing);
    };
    Image img;
    try {
        if (const std::string why = open_image(input_path, img); !why.empty()) {
            leave(LogLevel::Info, why);
            return;
        }
    } catch (const Damaged& e) {
        leave(LogLevel::Warning, "Damaged CSO (" + std::string(e.what()) + ")");
        return;
    }
    const auto iterations = static_cast<unsigned>(options.iterations);
    std::vector<uint32_t> newindex(img.blocks + 1);
    Counters count;
    {
        std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("cannot create " + output_path.string());
        // header, index (written again at the end) and whatever lies before the first block
        bytes head(img.pos(0));
        img.read_at(0, head.data(), head.size());
        out.write(reinterpret_cast<const char*>(head.data()), static_cast<std::streamsize>(head.size()));
        uint64_t cur = head.size();
        const uint64_t step = batch_size(img.block);
        try {
            bytes chunk;
            for (uint64_t first = 0; first < img.blocks; first += step) {
                check_stop();
                const uint64_t n = std::min(step, img.blocks - first);
                const uint64_t from = img.pos(first);
                chunk.resize(img.pos(first + n) - from);
                img.read_at(from, chunk.data(), chunk.size());
                std::vector<Result> results(n);
                run_parallel(n, [&](const size_t k) {
                    const uint64_t i = first + k;
                    results[k] = recompress_block(img, chunk.data() + (img.pos(i) - from), img.pos(i + 1) - img.pos(i), i, iterations, count);
                });
                for (uint64_t k = 0; k < n; ++k) {
                    const uint64_t i = first + k;
                    if (results[k].data.empty()) {
                        // the slot as it is, padding and flag included, so every reader takes it the same way
                        const uint64_t slot = img.pos(i + 1) - img.pos(i);
                        newindex[i] = static_cast<uint32_t>(cur >> img.shift) | (img.index[i] & kFlag);
                        out.write(reinterpret_cast<const char*>(chunk.data() + (img.pos(i) - from)), static_cast<std::streamsize>(slot));
                        cur += slot;
                    } else {
                        bytes& data = results[k].data;
                        newindex[i] = static_cast<uint32_t>(cur >> img.shift) | flag_of(img.format, results[k].method);
                        const uint64_t room = img.padded(data.size());
                        data.resize(room, 0);
                        out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(room));
                        cur += room;
                    }
                }
                if (!out) throw std::runtime_error("cannot write " + output_path.string());
            }
        } catch (const Damaged& e) {
            out.close();
            leave(LogLevel::Warning, "Damaged CSO (" + std::string(e.what()) + ")");
            return;
        }
        newindex[img.blocks] = static_cast<uint32_t>(cur >> img.shift) | (img.index[img.blocks] & kFlag);
        // anything after the last block, as it is
        if (img.pos(img.blocks) < img.size) {
            bytes tail(img.size - img.pos(img.blocks));
            img.read_at(img.pos(img.blocks), tail.data(), tail.size());
            out.write(reinterpret_cast<const char*>(tail.data()), static_cast<std::streamsize>(tail.size()));
        }
        bytes raw(4 * newindex.size());
        for (size_t i = 0; i < newindex.size(); ++i) put_le(raw.data() + 4 * i, newindex[i], 4);
        out.seekp(kHeaderSize);
        out.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
        out.close();
        if (!out) throw std::runtime_error("cannot write " + output_path.string());
    }
    if (count.failures) {
        Logger::log(LogLevel::Error, std::to_string(count.failures.load()) + " recompressed blocks didn't decode back and were left out: " +
                    input_path.filename().string(), get_name());
    }

    // read the written index back: every entry must be the one meant
    Image check;
    if (const std::string why = open_image(output_path, check); !why.empty() || check.index != newindex ||
        std::memcmp(check.header, img.header, kHeaderSize) != 0) {
        throw std::runtime_error("rewritten CSO index doesn't read back: " + output_path.string());
    }
    Logger::log(LogLevel::Info, std::to_string(count.rewritten.load()) + " of " + std::to_string(img.blocks) + " blocks rewritten, " +
                std::to_string(count.saved.load()) + " bytes saved: " + input_path.filename().string(), get_name());
}

bool CsoProcessor::raw_equal(const fs::path& a, const fs::path& b) const {
    using namespace cso_detail;
    // a file chisel doesn't rewrite equals only an identical copy
    auto same_bytes = [&] {
        if (fs::file_size(a) != fs::file_size(b)) return false;
        std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
        std::vector<char> ba(1 << 20), bb(1 << 20);
        while (fa && fb) {
            fa.read(ba.data(), static_cast<std::streamsize>(ba.size()));
            fb.read(bb.data(), static_cast<std::streamsize>(bb.size()));
            if (fa.gcount() != fb.gcount() || std::memcmp(ba.data(), bb.data(), static_cast<size_t>(fa.gcount())) != 0) return false;
        }
        return true;
    };
    try {
        Image x, y;
        try {
            if (!open_image(a, x).empty() || !open_image(b, y).empty()) return same_bytes();
        } catch (const Damaged&) {
            return same_bytes();
        }
        if (std::memcmp(x.header, y.header, kHeaderSize) != 0) return false;
        // what lies between the index and the first block, and after the last one
        const uint64_t index_end = kHeaderSize + 4 * (x.blocks + 1);
        if (x.pos(0) != y.pos(0) || x.size - x.pos(x.blocks) != y.size - y.pos(y.blocks)) return false;
        bytes gx(x.pos(0) - index_end), gy(gx.size()), tx(x.size - x.pos(x.blocks)), ty(tx.size());
        x.read_at(index_end, gx.data(), gx.size());
        y.read_at(index_end, gy.data(), gy.size());
        x.read_at(x.pos(x.blocks), tx.data(), tx.size());
        y.read_at(y.pos(y.blocks), ty.data(), ty.size());
        if (gx != gy || tx != ty) return false;
        std::atomic<bool> equal{true};
        const uint64_t step = batch_size(x.block);
        bytes cx, cy;
        for (uint64_t first = 0; first < x.blocks && equal; first += step) {
            check_stop();
            const uint64_t n = std::min(step, x.blocks - first);
            const uint64_t from_x = x.pos(first), from_y = y.pos(first);
            cx.resize(x.pos(first + n) - from_x);
            cy.resize(y.pos(first + n) - from_y);
            x.read_at(from_x, cx.data(), cx.size());
            y.read_at(from_y, cy.data(), cy.size());
            run_parallel(n, [&](const size_t k) {
                const uint64_t i = first + k;
                if (!equal) return;
                const uint64_t sx = x.pos(i + 1) - x.pos(i), sy = y.pos(i + 1) - y.pos(i);
                const uint8_t* px = cx.data() + (x.pos(i) - from_x);
                const uint8_t* py = cy.data() + (y.pos(i) - from_y);
                // a slot kept as it is, flag included, reads the same
                if (sx == sy && (x.index[i] & kFlag) == (y.index[i] & kFlag) && std::memcmp(px, py, sx) == 0) return;
                bytes dx, dy;
                if (!decode_block(x, x.method(i, sx), px, sx, i, dx) || !decode_block(y, y.method(i, sy), py, sy, i, dy) || dx != dy) {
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
