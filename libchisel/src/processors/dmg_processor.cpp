//
// Created by Giuseppe Francione on 24/12/26.
//

#include "../../include/dmg_processor.hpp"
#include "../../include/base64_utils.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include "../utils/stream_search.hpp"
#include <libdeflate.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/**
 * @file dmg_processor.cpp
 * @brief Chunk-by-chunk recompression of Apple disk images (UDIF).
 *
 * The compressed chunks come first, then a property list, the code signature if there is one, and a big-endian
 * 512-byte trailer ("koly") with the position of each and the CRC-32 of the chunks as they are in the file. In the
 * property list every partition has a base64 table ("mish"): a 204-byte header with the CRC-32 of the partition's
 * content, then 40 bytes per chunk: type, comment, first sector, number of sectors, position and size in the file.
 * Only the position, size and type of the chunks change, so the property list keeps its length and its layout.
 */

namespace chisel {

namespace fs = std::filesystem;

namespace dmg_detail {

using bytes = std::vector<uint8_t>;

constexpr size_t kTrailer = 512;
constexpr size_t kTableHeader = 204;
constexpr size_t kChunkEntry = 40;
constexpr uint64_t kSector = 512;
constexpr uint64_t kMaxChunk = uint64_t{1} << 28;
constexpr uint64_t kBatch = uint64_t{128} << 20;

// places in the trailer
constexpr size_t kForkLength = 32, kForkSum = 88, kListOffset = 216, kListLength = 224, kSignOffset = 296, kSignLength = 304, kMasterSum = 360;
// and in a table, the checksum of what the partition holds
constexpr size_t kPartSum = 72;

enum Type : uint32_t {
    kZero = 0, kRaw = 1, kIgnore = 2, kAdc = 0x80000004, kZlib = 0x80000005, kBzip2 = 0x80000006,
    kLzfse = 0x80000007, kLzma = 0x80000008, kComment = 0x7ffffffe, kEnd = 0xffffffff
};

struct Damaged : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// a healthy file of a kind chisel doesn't rewrite
struct Unsupported : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Chunk {
    uint32_t type = 0;
    uint64_t count = 0;
    // from the start of the file
    uint64_t offset = 0;
    uint64_t length = 0;
    [[nodiscard]] bool stored() const { return type != kZero && type != kIgnore && type != kComment && type != kEnd; }
};

struct Table {
    // its base64 text in the property list
    size_t begin = 0, end = 0;
    bytes data;
    std::vector<Chunk> chunks;
};

// the bytes of a chunk, which other chunks may share
struct Blob {
    uint64_t offset = 0, length = 0, raw = 0;
    uint32_t type = 0;
    // where the next one starts
    uint64_t next = 0;
};

struct Image {
    std::ifstream in;
    uint64_t size = 0;
    std::array<uint8_t, kTrailer> trailer{};
    uint64_t fork = 0;
    std::string list;
    std::vector<Table> tables;
    std::vector<Blob> blobs;

    bytes take(const uint64_t off, const uint64_t n) {
        if (off > size || n > size - off) throw Damaged("file cut off");
        bytes b(static_cast<size_t>(n));
        in.clear();
        in.seekg(static_cast<std::streamoff>(off));
        in.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(n));
        if (static_cast<uint64_t>(in.gcount()) != n) throw Damaged("file cut off");
        return b;
    }

