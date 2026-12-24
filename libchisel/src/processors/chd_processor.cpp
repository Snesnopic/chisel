//
// Created by Giuseppe Francione on 28/11/26.
//

#include "../../include/chd_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/zopfli_compressor.hpp"
#include <FLAC/all.h>
#include <libdeflate.h>
#include <lzma.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

/**
 * @file chd_processor.cpp
 * @brief Hunk-by-hunk recompression of CHD v5 images.
 *
 * A CHD v5 is a 124-byte header, metadata, the compressed hunks back to back, then a huffman-coded map giving
 * each hunk's codec slot, compressed length and crc16. The map, the huffman trees, the CD sector ECC and the
 * codec framing follow MAME's chd.cpp, huffman.cpp, cdrom.cpp, chdcodec.cpp, avhuff.cpp and flac.cpp
 * (license: BSD-3-Clause, copyright holders: Aaron Giles, R. Belmont). libchdr decodes the same streams with
 * dr_flac and miniz.
 */

namespace chisel {

namespace fs = std::filesystem;

namespace chd_detail {

using bytes = std::vector<uint8_t>;

constexpr uint32_t kHeaderSize = 124;
constexpr uint32_t kFrameSize = 2448;
constexpr uint32_t kSectorSize = 2352;
constexpr uint32_t kSubcodeSize = 96;
constexpr uint8_t kSyncHeader[12] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};

// map entry types: four codec slots, then uncompressed, a copy of another hunk, a parent unit
constexpr uint8_t kTypeNone = 4;
constexpr uint8_t kTypeSelf = 5;
constexpr uint8_t kTypeParent = 6;

enum Kind : int { kLzma, kZlib, kHuff, kFlac, kCdlz, kCdzl, kCdfl, kAvhu, kNone, kOther };
constexpr std::array<std::string_view, 8> kTags = {"lzma", "zlib", "huff", "flac", "cdlz", "cdzl", "cdfl", "avhu"};

struct Damaged : std::runtime_error {
    using std::runtime_error::runtime_error;
};


uint16_t crc16(const uint8_t* p, const size_t n) {
    static const auto table = [] {
        std::array<uint16_t, 256> t{};
        for (size_t i = 0; i < t.size(); ++i) {
            auto crc = static_cast<uint16_t>(i << 8);
            for (int k = 0; k < 8; ++k) crc = (crc & 0x8000) ? static_cast<uint16_t>(crc << 1 ^ 0x1021) : static_cast<uint16_t>(crc << 1);
            t[i] = crc;
        }
        return t;
    }();
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < n; ++i) crc = static_cast<uint16_t>(crc << 8 ^ table[static_cast<size_t>(crc >> 8 ^ p[i])]);
    return crc;
}

int bit_width(uint64_t v) {
    int r = 0;
    for (; v; v >>= 1) ++r;
    return r;
}

class BitReader {
public:
    BitReader(const uint8_t* p, const size_t len) : p_(p), len_(len) {}
    uint32_t read(const int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i, ++bit_) {
            const size_t byte = bit_ >> 3;
            const uint32_t b = byte < len_ ? (p_[byte] >> (7 - (bit_ & 7))) & 1u : 0u;
            v = v << 1 | b;
        }
        return v;
    }
    [[nodiscard]] bool overflow() const { return (bit_ + 7) / 8 > len_; }

private:
    const uint8_t* p_;
    size_t len_;
    size_t bit_ = 0;
};

class BitWriter {
public:
    void put(const uint64_t v, const int bits) {
        for (int i = bits - 1; i >= 0; --i) {
            acc_ = static_cast<uint8_t>(acc_ << 1 | static_cast<uint8_t>((v >> i) & 1u));
            if (++n_ == 8) { out.push_back(acc_); acc_ = 0; n_ = 0; }
        }
    }
    void flush() {
        if (n_) out.push_back(static_cast<uint8_t>(acc_ << (8 - n_)));
        acc_ = 0; n_ = 0;
    }
    bytes out;

private:
    uint8_t acc_ = 0;
    int n_ = 0;
};

// mame's huffman_context_base::build_tree: weights scaled to totalweight, sorted by weight then symbol, merged from the end
int huffman_build(const uint32_t* histo, const int n, const uint32_t total, const uint32_t weight, uint8_t* len) {
    struct Node { int parent; uint32_t weight, symbol; };
    std::vector<Node> nodes(static_cast<size_t>(n) * 2, Node{-1, 0, 0});
    std::vector<int> list;
    auto node = [&nodes](const int i) -> Node& { return nodes[static_cast<size_t>(i)]; };
    for (int c = 0; c < n; ++c) {
        if (!histo[c]) continue;
        const auto w = static_cast<uint32_t>(static_cast<uint64_t>(histo[c]) * weight / total);
        node(c) = {-1, w ? w : 1, static_cast<uint32_t>(c)};
        list.push_back(c);
    }
    std::sort(list.begin(), list.end(), [&](const int a, const int b) {
        return node(a).weight != node(b).weight ? node(a).weight > node(b).weight : node(a).symbol < node(b).symbol;
    });
    int next = n;
    while (list.size() > 1) {
        const int n1 = list.back(); list.pop_back();
        const int n0 = list.back(); list.pop_back();
        const int nn = next++;
        node(nn) = {-1, node(n0).weight + node(n1).weight, 0};
        node(n0).parent = node(n1).parent = nn;
        size_t at = 0;
        while (at < list.size() && node(nn).weight <= node(list[at]).weight) ++at;
        list.insert(list.begin() + static_cast<std::ptrdiff_t>(at), nn);
    }
    int maxbits = 0;
    for (int c = 0; c < n; ++c) {
        len[c] = 0;
        if (!node(c).weight) continue;
        int d = 0;
        for (int k = c; node(k).parent >= 0; k = node(k).parent) ++d;
        len[c] = static_cast<uint8_t>(d ? d : 1);
        maxbits = std::max(maxbits, static_cast<int>(len[c]));
    }
    return maxbits;
}

// mame's compute_tree_from_histo: binary search on the weight scale until no code is longer than maxbits
void huffman_lengths(const uint32_t* histo, const int n, const int maxbits, uint8_t* len) {
    uint32_t total = 0;
    for (int i = 0; i < n; ++i) total += histo[i];
    uint32_t lo = 0, hi = total * 2;
    std::vector<uint8_t> tmp(static_cast<size_t>(n));
    while (true) {
        const uint32_t w = (hi + lo) / 2;
        if (huffman_build(histo, n, total, w, tmp.data()) <= maxbits) {
            lo = w;
            std::copy(tmp.begin(), tmp.end(), len);
            if (w == total || hi - lo <= 1) break;
        } else {
            hi = w;
        }
    }
}

// canonical codes as mame assigns them, longest codes first; false where its assign_canonical_codes fails
bool huffman_codes(const uint8_t* len, const int n, const int maxbits, uint32_t* code) {
    uint32_t histo[33] = {};
    for (int i = 0; i < n; ++i) {
        if (len[i] > maxbits) return false;
        ++histo[len[i]];
    }
    uint32_t start = 0;
    for (int l = 32; l > 0; --l) {
        const uint32_t next = (start + histo[l]) >> 1;
        if (l != 1 && next * 2 != start + histo[l]) return false;
        histo[l] = start;
        start = next;
    }
    for (int i = 0; i < n; ++i) code[i] = len[i] ? histo[len[i]]++ : 0;
    return true;
}

class HuffmanDecoder {
public:
    bool init(const uint8_t* len, const int n, const int maxbits) {
        uint32_t code[256];
        if (n > 256 || !huffman_codes(len, n, maxbits, code)) return false;
        maxbits_ = maxbits;
        int k = 0;
        for (int l = 1; l <= maxbits; ++l) {
            first_[l] = static_cast<uint32_t>(k);
            for (int i = 0; i < n; ++i) {
                if (len[i] != l) continue;
                if (!count_[l]) start_[l] = code[i];
                ++count_[l];
                symbol_[k++] = static_cast<uint16_t>(i);
            }
        }
        return true;
    }
    int decode(BitReader& b) const {
        uint32_t v = 0;
        for (int l = 1; l <= maxbits_; ++l) {
            v = v << 1 | b.read(1);
            if (count_[l] && v >= start_[l] && v - start_[l] < count_[l]) return symbol_[first_[l] + v - start_[l]];
        }
        return -1;
    }

private:
    uint32_t start_[33] = {}, count_[33] = {}, first_[33] = {};
    uint16_t symbol_[256] = {};
    int maxbits_ = 0;
};

// the huff codec: 256 code lengths of at most 16 bits in a huffman-coded rle tree, then the bytes
bool huff_decode(const uint8_t* src, const size_t len, bytes& out, const size_t outlen) {
    BitReader b(src, len);
    uint8_t small_len[24] = {};
    small_len[0] = static_cast<uint8_t>(b.read(3));
    const int start = static_cast<int>(b.read(3)) + 1;
    int count = 0;
    for (int i = 1; i < 24; ++i) {
        if (i < start || count == 7) {
            small_len[i] = 0;
        } else {
            count = static_cast<int>(b.read(3));
            small_len[i] = static_cast<uint8_t>(count == 7 ? 0 : count);
        }
    }
    HuffmanDecoder small;
    if (!small.init(small_len, 24, 6)) return false;
    uint8_t code_len[256];
    int last = 0, cur = 0;
    while (cur < 256) {
        const int v = small.decode(b);
        if (v < 0) return false;
        if (v != 0) {
            code_len[cur++] = static_cast<uint8_t>(last = v - 1);
        } else {
            int run = static_cast<int>(b.read(3)) + 2;
            if (run == 9) run += static_cast<int>(b.read(8));
            for (; run && cur < 256; --run) code_len[cur++] = static_cast<uint8_t>(last);
        }
    }
    HuffmanDecoder big;
    if (!big.init(code_len, 256, 16)) return false;
    out.resize(outlen);
    for (size_t i = 0; i < outlen; ++i) {
        const int v = big.decode(b);
        if (v < 0) return false;
        out[i] = static_cast<uint8_t>(v);
    }
    return !b.overflow();
}

