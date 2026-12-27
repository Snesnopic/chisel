//
// Created by Giuseppe Francione on 24/12/26.
//

#include "../../include/rvz_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include "../utils/stream_search.hpp"
#include <qpdf/QPDFCryptoImpl.hh>
#include <qpdf/QPDFCryptoProvider.hh>
#include <lzma.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

/**
 * @file rvz_processor.cpp
 * @brief Group-by-group recompression of RVZ and WIA images.
 *
 * Written from the description of the formats in Dolphin's docs/WiaAndRvz.md. Everything is big-endian: a file head
 * (0x48 bytes, closed by its SHA-1, with the size of the file and the SHA-1 of what follows), the disc struct (0xdc
 * bytes: method, chunk size, position of the tables), the partitions, the table of the raw areas and the one of the
 * groups, both compressed like the data. A group holds one chunk: its offset divided by 4, its size and, in an RVZ, the
 * size it has with the junk data still packed; the highest bit of the size says there whether it's compressed.
 * What a group decompresses to is never looked into: the hash exceptions of Wii partitions and the packed junk data of
 * an RVZ stay as they are.
 */

namespace chisel {

namespace fs = std::filesystem;

namespace rvz_detail {

using bytes = std::vector<uint8_t>;
using Digest = std::array<uint8_t, 20>;

constexpr size_t kHeadSize = 0x48;
constexpr size_t kDiscSize = 0xdc;
constexpr size_t kRawEntry = 24;
constexpr uint32_t kVersion = 0x01000000;
constexpr uint32_t kPacked = 1u << 31;
constexpr uint32_t kMaxChunk = 1u << 28;
constexpr uint32_t kMaxGroups = 1u << 24;
constexpr size_t kNone = std::numeric_limits<size_t>::max();

enum Method : uint32_t { kStore = 0, kPurge = 1, kBzip2 = 2, kLzma = 3, kLzma2 = 4, kZstd = 5 };

struct Damaged : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// a healthy file of a kind chisel doesn't rewrite
struct Unsupported : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class Sha1 {
    std::array<uint32_t, 5> h_ = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};

    void block(const uint8_t* p) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) w[i] = read_be32(p + 4 * i);
        for (int i = 16; i < 80; ++i) w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        auto [a, b, c, d, e] = h_;
        for (int i = 0; i < 80; ++i) {
            const uint32_t f = i < 20 ? ((b & c) | (~b & d)) + 0x5a827999 : i < 40 ? (b ^ c ^ d) + 0x6ed9eba1
                             : i < 60 ? ((b & c) | (b & d) | (c & d)) + 0x8f1bbcdc : (b ^ c ^ d) + 0xca62c1d6;
            const uint32_t t = std::rotl(a, 5) + f + e + w[i];
            e = d;
            d = c;
            c = std::rotl(b, 30);
            b = a;
            a = t;
        }
        const std::array<uint32_t, 5> add = {a, b, c, d, e};
        for (size_t i = 0; i < h_.size(); ++i) h_[i] += add[i];
    }

public:
    static Digest of(const uint8_t* p, const size_t n) {
        Sha1 s;
        const size_t whole = n / 64 * 64;
        for (size_t i = 0; i < whole; i += 64) s.block(p + i);
        std::array<uint8_t, 128> end{};
        const size_t left = n - whole;
        if (left) std::memcpy(end.data(), p + whole, left);
        end[left] = 0x80;
        const size_t size = left < 56 ? 64 : 128;
        write_be64(end.data() + size - 8, uint64_t{n} * 8);
        for (size_t i = 0; i < size; i += 64) s.block(end.data() + i);
        Digest out;
        for (size_t i = 0; i < s.h_.size(); ++i) write_be32(out.data() + 4 * i, s.h_[i]);
        return out;
    }
};

bool has_digest(const uint8_t* stored, const uint8_t* p, const size_t n) {
    const Digest d = Sha1::of(p, n);
    return std::memcmp(stored, d.data(), d.size()) == 0;
}

struct Group {
    uint32_t offset = 0, size = 0, junk = 0;
    bool operator==(const Group&) const = default;
    [[nodiscard]] uint32_t length() const { return size & ~kPacked; }
};

// the literal and position settings of lzma, which lzma2 has in its stream and lzma in the disc struct
struct Props {
    uint32_t lc = 3, lp = 0, pb = 2;
    bool operator==(const Props&) const = default;
};

