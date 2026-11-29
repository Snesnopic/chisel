//
// Created by Giuseppe Francione on 29/11/26.
//

#include "../../include/zarchive_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include <qpdf/QPDFCryptoImpl.hh>
#include <qpdf/QPDFCryptoProvider.hh>
#include <zstd.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

/**
 * @file zarchive_processor.cpp
 * @brief Block-by-block recompression of ZArchive files.
 *
 * The layout follows ZArchive's zarchivewriter.cpp (license: MIT-0, author: Exzap): 64 KiB blocks, each a zstd
 * frame or raw when zstd doesn't shrink it, padded to 8 bytes; offset records (a big-endian 64-bit offset for
 * every 16 blocks, then their 16 sizes minus one); the name table; the file tree, whose offsets count
 * uncompressed bytes; the metadata sections; a 144-byte footer with the section offsets and sizes, a SHA-256 of
 * the whole file taken with the hash field zeroed, the total size, the version and the magic.
 */

namespace chisel {

namespace fs = std::filesystem;

namespace zarchive_detail {

using bytes = std::vector<uint8_t>;

constexpr size_t kBlock = 65536;
constexpr size_t kPerRecord = 16;
constexpr size_t kRecordSize = 8 + 2 * kPerRecord;
constexpr size_t kFooterSize = 144;
constexpr size_t kHashOffset = 96;
constexpr uint32_t kMagic = 0x169f52d6;
constexpr uint32_t kVersion1 = 0x61bf3a01;
// blocks per batch, 64 MiB of data at most
constexpr size_t kBatch = 1024;

enum Section : int { kData, kRecords, kNames, kTree, kMetaDirectory, kMetaData, kSections };

struct Damaged : std::runtime_error {
    using std::runtime_error::runtime_error;
};

uint64_t get_be(const uint8_t* p, const int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; ++i) v = v << 8 | p[i];
    return v;
}

void put_be(uint8_t* p, uint64_t v, const int n) {
    for (int i = n - 1; i >= 0; --i, v >>= 8) p[i] = static_cast<uint8_t>(v);
}

uint64_t align8(const uint64_t v) {
    return (v + 7) & ~uint64_t{7};
}

struct Footer {
    uint64_t offset[kSections] = {};
    uint64_t size[kSections] = {};
    uint8_t hash[32] = {};
    uint64_t total = 0;
    uint32_t version = 0;
    uint32_t magic = 0;

    void read(const uint8_t* p) {
        for (int s = 0; s < kSections; ++s) {
            offset[s] = get_be(p + 16 * s, 8);
            size[s] = get_be(p + 16 * s + 8, 8);
        }
        std::memcpy(hash, p + kHashOffset, 32);
        total = get_be(p + 128, 8);
        version = static_cast<uint32_t>(get_be(p + 136, 4));
        magic = static_cast<uint32_t>(get_be(p + 140, 4));
    }

    void write(uint8_t* p) const {
        for (int s = 0; s < kSections; ++s) {
            put_be(p + 16 * s, offset[s], 8);
            put_be(p + 16 * s + 8, size[s], 8);
        }
        std::memcpy(p + kHashOffset, hash, 32);
        put_be(p + 128, total, 8);
        put_be(p + 136, version, 4);
        put_be(p + 140, magic, 4);
    }
};

class Sha256 {
    std::shared_ptr<QPDFCryptoImpl> impl_ = QPDFCryptoProvider::getImpl();

public:
    Sha256() { impl_->SHA2_init(256); }
    void update(const uint8_t* p, const size_t n) { if (n) impl_->SHA2_update(p, n); }
    std::string digest() {
        impl_->SHA2_finalize();
        return impl_->SHA2_digest();
    }
};

struct Archive {
    std::ifstream in;
    uint64_t size = 0;
    Footer footer;
    std::vector<uint64_t> offset;
    std::vector<uint32_t> length;

    void read_at(const uint64_t off, uint8_t* dst, const size_t n) {
        in.clear();
        in.seekg(static_cast<std::streamoff>(off));
        in.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(n));
        if (static_cast<size_t>(in.gcount()) != n) throw Damaged("file cut off");
    }
};