// mame's write_rle_tree_bits with 4-bit entries, for the map's 16-symbol tree
void write_rle_tree(BitWriter& bw, const uint8_t* len, const int n) {
    auto flush = [&](const int value, int reps) {
        while (reps > 0) {
            if (value == 1) {
                bw.put(1, 4); bw.put(1, 4); --reps;
            } else if (reps <= 2) {
                bw.put(static_cast<uint64_t>(value), 4); --reps;
            } else {
                const int cur = std::min(reps - 3, 15);
                bw.put(1, 4); bw.put(static_cast<uint64_t>(value), 4); bw.put(static_cast<uint64_t>(cur), 4);
                reps -= cur + 3;
            }
        }
    };
    int last = -1, reps = 0;
    for (int i = 0; i < n; ++i) {
        if (len[i] == last) {
            ++reps;
        } else {
            if (reps) flush(last, reps);
            last = len[i];
            reps = 1;
        }
    }
    flush(last, reps);
}

struct Map {
    uint32_t mapbytes = 0;
    uint64_t firstoffs = 0, data_end = 0;
    bool crc_ok = false;
    std::vector<uint8_t> type;
    std::vector<uint32_t> length;
    std::vector<uint64_t> offset;
    std::vector<uint16_t> crc;
};

bytes raw_map(const Map& m, const std::vector<uint8_t>& type, const std::vector<uint32_t>& length, const std::vector<uint64_t>& offset) {
    bytes raw(type.size() * 12);
    for (size_t i = 0; i < type.size(); ++i) {
        uint8_t* r = &raw[i * 12];
        r[0] = type[i];
        write_be(r + 1, length[i], 3);
        write_be(r + 4, offset[i], 6);
        write_be(r + 10, m.crc[i], 2);
    }
    return raw;
}

// mame's decompress_v5_map; m points at the map's 16-byte header followed by avail - 16 bytes
Map parse_map(const uint8_t* m, const size_t avail, const uint32_t hunks, const uint32_t hunkbytes, const uint32_t unitbytes) {
    if (avail < 16) throw Damaged("map cut off");
    Map map;
    map.mapbytes = static_cast<uint32_t>(read_be(m, 4));
    if (avail < 16 + static_cast<uint64_t>(map.mapbytes)) throw Damaged("map cut off");
    map.firstoffs = read_be(m + 4, 6);
    const auto mapcrc = static_cast<uint16_t>(read_be(m + 10, 2));
    const int lengthbits = m[12], selfbits = m[13], parentbits = m[14];
    BitReader b(m + 16, map.mapbytes);
    uint8_t tree[16] = {};
    for (int cur = 0; cur < 16;) {
        int nb = static_cast<int>(b.read(4));
        if (nb != 1) {
            tree[cur++] = static_cast<uint8_t>(nb);
            continue;
        }
        nb = static_cast<int>(b.read(4));
        if (nb == 1) {
            tree[cur++] = 1;
        } else {
            int rep = static_cast<int>(b.read(4)) + 3;
            while (rep-- && cur < 16) tree[cur++] = static_cast<uint8_t>(nb);
        }
    }
    HuffmanDecoder hf;
    if (!hf.init(tree, 16, 8)) throw Damaged("bad map tree");
    auto decode = [&] {
        const int v = hf.decode(b);
        if (v < 0) throw Damaged("bad map code");
        return v;
    };
    map.type.resize(hunks);
    uint8_t last = 0;
    int rep = 0;
    for (uint32_t i = 0; i < hunks; ++i) {
        if (rep > 0) { map.type[i] = last; --rep; continue; }
        const int v = decode();
        if (v == 7) { map.type[i] = last; rep = 2 + decode(); }
        else if (v == 8) { map.type[i] = last; rep = 2 + 16 + (decode() << 4); rep += decode(); }
        else map.type[i] = last = static_cast<uint8_t>(v);
    }
    map.length.resize(hunks);
    map.offset.resize(hunks);
    map.crc.resize(hunks);
    uint64_t cur = map.firstoffs, last_self = 0, last_parent = 0;
    for (uint32_t i = 0; i < hunks; ++i) {
        uint64_t off = cur;
        uint32_t len = 0;
        uint16_t crc = 0;
        uint8_t t = map.type[i];
        switch (t) {
            case 0: case 1: case 2: case 3:
                len = b.read(lengthbits); cur += len; crc = static_cast<uint16_t>(b.read(16)); break;
            case kTypeNone:
                len = hunkbytes; cur += len; crc = static_cast<uint16_t>(b.read(16)); break;
            case kTypeSelf:
                last_self = off = b.read(selfbits); break;
            case kTypeParent:
                last_parent = off = b.read(parentbits); break;
            case 10: ++last_self; [[fallthrough]];
            case 9: t = kTypeSelf; off = last_self; break;
            case 11: t = kTypeParent; last_parent = off = static_cast<uint64_t>(i) * hunkbytes / unitbytes; break;
            case 13: last_parent += hunkbytes / unitbytes; [[fallthrough]];
            case 12: t = kTypeParent; off = last_parent; break;
            default: throw Damaged("bad map entry");
        }
        map.type[i] = t; map.length[i] = len; map.offset[i] = off; map.crc[i] = crc;
    }
    if (b.overflow()) throw Damaged("map cut off");
    map.data_end = cur;
    const bytes raw = raw_map(map, map.type, map.length, map.offset);
    map.crc_ok = crc16(raw.data(), raw.size()) == mapcrc;
    return map;
}

// mame's compress_v5_map, with lengthbits sized by the codec hunks alone: an uncompressed hunk's length is never read
bytes encode_map(const Map& m, const std::vector<uint8_t>& type, const std::vector<uint32_t>& length,
                 const std::vector<uint64_t>& offset, const uint32_t hunkbytes, const uint32_t unitbytes) {
    const size_t n = type.size();
    const bytes raw = raw_map(m, type, length, offset);
    const uint16_t mapcrc = crc16(raw.data(), raw.size());
    std::vector<uint8_t> promoted(n), rle;
    uint32_t histo[16] = {};
    uint64_t max_self = 0, last_self = 0, max_parent = 0, last_parent = 0, firstoffs = 0;
    uint32_t max_complen = 0;
    bool have_first = false;
    uint8_t lastcomp = 0;
    int count = 0;
    auto emit = [&](const uint8_t v) { rle.push_back(v); ++histo[v]; };
    for (size_t i = 0; i < n; ++i) {
        uint8_t cur = type[i];
        if (cur == kTypeSelf) {
            const uint64_t ref = offset[i];
            if (ref == last_self) cur = 9;
            else if (ref == last_self + 1) cur = 10;
            else max_self = std::max(max_self, ref);
            last_self = ref;
        } else if (cur == kTypeParent) {
            const uint64_t ref = offset[i];
            if (ref == static_cast<uint64_t>(i) * hunkbytes / unitbytes) cur = 11;
            else if (ref == last_parent) cur = 12;
            else if (ref == last_parent + hunkbytes / unitbytes) cur = 13;
            else max_parent = std::max(max_parent, ref);
            last_parent = ref;
        } else if (cur <= 3) {
            max_complen = std::max(max_complen, length[i]);
        }
        if (cur <= kTypeNone && !have_first) { firstoffs = offset[i]; have_first = true; }
        promoted[i] = cur;
        if (cur == lastcomp) ++count;
        if (cur != lastcomp || i == n - 1) {
            while (count) {
                if (count < 3) {
                    emit(lastcomp); --count;
                } else if (count <= 3 + 15) {
                    emit(7); emit(static_cast<uint8_t>(count - 3)); count = 0;
                } else {
                    const int t = std::min(count, 3 + 16 + 255);
                    emit(8); emit(static_cast<uint8_t>((t - 3 - 16) >> 4)); emit(static_cast<uint8_t>((t - 3 - 16) & 15));
                    count -= t;
                }
            }
            if (cur != lastcomp) { emit(cur); lastcomp = cur; }
        }
    }
    const int lengthbits = bit_width(max_complen), selfbits = bit_width(max_self), parentbits = bit_width(max_parent);
    uint8_t lens[16];
    uint32_t codes[16];
    huffman_lengths(histo, 16, 8, lens);
    if (!huffman_codes(lens, 16, 8, codes)) throw std::runtime_error("map huffman tree");
    BitWriter bw;
    write_rle_tree(bw, lens, 16);
    for (const uint8_t v : rle) bw.put(codes[v], lens[v]);
    for (size_t i = 0; i < n; ++i) {
        switch (promoted[i]) {
            case 0: case 1: case 2: case 3: bw.put(length[i], lengthbits); bw.put(m.crc[i], 16); break;
            case kTypeNone: bw.put(m.crc[i], 16); break;
            case kTypeSelf: bw.put(offset[i], selfbits); break;
            case kTypeParent: bw.put(offset[i], parentbits); break;
            default: break;
        }
    }
    bw.flush();
    bytes out(16 + bw.out.size());
    write_be(&out[0], bw.out.size(), 4);
    write_be(&out[4], firstoffs, 6);
    write_be(&out[10], mapcrc, 2);
    out[12] = static_cast<uint8_t>(lengthbits);
    out[13] = static_cast<uint8_t>(selfbits);
    out[14] = static_cast<uint8_t>(parentbits);
    std::copy(bw.out.begin(), bw.out.end(), out.begin() + 16);
    return out;
}