// a stretch of the file that one or more groups use
struct Blob {
    uint64_t offset = 0;
    uint32_t size = 0;
    bool packed = false;
    // none of its groups has junk data, which is made from the position on the disc
    bool plain = true;
    // where the next thing in the file starts
    uint64_t next = 0;
};

struct Image {
    std::ifstream in;
    uint64_t size = 0;
    std::array<uint8_t, kHeadSize> head{};
    std::array<uint8_t, kDiscSize> disc{};
    bool rvz = false;
    uint32_t method = 0, chunk = 0, parts = 0;
    uint32_t dict = 0;
    Props props;
    bytes part_table, raw_table;
    std::vector<Group> groups;
    std::vector<Blob> blobs;
    // the blob of each group, kNone for one that's all zeros
    std::vector<size_t> blob_of;

    void read_at(const uint64_t off, uint8_t* dst, const size_t n) {
        in.clear();
        in.seekg(static_cast<std::streamoff>(off));
        in.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(n));
        if (static_cast<size_t>(in.gcount()) != n) throw Damaged("file cut off");
    }

    bytes take(const uint64_t off, const uint64_t n) {
        if (off > size || n > size - off) throw Damaged("file cut off");
        bytes b(static_cast<size_t>(n));
        read_at(off, b.data(), b.size());
        return b;
    }

    // most bytes a group can hold: hash exceptions, 22 bytes each, come before the data in a wii partition
    [[nodiscard]] size_t limit() const {
        const size_t lists = parts ? std::max<size_t>(1, chunk >> 21) : 0;
        return size_t{chunk} * 2 + 65536 + lists * (2 + 22 * 65535);
    }
};

bool decode_lzma(const Image& img, const uint8_t* src, const size_t n, const size_t limit, bytes& out) {
    lzma_options_lzma o{};
    lzma_lzma_preset(&o, LZMA_PRESET_DEFAULT);
    // no match reaches further back than the start of the content
    o.dict_size = std::clamp<uint32_t>(img.dict, LZMA_DICT_SIZE_MIN, static_cast<uint32_t>(std::max<size_t>(limit, LZMA_DICT_SIZE_MIN)));
    o.lc = img.props.lc;
    o.lp = img.props.lp;
    o.pb = img.props.pb;
    const lzma_filter f[2] = {{img.method == kLzma ? LZMA_FILTER_LZMA1 : LZMA_FILTER_LZMA2, &o}, {LZMA_VLI_UNKNOWN, nullptr}};
    lzma_stream s = LZMA_STREAM_INIT;
    if (lzma_raw_decoder(&s, f) != LZMA_OK) throw std::runtime_error("lzma decoder init failed");
    out.resize(limit);
    s.next_in = src;
    s.avail_in = n;
    s.next_out = out.data();
    s.avail_out = out.size();
    const lzma_ret r = lzma_code(&s, LZMA_FINISH);
    const bool ok = r == LZMA_STREAM_END && s.avail_in == 0;
    out.resize(static_cast<size_t>(s.total_out));
    lzma_end(&s);
    return ok;
}

// what the compressed bytes at src hold, when they are one whole stream
bool decode(const Image& img, const uint8_t* src, const size_t n, const size_t limit, bytes& out) {
    switch (img.method) {
        case kBzip2: return decode_bzip2_stream({src, n}, limit, out);
        case kLzma:
        case kLzma2: return decode_lzma(img, src, n, limit, out);
        default: return decode_zstd_frame({src, n}, limit, out);
    }
}

bytes encode_lzma(const uint32_t method, const uint32_t dict, const bytes& raw, const Props& p) {
    lzma_options_lzma o{};
    lzma_lzma_preset(&o, 9 | LZMA_PRESET_EXTREME);
    // a window larger than the content only takes memory
    o.dict_size = std::max<uint32_t>(LZMA_DICT_SIZE_MIN, static_cast<uint32_t>(std::min<uint64_t>(dict, raw.size())));
    o.lc = p.lc;
    o.lp = p.lp;
    o.pb = p.pb;
    const lzma_filter f[2] = {{method == kLzma ? LZMA_FILTER_LZMA1 : LZMA_FILTER_LZMA2, &o}, {LZMA_VLI_UNKNOWN, nullptr}};
    bytes out(raw.size() + raw.size() / 4 + 1024);
    size_t n = 0;
    if (lzma_raw_buffer_encode(f, nullptr, raw.data(), raw.size(), out.data(), &n, out.size()) != LZMA_OK) return {};
    out.resize(n);
    return out;
}