// opens a zarchive and reads its footer and offset records; an empty string means it can be rewritten, otherwise why not
std::string open_archive(const fs::path& path, Archive& a) {
    a.in.open(path, std::ios::binary);
    if (!a.in) throw std::runtime_error("cannot open " + path.string());
    a.size = fs::file_size(path);
    if (a.size <= kFooterSize) throw Damaged("not a zarchive file");
    uint8_t raw[kFooterSize];
    a.read_at(a.size - kFooterSize, raw, kFooterSize);
    a.footer.read(raw);
    const Footer& f = a.footer;
    if (f.magic != kMagic) throw Damaged("not a zarchive file");
    if (f.version != kVersion1) return "unknown ZArchive version";
    if (f.total != a.size) throw Damaged("size doesn't match the footer");
    for (int s = 0; s < kSections; ++s)
        if (f.offset[s] > a.size || f.size[s] > a.size - f.offset[s]) throw Damaged("section out of range");
    if (f.size[kRecords] % kRecordSize != 0) throw Damaged("bad offset records");
    if (f.size[kRecords] == 0) return "no data blocks";
    if (f.offset[kData] != 0 || f.offset[kRecords] != align8(f.size[kData]) || f.offset[kNames] != f.offset[kRecords] + f.size[kRecords] ||
        f.offset[kTree] != f.offset[kNames] + f.size[kNames] || f.offset[kMetaDirectory] != f.offset[kTree] + f.size[kTree] ||
        f.offset[kMetaData] != f.offset[kMetaDirectory] + f.size[kMetaDirectory] || f.offset[kMetaData] + f.size[kMetaData] != a.size - kFooterSize) {
        return "sections not laid out as ZArchive writes them";
    }
    bytes rec(f.size[kRecords]);
    a.read_at(f.offset[kRecords], rec.data(), rec.size());
    const size_t records = rec.size() / kRecordSize;
    uint64_t cur = 0;
    for (size_t r = 0; r < records && cur < f.size[kData]; ++r) {
        const uint8_t* p = rec.data() + r * kRecordSize;
        if (get_be(p, 8) != cur) throw Damaged("offset records don't match the data");
        for (size_t j = 0; j < kPerRecord && cur < f.size[kData]; ++j) {
            const auto len = static_cast<uint32_t>(get_be(p + 8 + 2 * j, 2) + 1);
            a.offset.push_back(cur);
            a.length.push_back(len);
            cur += len;
        }
    }
    if (cur != f.size[kData]) throw Damaged("offset records don't match the data");
    if (records != (a.offset.size() + kPerRecord - 1) / kPerRecord) return "offset records not as ZArchive writes them";
    return {};
}

struct Coders {
    ZSTD_CCtx* c = ZSTD_createCCtx();
    ZSTD_DCtx* d = ZSTD_createDCtx();
    Coders() { if (!c || !d) throw std::bad_alloc(); }
    ~Coders() {
        ZSTD_freeCCtx(c);
        ZSTD_freeDCtx(d);
    }
    Coders(const Coders&) = delete;
    Coders& operator=(const Coders&) = delete;
};

Coders& coders() {
    thread_local Coders c;
    return c;
}

// as zarchive's reader does: a 64 KiB block is raw, a shorter one zstd giving exactly 64 KiB
bool decode_block(const uint8_t* src, const size_t len, bytes& out) {
    out.resize(kBlock);
    if (len == kBlock) {
        std::memcpy(out.data(), src, kBlock);
        return true;
    }
    const size_t n = ZSTD_decompressDCtx(coders().d, out.data(), kBlock, src, len);
    return !ZSTD_isError(n) && n == kBlock;
}

// without the content size the frame carries a one-byte window descriptor instead of two bytes of size
bytes encode_block(const bytes& raw, const int level) {
    ZSTD_CCtx* c = coders().c;
    ZSTD_CCtx_reset(c, ZSTD_reset_session_and_parameters);
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, level);
    ZSTD_CCtx_setParameter(c, ZSTD_c_contentSizeFlag, 0);
    bytes out(ZSTD_compressBound(raw.size()));
    const size_t n = ZSTD_compress2(c, out.data(), out.size(), raw.data(), raw.size());
    if (ZSTD_isError(n)) return {};
    out.resize(n);
    return out;
}

struct Counters {
    std::atomic<uint64_t> rewritten{0}, saved{0}, failures{0};
};