    [[nodiscard]] bool summed() const { return read_be32(trailer.data() + 80) == 2; }
    [[nodiscard]] bool uses(const uint32_t type) const {
        return std::ranges::any_of(blobs, [&](const Blob& b) { return b.type == type; });
    }
    [[nodiscard]] size_t find(const uint64_t offset) const {
        return static_cast<size_t>(std::ranges::lower_bound(blobs, offset, {}, &Blob::offset) - blobs.begin());
    }
};

bool is_blank(const char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

bool all_zeros(const bytes& b) {
    return std::ranges::all_of(b, [](const uint8_t v) { return v == 0; });
}

bool read_trailer(std::ifstream& in, const uint64_t size, std::array<uint8_t, kTrailer>& out) {
    if (size < kTrailer) return false;
    in.clear();
    in.seekg(static_cast<std::streamoff>(size - kTrailer));
    in.read(reinterpret_cast<char*>(out.data()), kTrailer);
    return in.gcount() == static_cast<std::streamsize>(kTrailer) && std::memcmp(out.data(), "koly", 4) == 0;
}

Table read_table(const std::string& list, const size_t begin, const size_t end, const uint64_t fork) {
    Table t{begin, end, {}, {}};
    std::string text(list, begin, end - begin);
    std::erase_if(text, is_blank);
    auto data = Base64Utils::decode_canonical(text);
    if (!data) throw Damaged("a block table isn't valid base64");
    t.data = std::move(*data);
    const uint8_t* p = t.data.data();
    if (t.data.size() < kTableHeader || std::memcmp(p, "mish", 4) != 0) throw Damaged("a block table without its header");
    if (read_be32(p + 4) != 1) throw Unsupported("a version chisel doesn't know");
    const uint64_t base = read_be64(p + 24);
    const uint64_t count = read_be32(p + 200);
    if (t.data.size() != kTableHeader + count * kChunkEntry) throw Damaged("a block table of the wrong size");
    for (p += kTableHeader; t.chunks.size() < count; p += kChunkEntry) {
        Chunk c{read_be32(p), read_be64(p + 16), read_be64(p + 24), read_be64(p + 32)};
        if (c.offset > fork || base > fork - c.offset) throw Damaged("a block past the end of the data");
        c.offset += base;
        switch (c.type) {
            case kZero: case kIgnore: case kComment: case kEnd: break;
            case kRaw: case kAdc: case kZlib: case kBzip2: case kLzfse: case kLzma:
                if (c.length == 0 || c.length > fork - c.offset) throw Damaged("a block past the end of the data");
                if (c.count == 0 || c.count > kMaxChunk / kSector) throw Unsupported("a block size chisel doesn't know");
                if (c.type == kRaw && c.length != c.count * kSector) throw Damaged("a stored block of the wrong size");
                break;
            default: throw Unsupported("a type of block chisel doesn't know");
        }
        t.chunks.push_back(c);
    }
    return t;
}

void open_image(const fs::path& path, Image& img) {
    img.in.open(path, std::ios::binary);
    if (!img.in) throw std::runtime_error("cannot open " + path.string());
    img.size = fs::file_size(path);
    if (!read_trailer(img.in, img.size, img.trailer)) throw Unsupported("it isn't a compressed image");
    const uint8_t* k = img.trailer.data();
    if (read_be32(k + 4) != 4 || read_be32(k + 8) != kTrailer) throw Unsupported("a version chisel doesn't know");
    // the start of the data and of its part in this file, the size of the resource fork, the number of files
    if (read_be64(k + 16) != 0 || read_be64(k + 24) != 0 || read_be64(k + 48) != 0 || read_be32(k + 60) > 1) throw Unsupported("an old or split image");
    if (const uint32_t kind = read_be32(k + 80); kind != 0 && (kind != 2 || read_be32(k + 84) != 32)) throw Unsupported("a checksum chisel doesn't know");
    img.fork = read_be64(k + kForkLength);
    const uint64_t list = read_be64(k + kListOffset), list_size = read_be64(k + kListLength);
    const uint64_t sign = read_be64(k + kSignOffset), sign_size = read_be64(k + kSignLength), last = img.size - kTrailer;
    if (list > last || list_size > last - list || img.fork > list) throw Damaged("file cut off");
    const uint64_t list_end = list + list_size;
    if (sign_size && (sign < list_end || sign > last || sign_size > last - sign)) throw Damaged("file cut off");
    // nothing else than zeros between the parts
    const std::array<std::pair<uint64_t, uint64_t>, 3> gaps = {{{img.fork, list}, {list_end, sign_size ? sign : last}, {sign_size ? sign + sign_size : last, last}}};
    for (const auto& [from, to] : gaps) {
        if (to - from > (1u << 20) || !all_zeros(img.take(from, to - from))) throw Unsupported("it holds data that no table describes");
    }
    const bytes text = img.take(list, list_size);
    img.list.assign(text.begin(), text.end());

    constexpr std::string_view kKey = "<key>Data</key>", kOpen = "<data>", kClose = "</data>";
    const size_t area = img.list.find("<key>blkx</key>");
    const size_t from = area == std::string::npos ? area : img.list.find("<array>", area);
    const size_t to = from == std::string::npos ? from : img.list.find("</array>", from);
    if (to == std::string::npos) throw Damaged("no block tables");
    for (size_t at = from; (at = img.list.find(kKey, at)) < to;) {
        const size_t begin = img.list.find(kOpen, at);
        const size_t end = begin == std::string::npos ? begin : img.list.find(kClose, begin);
        if (end >= to) throw Damaged("a block table without its end");
        img.tables.push_back(read_table(img.list, begin + kOpen.size(), end, img.fork));
        at = end;
    }

    std::map<uint64_t, Blob> found;
    for (const Table& t : img.tables) {
        for (const Chunk& c : t.chunks) {
            if (!c.stored()) continue;
            const auto [at, added] = found.emplace(c.offset, Blob{c.offset, c.length, c.count * kSector, c.type, 0});
            if (!added && (at->second.length != c.length || at->second.raw != c.count * kSector || at->second.type != c.type)) throw Damaged("blocks overlap");
        }
    }
    for (const auto& [off, b] : found) img.blobs.push_back(b);
    for (size_t i = 0; i < img.blobs.size(); ++i) {
        Blob& b = img.blobs[i];
        b.next = i + 1 < img.blobs.size() ? img.blobs[i + 1].offset : img.fork;
        if (b.offset + b.length > b.next) throw Damaged("blocks overlap");
    }
}

// what a chunk holds; false when it isn't exactly as long as its sectors, or of a type chisel only copies
bool decode(const Blob& b, const uint8_t* p, bytes& out) {
    const std::span<const uint8_t> packed(p, static_cast<size_t>(b.length));
    const auto raw = static_cast<size_t>(b.raw);
    switch (b.type) {
        case kRaw: out.assign(packed.begin(), packed.end()); break;
        case kZlib: if (!decode_zlib_stream(packed, raw, out)) return false; break;
        case kBzip2: if (!decode_bzip2_stream(packed, raw, out)) return false; break;
        default: return false;
    }
    return out.size() == raw;
}

// chunks from first that fit in one batch, so that a large image never sits in memory at once
size_t batch(const Image& img, const size_t first) {
    size_t n = 0;
    for (uint64_t held = 0; first + n < img.blobs.size() && (n == 0 || held + img.blobs[first + n].raw <= kBatch); ++n) held += img.blobs[first + n].raw;
    return n;
}

struct Counters {
    std::atomic<uint64_t> rewritten{0}, saved{0};
};

struct Result {
    bytes data;
    uint32_t type = 0;
    // of what the chunk holds, when chisel can read it
    std::optional<uint32_t> crc;
};

// a times b modulo the polynomial of CRC-32
uint32_t crc_product(const uint32_t a, uint32_t b) {
    uint32_t r = 0;
    for (uint32_t bit = 1u << 31; bit; bit >>= 1) {
        if (a & bit) r ^= b;
        b = b & 1 ? b >> 1 ^ 0xedb88320u : b >> 1;
    }
    return r;
}

// a checksum moved ahead by n bytes
uint32_t crc_shift(uint32_t crc, uint64_t n) {
    for (uint32_t step = 1u << 23; n; n >>= 1, step = crc_product(step, step)) {
        if (n & 1) crc = crc_product(step, crc);
    }
    return crc;
}

// true when every partition's checksum, and the one of them all, is right for what the tables describe
bool tables_complete(const Image& img, const std::vector<std::optional<uint32_t>>& crcs) {
    bytes sums;
    for (const Table& t : img.tables) {
        const uint8_t* p = t.data.data() + kPartSum;
        if (read_be32(p - 8) != 2 || read_be32(p - 4) != 32) return false;
        uint32_t crc = 0;
        for (const Chunk& c : t.chunks) {
            // the sectors to ignore don't count
            if (!c.stored() && c.type != kZero) continue;
            const uint64_t n = c.count * kSector;
            const auto sum = c.stored() ? crcs[img.find(c.offset)] : std::optional(~crc_shift(~0u, n));
            if (!sum) return false;
            crc = crc_shift(crc, n) ^ *sum;
        }
        if (crc != read_be32(p)) return false;
        sums.insert(sums.end(), p, p + 4);
    }
    const uint8_t* master = img.trailer.data() + kMasterSum;
    return read_be32(master - 8) == 2 && read_be32(master - 4) == 32 && libdeflate_crc32(0, sums.data(), sums.size()) == read_be32(master);
}

// a stored chunk takes the method of the image's other ones, when it has one
Result recompress_blob(const Blob& b, const uint8_t* p, const uint32_t for_raw, const unsigned iterations, Counters& count) {
    const uint32_t to = b.type == kRaw ? for_raw : b.type;
    Result r{{}, b.type, std::nullopt};
    if (to == kZlib || to == kBzip2) {
        bytes raw;
        if (!decode(b, p, raw)) throw Damaged("a block doesn't decode");
        r.crc = libdeflate_crc32(0, raw.data(), raw.size());
        bytes c = to == kZlib ? smallest_zlib(raw, iterations) : smallest_bzip2(raw);
        if (!c.empty() && c.size() < b.length) {
            ++count.rewritten;
            count.saved += b.length - c.size();
            r.data = std::move(c);
            r.type = to;
            return r;
        }
    }
    r.data.assign(p, p + b.length);
    return r;
}

// the property list with the chunks where they are now; a base64 text of the same length takes the place of the old one
std::string new_list(const Image& img, const std::vector<Blob>& moved, const uint64_t fork) {
    std::string list = img.list;
    // where something that takes no room is now: at the next chunk
    auto place = [&](const uint64_t offset) {
        const size_t i = img.find(offset);
        return i < moved.size() ? moved[i].offset : fork;
    };
    for (const Table& t : img.tables) {
        bytes data = t.data;
        const uint64_t base = place(read_be64(data.data() + 24));
        write_be64(data.data() + 24, base);
        for (size_t i = 0; i < t.chunks.size(); ++i) {
            const Chunk& c = t.chunks[i];
            uint8_t* p = data.data() + kTableHeader + i * kChunkEntry;
            write_be64(p + 24, place(c.offset) - base);
            if (!c.stored()) continue;
            const Blob& b = moved[img.find(c.offset)];
            write_be32(p, b.type);
            write_be64(p + 32, b.length);
        }
        const std::string text = Base64Utils::encode(data);
        size_t used = 0;
        for (size_t at = t.begin; at < t.end; ++at) {
            if (!is_blank(list[at])) list[at] = text.at(used++);
        }
        if (used != text.size()) throw std::runtime_error("a block table changed its length");
    }
    return list;
}

} // namespace dmg_detail

void DmgProcessor::recompress(const fs::path& input_path, const fs::path& output_path, const ProcessingOptions& options) {
    using namespace dmg_detail;
    Logger::log(LogLevel::Info, "Recompressing DMG blocks: " + input_path.string(), get_name());
    Image img;
    std::vector<Blob> moved;
    Counters count;
    uint64_t end = 0;
    uint32_t crc_out = 0;
    try {
        open_image(input_path, img);
        const uint32_t for_raw = img.uses(kZlib) ? kZlib : img.uses(kBzip2) ? kBzip2 : kRaw;
        if (for_raw == kRaw) throw Unsupported("it has no zlib or bzip2 blocks");
        moved = img.blobs;
        std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("cannot create " + output_path.string());
        uint32_t crc_in = 0;
        std::vector<std::optional<uint32_t>> crcs(img.blobs.size());
        bool leftovers = false;
        uint64_t pos = 0;
        for (size_t first = 0, n = 0; first < img.blobs.size(); first += n) {
            check_stop();
            n = batch(img, first);
            const uint64_t from = pos;
            pos = img.blobs[first + n - 1].next;
            const bytes chunk = img.take(from, pos - from);
            crc_in = libdeflate_crc32(crc_in, chunk.data(), chunk.size());
            std::vector<Result> results(n);
            run_parallel(n, [&](const size_t k) {
                const Blob& b = img.blobs[first + k];
                results[k] = recompress_blob(b, chunk.data() + (b.offset - from), for_raw, static_cast<unsigned>(options.iterations), count);
            });
            for (size_t k = 0; k < n; ++k) {
                Blob& b = moved[first + k];
                const Result& r = results[k];
                b.offset = end;
                b.length = r.data.size();
                b.type = r.type;
                crcs[first + k] = r.crc;
                end += r.data.size();
                crc_out = libdeflate_crc32(crc_out, r.data.data(), r.data.size());
                out.write(reinterpret_cast<const char*>(r.data.data()), static_cast<std::streamsize>(r.data.size()));
            }
            // what lies between the chunks isn't written: hdiutil create leaves pieces of its buffers there
            for (size_t k = 0, at = 0; k <= n && !leftovers; ++k) {
                const size_t to = k < n ? static_cast<size_t>(img.blobs[first + k].offset - from) : chunk.size();
                leftovers = std::any_of(chunk.data() + at, chunk.data() + to, [](const uint8_t v) { return v != 0; });
                if (k < n) at = to + static_cast<size_t>(img.blobs[first + k].length);
            }
            if (!out) throw std::runtime_error("cannot write " + output_path.string());
        }
        if (img.summed() && crc_in != read_be32(img.trailer.data() + kForkSum)) throw Damaged("the data's checksum doesn't match");
        // a block that a damaged table lost looks like a leftover
        if (leftovers && !tables_complete(img, crcs)) throw Unsupported("it holds data that no table describes");

        const std::string list = new_list(img, moved, end);
        std::array<uint8_t, kTrailer> trailer = img.trailer;
        write_be64(trailer.data() + kForkLength, end);
        if (img.summed()) write_be32(trailer.data() + kForkSum, crc_out);
        write_be64(trailer.data() + kListOffset, end);
        // a signature is only dropped when the user asked for it
        write_be64(trailer.data() + kSignOffset, 0);
        write_be64(trailer.data() + kSignLength, 0);
        out.write(list.data(), static_cast<std::streamsize>(list.size()));
        out.write(reinterpret_cast<const char*>(trailer.data()), static_cast<std::streamsize>(trailer.size()));
        out.close();
        if (!out) throw std::runtime_error("cannot write " + output_path.string());
    } catch (const Damaged& e) {
        Logger::log(LogLevel::Warning, "Damaged DMG (" + std::string(e.what()) + "), left as is: " + input_path.filename().string(), get_name());
        fs::copy_file(input_path, output_path, fs::copy_options::overwrite_existing);
        return;
    } catch (const Unsupported& e) {
        Logger::log(LogLevel::Info, "DMG not recompressed (" + std::string(e.what()) + "): " + input_path.filename().string(), get_name());
        fs::copy_file(input_path, output_path, fs::copy_options::overwrite_existing);
        return;
    }

    // read the written tables back: every chunk must be the one meant
    Image check;
    try {
        open_image(output_path, check);
    } catch (const std::runtime_error& e) {
        throw std::runtime_error("rewritten DMG doesn't read back (" + std::string(e.what()) + "): " + output_path.string());
    }
    if (!std::ranges::equal(check.blobs, moved, [](const Blob& a, const Blob& b) {
            return a.offset == b.offset && a.length == b.length && a.raw == b.raw && a.type == b.type;
        })) {
        throw std::runtime_error("rewritten DMG tables don't read back: " + output_path.string());
    }
    Logger::log(LogLevel::Info, std::to_string(count.rewritten.load()) + " of " + std::to_string(img.blobs.size()) + " blocks rewritten, " +
                std::to_string(count.saved.load()) + " bytes saved: " + input_path.filename().string(), get_name());
    uint64_t unused = img.fork;
    for (const Blob& b : img.blobs) unused -= b.length;
    if (unused) Logger::log(LogLevel::Info, std::to_string(unused) + " bytes between the blocks left out, no table describes them: " + input_path.filename().string(), get_name());
}

bool DmgProcessor::is_signed(const fs::path& file_path) const {
    using namespace dmg_detail;
    std::ifstream in(file_path, std::ios::binary);
    std::error_code ec;
    const uint64_t size = fs::file_size(file_path, ec);
    std::array<uint8_t, kTrailer> trailer{};
    return in && !ec && read_trailer(in, size, trailer) && read_be64(trailer.data() + kSignLength) != 0;
}

bool DmgProcessor::raw_equal(const fs::path& a, const fs::path& b) const {
    using namespace dmg_detail;
    try {
        Image x, y;
        // a file chisel doesn't rewrite equals only an identical copy
        try {
            open_image(a, x);
            open_image(b, y);
        } catch (const Damaged&) {
            return same_file_content(a, b);
        } catch (const Unsupported&) {
            return same_file_content(a, b);
        }
        // the trailer without the positions, the checksum of the data and the signature
        auto fixed = [](const Image& i) {
            std::array<uint8_t, kTrailer> t = i.trailer;
            for (const auto& [at, n] : {std::pair{kForkLength, 8}, {kForkSum, 4}, {kListOffset, 8}, {kSignOffset, 16}}) std::fill_n(t.begin() + at, n, uint8_t{0});
            return t;
        };
        if (fixed(x) != fixed(y) || x.list.size() != y.list.size() || x.tables.size() != y.tables.size()) return false;
        std::vector<std::pair<size_t, size_t>> pairs;
        size_t at = 0;
        for (size_t t = 0; t < x.tables.size(); ++t) {
            const Table& tx = x.tables[t];
            const Table& ty = y.tables[t];
            if (tx.begin != ty.begin || tx.end != ty.end || x.list.compare(at, tx.begin - at, y.list, at, tx.begin - at) != 0) return false;
            at = tx.end;
            if (tx.data.size() != ty.data.size()) return false;
            for (size_t i = 0; i < kTableHeader; ++i) {
                if ((i < 24 || i >= 32) && tx.data[i] != ty.data[i]) return false;
            }
            for (size_t i = 0; i < tx.chunks.size(); ++i) {
                const Chunk& cx = tx.chunks[i];
                const Chunk& cy = ty.chunks[i];
                const size_t e = kTableHeader + i * kChunkEntry;
                // comment, first sector and number of sectors
                if (std::memcmp(tx.data.data() + e + 4, ty.data.data() + e + 4, 20) != 0 || cx.stored() != cy.stored()) return false;
                if (cx.type != cy.type && (cx.type != kRaw || (cy.type != kZlib && cy.type != kBzip2))) return false;
                if (cx.stored()) pairs.emplace_back(x.find(cx.offset), y.find(cy.offset));
                else if (cx.length != cy.length) return false;
            }
        }
        if (x.list.compare(at, std::string::npos, y.list, at, std::string::npos) != 0) return false;

        std::ranges::sort(pairs);
        const auto repeated = std::ranges::unique(pairs);
        pairs.erase(repeated.begin(), repeated.end());
        std::atomic<bool> equal{true};
        constexpr size_t step = 128;
        for (size_t first = 0; first < pairs.size() && equal; first += step) {
            check_stop();
            const size_t n = std::min(step, pairs.size() - first);
            std::vector<bytes> px(n), py(n);
            for (size_t k = 0; k < n; ++k) {
                const Blob& bx = x.blobs[pairs[first + k].first];
                const Blob& by = y.blobs[pairs[first + k].second];
                px[k] = x.take(bx.offset, bx.length);
                py[k] = y.take(by.offset, by.length);
            }
            run_parallel(n, [&](const size_t k) {
                const Blob& bx = x.blobs[pairs[first + k].first];
                const Blob& by = y.blobs[pairs[first + k].second];
                if (!equal || (bx.type == by.type && px[k] == py[k])) return;
                bytes rx, ry;
                if (!decode(bx, px[k].data(), rx) || !decode(by, py[k].data(), ry) || rx != ry) equal = false;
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