// data in words of 4 or 8 bytes, text, code, the usual setting, and the ones that add most to them on a disc's groups:
// within 0.01% of the smallest of all 75
constexpr std::array<Props, 8> kProps = {{{0, 3, 3}, {4, 0, 0}, {1, 2, 2}, {3, 0, 2}, {1, 3, 0}, {0, 0, 0}, {4, 0, 3}, {1, 3, 3}}};

// the smallest stream of raw that decodes back to it; the lzma settings of img are the ones its streams must have
bytes encode(const Image& img, const bytes& raw, std::atomic<uint64_t>& failures) {
    bytes best, check;
    auto consider = [&](bytes&& c) {
        if (c.empty() || (!best.empty() && c.size() >= best.size())) return;
        if (decode(img, c.data(), c.size(), raw.size() + 1, check) && check == raw) best = std::move(c);
        else ++failures;
    };
    switch (img.method) {
        case kBzip2: consider(smallest_bzip2(raw)); break;
        case kLzma: consider(encode_lzma(kLzma, img.dict, raw, img.props)); break;
        case kLzma2:
            for (const Props& p : kProps) consider(encode_lzma(kLzma2, img.dict, raw, p));
            break;
        default: consider(smallest_zstd(raw)); break;
    }
    return best;
}

bool all_zeros(const uint8_t* p, const size_t n) {
    return std::all_of(p, p + n, [](const uint8_t v) { return v == 0; });
}

// lists each group's bytes once, in file order, and makes sure that only zeros lie between the parts of the header
void map_blobs(Image& img, const std::vector<std::pair<uint64_t, uint64_t>>& tables) {
    std::map<uint64_t, Blob> found;
    for (const Group& g : img.groups) {
        if (g.length() == 0) continue;
        const Blob b{uint64_t{g.offset} * 4, g.length(), !img.rvz || (g.size & kPacked) != 0, g.junk == 0, 0};
        if (b.offset > img.size || b.size > img.size - b.offset) throw Damaged("a group past the end of the file");
        const auto [at, added] = found.emplace(b.offset, b);
        if (!added && (at->second.size != b.size || at->second.packed != b.packed)) throw Damaged("groups overlap");
        at->second.plain = at->second.plain && b.plain;
    }
    std::vector<std::pair<uint64_t, uint64_t>> used = tables;
    for (const auto& [off, b] : found) used.emplace_back(off, b.size);
    std::erase_if(used, [](const auto& u) { return u.second == 0; });
    std::ranges::sort(used);
    for (size_t i = 0; i < used.size(); ++i) {
        const uint64_t end = used[i].first + used[i].second;
        const uint64_t next = i + 1 < used.size() ? used[i + 1].first : img.size;
        if (end > next) throw Damaged("groups overlap");
        if (const auto at = found.find(used[i].first); at != found.end()) {
            at->second.next = next;
            continue;
        }
        if (next - end > (1u << 20)) throw Unsupported("it holds data that no table describes");
        const bytes gap = img.take(end, next - end);
        if (!all_zeros(gap.data(), gap.size())) throw Unsupported("it holds data that no table describes");
    }
    std::map<uint64_t, size_t> place;
    for (const auto& [off, b] : found) {
        place.emplace(off, img.blobs.size());
        img.blobs.push_back(b);
    }
    for (const Group& g : img.groups) img.blob_of.push_back(g.length() ? place.at(uint64_t{g.offset} * 4) : kNone);
}