// the smaller of zstd 19 and 22, or nothing when neither beats the stored block
bytes recompress_block(const uint8_t* src, const size_t len, Counters& count) {
    bytes raw, best, chk;
    if (!decode_block(src, len, raw)) throw Damaged("a block doesn't decode");
    for (const int level : {19, 22}) {
        bytes e = encode_block(raw, level);
        if (e.empty() || e.size() >= (best.empty() ? len : best.size())) continue;
        if (!decode_block(e.data(), e.size(), chk) || chk != raw) {
            ++count.failures;
            continue;
        }
        best.swap(e);
    }
    if (!best.empty()) {
        ++count.rewritten;
        count.saved += len - best.size();
    }
    return best;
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

// hashes everything after the data section, the footer with its hash zeroed, and compares with the stored hash
bool hash_matches(Archive& a, Sha256& hash) {
    bytes tail(a.size - a.footer.size[kData]);
    a.read_at(a.footer.size[kData], tail.data(), tail.size());
    uint8_t* footer = tail.data() + tail.size() - kFooterSize;
    std::memset(footer + kHashOffset, 0, 32);
    hash.update(tail.data(), tail.size());
    return std::memcmp(hash.digest().data(), a.footer.hash, 32) == 0;
}

} // namespace zarchive_detail

void ZarchiveProcessor::recompress(const fs::path& input_path, const fs::path& output_path, const ProcessingOptions&) {
    using namespace zarchive_detail;
    Logger::log(LogLevel::Info, "Recompressing ZArchive blocks: " + input_path.string(), get_name());
    auto leave = [&](const LogLevel level, const std::string& why) {
        Logger::log(level, why + ", left as is: " + input_path.filename().string(), get_name());
        fs::copy_file(input_path, output_path, fs::copy_options::overwrite_existing);
    };
    Archive a;
    try {
        if (const std::string why = open_archive(input_path, a); !why.empty()) {
            leave(LogLevel::Info, why);
            return;
        }
    } catch (const Damaged& e) {
        leave(LogLevel::Warning, "Damaged ZArchive (" + std::string(e.what()) + ")");
        return;
    }
    const Footer& f = a.footer;
    const size_t n = a.offset.size();
    std::vector<uint32_t> newlen(n);
    Counters count;
    {
        std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("cannot create " + output_path.string());
        Sha256 in_hash, out_hash;
        uint64_t cur = 0;
        auto emit = [&](const uint8_t* p, const size_t len) {
            out.write(reinterpret_cast<const char*>(p), static_cast<std::streamsize>(len));
            out_hash.update(p, len);
            cur += len;
        };
        try {
            bytes chunk;
            for (size_t first = 0; first < n; first += kBatch) {
                check_stop();
                const size_t m = std::min(kBatch, n - first);
                const uint64_t from = a.offset[first];
                chunk.resize(a.offset[first + m - 1] + a.length[first + m - 1] - from);
                a.read_at(from, chunk.data(), chunk.size());
                in_hash.update(chunk.data(), chunk.size());
                std::vector<bytes> results(m);
                run_parallel(m, [&](const size_t k) {
                    const size_t i = first + k;
                    results[k] = recompress_block(chunk.data() + (a.offset[i] - from), a.length[i], count);
                });
                for (size_t k = 0; k < m; ++k) {
                    const size_t i = first + k;
                    if (results[k].empty()) {
                        emit(chunk.data() + (a.offset[i] - from), a.length[i]);
                        newlen[i] = a.length[i];
                    } else {
                        emit(results[k].data(), results[k].size());
                        newlen[i] = static_cast<uint32_t>(results[k].size());
                    }
                }
                if (!out) throw std::runtime_error("cannot write " + output_path.string());
            }
            if (!hash_matches(a, in_hash)) throw Damaged("integrity hash doesn't match");
        } catch (const Damaged& e) {
            out.close();
            leave(LogLevel::Warning, "Damaged ZArchive (" + std::string(e.what()) + ")");
            return;
        }

        Footer nf = f;
        nf.size[kData] = cur;
        static constexpr uint8_t kZeros[8] = {};
        emit(kZeros, align8(cur) - cur);
        nf.offset[kRecords] = cur;
        bytes rec(f.size[kRecords], 0);
        for (uint64_t i = 0, off = 0; i < n; off += newlen[i], ++i) {
            uint8_t* p = rec.data() + i / kPerRecord * kRecordSize;
            if (i % kPerRecord == 0) put_be(p, off, 8);
            put_be(p + 8 + 2 * (i % kPerRecord), newlen[i] - 1, 2);
        }
        emit(rec.data(), rec.size());
        // names, file tree and metadata as they are, moved back by what the blocks saved
        const uint64_t moved = f.offset[kNames] - cur;
        for (int s = kNames; s < kSections; ++s) nf.offset[s] = f.offset[s] - moved;
        bytes rest(a.size - kFooterSize - f.offset[kNames]);
        a.read_at(f.offset[kNames], rest.data(), rest.size());
        emit(rest.data(), rest.size());
        nf.total = cur + kFooterSize;
        std::memset(nf.hash, 0, 32);
        uint8_t footer[kFooterSize];
        nf.write(footer);
        out_hash.update(footer, kFooterSize);
        std::memcpy(nf.hash, out_hash.digest().data(), 32);
        nf.write(footer);
        out.write(reinterpret_cast<const char*>(footer), kFooterSize);
        out.close();
        if (!out) throw std::runtime_error("cannot write " + output_path.string());
    }
    if (count.failures) {
        Logger::log(LogLevel::Error, std::to_string(count.failures.load()) + " recompressed blocks didn't decode back and were left out: " +
                    input_path.filename().string(), get_name());
    }

    // read the written records back: every block must be the one meant
    Archive check;
    if (const std::string why = open_archive(output_path, check); !why.empty() || check.length != newlen) {
        throw std::runtime_error("rewritten ZArchive doesn't read back: " + output_path.string());
    }
    Logger::log(LogLevel::Info, std::to_string(count.rewritten.load()) + " of " + std::to_string(n) + " blocks rewritten, " +
                std::to_string(count.saved.load()) + " bytes saved in blocks: " + input_path.filename().string(), get_name());
}