// chd's lzma: raw lzma1 with lc3 lp0 pb2 and no end marker, dictionary from LzmaEncProps_Normalize's reduceSize rule
uint32_t lzma_dict(const uint32_t reduce) {
    for (int i = 11; i <= 30; ++i) {
        if (reduce <= 2u << i) return 2u << i;
        if (reduce <= 3u << i) return 3u << i;
    }
    return 1u << 25;
}

bool lzma_decode(const uint8_t* src, const size_t len, bytes& out, const size_t outlen, const uint32_t dict) {
    lzma_options_lzma o{};
    lzma_lzma_preset(&o, 6);
    o.dict_size = dict; o.lc = 3; o.lp = 0; o.pb = 2; o.ext_flags = 0;
    lzma_set_ext_size(o, outlen);
    const lzma_filter f[2] = {{LZMA_FILTER_LZMA1EXT, &o}, {LZMA_VLI_UNKNOWN, nullptr}};
    lzma_stream s = LZMA_STREAM_INIT;
    if (lzma_raw_decoder(&s, f) != LZMA_OK) return false;
    out.assign(outlen, 0);
    s.next_in = src; s.avail_in = len; s.next_out = out.data(); s.avail_out = outlen;
    const lzma_ret r = lzma_code(&s, LZMA_FINISH);
    const bool ok = r == LZMA_STREAM_END && s.total_out == outlen && s.avail_in == 0;
    lzma_end(&s);
    return ok;
}

bytes lzma_encode(const bytes& in, const uint32_t dict, const uint32_t nice) {
    lzma_options_lzma o{};
    lzma_lzma_preset(&o, 9 | LZMA_PRESET_EXTREME);
    o.dict_size = dict; o.lc = 3; o.lp = 0; o.pb = 2;
    o.mode = LZMA_MODE_NORMAL; o.mf = LZMA_MF_BT4; o.nice_len = nice; o.depth = 0; o.ext_flags = 0;
    lzma_set_ext_size(o, in.size());
    const lzma_filter f[2] = {{LZMA_FILTER_LZMA1EXT, &o}, {LZMA_VLI_UNKNOWN, nullptr}};
    lzma_stream s = LZMA_STREAM_INIT;
    if (lzma_raw_encoder(&s, f) != LZMA_OK) throw std::runtime_error("lzma encoder init failed");
    bytes out(in.size() * 2 + 1024);
    s.next_in = in.data(); s.avail_in = in.size(); s.next_out = out.data(); s.avail_out = out.size();
    const lzma_ret r = lzma_code(&s, LZMA_FINISH);
    const auto total = static_cast<size_t>(s.total_out);
    lzma_end(&s);
    if (r != LZMA_STREAM_END) throw std::runtime_error("lzma encoding failed");
    out.resize(total);
    return out;
}

// the smallest of several nice lengths, since longer ones aren't always better on 4-19 KB hunks
bytes lzma_best(const bytes& in, const uint32_t dict) {
    bytes best;
    for (const uint32_t nice : {16u, 32u, 64u, 128u, 273u}) {
        bytes t = lzma_encode(in, dict, nice);
        if (best.empty() || t.size() < best.size()) best.swap(t);
    }
    return best;
}

struct DeflateCoders {
    libdeflate_compressor* c = libdeflate_alloc_compressor(12);
    libdeflate_decompressor* d = libdeflate_alloc_decompressor();
    DeflateCoders() { if (!c || !d) throw std::bad_alloc(); }
    ~DeflateCoders() { libdeflate_free_compressor(c); libdeflate_free_decompressor(d); }
    DeflateCoders(const DeflateCoders&) = delete;
    DeflateCoders& operator=(const DeflateCoders&) = delete;
};

DeflateCoders& deflate_coders() {
    thread_local DeflateCoders coders;
    return coders;
}

bool inflate_exact(const uint8_t* src, const size_t len, bytes& out, const size_t outlen) {
    out.assign(outlen, 0);
    return libdeflate_deflate_decompress(deflate_coders().d, src, len, out.data(), outlen, nullptr) == LIBDEFLATE_SUCCESS;
}

// libdeflate 12, and zopfli where libdeflate comes within 6% of the best so far: zopfli is slow on data that won't shrink
bytes deflate_best(const bytes& in, const size_t best_so_far, const bool force, const unsigned iterations, std::atomic<uint64_t>& failures) {
    bytes best(libdeflate_deflate_compress_bound(deflate_coders().c, in.size()));
    best.resize(libdeflate_deflate_compress(deflate_coders().c, in.data(), in.size(), best.data(), best.size()));
    bytes chk;
    if (best.empty() || !inflate_exact(best.data(), best.size(), chk, in.size()) || chk != in) { ++failures; best.clear(); }
    if (!force && !best.empty() && static_cast<double>(best.size()) >= 1.06 * static_cast<double>(best_so_far)) return best;
    bytes z = ZopfliCompressor::compress(in, iterations, ZopfliFormat::DEFLATE);
    if (z.empty() || !inflate_exact(z.data(), z.size(), chk, in.size()) || chk != in) { ++failures; return best; }
    if (best.empty() || z.size() < best.size()) best.swap(z);
    return best;
}

// chd's flac: frames only, 44.1 kHz stereo 16-bit, the block size derived from the hunk size by both sides
uint32_t flac_blocksize(const uint32_t bytes) {
    uint32_t b = bytes / 4;
    while (b > 2048) b /= 2;
    return b;
}
uint32_t cdfl_blocksize(const uint32_t bytes) {
    uint32_t b = bytes / 4;
    while (b > kSectorSize) b /= 2;
    return b;
}

struct FlacInput {
    uint8_t header[0x2a] = {};
    const uint8_t* data = nullptr;
    size_t len = 0, pos = 0, want = 0;
    bytes out;
    bool big = false, error = false;
    unsigned channels = 2;
};

FLAC__StreamDecoderReadStatus flac_read(const FLAC__StreamDecoder*, FLAC__byte buf[], size_t* n, void* ctx) {
    auto* s = static_cast<FlacInput*>(ctx);
    const size_t total = sizeof s->header + s->len;
    size_t k = 0;
    while (k < *n && s->pos < total) {
        buf[k++] = s->pos < sizeof s->header ? s->header[s->pos] : s->data[s->pos - sizeof s->header];
        ++s->pos;
    }
    *n = k;
    return k ? FLAC__STREAM_DECODER_READ_STATUS_CONTINUE : FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
}

FLAC__StreamDecoderTellStatus flac_tell(const FLAC__StreamDecoder*, FLAC__uint64* off, void* ctx) {
    *off = static_cast<FlacInput*>(ctx)->pos;
    return FLAC__STREAM_DECODER_TELL_STATUS_OK;
}