void open_image(const fs::path& path, Image& img) {
    img.in.open(path, std::ios::binary);
    if (!img.in) throw std::runtime_error("cannot open " + path.string());
    img.size = fs::file_size(path);
    if (img.size < kHeadSize + kDiscSize) throw Damaged("file cut off");
    img.read_at(0, img.head.data(), kHeadSize);
    const uint8_t* h = img.head.data();
    img.rvz = std::memcmp(h, "RVZ\1", 4) == 0;
    if (!img.rvz && std::memcmp(h, "WIA\1", 4) != 0) throw Damaged("not an rvz or wia file");
    if (!has_digest(h + 0x34, h, 0x34)) throw Damaged("the header's checksum doesn't match");
    if (read_be32(h + 8) > kVersion || read_be32(h + 12) != kDiscSize) throw Unsupported("a version chisel doesn't know");
    if (read_be64(h + 0x2c) != img.size) throw Damaged("the file isn't as long as its header says");
    img.read_at(kHeadSize, img.disc.data(), kDiscSize);
    const uint8_t* d = img.disc.data();
    if (!has_digest(h + 0x10, d, kDiscSize)) throw Damaged("the header's checksum doesn't match");
    img.method = read_be32(d + 4);
    img.chunk = read_be32(d + 12);
    img.parts = read_be32(d + 0x90);
    if (img.method == kStore || img.method == kPurge) throw Unsupported("it isn't compressed");
    if (img.method > (img.rvz ? kZstd : kLzma2)) throw Unsupported("a method chisel doesn't know");
    if (img.chunk == 0 || img.chunk > kMaxChunk) throw Unsupported("a chunk size chisel doesn't know");
    if (img.method == kLzma || img.method == kLzma2) {
        lzma_filter f{img.method == kLzma ? LZMA_FILTER_LZMA1 : LZMA_FILTER_LZMA2, nullptr};
        if (d[0xd4] > 7 || lzma_properties_decode(&f, nullptr, d + 0xd5, d[0xd4]) != LZMA_OK) throw Damaged("bad lzma settings");
        const auto* o = static_cast<const lzma_options_lzma*>(f.options);
        img.dict = o->dict_size;
        if (img.method == kLzma) img.props = {o->lc, o->lp, o->pb};
        std::free(f.options);
    }

    const uint64_t part_size = uint64_t{img.parts} * read_be32(d + 0x94);
    const uint32_t raws = read_be32(d + 0xb4), groups = read_be32(d + 0xc4);
    if (raws > kMaxGroups || groups > kMaxGroups) throw Unsupported("too many groups");
    img.part_table = img.take(read_be64(d + 0x98), part_size);
    if (!has_digest(d + 0xa0, img.part_table.data(), img.part_table.size())) throw Damaged("the partitions' checksum doesn't match");
    auto table = [&](const uint64_t off, const uint32_t size, const size_t wanted) {
        const bytes packed = img.take(off, size);
        bytes out;
        if (wanted && (!decode(img, packed.data(), packed.size(), wanted + 1, out) || out.size() != wanted)) throw Damaged("a table doesn't decode");
        return out;
    };
    img.raw_table = table(read_be64(d + 0xb8), read_be32(d + 0xc0), size_t{raws} * kRawEntry);
    const size_t entry = img.rvz ? 12 : 8;
    const bytes g = table(read_be64(d + 0xc8), read_be32(d + 0xd0), size_t{groups} * entry);
    img.groups.resize(groups);
    for (size_t i = 0; i < groups; ++i) {
        const uint8_t* p = g.data() + i * entry;
        img.groups[i] = {read_be32(p), read_be32(p + 4), img.rvz ? read_be32(p + 8) : 0};
        if (!img.rvz && (img.groups[i].size & kPacked) != 0) throw Damaged("a group past the end of the file");
    }
    map_blobs(img, {{0, kHeadSize + kDiscSize}, {read_be64(d + 0x98), part_size}, {read_be64(d + 0xb8), read_be32(d + 0xc0)},
                    {read_be64(d + 0xc8), read_be32(d + 0xd0)}});
}

// blobs per batch, so that a multi-gigabyte image never sits in memory at once
size_t batch_size(const uint32_t chunk) {
    return std::max<size_t>(1, (size_t{128} << 20) / chunk);
}

std::string content_key(const bytes& b) {
    const std::shared_ptr<QPDFCryptoImpl> impl = QPDFCryptoProvider::getImpl();
    impl->SHA2_init(256);
    impl->SHA2_update(b.data(), b.size());
    impl->SHA2_finalize();
    return impl->SHA2_digest();
}

// lzma's settings hold for the whole file: the best ones on a few groups spread over it
Props choose_props(Image& img) {
    std::vector<bytes> raw;
    const size_t step = std::max<size_t>(1, img.blobs.size() / 48);
    for (size_t i = 0; i < img.blobs.size(); i += step) {
        const Blob& b = img.blobs[i];
        if (!b.packed) continue;
        const bytes src = img.take(b.offset, b.size);
        if (!decode(img, src.data(), src.size(), img.limit(), raw.emplace_back())) throw Damaged("a group doesn't decode");
    }
    std::vector<Props> all(kProps.begin(), kProps.end());
    if (std::ranges::find(all, img.props) == all.end()) all.push_back(img.props);
    std::vector<std::atomic<uint64_t>> total(all.size());
    run_parallel(all.size() * raw.size(), [&](const size_t i) {
        const bytes c = encode_lzma(kLzma, img.dict, raw[i / all.size()], all[i % all.size()]);
        total[i % all.size()] += c.empty() ? uint64_t{1} << 40 : c.size();
    });
    size_t best = 0;
    for (size_t i = 1; i < all.size(); ++i) {
        if (total[i] < total[best]) best = i;
    }
    return all[best];
}