bool ZarchiveProcessor::raw_equal(const fs::path& a, const fs::path& b) const {
    using namespace zarchive_detail;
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
        Archive x, y;
        try {
            if (!open_archive(a, x).empty() || !open_archive(b, y).empty()) return same_bytes();
        } catch (const Damaged&) {
            return same_bytes();
        }
        const Footer& fx = x.footer;
        const Footer& fy = y.footer;
        if (x.offset.size() != y.offset.size()) return false;
        for (int s = kNames; s < kSections; ++s)
            if (fx.size[s] != fy.size[s]) return false;
        bytes rx(x.size - kFooterSize - fx.offset[kNames]), ry(y.size - kFooterSize - fy.offset[kNames]);
        x.read_at(fx.offset[kNames], rx.data(), rx.size());
        y.read_at(fy.offset[kNames], ry.data(), ry.size());
        if (rx != ry) return false;
        // every block decodes to the same data, and b's footer hash holds
        Sha256 hash;
        std::atomic<bool> equal{true};
        bytes cx, cy;
        const size_t n = x.offset.size();
        for (size_t first = 0; first < n && equal; first += kBatch) {
            check_stop();
            const size_t m = std::min(kBatch, n - first);
            const uint64_t from_x = x.offset[first], from_y = y.offset[first];
            cx.resize(x.offset[first + m - 1] + x.length[first + m - 1] - from_x);
            cy.resize(y.offset[first + m - 1] + y.length[first + m - 1] - from_y);
            x.read_at(from_x, cx.data(), cx.size());
            y.read_at(from_y, cy.data(), cy.size());
            hash.update(cy.data(), cy.size());
            run_parallel(m, [&](const size_t k) {
                const size_t i = first + k;
                if (!equal) return;
                const uint8_t* px = cx.data() + (x.offset[i] - from_x);
                const uint8_t* py = cy.data() + (y.offset[i] - from_y);
                if (x.length[i] == y.length[i] && std::memcmp(px, py, x.length[i]) == 0) return;
                bytes dx, dy;
                if (!decode_block(px, x.length[i], dx) || !decode_block(py, y.length[i], dy) || dx != dy) {
                    equal = false;
                }
            });
        }
        return equal && hash_matches(y, hash);
    } catch (const Interrupted&) {
        throw;
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Error, "raw_equal comparison failed: " + std::string(e.what()), get_name());
        return false;
    }
}

} // namespace chisel