FLAC__StreamDecoderWriteStatus flac_write(const FLAC__StreamDecoder*, const FLAC__Frame* frame, const FLAC__int32* const channel[], void* ctx) {
    auto* s = static_cast<FlacInput*>(ctx);
    if (frame->header.channels != s->channels) { s->error = true; return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT; }
    for (unsigned i = 0; i < frame->header.blocksize && s->out.size() < s->want; ++i) {
        for (unsigned c = 0; c < s->channels; ++c) {
            const auto v = static_cast<uint16_t>(static_cast<int16_t>(channel[c][i]));
            if (s->big) { s->out.push_back(static_cast<uint8_t>(v >> 8)); s->out.push_back(static_cast<uint8_t>(v)); }
            else { s->out.push_back(static_cast<uint8_t>(v)); s->out.push_back(static_cast<uint8_t>(v >> 8)); }
        }
    }
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

void flac_error(const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void* ctx) {
    static_cast<FlacInput*>(ctx)->error = true;
}

// mame's flac_decoder behind the streaminfo it makes up; consumed gets the bytes of the frames used
bool flac_decode(const uint8_t* src, const size_t len, bytes& out, const size_t outlen, const uint32_t blocksize, const bool big, size_t* consumed,
                 const bool mono = false) {
    static constexpr uint8_t kTemplate[0x2a] = {0x66, 0x4C, 0x61, 0x43, 0x80, 0x00, 0x00, 0x22, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                                0x0A, 0xC4, 0x42, 0xF0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    FlacInput s;
    std::memcpy(s.header, kTemplate, sizeof kTemplate);
    write_be(&s.header[8], blocksize, 2);
    write_be(&s.header[10], blocksize, 2);
    if (mono) {
        // 48 kHz, one channel
        write_be(&s.header[18], 0x0bb800f0, 4);
        s.channels = 1;
    }
    s.data = src; s.len = len; s.want = outlen; s.big = big;
    s.out.reserve(outlen);
    FLAC__StreamDecoder* d = FLAC__stream_decoder_new();
    if (!d) throw std::bad_alloc();
    bool ok = FLAC__stream_decoder_init_stream(d, flac_read, nullptr, flac_tell, nullptr, nullptr, flac_write, nullptr, flac_error, &s) ==
              FLAC__STREAM_DECODER_INIT_STATUS_OK;
    ok = ok && FLAC__stream_decoder_process_until_end_of_metadata(d);
    while (ok && s.out.size() < outlen && !s.error) {
        if (!FLAC__stream_decoder_process_single(d)) ok = false;
        else if (FLAC__stream_decoder_get_state(d) == FLAC__STREAM_DECODER_END_OF_STREAM) break;
    }
    FLAC__uint64 pos = 0;
    ok = ok && !s.error && s.out.size() == outlen && FLAC__stream_decoder_get_decode_position(d, &pos) && pos >= sizeof s.header;
    FLAC__stream_decoder_finish(d);
    FLAC__stream_decoder_delete(d);
    if (!ok) return false;
    if (consumed) *consumed = static_cast<size_t>(pos) - sizeof s.header;
    out.swap(s.out);
    return true;
}

FLAC__StreamEncoderWriteStatus flac_collect(const FLAC__StreamEncoder*, const FLAC__byte buf[], const size_t n, const uint32_t samples, uint32_t, void* ctx) {
    // metadata comes with no samples: chd keeps the frames alone
    if (samples) static_cast<bytes*>(ctx)->insert(static_cast<bytes*>(ctx)->end(), buf, buf + n);
    return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
}

// deep: level 8 with exhaustive model and precision search and partition orders up to 8, still within the subset
bytes flac_encode(const bytes& pcm, const uint32_t blocksize, const bool big, const bool deep, const bool mono = false) {
    const size_t n = pcm.size() / 2;
    std::vector<FLAC__int32> s(n);
    for (size_t i = 0; i < n; ++i)
        s[i] = static_cast<int16_t>(big ? pcm[2 * i] << 8 | pcm[2 * i + 1] : pcm[2 * i + 1] << 8 | pcm[2 * i]);
    FLAC__StreamEncoder* e = FLAC__stream_encoder_new();
    if (!e) throw std::bad_alloc();
    std::unique_ptr<FLAC__StreamEncoder, void (*)(FLAC__StreamEncoder*)> guard(e, FLAC__stream_encoder_delete);
    FLAC__stream_encoder_set_verify(e, false);
    FLAC__stream_encoder_set_compression_level(e, deep ? 8 : 5);
    FLAC__stream_encoder_set_channels(e, mono ? 1 : 2);
    FLAC__stream_encoder_set_bits_per_sample(e, 16);
    FLAC__stream_encoder_set_sample_rate(e, mono ? 48000 : 44100);
    FLAC__stream_encoder_set_total_samples_estimate(e, 0);
    FLAC__stream_encoder_set_streamable_subset(e, false);
    FLAC__stream_encoder_set_blocksize(e, blocksize);
    if (deep) {
        FLAC__stream_encoder_set_max_lpc_order(e, 12);
        FLAC__stream_encoder_set_qlp_coeff_precision(e, 0);
        FLAC__stream_encoder_set_do_qlp_coeff_prec_search(e, true);
        FLAC__stream_encoder_set_do_exhaustive_model_search(e, true);
        FLAC__stream_encoder_set_min_residual_partition_order(e, 0);
        FLAC__stream_encoder_set_max_residual_partition_order(e, 8);
        FLAC__stream_encoder_set_apodization(e, "subdivide_tukey(3)");
    }
    bytes out;
    if (FLAC__stream_encoder_init_stream(e, flac_collect, nullptr, nullptr, nullptr, &out) != FLAC__STREAM_ENCODER_INIT_STATUS_OK)
        throw std::runtime_error("flac encoder init failed");
    if (!FLAC__stream_encoder_process_interleaved(e, s.data(), static_cast<uint32_t>(mono ? n : n / 2)) || !FLAC__stream_encoder_finish(e))
        throw std::runtime_error("flac encoding failed");
    return out;
}

// the avhu codec: a laserdisc field's metadata, audio channels and 4:2:2 pixels. each plane of the pixels is huffman-coded
// differences between neighbours, a run of zeros taking either one zero each or codes for 8 to 15 and 16 to 2048 of them,
// the last of which may go past the end of its row
namespace avhu {

constexpr int kSymbols = 272;
constexpr int kMaxBits = 16;
constexpr std::array<size_t, 4> kPlanes = {0, 1, 0, 2};

using Lengths = std::array<uint8_t, kSymbols>;
using Histogram = std::array<uint32_t, kSymbols>;

uint32_t run_of(const int symbol) {
    const int c = symbol - 256;
    return c < 8 ? 8 + static_cast<uint32_t>(c) : 16u << (c - 8);
}

struct Frame {
    size_t meta = 0, channels = 0, samples = 0, width = 0, height = 0;
    size_t audio = 0, video = 0;
    bool flac = false;
    [[nodiscard]] size_t raw_size() const { return 12 + meta + 2 * channels * samples + 2 * width * height; }
};

bool open_frame(const uint8_t* src, const size_t len, const size_t hunkbytes, Frame& f) {
    if (len < 10) return false;
    f.meta = src[0];
    f.channels = src[1];
    f.samples = read_be16(src + 2);
    f.width = read_be16(src + 4);
    f.height = read_be16(src + 6);
    f.audio = 10 + 2 * f.channels + f.meta;
    if (f.audio >= len || f.raw_size() > hunkbytes || f.width % 2 != 0) return false;
    f.flac = read_be16(src + 8) == 0xffff;
    if (f.channels != 0 && f.samples != 0 && !f.flac) return false;
    f.video = f.audio + (f.flac ? 0 : read_be16(src + 8));
    for (size_t c = 0; c < f.channels; ++c) f.video += read_be16(src + 10 + 2 * c);
    return f.video < len;
}

// audio in huffman trees, from old versions of chdman: those hunks stay as they are
bool huffman_audio(const uint8_t* src, const size_t len) {
    return len >= 10 && src[1] != 0 && read_be16(src + 2) != 0 && read_be16(src + 8) != 0xffff;
}

class Bits {
public:
    Bits(const uint8_t* p, const size_t len) : p_(p), len_(len) {}
    // the next n bits, at most 16, zeros past the end
    [[nodiscard]] uint32_t peek(const int n) {
        while (have_ < n) {
            acc_ = acc_ << 8 | (at_ < len_ ? p_[at_] : 0u);
            ++at_;
            have_ += 8;
        }
        return static_cast<uint32_t>(acc_ >> (have_ - n)) & ((1u << n) - 1);
    }
    void skip(const int n) { have_ -= n; }
    uint32_t read(const int n) {
        const uint32_t v = peek(n);
        skip(n);
        return v;
    }
    void align() { have_ -= have_ % 8; }
    // bytes used, a partial one counting whole
    [[nodiscard]] size_t used() const { return at_ - static_cast<size_t>(have_ / 8); }

private:
    const uint8_t* p_;
    size_t len_, at_ = 0;
    uint64_t acc_ = 0;
    int have_ = 0;
};

class BitSink {
public:
    void put(const uint32_t v, const int n) {
        acc_ = acc_ << n | v;
        have_ += n;
        while (have_ >= 8) {
            have_ -= 8;
            out.push_back(static_cast<uint8_t>(acc_ >> have_));
        }
    }
    void flush() {
        if (have_ != 0) put(0, 8 - have_);
    }
    bytes out;

private:
    uint64_t acc_ = 0;
    int have_ = 0;
};

// code lengths in 5 bits, 1 announcing either a length of one or a run
bool read_tree(Bits& b, Lengths& len) {
    size_t at = 0;
    while (at < len.size()) {
        uint32_t v = b.read(5), n = 1;
        if (v == 1) {
            v = b.read(5);
            if (v != 1) n = b.read(5) + 3;
        }
        if (v > kMaxBits || n > len.size() - at) return false;
        for (; n != 0; --n) len[at++] = static_cast<uint8_t>(v);
    }
    b.align();
    return true;
}

template <typename Put>
void each_tree_field(const Lengths& len, Put&& put) {
    for (size_t at = 0; at < len.size();) {
        const uint32_t v = len[at];
        size_t n = 1;
        while (at + n < len.size() && len[at + n] == v) ++n;
        at += n;
        while (n != 0) {
            if (v == 1 || n <= 2) {
                put(v);
                if (v == 1) put(v);
                --n;
            } else {
                const auto more = static_cast<uint32_t>(std::min<size_t>(n - 3, 31));
                put(1u);
                put(v);
                put(more);
                n -= more + 3;
            }
        }
    }
}

uint64_t tree_bits(const Lengths& len) {
    uint64_t bits = 0;
    each_tree_field(len, [&](uint32_t) { bits += 5; });
    return bits;
}

struct Table {
    std::vector<uint16_t> entry;
    bool init(const Lengths& len) {
        std::array<uint32_t, kSymbols> code{};
        if (!huffman_codes(len.data(), kSymbols, kMaxBits, code.data())) return false;
        // symbol and length; zero where no code leads
        entry.assign(size_t{1} << kMaxBits, 0);
        for (size_t i = 0; i < len.size(); ++i) {
            if (len[i] == 0) continue;
            const int shift = kMaxBits - len[i];
            if ((uint64_t{code[i]} + 1) << shift > entry.size()) return false;
            std::fill_n(entry.begin() + static_cast<std::ptrdiff_t>(code[i] << shift), size_t{1} << shift, static_cast<uint16_t>(i << 5 | len[i]));
        }
        return true;
    }
};

bool decode_video(const uint8_t* src, const size_t len, const Frame& f, uint8_t* out) {
    if (f.width == 0 || f.height == 0) return true;
    // the only video coding there is
    if ((src[0] & 0x80) == 0) return false;
    Bits b(src + 1, len - 1);
    std::array<Table, 3> tables;
    for (Table& t : tables) {
        Lengths l;
        if (!read_tree(b, l) || !t.init(l)) return false;
    }
    std::array<uint8_t, 3> last{};
    for (size_t y = 0; y < f.height; ++y) {
        std::array<uint32_t, 3> run{};
        for (size_t x = 0; x < 2 * f.width; ++x) {
            const size_t c = kPlanes[x % 4];
            if (run[c] != 0) {
                --run[c];
            } else {
                const uint32_t e = tables[c].entry[b.peek(kMaxBits)];
                if (e == 0) return false;
                b.skip(static_cast<int>(e & 31));
                const int symbol = static_cast<int>(e >> 5);
                if (symbol < 256) last[c] = static_cast<uint8_t>(last[c] + symbol);
                else run[c] = run_of(symbol) - 1;
            }
            *out++ = last[c];
        }
    }
    return b.used() == len - 1;
}

bool decode(const uint8_t* src, const size_t len, const size_t hunkbytes, bytes& out) {
    Frame f;
    if (!open_frame(src, len, hunkbytes, f)) return false;
    out.assign(hunkbytes, 0);
    std::memcpy(out.data(), "chav", 4);
    std::memcpy(out.data() + 4, src, 8);
    std::memcpy(out.data() + 12, src + 10 + 2 * f.channels, f.meta);
    size_t to = 12 + f.meta, from = f.audio;
    for (size_t c = 0; c < f.channels && f.samples != 0; ++c) {
        const size_t n = read_be16(src + 10 + 2 * c);
        bytes pcm;
        if (!flac_decode(src + from, n, pcm, 2 * f.samples, static_cast<uint32_t>(f.samples), true, nullptr, true)) return false;
        std::copy(pcm.begin(), pcm.end(), out.begin() + static_cast<std::ptrdiff_t>(to));
        to += pcm.size();
        from += n;
    }
    return decode_video(src + f.video, len - f.video, f, out.data() + to);
}

// a plane's differences: how often each comes, and how many runs of zeros there are of each length, those that end a row apart
struct Plane {
    Histogram plain{};
    std::array<std::vector<uint32_t>, 2> runs;
};

// the cheapest way to write runs of every length with given code lengths
struct Runs {
    std::array<std::vector<uint16_t>, 2> pick;
    Runs(const Lengths& len, const size_t longest) {
        for (size_t end = 0; end < 2; ++end) {
            std::vector<uint32_t> cost(longest + 1, 0);
            pick[end].assign(longest + 1, 0);
            for (size_t r = 1; r <= longest; ++r) {
                // a code that isn't in use yet counts as a long one
                const auto price = [&](const int symbol) { return len[static_cast<size_t>(symbol)] != 0 ? len[static_cast<size_t>(symbol)] : kMaxBits + 1u; };
                cost[r] = cost[r - 1] + price(0);
                for (int symbol = 256; symbol < kSymbols; ++symbol) {
                    const size_t n = run_of(symbol);
                    if (n > r && end == 0) break;
                    const uint32_t c = cost[r > n ? r - n : 0] + price(symbol);
                    if (c < cost[r]) {
                        cost[r] = c;
                        pick[end][r] = static_cast<uint16_t>(symbol);
                    }
                }
            }
        }
    }
    template <typename Put>
    void write(size_t r, const size_t end, Put&& put) const {
        while (r != 0) {
            const int symbol = pick[end][r];
            put(symbol);
            const size_t n = symbol != 0 ? run_of(symbol) : 1;
            r = r > n ? r - n : 0;
        }
    }
};

struct Code {
    Lengths len{};
    Lengths parse{};
    uint64_t bits = UINT64_MAX;
};

// the best code lengths of at most 16 bits, by package-merge
Lengths code_lengths(const Histogram& h) {
    std::vector<std::pair<uint32_t, uint16_t>> leaves;
    for (size_t i = 0; i < h.size(); ++i)
        if (h[i] != 0) leaves.emplace_back(h[i], static_cast<uint16_t>(i));
    std::sort(leaves.begin(), leaves.end());
    const size_t n = leaves.size();
    Lengths len{};
    if (n <= 2) {
        for (const auto& [weight, symbol] : leaves) len[symbol] = 1;
        return len;
    }
    std::vector<uint64_t> last, next;
    std::array<std::vector<uint8_t>, kMaxBits> is_leaf;
    for (auto& marks : is_leaf) {
        next.clear();
        size_t a = 0, b = 0;
        while (a < n || b + 1 < last.size()) {
            const uint64_t pair = b + 1 < last.size() ? last[b] + last[b + 1] : UINT64_MAX;
            const bool leaf = a < n && leaves[a].first <= pair;
            next.push_back(leaf ? leaves[a].first : pair);
            marks.push_back(leaf ? 1 : 0);
            if (leaf) ++a;
            else b += 2;
        }
        last.swap(next);
    }
    size_t take = 2 * n - 2;
    for (size_t level = kMaxBits; level-- > 0 && take != 0;) {
        const auto k = static_cast<size_t>(std::count(is_leaf[level].begin(), is_leaf[level].begin() + static_cast<std::ptrdiff_t>(take), uint8_t{1}));
        for (size_t i = 0; i < k; ++i) ++len[leaves[i].second];
        take = 2 * (take - k);
    }
    return len;
}

// trades lengths between symbols one bit apart where the tree saves more than the data loses
void smooth(const Histogram& h, Lengths& len) {
    uint64_t tree = tree_bits(len);
    for (bool again = true; again;) {
        again = false;
        for (size_t i = 0; i < len.size(); ++i) {
            for (size_t j = 0; j < len.size(); ++j) {
                if (len[i] == 0 || len[j] != len[i] + 1 || h[i] < h[j] || h[i] - h[j] > 15) continue;
                std::swap(len[i], len[j]);
                const uint64_t t = tree_bits(len);
                if (t + (h[i] - h[j]) < tree) {
                    tree = t;
                    again = true;
                } else {
                    std::swap(len[i], len[j]);
                }
            }
        }
    }
}

Code price(const Plane& p, const Lengths& parse) {
    const Runs runs(parse, p.runs[0].size() - 1);
    Histogram h = p.plain;
    for (size_t end = 0; end < 2; ++end) {
        for (size_t r = 1; r < p.runs[end].size(); ++r) {
            const uint32_t n = p.runs[end][r];
            if (n != 0) runs.write(r, end, [&](const int symbol) { h[static_cast<size_t>(symbol)] += n; });
        }
    }
    Code c;
    c.parse = parse;
    c.len = code_lengths(h);
    smooth(h, c.len);
    c.bits = (tree_bits(c.len) + 7) / 8 * 8;
    for (size_t i = 0; i < h.size(); ++i) c.bits += uint64_t{h[i]} * c.len[i];
    return c;
}

// code lengths and runs chosen for each other in turns, then again without each of the run codes
Code best_code(const Plane& p, const Lengths& start) {
    const auto settle = [&](Lengths parse) {
        Code best;
        while (true) {
            Code c = price(p, parse);
            if (c.bits >= best.bits) return best;
            parse = c.len;
            best = c;
        }
    };
    Code best = settle(start);
    for (size_t symbol = 256; symbol < kSymbols; ++symbol) {
        if (best.len[symbol] == 0) continue;
        Lengths without = best.len;
        without[symbol] = 60;
        if (const Code c = settle(without); c.bits < best.bits) best = c;
    }
    return best;
}

bytes encode_video(const uint8_t* src, const size_t len, const Frame& f, const uint8_t* pixels) {
    Bits b(src + 1, len - 1);
    std::array<Plane, 3> planes;
    std::array<Code, 3> codes;
    std::vector<uint8_t> diff(2 * f.width * f.height);
    std::array<uint8_t, 3> last{};
    for (size_t c = 0; c < 3; ++c)
        for (auto& r : planes[c].runs) r.assign(f.width + 1, 0);
    for (size_t y = 0; y < f.height; ++y) {
        std::array<size_t, 3> run{};
        for (size_t x = 0; x < 2 * f.width; ++x) {
            const size_t c = kPlanes[x % 4], i = y * 2 * f.width + x;
            const auto d = static_cast<uint8_t>(pixels[i] - last[c]);
            last[c] = pixels[i];
            diff[i] = d;
            if (d == 0) { ++run[c]; continue; }
            ++planes[c].plain[d];
            ++planes[c].runs[0][run[c]];
            run[c] = 0;
        }
        for (size_t c = 0; c < 3; ++c) ++planes[c].runs[1][run[c]];
    }
    for (size_t c = 0; c < 3; ++c) {
        Lengths start{};
        if (!read_tree(b, start)) return {};
        codes[c] = best_code(planes[c], start);
    }
    BitSink out;
    out.put(0x80, 8);
    std::array<std::array<uint32_t, kSymbols>, 3> code{};
    std::vector<Runs> runs;
    for (size_t c = 0; c < 3; ++c) {
        if (!huffman_codes(codes[c].len.data(), kSymbols, kMaxBits, code[c].data())) return {};
        each_tree_field(codes[c].len, [&](const uint32_t v) { out.put(v, 5); });
        out.flush();
        runs.emplace_back(codes[c].parse, f.width);
    }
    const auto put = [&](const size_t c, const int symbol) { out.put(code[c][static_cast<size_t>(symbol)], codes[c].len[static_cast<size_t>(symbol)]); };
    // what is left of each plane's run, and the codes it takes, come out where the decoder asks for them
    for (size_t y = 0; y < f.height; ++y) {
        const uint8_t* row = &diff[y * 2 * f.width];
        std::array<size_t, 3> left{}, covered{};
        std::array<size_t, 3> end{};
        for (size_t x = 0; x < 2 * f.width; ++x) {
            const size_t c = kPlanes[x % 4];
            if (covered[c] != 0) { --covered[c]; continue; }
            if (row[x] != 0) { put(c, row[x]); continue; }
            if (left[c] == 0) {
                const size_t step = c == 0 ? 2 : 4;
                size_t at = x;
                while (at < 2 * f.width && row[at] == 0) { ++left[c]; at += step; }
                end[c] = at >= 2 * f.width ? 1 : 0;
            }
            const int symbol = runs[c].pick[end[c]][left[c]];
            put(c, symbol);
            const size_t n = std::min<size_t>(symbol != 0 ? run_of(symbol) : 1, left[c]);
            left[c] -= n;
            covered[c] = n - 1;
        }
    }
    out.flush();
    return std::move(out.out);
}

// the hunk again with each part no larger than it was
bytes recompress(const uint8_t* src, const size_t len, const bytes& raw) {
    Frame f;
    if (!open_frame(src, len, raw.size(), f)) return {};
    bytes out(src, src + f.audio);
    size_t from = f.audio, pcm = 12 + f.meta;
    for (size_t c = 0; c < f.channels; ++c) {
        size_t n = read_be16(src + 10 + 2 * c);
        const uint8_t* p = src + from;
        from += n;
        bytes best;
        if (f.samples >= 16) {
            const auto at = raw.begin() + static_cast<std::ptrdiff_t>(pcm);
            best = flac_encode(bytes(at, at + static_cast<std::ptrdiff_t>(2 * f.samples)), static_cast<uint32_t>(f.samples), true, true, true);
        }
        pcm += 2 * f.samples;
        if (!best.empty() && best.size() < n) {
            p = best.data();
            n = best.size();
        }
        write_be16(&out[10 + 2 * c], static_cast<uint16_t>(n));
        out.insert(out.end(), p, p + n);
    }
    bytes video;
    if (f.width != 0 && f.height != 0) video = encode_video(src + f.video, len - f.video, f, raw.data() + pcm);
    if (video.empty() || video.size() >= len - f.video) video.assign(src + f.video, src + len);
    out.insert(out.end(), video.begin(), video.end());
    return out;
}

} // namespace avhu

// cd-rom p and q parity as mame's cdrom_file::ecc_generate computes it, tables built from their formulas
struct Ecc {
    uint8_t low[256] = {}, high[256] = {};
    Ecc() {
        for (int i = 0; i < 256; ++i) {
            low[i] = static_cast<uint8_t>((i << 1) ^ ((i & 0x80) ? 0x11d : 0));
            high[i ^ low[i]] = static_cast<uint8_t>(i);
        }
    }
    [[nodiscard]] static uint8_t source(const uint8_t* sector, const uint32_t off) {
        // mode 2 sectors count their header as zero
        return (sector[15] == 2 && off < 4) ? 0 : sector[12 + off];
    }
    void compute(const uint8_t* sector, const bool q, const int byte, uint8_t& v1, uint8_t& v2) const {
        v1 = v2 = 0;
        const int comps = q ? 43 : 24;
        for (int c = 0; c < comps; ++c) {
            const uint32_t off = q ? static_cast<uint32_t>(((byte >> 1) * 86 + (byte & 1) + c * 88) % 2236) : static_cast<uint32_t>(byte + 86 * c);
            const uint8_t b = source(sector, off);
            v1 ^= b; v2 ^= b;
            v1 = low[v1];
        }
        v1 = high[low[v1] ^ v2];
        v2 ^= v1;
    }
    void generate(uint8_t* sector) const {
        for (int byte = 0; byte < 86; ++byte) compute(sector, false, byte, sector[0x81c + byte], sector[0x81c + 86 + byte]);
        for (int byte = 0; byte < 52; ++byte) compute(sector, true, byte, sector[0x8c8 + byte], sector[0x8c8 + 52 + byte]);
    }
    [[nodiscard]] bool verify(const uint8_t* sector) const {
        uint8_t v1, v2;
        for (int byte = 0; byte < 86; ++byte) {
            compute(sector, false, byte, v1, v2);
            if (sector[0x81c + byte] != v1 || sector[0x81c + 86 + byte] != v2) return false;
        }
        for (int byte = 0; byte < 52; ++byte) {
            compute(sector, true, byte, v1, v2);
            if (sector[0x8c8 + byte] != v1 || sector[0x8c8 + 52 + byte] != v2) return false;
        }
        return true;
    }
};

const Ecc& ecc() {
    static const Ecc tables;
    return tables;
}

struct Layout {
    uint32_t hunkbytes = 0, unitbytes = 0, hunks = 0;
    uint32_t frames = 0, ecc_bytes = 0, clb = 0, hb = 0, base_len = 0, sub_len = 0;
    uint32_t cd_dict = 0, plain_dict = 0, fbs = 0, cbs = 0;
    bool cd = false;
    std::array<int, 4> kind{};
    std::array<int, 8> slot{};

    explicit Layout(const uint8_t* h) {
        hunkbytes = static_cast<uint32_t>(read_be(h + 56, 4));
        unitbytes = static_cast<uint32_t>(read_be(h + 60, 4));
        const uint64_t logical = read_be(h + 32, 8);
        if (!hunkbytes || !unitbytes || hunkbytes % unitbytes) throw Damaged("bad hunk size");
        const uint64_t n = (logical + hunkbytes - 1) / hunkbytes;
        if (n > UINT32_MAX) throw Damaged("bad logical size");
        hunks = static_cast<uint32_t>(n);
        slot.fill(-1);
        for (size_t k = 0; k < 4; ++k) {
            kind[k] = kOther;
            const std::string_view tag(reinterpret_cast<const char*>(h + 16 + 4 * k), 4);
            for (size_t j = 0; j < kTags.size(); ++j)
                if (tag == kTags[j]) { kind[k] = static_cast<int>(j); slot[j] = static_cast<int>(k); }
        }
        cd = slot[kCdlz] >= 0 || slot[kCdzl] >= 0 || slot[kCdfl] >= 0;
        if (cd && hunkbytes % kFrameSize) throw Damaged("cd hunk size not a whole number of frames");
        frames = hunkbytes / kFrameSize;
        ecc_bytes = (frames + 7) / 8;
        clb = hunkbytes < 65536 ? 2 : 3;
        hb = ecc_bytes + clb;
        base_len = frames * kSectorSize;
        sub_len = frames * kSubcodeSize;
        cd_dict = lzma_dict(base_len);
        plain_dict = lzma_dict(hunkbytes);
        fbs = flac_blocksize(hunkbytes);
        cbs = cdfl_blocksize(base_len);
    }
    [[nodiscard]] bool handles_any() const {
        return std::any_of(kind.begin(), kind.end(), [](const int k) { return k != kOther; });
    }
    [[nodiscard]] int kind_of(const uint8_t type) const { return type == kTypeNone ? kNone : type < 4 ? kind[type] : kOther; }
};

// a hunk split the way its codec sees it: the whole hunk, or a cd hunk's sector data, ecc map and subcode
struct Parts {
    bytes raw, base, sub, ecc;
    size_t old_base_len = 0, old_sub_len = 0;
    const uint8_t* old_sub = nullptr;
};

void split_frames(const Layout& l, const uint8_t* src, Parts& p) {
    p.base.resize(l.base_len);
    p.sub.resize(l.sub_len);
    for (uint32_t f = 0; f < l.frames; ++f) {
        std::memcpy(&p.base[f * kSectorSize], src + f * kFrameSize, kSectorSize);
        std::memcpy(&p.sub[f * kSubcodeSize], src + f * kFrameSize + kSectorSize, kSubcodeSize);
    }
}

bool decode_parts(const Layout& l, const int kind, const uint8_t* src, const uint32_t len, Parts& p) {
    p.ecc.assign(l.ecc_bytes, 0);
    switch (kind) {
        case kLzma: return lzma_decode(src, len, p.raw, l.hunkbytes, l.plain_dict);
        case kZlib: return inflate_exact(src, len, p.raw, l.hunkbytes);
        case kHuff: return huff_decode(src, len, p.raw, l.hunkbytes);
        case kFlac:
            return len > 1 && (src[0] == 'L' || src[0] == 'B') && flac_decode(src + 1, len - 1, p.raw, l.hunkbytes, l.fbs, src[0] == 'B', nullptr);
        case kCdlz: case kCdzl: {
            if (len < l.hb) return false;
            const auto cb = static_cast<uint32_t>(read_be(src + l.ecc_bytes, static_cast<int>(l.clb)));
            if (l.hb + static_cast<uint64_t>(cb) > len) return false;
            p.ecc.assign(src, src + l.ecc_bytes);
            const bool ok = kind == kCdlz ? lzma_decode(src + l.hb, cb, p.base, l.base_len, l.cd_dict) : inflate_exact(src + l.hb, cb, p.base, l.base_len);
            p.old_base_len = cb;
            p.old_sub = src + l.hb + cb;
            p.old_sub_len = len - l.hb - cb;
            return ok && inflate_exact(p.old_sub, p.old_sub_len, p.sub, l.sub_len);
        }
        case kCdfl: {
            size_t used = 0;
            if (!flac_decode(src, len, p.base, l.base_len, l.cbs, true, &used) || used > len) return false;
            p.old_base_len = used;
            p.old_sub = src + used;
            p.old_sub_len = len - used;
            return inflate_exact(p.old_sub, p.old_sub_len, p.sub, l.sub_len);
        }
        case kAvhu: return avhu::decode(src, len, l.hunkbytes, p.raw);
        case kNone:
            if (l.cd) split_frames(l, src, p);
            else p.raw.assign(src, src + l.hunkbytes);
            return true;
        default: return false;
    }
}

// the hunk as chdman hands it out: frames reassembled, sync header and ecc put back where the ecc map says
bytes assemble(const Layout& l, const Parts& p) {
    if (!l.cd) return p.raw;
    bytes out(l.hunkbytes);
    for (uint32_t f = 0; f < l.frames; ++f) {
        uint8_t* sector = &out[f * kFrameSize];
        std::memcpy(sector, &p.base[f * kSectorSize], kSectorSize);
        std::memcpy(sector + kSectorSize, &p.sub[f * kSubcodeSize], kSubcodeSize);
        if (p.ecc[f / 8] & (1u << (f % 8))) {
            std::memcpy(sector, kSyncHeader, sizeof kSyncHeader);
            ecc().generate(sector);
        }
    }
    return out;
}

bool decode_hunk(const Layout& l, const int kind, const uint8_t* src, const uint32_t len, bytes& out) {
    if (kind == kNone) { out.assign(src, src + l.hunkbytes); return true; }
    Parts p;
    if (!decode_parts(l, kind, src, len, p)) return false;
    out = assemble(l, p);
    return true;
}

// what chdman's cd compressor does to raw sectors: drop sync and ecc where they can be regenerated
void clear_ecc(const Layout& l, bytes& base, bytes& map) {
    map.assign(l.ecc_bytes, 0);
    for (uint32_t f = 0; f < l.frames; ++f) {
        uint8_t* sector = &base[f * kSectorSize];
        if (std::memcmp(sector, kSyncHeader, sizeof kSyncHeader) != 0 || !ecc().verify(sector)) continue;
        map[f / 8] |= static_cast<uint8_t>(1u << (f % 8));
        std::memset(sector, 0, sizeof kSyncHeader);
        std::memset(sector + 0x81c, 0, 2 * 86);
        std::memset(sector + 0x8c8, 0, 2 * 52);
    }
}

struct HunkResult {
    bytes data;  // empty: the hunk keeps its bytes
    int kind = kOther;
};

struct Counters {
    std::atomic<uint64_t> failures{0}, rewritten{0}, saved{0};
};

HunkResult recompress_hunk(const Layout& l, const int sk, const uint8_t* src, const uint32_t len, const uint16_t crc, const unsigned iterations,
                           Counters& count) {
    Parts p;
    if (!decode_parts(l, sk, src, len, p)) throw Damaged("a hunk doesn't decode");
    if (const bytes whole = assemble(l, p); crc16(whole.data(), whole.size()) != crc) throw Damaged("a hunk doesn't match its crc");
    HunkResult r;
    size_t best = len;
    auto take = [&](const int k, bytes&& o) {
        if (o.size() < best) { best = o.size(); r.kind = k; r.data = std::move(o); }
    };
    bytes chk;
    if (sk == kAvhu) {
        bytes av = avhu::recompress(src, len, p.raw);
        if (av.size() < best) {
            if (!avhu::decode(av.data(), av.size(), l.hunkbytes, chk) || chk != p.raw) ++count.failures;
            else take(kAvhu, std::move(av));
        }
    } else if (!l.cd) {
        if (l.slot[kLzma] >= 0) {
            bytes lz = lzma_best(p.raw, l.plain_dict);
            if (!lzma_decode(lz.data(), lz.size(), chk, p.raw.size(), l.plain_dict) || chk != p.raw) ++count.failures;
            else take(kLzma, std::move(lz));
        }
        if (l.slot[kZlib] >= 0) {
            bytes d = deflate_best(p.raw, best, sk == kZlib, iterations, count.failures);
            if (!d.empty()) take(kZlib, std::move(d));
        }
        if (l.slot[kFlac] >= 0) {
            // a quick level 5 tells whether flac could come close, except for hunks that are flac already
            const bool go = sk == kFlac || static_cast<double>(std::min(flac_encode(p.raw, l.fbs, false, false).size(),
                                                                       flac_encode(p.raw, l.fbs, true, false).size()) + 1) <
                                               1.06 * static_cast<double>(best);
            for (const bool big : {false, true}) {
                if (!go) break;
                bytes fl = flac_encode(p.raw, l.fbs, big, true);
                if (!flac_decode(fl.data(), fl.size(), chk, p.raw.size(), l.fbs, big, nullptr) || chk != p.raw) { ++count.failures; continue; }
                fl.insert(fl.begin(), static_cast<uint8_t>(big ? 'B' : 'L'));
                take(kFlac, std::move(fl));
            }
        }
    } else {
        bytes sub = ZopfliCompressor::compress(p.sub, iterations, ZopfliFormat::DEFLATE);
        if (sub.empty() || !inflate_exact(sub.data(), sub.size(), chk, p.sub.size()) || chk != p.sub) { ++count.failures; sub.clear(); }
        if (p.old_sub && (sub.empty() || p.old_sub_len <= sub.size())) sub.assign(p.old_sub, p.old_sub + p.old_sub_len);
        if (sub.empty()) {
            sub.resize(libdeflate_deflate_compress_bound(deflate_coders().c, p.sub.size()));
            sub.resize(libdeflate_deflate_compress(deflate_coders().c, p.sub.data(), p.sub.size(), sub.data(), sub.size()));
            if (sub.empty() || !inflate_exact(sub.data(), sub.size(), chk, p.sub.size()) || chk != p.sub) { ++count.failures; return r; }
        }
        // sector data for cdlz/cdzl: as decoded, or raw sectors with what can be regenerated dropped
        const bool raw_base = sk == kCdfl || sk == kNone;
        bytes lz_base = p.base, lz_map = p.ecc;
        if (raw_base) clear_ecc(l, lz_base, lz_map);
        const bool zero_map = std::all_of(p.ecc.begin(), p.ecc.end(), [](const uint8_t b) { return b == 0; });
        int base_kind = -1;
        bytes base_out, base_map;
        auto cost = [&](const int k, const size_t n) { return n + (k == kCdfl ? 0 : l.hb); };
        auto take_base = [&](const int k, bytes&& o, const bytes& map) {
            if (base_kind < 0 || cost(k, o.size()) < cost(base_kind, base_out.size())) { base_kind = k; base_out = std::move(o); base_map = map; }
        };
        if (sk == kCdlz || sk == kCdzl) take_base(sk, bytes(src + l.hb, src + l.hb + p.old_base_len), p.ecc);
        if (sk == kCdfl) take_base(sk, bytes(src, src + p.old_base_len), p.ecc);
        if (l.slot[kCdlz] >= 0) {
            bytes lz = lzma_best(lz_base, l.cd_dict);
            if (!lzma_decode(lz.data(), lz.size(), chk, lz_base.size(), l.cd_dict) || chk != lz_base) ++count.failures;
            else take_base(kCdlz, std::move(lz), lz_map);
        }
        if (l.slot[kCdzl] >= 0) {
            const size_t so_far = base_kind < 0 ? lz_base.size() : cost(base_kind, base_out.size()) - l.hb;
            bytes d = deflate_best(lz_base, so_far, sk == kCdzl, iterations, count.failures);
            if (!d.empty()) take_base(kCdzl, std::move(d), lz_map);
        }
        // flac needs the raw sectors: only where no ecc was dropped
        if (l.slot[kCdfl] >= 0 && zero_map) {
            const bool go = sk == kCdfl || base_kind < 0 ||
                            static_cast<double>(flac_encode(p.base, l.cbs, true, false).size()) < 1.06 * static_cast<double>(cost(base_kind, base_out.size()));
            if (go) {
                bytes fl = flac_encode(p.base, l.cbs, true, true);
                size_t used = 0;
                if (!flac_decode(fl.data(), fl.size(), chk, p.base.size(), l.cbs, true, &used) || chk != p.base || used != fl.size()) ++count.failures;
                else take_base(kCdfl, std::move(fl), p.ecc);
            }
        }
        if (base_kind < 0) return r;
        bytes o;
        if (base_kind != kCdfl) {
            o.assign(base_map.begin(), base_map.end());
            o.resize(l.hb);
            write_be(&o[l.ecc_bytes], base_out.size(), static_cast<int>(l.clb));
        }
        o.insert(o.end(), base_out.begin(), base_out.end());
        o.insert(o.end(), sub.begin(), sub.end());
        take(base_kind, std::move(o));
    }
    if (!r.data.empty()) { ++count.rewritten; count.saved += len - r.data.size(); }
    return r;
}

struct Image {
    std::ifstream in;
    uint64_t size = 0;
    uint8_t header[kHeaderSize] = {};
    std::unique_ptr<Layout> layout;
    Map map;
    uint64_t mapoffset = 0;

    void read_at(const uint64_t off, uint8_t* dst, const size_t n) {
        in.clear();
        in.seekg(static_cast<std::streamoff>(off));
        in.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(n));
        if (static_cast<size_t>(in.gcount()) != n) throw Damaged("file cut off");
    }
};

// opens a chd and reads its header and map; an empty string means it can be rewritten, otherwise why not
std::string open_image(const fs::path& path, Image& img) {
    img.in.open(path, std::ios::binary);
    if (!img.in) throw std::runtime_error("cannot open " + path.string());
    img.size = fs::file_size(path);
    if (img.size < kHeaderSize) throw Damaged("not a chd file");
    img.read_at(0, img.header, kHeaderSize);
    if (std::memcmp(img.header, "MComprHD", 8) != 0) throw Damaged("not a chd file");
    if (read_be(img.header + 12, 4) != 5) return "only chd v5 is recompressed";
    img.layout = std::make_unique<Layout>(img.header);
    img.mapoffset = read_be(img.header + 40, 8);
    if (img.mapoffset < kHeaderSize || img.mapoffset + 16 > img.size) throw Damaged("bad map offset");
    uint8_t mh[16];
    img.read_at(img.mapoffset, mh, 16);
    const uint64_t mapbytes = read_be(mh, 4);
    if (img.mapoffset + 16 + mapbytes > img.size) throw Damaged("map cut off");
    bytes m(16 + mapbytes);
    img.read_at(img.mapoffset, m.data(), m.size());
    const Layout& l = *img.layout;
    img.map = parse_map(m.data(), m.size(), l.hunks, l.hunkbytes, l.unitbytes);
    if (!img.map.crc_ok) throw Damaged("map crc mismatch");
    if (img.map.data_end > img.mapoffset || img.map.firstoffs < kHeaderSize) throw Damaged("hunks overlap the map");
    for (uint32_t i = 0; i < l.hunks; ++i)
        if (img.map.type[i] == kTypeSelf && img.map.offset[i] >= l.hunks) throw Damaged("bad hunk reference");
    if (img.map.data_end != img.mapoffset || img.mapoffset + 16 + mapbytes != img.size) return "data after the hunks or the map";
    for (uint64_t off = read_be(img.header + 48, 8), steps = 0; off; ++steps) {
        uint8_t meta[16];
        if (steps > 100000 || off + 16 > img.size) throw Damaged("bad metadata chain");
        img.read_at(off, meta, 16);
        if (off + 16 + read_be(meta + 5, 3) > img.map.firstoffs) return "metadata after the hunks";
        off = read_be(meta + 8, 8);
    }
    if (!l.handles_any()) return "no codec chisel handles";
    return {};
}

// the stored bytes of hunks [first, first + n), read in file order
std::vector<bytes> read_hunks(Image& img, const uint32_t first, const uint32_t n) {
    std::vector<bytes> out(n);
    for (uint32_t k = 0; k < n; ++k) {
        const uint32_t i = first + k;
        if (img.map.type[i] > kTypeNone) continue;
        out[k].resize(img.map.length[i]);
        img.read_at(img.map.offset[i], out[k].data(), out[k].size());
    }
    return out;
}

// hunks per batch, so that a multi-gigabyte image never sits in memory at once
uint32_t batch_size(const uint32_t hunkbytes) {
    return std::max<uint32_t>(1, (64u << 20) / std::max<uint32_t>(hunkbytes, 1));
}

} // namespace chd_detail