struct Counters {
    std::atomic<uint64_t> rewritten{0}, saved{0}, failures{0};
};

struct Result {
    bytes data;
    bool packed = false;
    std::string key;
};

// a blob as it goes into the new file; made has the settings of the new streams
Result recompress_blob(const Image& img, const Image& made, const Blob& b, const uint8_t* src, Counters& count) {
    Result r{{src, src + b.size}, b.packed, {}};
    bytes raw;
    if (b.packed && !decode(img, src, b.size, img.limit(), raw)) throw Damaged("a group doesn't decode");
    const bool must = b.packed && img.props != made.props;
    // hash exceptions are laid out differently in a group that isn't compressed
    if (b.packed || img.parts == 0) {
        bytes c = encode(made, b.packed ? raw : r.data, count.failures);
        if (must && c.empty()) throw std::runtime_error("a recompressed group doesn't decode back");
        if (!c.empty() && (must || c.size() < b.size)) {
            ++count.rewritten;
            if (c.size() < b.size) count.saved += b.size - c.size();
            r.data = std::move(c);
            r.packed = true;
        }
    }
    if (b.plain && img.parts == 0) r.key = content_key(r.data) + (r.packed ? '1' : '0');
    return r;
}

bytes group_table(const std::vector<Group>& groups, const bool rvz, const uint64_t shift) {
    const size_t entry = rvz ? 12 : 8;
    bytes t(groups.size() * entry);
    for (size_t i = 0; i < groups.size(); ++i) {
        uint8_t* p = t.data() + i * entry;
        write_be32(p, groups[i].length() ? groups[i].offset - static_cast<uint32_t>(shift / 4) : groups[i].offset);
        write_be32(p + 4, groups[i].size);
        if (rvz) write_be32(p + 8, groups[i].junk);
    }
    return t;
}

uint64_t round_up4(const uint64_t v) {
    return (v + 3) & ~uint64_t{3};
}

// moves the last n bytes of the file back
void move_down(std::fstream& f, uint64_t from, uint64_t to, uint64_t n) {
    bytes buf(static_cast<size_t>(std::min<uint64_t>(n, uint64_t{8} << 20)));
    while (n) {
        check_stop();
        const uint64_t len = std::min<uint64_t>(n, buf.size());
        f.seekg(static_cast<std::streamoff>(from));
        f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(len));
        f.seekp(static_cast<std::streamoff>(to));
        f.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(len));
        if (!f) throw std::runtime_error("cannot move the groups of the written image");
        from += len;
        to += len;
        n -= len;
    }
}

} // namespace rvz_detail

void RvzProcessor::recompress(const fs::path& input_path, const fs::path& output_path, const ProcessingOptions&) {
    using namespace rvz_detail;
    Logger::log(LogLevel::Info, "Recompressing RVZ groups: " + input_path.string(), get_name());
    auto leave = [&](const LogLevel level, const std::string& why) {
        Logger::log(level, why + ", left as is: " + input_path.filename().string(), get_name());
        fs::copy_file(input_path, output_path, fs::copy_options::overwrite_existing);
    };
    Image img;
    // only its method, dictionary and settings count
    Image made;
    Counters count;
    uint64_t room = 0, end = 0;
    std::vector<uint32_t> place, length;
    try {
        open_image(input_path, img);
        made.method = img.method;
        made.dict = img.dict;
        made.props = img.method == kLzma ? choose_props(img) : img.props;

        place.resize(img.blobs.size());
        length.resize(img.blobs.size());
        // the groups go after the most room the tables can take, and move back once the tables are known
        const size_t tables = img.part_table.size() + img.raw_table.size() + group_table(img.groups, img.rvz, 0).size();
        room = end = round_up4(kHeadSize + kDiscSize + tables + tables / 4 + 4096);
        std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("cannot create " + output_path.string());
        out.seekp(static_cast<std::streamoff>(room));
        std::map<std::string, uint64_t> seen;
        const size_t step = batch_size(img.chunk);
        for (size_t first = 0; first < img.blobs.size(); first += step) {
            check_stop();
            const size_t n = std::min(step, img.blobs.size() - first);
            const uint64_t from = img.blobs[first].offset;
            const bytes chunk = img.take(from, img.blobs[first + n - 1].next - from);
            std::vector<Result> results(n);
            run_parallel(n, [&](const size_t k) {
                const Blob& b = img.blobs[first + k];
                const uint8_t* p = chunk.data() + (b.offset - from);
                if (!all_zeros(p + b.size, static_cast<size_t>(b.next - b.offset - b.size))) {
                    throw Unsupported("it holds data that no table describes");
                }
                results[k] = recompress_blob(img, made, b, p, count);
            });
            for (size_t k = 0; k < n; ++k) {
                const Result& r = results[k];
                length[first + k] = static_cast<uint32_t>(r.data.size()) | (img.rvz && r.packed ? kPacked : 0);
                if (!r.key.empty()) {
                    const auto [at, added] = seen.emplace(r.key, round_up4(end));
                    if (!added) {
                        place[first + k] = static_cast<uint32_t>(at->second / 4);
                        continue;
                    }
                }
                constexpr char zeros[4] = {};
                out.write(zeros, static_cast<std::streamsize>(round_up4(end) - end));
                end = round_up4(end);
                if (end / 4 > std::numeric_limits<uint32_t>::max()) throw std::runtime_error("image too large");
                place[first + k] = static_cast<uint32_t>(end / 4);
                out.write(reinterpret_cast<const char*>(r.data.data()), static_cast<std::streamsize>(r.data.size()));
                end += r.data.size();
            }
            if (!out) throw std::runtime_error("cannot write " + output_path.string());
        }
        out.close();
        if (!out) throw std::runtime_error("cannot write " + output_path.string());
    } catch (const Damaged& e) {
        leave(LogLevel::Warning, "Damaged image (" + std::string(e.what()) + ")");
        return;
    } catch (const Unsupported& e) {
        leave(LogLevel::Info, "Image not recompressed (" + std::string(e.what()) + ")");
        return;
    }

    std::vector<Group> groups = img.groups;
    for (size_t i = 0; i < groups.size(); ++i) {
        const size_t b = img.blob_of[i];
        if (b != kNone) groups[i] = {place[b], length[b], groups[i].junk};
    }
    auto pack = [&](const bytes& t) {
        if (t.empty()) return bytes{};
        bytes c = encode(made, t, count.failures);
        if (c.empty()) throw std::runtime_error("a recompressed table doesn't decode back");
        return c;
    };
    const uint64_t fixed = kHeadSize + kDiscSize + img.part_table.size();
    const bytes raws = pack(img.raw_table);
    const uint64_t before = fixed + raws.size();
    // the positions change the size of their own table
    uint64_t start = round_up4(before + pack(group_table(groups, img.rvz, 0)).size());
    bytes table = pack(group_table(groups, img.rvz, room - start));
    while (before + table.size() > start) {
        start = round_up4(before + table.size()) + 16;
        if (start > room) throw std::runtime_error("the tables of the image don't fit");
        table = pack(group_table(groups, img.rvz, room - start));
    }
    const uint64_t file_size = start + (end - room);
    {
        std::fstream f(output_path, std::ios::binary | std::ios::in | std::ios::out);
        if (!f) throw std::runtime_error("cannot open " + output_path.string());
        move_down(f, room, start, end - room);

        std::array<uint8_t, kDiscSize> disc = img.disc;
        write_be64(disc.data() + 0x98, kHeadSize + kDiscSize);
        write_be64(disc.data() + 0xb8, fixed);
        write_be32(disc.data() + 0xc0, static_cast<uint32_t>(raws.size()));
        write_be64(disc.data() + 0xc8, before);
        write_be32(disc.data() + 0xd0, static_cast<uint32_t>(table.size()));
        if (img.method == kLzma) disc[0xd5] = static_cast<uint8_t>((made.props.pb * 5 + made.props.lp) * 9 + made.props.lc);
        std::array<uint8_t, kHeadSize> head = img.head;
        write_be64(head.data() + 0x2c, file_size);
        std::ranges::copy(Sha1::of(disc.data(), disc.size()), head.begin() + 0x10);
        std::ranges::copy(Sha1::of(head.data(), 0x34), head.begin() + 0x34);

        bytes front(head.begin(), head.end());
        front.insert(front.end(), disc.begin(), disc.end());
        front.insert(front.end(), img.part_table.begin(), img.part_table.end());
        front.insert(front.end(), raws.begin(), raws.end());
        front.insert(front.end(), table.begin(), table.end());
        front.resize(static_cast<size_t>(start));
        f.seekp(0);
        f.write(reinterpret_cast<const char*>(front.data()), static_cast<std::streamsize>(front.size()));
        f.close();
        if (!f) throw std::runtime_error("cannot write " + output_path.string());
    }
    fs::resize_file(output_path, file_size);
    if (count.failures) {
        Logger::log(LogLevel::Error, std::to_string(count.failures.load()) + " recompressed groups didn't decode back and were left out: " +
                    input_path.filename().string(), get_name());
    }

    // read the written tables back: every entry must be the one meant
    for (Group& g : groups) {
        if (g.length()) g.offset -= static_cast<uint32_t>((room - start) / 4);
    }
    Image check;
    try {
        open_image(output_path, check);
    } catch (const std::runtime_error& e) {
        throw std::runtime_error("rewritten image doesn't read back (" + std::string(e.what()) + "): " + output_path.string());
    }
    if (check.groups != groups || check.raw_table != img.raw_table || check.part_table != img.part_table) {
        throw std::runtime_error("rewritten tables don't read back: " + output_path.string());
    }
    Logger::log(LogLevel::Info, std::to_string(count.rewritten.load()) + " of " + std::to_string(img.blobs.size()) + " groups rewritten, " +
                std::to_string(count.saved.load()) + " bytes saved: " + input_path.filename().string(), get_name());
}