void ChdProcessor::recompress(const fs::path& input_path, const fs::path& output_path, const ProcessingOptions& options) {
    using namespace chd_detail;
    Logger::log(LogLevel::Info, "Recompressing CHD hunks: " + input_path.string(), get_name());
    Image img;
    try {
        if (const std::string why = open_image(input_path, img); !why.empty()) {
            Logger::log(LogLevel::Info, why + ", left as is: " + input_path.filename().string(), get_name());
            fs::copy_file(input_path, output_path, fs::copy_options::overwrite_existing);
            return;
        }
    } catch (const Damaged& e) {
        Logger::log(LogLevel::Warning, "Damaged CHD (" + std::string(e.what()) + "), left as is: " + input_path.filename().string(), get_name());
        fs::copy_file(input_path, output_path, fs::copy_options::overwrite_existing);
        return;
    }
    const Layout& l = *img.layout;
    const Map& map = img.map;
    const auto iterations = static_cast<unsigned>(options.iterations);

    std::vector<uint8_t> newtype = map.type;
    std::vector<uint32_t> newlen(l.hunks, 0);
    std::vector<uint64_t> newoff(l.hunks, 0);
    Counters count;
    {
        std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("cannot create " + output_path.string());
        bytes head(map.firstoffs);
        img.read_at(0, head.data(), head.size());
        out.write(reinterpret_cast<const char*>(head.data()), static_cast<std::streamsize>(head.size()));
        uint64_t cur = map.firstoffs;
        const uint32_t step = batch_size(l.hunkbytes);
        try {
            for (uint32_t first = 0; first < l.hunks; first += step) {
                check_stop();
                const uint32_t n = std::min(step, l.hunks - first);
                const std::vector<bytes> stored = read_hunks(img, first, n);
                std::vector<HunkResult> results(n);
                run_parallel(n, [&](const size_t k) {
                    const uint32_t i = first + static_cast<uint32_t>(k);
                    if (map.type[i] > kTypeNone) return;
                    const int sk = l.kind_of(map.type[i]);
                    if (sk == kOther || (sk == kAvhu && avhu::huffman_audio(stored[k].data(), stored[k].size()))) return;
                    results[k] = recompress_hunk(l, sk, stored[k].data(), map.length[i], map.crc[i], iterations, count);
                });
                for (uint32_t k = 0; k < n; ++k) {
                    const uint32_t i = first + k;
                    if (map.type[i] > kTypeNone) { newoff[i] = map.offset[i]; continue; }
                    const bytes& data = results[k].data.empty() ? stored[k] : results[k].data;
                    if (!results[k].data.empty()) newtype[i] = static_cast<uint8_t>(l.slot[static_cast<size_t>(results[k].kind)]);
                    newlen[i] = static_cast<uint32_t>(data.size());
                    newoff[i] = cur;
                    cur += data.size();
                    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
                }
                if (!out) throw std::runtime_error("cannot write " + output_path.string());
            }
        } catch (const Damaged& e) {
            out.close();
            Logger::log(LogLevel::Warning, "Damaged CHD (" + std::string(e.what()) + "), left as is: " + input_path.filename().string(), get_name());
            fs::copy_file(input_path, output_path, fs::copy_options::overwrite_existing);
            return;
        }
        const bytes newmap = encode_map(map, newtype, newlen, newoff, l.hunkbytes, l.unitbytes);
        out.write(reinterpret_cast<const char*>(newmap.data()), static_cast<std::streamsize>(newmap.size()));
        uint8_t mapoffset[8];
        write_be(mapoffset, cur, 8);
        out.seekp(40);
        out.write(reinterpret_cast<const char*>(mapoffset), 8);
        out.close();
        if (!out) throw std::runtime_error("cannot write " + output_path.string());
    }
    if (count.failures) {
        Logger::log(LogLevel::Error, std::to_string(count.failures.load()) + " recompressed hunks didn't decode back and were left out: " +
                    input_path.filename().string(), get_name());
    }

    // read the written map back: every entry must be the one meant
    Image check;
    if (const std::string why = open_image(output_path, check); !why.empty() || check.map.type != newtype || check.map.length != newlen ||
        check.map.offset != newoff || check.map.crc != map.crc) {
        throw std::runtime_error("rewritten CHD map doesn't read back: " + output_path.string());
    }
    Logger::log(LogLevel::Info, std::to_string(count.rewritten.load()) + " of " + std::to_string(l.hunks) + " hunks rewritten, " +
                std::to_string(count.saved.load()) + " bytes saved in hunks: " + input_path.filename().string(), get_name());
}