bool RvzProcessor::raw_equal(const fs::path& a, const fs::path& b) const {
    using namespace rvz_detail;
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
        // all but the size of the file, the hashes, and the position and size of the tables
        auto fields = [](const Image& i) {
            bytes f(i.head.begin(), i.head.begin() + 0x10);
            f.insert(f.end(), i.head.begin() + 0x24, i.head.begin() + 0x2c);
            f.insert(f.end(), i.disc.begin(), i.disc.begin() + 0x98);
            f.insert(f.end(), i.disc.begin() + 0xa0, i.disc.begin() + 0xb8);
            f.insert(f.end(), i.disc.begin() + 0xc4, i.disc.begin() + 0xc8);
            f.insert(f.end(), i.disc.begin() + (i.method == kLzma ? 0xd6 : 0xd4), i.disc.end());
            return f;
        };
        if (fields(x) != fields(y) || x.part_table != y.part_table || x.raw_table != y.raw_table || x.groups.size() != y.groups.size()) return false;
        std::set<std::pair<size_t, size_t>> distinct;
        for (size_t i = 0; i < x.groups.size(); ++i) {
            if (x.groups[i].junk != y.groups[i].junk || (x.blob_of[i] == kNone) != (y.blob_of[i] == kNone)) return false;
            if (x.blob_of[i] != kNone) distinct.emplace(x.blob_of[i], y.blob_of[i]);
        }
        const std::vector<std::pair<size_t, size_t>> pairs(distinct.begin(), distinct.end());
        std::atomic<bool> equal{true};
        const size_t step = batch_size(x.chunk);
        for (size_t first = 0; first < pairs.size() && equal; first += step) {
            check_stop();
            const size_t n = std::min(step, pairs.size() - first);
            std::vector<bytes> px(n), py(n);
            for (size_t k = 0; k < n; ++k) {
                const Blob& bx = x.blobs[pairs[first + k].first];
                const Blob& by = y.blobs[pairs[first + k].second];
                px[k] = x.take(bx.offset, bx.size);
                py[k] = y.take(by.offset, by.size);
            }
            run_parallel(n, [&](const size_t k) {
                if (!equal) return;
                const bool zx = x.blobs[pairs[first + k].first].packed, zy = y.blobs[pairs[first + k].second].packed;
                bytes rx, ry;
                if (zx && !decode(x, px[k].data(), px[k].size(), x.limit(), rx)) equal = false;
                if (zy && !decode(y, py[k].data(), py[k].size(), y.limit(), ry)) equal = false;
                if ((zx ? rx : px[k]) != (zy ? ry : py[k])) equal = false;
                // only without partitions is a group the same whether it's compressed or not
                if (zx != zy && x.parts) equal = false;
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