bool ChdProcessor::raw_equal(const fs::path& a, const fs::path& b) const {
    using namespace chd_detail;
    try {
        Image ia, ib;
        // a file chisel doesn't rewrite equals only an identical copy
        try {
            if (!open_image(a, ia).empty() || !open_image(b, ib).empty()) return same_file_content(a, b);
        } catch (const Damaged&) {
            return same_file_content(a, b);
        }
        // headers equal but for the map offset, then metadata and hunk references
        uint8_t ha[kHeaderSize], hb[kHeaderSize];
        std::memcpy(ha, ia.header, kHeaderSize);
        std::memcpy(hb, ib.header, kHeaderSize);
        std::memset(ha + 40, 0, 8);
        std::memset(hb + 40, 0, 8);
        if (std::memcmp(ha, hb, kHeaderSize) != 0 || ia.map.firstoffs != ib.map.firstoffs || ia.map.crc != ib.map.crc) return false;
        bytes ma(ia.map.firstoffs - kHeaderSize), mb(ma.size());
        ia.read_at(kHeaderSize, ma.data(), ma.size());
        ib.read_at(kHeaderSize, mb.data(), mb.size());
        if (ma != mb) return false;
        const Layout& la = *ia.layout;
        const Layout& lb = *ib.layout;
        for (uint32_t i = 0; i < la.hunks; ++i) {
            const bool ra = ia.map.type[i] > kTypeNone, rb = ib.map.type[i] > kTypeNone;
            if (ra != rb || (ra && (ia.map.type[i] != ib.map.type[i] || ia.map.offset[i] != ib.map.offset[i]))) return false;
        }
        std::atomic<bool> equal{true};
        const uint32_t step = batch_size(la.hunkbytes);
        for (uint32_t first = 0; first < la.hunks && equal; first += step) {
            check_stop();
            const uint32_t n = std::min(step, la.hunks - first);
            const std::vector<bytes> sa = read_hunks(ia, first, n), sb = read_hunks(ib, first, n);
            run_parallel(n, [&](const size_t k) {
                const uint32_t i = first + static_cast<uint32_t>(k);
                if (ia.map.type[i] > kTypeNone || !equal) return;
                if (ia.map.type[i] == ib.map.type[i] && sa[k] == sb[k]) return;
                const int ka = la.kind_of(ia.map.type[i]), kb = lb.kind_of(ib.map.type[i]);
                if (ka == kOther || kb == kOther) {
                    equal = false;
                    return;
                }
                bytes da, db;
                if (!decode_hunk(la, ka, sa[k].data(), ia.map.length[i], da) || !decode_hunk(lb, kb, sb[k].data(), ib.map.length[i], db) ||
                    da != db || crc16(db.data(), db.size()) != ib.map.crc[i]) {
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
