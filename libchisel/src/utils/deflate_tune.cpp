//
// Created by Giuseppe Francione on 25/12/26.
//

#include "deflate_tune.hpp"
#include "../../include/thread_pool.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <unordered_map>
#include <utility>

/**
 * @file deflate_tune.cpp
 * @brief Second look at a finished DEFLATE stream.
 *
 * No new matches are searched for: the distances an encoder chose are followed as far as they go in both directions,
 * and the cheapest path through them is taken with the prices of the codes that the block ends up with. Then
 * neighbouring blocks are joined, split and their borders moved while that makes the whole smaller.
 */

namespace chisel {

namespace {

constexpr std::array<uint16_t, 29> kLenBase = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::array<uint8_t, 29> kLenExtra = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr std::array<uint16_t, 30> kDistBase = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr std::array<uint8_t, 30> kDistExtra = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
constexpr std::array<uint8_t, 19> kOrder = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
constexpr size_t kLits = 286, kDists = 30, kEnd = 256;
constexpr size_t kMaxMatch = 258;

constexpr auto kLenSymbol = [] {
    std::array<uint8_t, kMaxMatch + 1> t{};
    for (size_t s = 0; s < kLenBase.size(); ++s) {
        for (size_t l = kLenBase[s]; l <= kMaxMatch && (s + 1 == kLenBase.size() || l < kLenBase[s + 1]); ++l) t[l] = static_cast<uint8_t>(s);
    }
    return t;
}();

size_t dist_symbol(const uint32_t d) {
    if (d < 5) return d - 1;
    const auto top = static_cast<unsigned>(std::bit_width(d - 1)) - 1;
    return 2 * top + (((d - 1) >> (top - 1)) & 1);
}

// a literal has no length; its value is in the content
struct Token {
    uint16_t length = 0;
    // minus one, so that 32768 fits
    uint16_t dist = 0;
    [[nodiscard]] size_t size() const { return length ? length : 1; }
};

struct Counts {
    std::array<uint32_t, kLits> lit{};
    std::array<uint32_t, kDists> dist{};
    uint64_t extra = 0;

    void add(const Token& t, const uint8_t c, const int n) {
        if (!t.length) {
            lit[c] += static_cast<uint32_t>(n);
            return;
        }
        const size_t l = kLenSymbol[t.length], d = dist_symbol(uint32_t{t.dist} + 1);
        lit[kEnd + 1 + l] += static_cast<uint32_t>(n);
        dist[d] += static_cast<uint32_t>(n);
        extra += static_cast<uint64_t>(static_cast<int64_t>(n) * (kLenExtra[l] + kDistExtra[d]));
    }
    void add(const Counts& o) {
        for (size_t i = 0; i < kLits; ++i) lit[i] += o.lit[i];
        for (size_t i = 0; i < kDists; ++i) dist[i] += o.dist[i];
        extra += o.extra;
    }
    void remove(const Counts& o) {
        for (size_t i = 0; i < kLits; ++i) lit[i] -= o.lit[i];
        for (size_t i = 0; i < kDists; ++i) dist[i] -= o.dist[i];
        extra -= o.extra;
    }
};

struct Lengths {
    std::array<uint8_t, kLits> lit{};
    std::array<uint8_t, kDists> dist{};
};

// what a run-length parse of the code lengths is made of: a symbol of the code length code and its extra bits
struct Run {
    uint8_t symbol = 0, extra = 0;
};

struct Header {
    std::vector<Run> runs;
    std::array<uint8_t, 19> code{};
    size_t lits = 0, dists = 0, codes = 0;
    uint64_t bits = 0;
};

// optimal lengths of at most limit bits
template <size_t N>
void code_lengths(const std::array<uint32_t, N>& counts, const int limit, std::array<uint8_t, N>& out) {
    out.fill(0);
    std::array<std::pair<uint32_t, uint16_t>, N> leaf;
    size_t n = 0;
    for (size_t i = 0; i < N; ++i) {
        if (counts[i]) leaf[n++] = {counts[i], static_cast<uint16_t>(i)};
    }
    if (n == 0) return;
    if (n == 1) {
        out[leaf[0].second] = 1;
        return;
    }
    std::sort(leaf.begin(), leaf.begin() + static_cast<std::ptrdiff_t>(n));
    // huffman with two queues, the internal nodes come out in order
    std::array<uint64_t, 2 * N> weight;
    std::array<uint16_t, 2 * N> parent;
    for (size_t i = 0; i < n; ++i) weight[i] = leaf[i].first;
    size_t a = 0, b = n, end = n;
    while (end < 2 * n - 1) {
        uint64_t w = 0;
        for (int k = 0; k < 2; ++k) {
            const size_t pick = a < n && (b >= end || weight[a] <= weight[b]) ? a++ : b++;
            w += weight[pick];
            parent[pick] = static_cast<uint16_t>(end);
        }
        weight[end++] = w;
    }
    std::array<uint8_t, 2 * N> depth;
    depth[end - 1] = 0;
    int deepest = 0;
    for (size_t i = end - 1; i-- > 0;) {
        depth[i] = static_cast<uint8_t>(std::min(depth[parent[i]] + 1, 255));
        if (i < n) deepest = std::max<int>(deepest, depth[i]);
    }
    if (deepest <= limit) {
        for (size_t i = 0; i < n; ++i) out[leaf[i].second] = depth[i];
        return;
    }
    // package merge: which of the packages of each level are leaves is all it needs to keep
    std::vector<std::vector<bool>> is_leaf(static_cast<size_t>(limit));
    std::vector<uint64_t> level;
    for (int k = 0; k < limit; ++k) {
        std::vector<uint64_t> merged;
        size_t i = 0, j = 0;
        const size_t pairs = level.size() / 2;
        while (i < n || j < pairs) {
            const bool take = i < n && (j >= pairs || leaf[i].first <= level[2 * j] + level[2 * j + 1]);
            is_leaf[static_cast<size_t>(k)].push_back(take);
            merged.push_back(take ? leaf[i].first : level[2 * j] + level[2 * j + 1]);
            take ? ++i : ++j;
        }
        level = std::move(merged);
    }
    size_t used = 2 * n - 2;
    for (int k = limit; k-- > 0;) {
        size_t leaves = 0;
        for (size_t i = 0; i < used; ++i) leaves += is_leaf[static_cast<size_t>(k)][i];
        for (size_t i = 0; i < leaves; ++i) ++out[leaf[i].second];
        used = 2 * (used - leaves);
    }
}

constexpr std::array<uint8_t, 19> kRunExtra = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 3, 7};

// the cheapest header for these lengths: the run-length parse and its code are improved in turns
Header make_header(const Lengths& len, const int rounds) {
    Header best;
    best.lits = kLits;
    while (best.lits > kEnd + 1 && !len.lit[best.lits - 1]) --best.lits;
    best.dists = kDists;
    while (best.dists > 1 && !len.dist[best.dists - 1]) --best.dists;
    std::array<uint8_t, kLits + kDists> all;
    const size_t n = best.lits + best.dists;
    std::copy_n(len.lit.begin(), best.lits, all.begin());
    std::copy_n(len.dist.begin(), best.dists, all.begin() + static_cast<std::ptrdiff_t>(best.lits));
    // how many equal lengths begin at each place
    std::array<uint16_t, kLits + kDists + 1> same{};
    for (size_t i = n; i-- > 0;) same[i] = static_cast<uint16_t>(i + 1 < n && all[i + 1] == all[i] ? same[i + 1] + 1 : 1);

    best.bits = std::numeric_limits<uint64_t>::max();
    std::array<uint8_t, 19> price;
    price.fill(4);
    std::array<uint32_t, kLits + kDists + 1> cost;
    std::array<uint16_t, kLits + kDists + 1> step;
    std::array<uint8_t, kLits + kDists + 1> symbol;
    for (int round = 0; round < rounds; ++round) {
        cost.fill(std::numeric_limits<uint32_t>::max());
        cost[0] = 0;
        for (size_t i = 0; i < n; ++i) {
            auto go = [&](const size_t k, const uint8_t s) {
                const uint32_t c = cost[i] + price[s] + kRunExtra[s];
                if (c < cost[i + k]) {
                    cost[i + k] = c;
                    step[i + k] = static_cast<uint16_t>(k);
                    symbol[i + k] = s;
                }
            };
            go(1, all[i]);
            if (all[i] == 0) {
                for (size_t k = 3; k <= std::min<size_t>(same[i], 10); ++k) go(k, 17);
                // they all cost the same: a shorter one only helps what's left of the run
                const size_t longest = std::min<size_t>(same[i], 138);
                for (size_t k = longest > 22 ? longest - 11 : 11; k <= longest; ++k) go(k, 18);
            }
            if (i && all[i] == all[i - 1]) {
                for (size_t k = 3; k <= std::min<size_t>(same[i], 6); ++k) go(k, 16);
            }
        }
        std::array<uint32_t, 19> counts{};
        Header h{{}, {}, best.lits, best.dists, 19, 14};
        for (size_t i = n; i > 0; i -= step[i]) {
            const uint8_t s = symbol[i];
            ++counts[s];
            h.runs.push_back({s, static_cast<uint8_t>(s < 16 ? 0 : step[i] - (s == 18 ? 11 : 3))});
        }
        std::ranges::reverse(h.runs);
        code_lengths(counts, 7, h.code);
        // readers refuse a code length code with a single symbol
        if (std::ranges::count_if(h.code, [](const uint8_t l) { return l != 0; }) == 1) h.code[h.code[0] ? 1 : 0] = 1;
        while (h.codes > 4 && !h.code[kOrder[h.codes - 1]]) --h.codes;
        h.bits += 3 * h.codes;
        for (size_t s = 0; s < 19; ++s) h.bits += uint64_t{counts[s]} * (h.code[s] + kRunExtra[s]);
        const bool better = h.bits < best.bits;
        for (size_t s = 0; s < 19; ++s) price[s] = h.code[s] ? h.code[s] : 7;
        if (better) best = std::move(h);
        else if (round > 1) break;
    }
    return best;
}

// old readers want two distance codes
void two_distances(Lengths& len) {
    const auto used = std::ranges::count_if(len.dist, [](const uint8_t l) { return l != 0; });
    if (used == 0) len.dist[0] = len.dist[1] = 1;
    else if (used == 1) len.dist[len.dist[0] ? 1 : 0] = 1;
}

uint64_t body_bits(const Counts& c, const Lengths& len) {
    uint64_t bits = c.extra;
    for (size_t i = 0; i < kLits; ++i) bits += uint64_t{c.lit[i]} * len.lit[i];
    for (size_t i = 0; i < kDists; ++i) bits += uint64_t{c.dist[i]} * len.dist[i];
    return bits;
}

struct Price {
    uint64_t bits = 0;
    Lengths len;
    bool fixed = false;
};

Lengths fixed_lengths() {
    Lengths f;
    for (size_t i = 0; i < kLits; ++i) f.lit[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    f.dist.fill(5);
    return f;
}

// evens out counts that are close to each other, so that their lengths make longer runs
template <size_t N>
std::array<uint32_t, N> smooth(const std::array<uint32_t, N>& counts) {
    std::array<uint32_t, N> out = counts;
    size_t begin = 0;
    uint64_t sum = 0;
    auto close = [&](const size_t end) {
        if (end - begin >= 4 && sum) {
            const auto mean = static_cast<uint32_t>(std::max<uint64_t>(1, (sum + (end - begin) / 2) / (end - begin)));
            // a symbol that's used must keep a code
            for (size_t i = begin; i < end; ++i) out[i] = counts[i] || mean > 1 ? mean : 0;
        }
        begin = end;
        sum = 0;
    };
    for (size_t i = 0; i < N; ++i) {
        if (i > begin) {
            const uint64_t mean = sum / (i - begin), c = counts[i];
            if ((c > mean ? c - mean : mean - c) >= 4 || (c == 0) != (mean == 0)) close(i);
        }
        sum += counts[i];
    }
    close(N);
    return out;
}

// the cheapest way to write a block with these counts; careful also tries evened out lengths
Price price(const Counts& c, const bool careful) {
    static const Lengths kFixed = fixed_lengths();
    Price best{3 + body_bits(c, kFixed), kFixed, true};
    auto consider = [&](const std::array<uint32_t, kLits>& lit, const std::array<uint32_t, kDists>& dist) {
        Lengths len;
        code_lengths(lit, 15, len.lit);
        code_lengths(dist, 15, len.dist);
        two_distances(len);
        const uint64_t bits = 3 + body_bits(c, len) + make_header(len, careful ? 8 : 3).bits;
        if (bits < best.bits) best = {bits, len, false};
    };
    consider(c.lit, c.dist);
    if (careful) {
        const auto lit = smooth(c.lit);
        const auto dist = smooth(c.dist);
        consider(lit, dist);
        consider(lit, c.dist);
        consider(c.lit, dist);
    }
    return best;
}

struct Block {
    std::vector<Token> tokens;
    // of the content, history included
    size_t begin = 0, end = 0;
    // stored ones are copied as they are
    bool stored = false;
    // whether other tokens were looked for since it took this shape
    bool improved = false;
    Counts counts;
    Price cost;
};

Counts count(const std::vector<Token>& tokens, const uint8_t* p) {
    Counts c;
    c.lit[kEnd] = 1;
    for (const Token& t : tokens) {
        c.add(t, *p, 1);
        p += t.size();
    }
    return c;
}

class BitReader {
public:
    explicit BitReader(const std::span<const uint8_t> data) : data_(data) {}

    uint32_t peek(const unsigned n) {
        while (held_ < n) {
            bits_ |= uint64_t{at_ < data_.size() ? data_[at_] : uint8_t{0}} << held_;
            ++at_;
            held_ += 8;
        }
        return static_cast<uint32_t>(bits_ & ((uint64_t{1} << n) - 1));
    }
    void skip(const unsigned n) {
        bits_ >>= n;
        held_ -= n;
    }
    uint32_t get(const unsigned n) {
        const uint32_t v = peek(n);
        skip(n);
        return v;
    }
    // back to whole bytes: the place in the data of the next one
    size_t align() {
        skip(held_ % 8);
        at_ -= held_ / 8;
        bits_ = 0;
        held_ = 0;
        return at_;
    }
    void jump(const size_t to) { at_ = to; }
    // the bits read so far, and a place among them to go on from
    [[nodiscard]] uint64_t position() const { return uint64_t{at_} * 8 - held_; }
    void start_at(const uint64_t bit) {
        at_ = static_cast<size_t>(bit / 8);
        bits_ = 0;
        held_ = 0;
        get(static_cast<unsigned>(bit % 8));
    }
    [[nodiscard]] bool past_end() const { return at_ > data_.size() + held_ / 8; }

private:
    std::span<const uint8_t> data_;
    size_t at_ = 0;
    uint64_t bits_ = 0;
    unsigned held_ = 0;
};

class Decoder {
public:
    // false when the lengths aren't those of a code
    bool build(const uint8_t* len, const size_t n) {
        std::array<uint32_t, 17> next{};
        std::array<uint32_t, 16> total{};
        for (size_t i = 0; i < n; ++i) ++total[len[i]];
        total[0] = 0;
        uint32_t code = 0;
        for (size_t l = 1; l < 16; ++l) {
            next[l] = code;
            code = (code + total[l]) << 1;
        }
        if (code > 1u << 16) return false;
        std::ranges::fill(table_, uint16_t{0});
        for (size_t i = 0; i < n; ++i) {
            if (!len[i]) continue;
            uint32_t c = next[len[i]]++, back = 0;
            for (unsigned b = 0; b < len[i]; ++b, c >>= 1) back = back << 1 | (c & 1);
            for (uint32_t at = back; at < table_.size(); at += 1u << len[i]) table_[at] = static_cast<uint16_t>(i << 4 | len[i]);
        }
        return true;
    }
    // the next symbol, or -1
    int get(BitReader& in) const {
        const uint16_t e = table_[in.peek(15)];
        if (!e) return -1;
        in.skip(e & 15);
        return e >> 4;
    }

private:
    std::vector<uint16_t> table_ = std::vector<uint16_t>(size_t{1} << 15);
};

// reads a stream block by block and hands what it finds to a sink
class Reader {
public:
    explicit Reader(const std::span<const uint8_t> stream, const uint64_t bit = 0) : stream_(stream), in_(stream) { in_.start_at(bit); }

    [[nodiscard]] bool last() const { return last_; }
    // whether the last block ends in the last byte
    [[nodiscard]] bool finished() { return in_.align() == stream_.size(); }
    [[nodiscard]] uint64_t position() const { return in_.position(); }

    // false when the stream is damaged or the sink refuses something
    template <class Sink>
    bool block(Sink& sink) {
        last_ = in_.get(1) != 0;
        const uint32_t type = in_.get(2);
        if (type == 0) {
            const size_t at = in_.align();
            if (at > stream_.size() || stream_.size() - at < 4) return false;
            const auto n = static_cast<size_t>(stream_[at] | stream_[at + 1] << 8);
            if ((stream_[at + 2] | stream_[at + 3] << 8) != (~n & 0xffff) || stream_.size() - at - 4 < n) return false;
            in_.jump(at + 4 + n);
            return sink.stored(stream_.subspan(at + 4, n));
        }
        std::array<uint8_t, 320> len{};
        size_t nl = 288, nd = 30;
        if (type == 1) {
            for (size_t i = 0; i < 288; ++i) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            std::fill_n(len.begin() + 288, 30, uint8_t{5});
        } else if (type == 2) {
            nl = in_.get(5) + 257;
            nd = in_.get(5) + 1;
            const size_t nc = in_.get(4) + 4;
            if (nl > kLits || nd > kDists) return false;
            std::array<uint8_t, 19> code{};
            for (size_t i = 0; i < nc; ++i) code[kOrder[i]] = static_cast<uint8_t>(in_.get(3));
            if (!lits_.build(code.data(), code.size())) return false;
            for (size_t i = 0; i < nl + nd;) {
                const int s = lits_.get(in_);
                if (s < 0 || in_.past_end()) return false;
                if (s < 16) {
                    len[i++] = static_cast<uint8_t>(s);
                    continue;
                }
                if (s == 16 && i == 0) return false;
                const uint8_t v = s == 16 ? len[i - 1] : 0;
                const size_t n = s == 16 ? 3 + in_.get(2) : s == 17 ? 3 + in_.get(3) : 11 + in_.get(7);
                if (n > nl + nd - i) return false;
                std::fill_n(len.begin() + static_cast<std::ptrdiff_t>(i), n, v);
                i += n;
            }
        } else {
            return false;
        }
        if (!lits_.build(len.data(), nl) || !dists_.build(len.data() + nl, nd)) return false;
        for (;;) {
            const int s = lits_.get(in_);
            if (s < 0 || in_.past_end()) return false;
            if (s == static_cast<int>(kEnd)) return true;
            if (s < static_cast<int>(kEnd)) {
                if (!sink.literal(static_cast<uint8_t>(s))) return false;
                continue;
            }
            const auto l = static_cast<size_t>(s) - kEnd - 1;
            if (l >= kLenBase.size()) return false;
            const size_t n = kLenBase[l] + in_.get(kLenExtra[l]);
            const int d = dists_.get(in_);
            if (d < 0 || d >= static_cast<int>(kDists)) return false;
            const size_t back = kDistBase[static_cast<size_t>(d)] + in_.get(kDistExtra[static_cast<size_t>(d)]);
            if (in_.past_end() || !sink.match(n, back)) return false;
        }
    }

private:
    std::span<const uint8_t> stream_;
    BitReader in_;
    Decoder lits_, dists_;
    bool last_ = false;
};

// keeps the content and the tokens of a block
struct Collect {
    std::vector<uint8_t>& content;
    Block& block;

    bool stored(const std::span<const uint8_t> data) {
        content.insert(content.end(), data.begin(), data.end());
        block.stored = true;
        return true;
    }
    bool literal(const uint8_t c) {
        content.push_back(c);
        block.tokens.push_back({});
        return true;
    }
    bool match(const size_t n, const size_t back) {
        const size_t at = content.size();
        if (back > at) return false;
        block.tokens.push_back({static_cast<uint16_t>(n), static_cast<uint16_t>(back - 1)});
        content.resize(at + n);
        uint8_t* p = content.data() + at;
        const uint8_t* from = p - back;
        for (size_t i = 0; i < n; ++i) p[i] = from[i];
        return true;
    }
};

// holds a stream against the content it should have
struct Compare {
    const std::vector<uint8_t>& content;
    size_t at;

    bool stored(const std::span<const uint8_t> data) {
        if (content.size() - at < data.size() || !std::equal(data.begin(), data.end(), content.begin() + static_cast<std::ptrdiff_t>(at))) return false;
        at += data.size();
        return true;
    }
    bool literal(const uint8_t c) { return at < content.size() && content[at++] == c; }
    bool match(const size_t n, const size_t back) {
        if (back > at || content.size() - at < n) return false;
        for (const size_t end = at + n; at < end; ++at) {
            if (content[at] != content[at - back]) return false;
        }
        return true;
    }
};

// prices in 1/256 of a bit
struct Costs {
    std::array<uint32_t, 256> lit;
    std::array<uint32_t, kMaxMatch + 1> len;
    std::array<uint32_t, kDists> dist;
};

// with the lengths of the block's own codes, or what the counts alone would cost
Costs costs_of(const Counts& c, const Lengths* len) {
    auto bits = [](const uint64_t n, const uint64_t total) {
        return static_cast<uint32_t>(256.0 * std::log2(static_cast<double>(total) / (n ? static_cast<double>(n) : 0.5)) + 0.5);
    };
    uint64_t lits = 0, dists = 0;
    for (const uint32_t n : c.lit) lits += n;
    for (const uint32_t n : c.dist) dists += n;
    // a symbol without a code would need one, and room in the header
    auto of_code = [](const uint8_t l) { return l ? uint32_t{l} * 256 : uint32_t{18} * 256; };
    auto lit = [&](const size_t s) { return len ? of_code(len->lit[s]) : bits(c.lit[s], lits + 1); };
    Costs o;
    for (size_t i = 0; i < 256; ++i) o.lit[i] = lit(i);
    for (size_t l = 0; l <= kMaxMatch; ++l) o.len[l] = l < 3 ? 0 : lit(kEnd + 1 + kLenSymbol[l]) + uint32_t{kLenExtra[kLenSymbol[l]]} * 256;
    for (size_t d = 0; d < kDists; ++d) o.dist[d] = (len ? of_code(len->dist[d]) : bits(c.dist[d], dists + 1)) + uint32_t{kDistExtra[d]} * 256;
    return o;
}

// a stretch of the block that repeats what lies dist bytes before it
struct Reach {
    size_t begin, end;
    uint32_t dist;
    uint8_t symbol;
};

// every distance of the block's matches, as far as it holds
std::vector<Reach> reaches(const Block& b, const uint8_t* content) {
    std::vector<Reach> out;
    std::unordered_map<uint32_t, size_t> last;
    size_t at = b.begin;
    // runs hold for every distance: a damaged or odd stream must not cost the square of its size
    size_t budget = 64 * (b.end - b.begin) + 65536;
    for (const Token& t : b.tokens) {
        if (t.length) {
            const uint32_t d = uint32_t{t.dist} + 1;
            const auto [it, added] = last.try_emplace(d, 0);
            if (added || out[it->second].end < at + t.length) {
                size_t begin = at, end = at + t.length;
                while (budget && begin > b.begin && begin > d && content[begin - 1] == content[begin - 1 - d]) --begin, --budget;
                while (budget && end < b.end && content[end] == content[end - d]) ++end, --budget;
                it->second = out.size();
                out.push_back({begin, end, d, static_cast<uint8_t>(dist_symbol(d))});
            }
        }
        at += t.size();
    }
    std::ranges::sort(out, {}, &Reach::begin);
    return out;
}

// the cheapest tokens for the block at these prices
std::vector<Token> parse(const Block& b, const uint8_t* content, const std::vector<Reach>& all, const Costs& c) {
    const size_t n = b.end - b.begin;
    // a place in the window holds its cost above the token that leads there, the longest first when they cost the same
    constexpr size_t kWindow = 8192;
    constexpr uint64_t kNever = std::numeric_limits<uint64_t>::max();
    std::array<uint64_t, kMaxMatch + 1> length;
    for (size_t l = 0; l <= kMaxMatch; ++l) length[l] = uint64_t{c.len[l]} << 32 | (kMaxMatch - l) << 16;
    std::vector<uint64_t> window(kWindow + kMaxMatch + 1, kNever);
    std::vector<Token> from(n + 1);
    window[0] = 0;
    uint64_t* w = window.data();
    // the ones that go furthest first, each cheaper than those before it
    std::vector<Reach> active;
    size_t next = 0;
    for (size_t i = 0;; ++i, ++w) {
        if (w == window.data() + kWindow) {
            // a match that jumps over this place may lead further for less
            const uint64_t base = *std::min_element(w, w + kMaxMatch + 1) >> 32 << 32;
            for (size_t k = 0; k <= kMaxMatch; ++k) window[k] = w[k] == kNever ? kNever : w[k] - base;
            std::fill(window.begin() + kMaxMatch + 1, window.end(), kNever);
            w = window.data();
        }
        from[i] = {static_cast<uint16_t>(kMaxMatch - (*w >> 16 & 0xffff)), static_cast<uint16_t>(*w)};
        if (i == n) break;
        const size_t at = b.begin + i;
        const uint64_t here = *w >> 32 << 32;
        w[1] = std::min(w[1], here + (uint64_t{c.lit[content[at]]} << 32 | kMaxMatch << 16));
        while (!active.empty() && active.back().end < at + 3) active.pop_back();
        for (; next < all.size() && all[next].begin <= at; ++next) {
            const Reach& r = all[next];
            if (r.end < at + 3) continue;
            const uint32_t d = c.dist[r.symbol];
            size_t k = active.size();
            while (k > 0 && active[k - 1].end < r.end) --k;
            if (k > 0 && c.dist[active[k - 1].symbol] <= d) continue;
            size_t worse = k;
            while (worse < active.size() && c.dist[active[worse].symbol] >= d) ++worse;
            active.erase(active.begin() + static_cast<std::ptrdiff_t>(k), active.begin() + static_cast<std::ptrdiff_t>(worse));
            active.insert(active.begin() + static_cast<std::ptrdiff_t>(k), r);
        }
        if (active.empty()) continue;
        // in a long run only the longest match is worth a look
        const bool run = active.front().end - at > 2 * kMaxMatch && active.front().begin < at;
        size_t l = 3;
        for (size_t k = active.size(); k-- > 0;) {
            const Reach& r = active[k];
            const uint64_t base = here + (uint64_t{c.dist[r.symbol]} << 32) + (r.dist - 1);
            const size_t longest = std::min(kMaxMatch, r.end - at);
            for (l = run ? std::max(l, longest) : l; l <= longest; ++l) w[l] = std::min(w[l], base + length[l]);
        }
    }
    std::vector<Token> out;
    for (size_t i = n; i > 0; i -= from[i].size()) out.push_back(from[i]);
    std::ranges::reverse(out);
    return out;
}

// takes other tokens for the block while they make it smaller
void improve(Block& b, const uint8_t* content) {
    if (b.stored || b.improved) return;
    b.improved = true;
    const std::vector<Reach> all = reaches(b, content);
    if (all.empty()) return;
    Counts counts = b.counts;
    Lengths len = b.cost.len;
    int idle = 0;
    for (int round = 0; round < 4 && idle < 2; ++round) {
        check_stop();
        // what the counts would cost first, it's less tied to the codes of the moment
        const Costs c = costs_of(counts, round == 0 ? nullptr : &len);
        std::vector<Token> tokens = parse(b, content, all, c);
        counts = count(tokens, content + b.begin);
        const Price p = price(counts, true);
        len = p.len;
        if (p.bits < b.cost.bits) {
            b.tokens = std::move(tokens);
            b.counts = counts;
            b.cost = p;
            idle = 0;
        } else {
            ++idle;
        }
    }
}

// counts up to regular places in a block, so that any part of it can be priced
class Prefix {
public:
    Prefix(const std::vector<Token>& tokens, const uint8_t* p) : tokens_(tokens), start_(p) {
        step_ = std::max<size_t>(64, tokens.size() / 512);
        Counts c;
        size_t at = 0;
        for (size_t i = 0; i <= tokens.size(); ++i) {
            if (i % step_ == 0) {
                sums_.push_back(c);
                places_.push_back(at);
            }
            if (i == tokens.size()) break;
            c.add(tokens[i], p[at], 1);
            at += tokens[i].size();
        }
    }
    // the first n tokens, and how many bytes they are
    [[nodiscard]] std::pair<Counts, size_t> first(const size_t n) const {
        Counts c = sums_[n / step_];
        size_t at = places_[n / step_];
        for (size_t i = n / step_ * step_; i < n; ++i) {
            c.add(tokens_[i], start_[at], 1);
            at += tokens_[i].size();
        }
        return {c, at};
    }

private:
    const std::vector<Token>& tokens_;
    const uint8_t* start_;
    size_t step_ = 1;
    std::vector<Counts> sums_;
    std::vector<size_t> places_;
};

// the best place to cut the tokens in two blocks, and what both cost
std::pair<size_t, uint64_t> best_cut(const Prefix& prefix, const Counts& all, const size_t tokens) {
    auto cost = [&](const size_t n) {
        Counts a = prefix.first(n).first, b = all;
        b.remove(a);
        ++a.lit[kEnd];
        return price(a, false).bits + price(b, false).bits;
    };
    size_t from = 1, to = tokens - 1, best = 0;
    uint64_t bits = std::numeric_limits<uint64_t>::max();
    constexpr size_t kTries = 9;
    while (to - from > kTries) {
        size_t pick = 0;
        std::array<size_t, kTries> place;
        uint64_t least = std::numeric_limits<uint64_t>::max();
        for (size_t i = 0; i < kTries; ++i) {
            place[i] = from + (i + 1) * ((to - from) / (kTries + 1));
            if (const uint64_t c = cost(place[i]); c < least) {
                least = c;
                pick = i;
            }
        }
        if (least >= bits) break;
        bits = least;
        best = place[pick];
        const size_t low = pick == 0 ? from : place[pick - 1], high = pick + 1 == kTries ? to : place[pick + 1];
        from = low;
        to = high;
    }
    return {best, bits};
}

Block slice(const Block& b, const size_t from, const size_t to, const size_t begin, const size_t end, const uint8_t* content) {
    Block o;
    o.tokens.assign(b.tokens.begin() + static_cast<std::ptrdiff_t>(from), b.tokens.begin() + static_cast<std::ptrdiff_t>(to));
    o.begin = begin;
    o.end = end;
    o.counts = count(o.tokens, content + begin);
    o.cost = price(o.counts, true);
    return o;
}

// one block, cut wherever that makes it smaller
std::vector<Block> split(Block&& b, const uint8_t* content) {
    check_stop();
    std::vector<Block> parts;
    if (!b.stored && b.tokens.size() > 32) {
        const Prefix prefix(b.tokens, content + b.begin);
        const auto [cut, bits] = best_cut(prefix, b.counts, b.tokens.size());
        if (cut && bits < b.cost.bits) {
            const size_t middle = b.begin + prefix.first(cut).second;
            std::array<Block, 2> half = {slice(b, 0, cut, b.begin, middle, content), slice(b, cut, b.tokens.size(), middle, b.end, content)};
            if (half[0].cost.bits + half[1].cost.bits < b.cost.bits) {
                std::vector<Block> right;
                run_parallel(2, [&](const size_t i) { (i == 0 ? parts : right) = split(std::move(half[i]), content); });
                std::ranges::move(right, std::back_inserter(parts));
                return parts;
            }
        }
    }
    parts.push_back(std::move(b));
    return parts;
}

Block join(const Block& a, const Block& b) {
    Block o;
    o.tokens = a.tokens;
    o.tokens.insert(o.tokens.end(), b.tokens.begin(), b.tokens.end());
    o.begin = a.begin;
    o.end = b.end;
    o.counts = a.counts;
    o.counts.add(b.counts);
    o.counts.lit[kEnd] = 1;
    o.cost = price(o.counts, true);
    return o;
}

enum class Settled { AsTheyWere, Moved, Joined };

// makes one block of two neighbours, in the second, when it costs less, else looks for a better border between them
Settled settle(Block& left, Block& right, const uint8_t* content) {
    check_stop();
    if (left.stored || right.stored) return Settled::AsTheyWere;
    Block both = join(left, right);
    const uint64_t apart = left.cost.bits + right.cost.bits;
    if (both.cost.bits <= apart) {
        right = std::move(both);
        return Settled::Joined;
    }
    const Prefix prefix(both.tokens, content + both.begin);
    size_t border = left.tokens.size();
    const size_t count = both.tokens.size();
    uint64_t bits = apart;
    // steps that get shorter, to both sides
    for (size_t step = std::max<size_t>(1, std::min(border, count - border) / 4); step > 0; step /= 4) {
        for (const bool up : {true, false}) {
            for (;;) {
                if (up ? border + step >= count : border <= step) break;
                const size_t to = up ? border + step : border - step;
                Counts a = prefix.first(to).first, b = both.counts;
                b.remove(a);
                ++a.lit[kEnd];
                const uint64_t c = price(a, true).bits + price(b, true).bits;
                if (c >= bits) break;
                bits = c;
                border = to;
            }
        }
    }
    if (bits >= apart) return Settled::AsTheyWere;
    const size_t middle = both.begin + prefix.first(border).second;
    left = slice(both, 0, border, both.begin, middle, content);
    right = slice(both, border, count, middle, both.end, content);
    return Settled::Moved;
}

// settles a row of blocks with what comes before it; a row settled in itself is done once one of them stays as it was
std::vector<Block> settle_row(std::vector<Block> out, const std::span<Block> rest, const bool settled, const uint8_t* content) {
    for (size_t i = 0; i < rest.size(); ++i) {
        Block next = std::move(rest[i]);
        bool changed = false;
        while (!out.empty()) {
            const Settled s = settle(out.back(), next, content);
            changed |= s != Settled::AsTheyWere;
            if (s != Settled::Joined) break;
            out.pop_back();
        }
        out.push_back(std::move(next));
        if (settled && !changed) {
            std::move(rest.begin() + static_cast<std::ptrdiff_t>(i) + 1, rest.end(), std::back_inserter(out));
            break;
        }
    }
    return out;
}

// settles every pair of neighbours: halves apart from each other first, then what meets where they touch
std::vector<Block> merge(const std::span<Block> blocks, const uint8_t* content) {
    struct Range {
        std::span<Block> blocks;
        size_t parent = 0;
        // of its two halves, the other one follows
        size_t half = 0;
        std::vector<Block> merged;
    };
    std::vector<Range> ranges(1);
    ranges[0].blocks = blocks;
    std::vector<size_t> whole;
    for (size_t i = 0; i < ranges.size(); ++i) {
        const std::span<Block> all = ranges[i].blocks;
        if (all.size() <= 8) {
            whole.push_back(i);
            continue;
        }
        ranges[i].half = ranges.size();
        ranges.push_back({.blocks = all.first(all.size() / 2), .parent = i});
        ranges.push_back({.blocks = all.subspan(all.size() / 2), .parent = i});
    }
    // whoever finishes the second half of a range goes on with the range, so nobody waits
    std::vector<std::atomic<bool>> half_done(ranges.size());
    run_parallel(whole.size(), [&](const size_t k) {
        size_t at = whole[k];
        ranges[at].merged = settle_row({}, ranges[at].blocks, false, content);
        while (at != 0) {
            at = ranges[at].parent;
            if (!half_done[at].exchange(true)) return;
            std::vector<Block> right = std::move(ranges[ranges[at].half + 1].merged);
            ranges[at].merged = settle_row(std::move(ranges[ranges[at].half].merged), right, true, content);
        }
    });
    return std::move(ranges[0].merged);
}

class BitWriter {
public:
    void put(const uint32_t value, const unsigned n) {
        bits_ |= uint64_t{value} << held_;
        held_ += n;
        while (held_ >= 8) {
            out_.push_back(static_cast<uint8_t>(bits_));
            bits_ >>= 8;
            held_ -= 8;
        }
    }
    std::vector<uint8_t> finish() {
        align();
        return std::move(out_);
    }
    void align() {
        if (held_) put(0, 8 - held_);
    }
    void copy(const uint8_t* p, const size_t n) { out_.insert(out_.end(), p, p + n); }
    [[nodiscard]] uint64_t position() const { return uint64_t{out_.size()} * 8 + held_; }

private:
    std::vector<uint8_t> out_;
    uint64_t bits_ = 0;
    unsigned held_ = 0;
};

// canonical codes, their first bit lowest as they are written
template <size_t N>
std::array<uint16_t, N> codes_of(const std::array<uint8_t, N>& len) {
    std::array<uint32_t, 17> next{};
    std::array<uint32_t, 16> total{};
    for (const uint8_t l : len) ++total[l];
    total[0] = 0;
    for (size_t l = 1; l < 16; ++l) next[l + 1] = (next[l] + total[l]) << 1;
    std::array<uint16_t, N> out{};
    for (size_t i = 0; i < N; ++i) {
        if (!len[i]) continue;
        uint32_t c = next[len[i]]++, back = 0;
        for (unsigned b = 0; b < len[i]; ++b, c >>= 1) back = back << 1 | (c & 1);
        out[i] = static_cast<uint16_t>(back);
    }
    return out;
}

void write_stored(BitWriter& out, const uint8_t* p, size_t n, const bool last) {
    while (n) {
        const size_t part = std::min<size_t>(n, 65535);
        out.put(last && part == n, 1);
        out.put(0, 2);
        out.align();
        out.put(static_cast<uint32_t>(part), 16);
        out.put(static_cast<uint32_t>(~part & 0xffff), 16);
        out.copy(p, part);
        p += part;
        n -= part;
    }
}

void write_block(BitWriter& out, const Block& b, const uint8_t* content, const bool last) {
    const size_t n = b.end - b.begin;
    // five bytes for each stored part, after the padding
    const uint64_t stored = uint64_t{n} * 8 + (n + 65534) / 65535 * 40;
    if (b.stored || stored < b.cost.bits) {
        write_stored(out, content + b.begin, n, last);
        return;
    }
    out.put(last, 1);
    out.put(b.cost.fixed ? 1 : 2, 2);
    std::array<uint8_t, 288> lit{};
    std::ranges::copy(b.cost.len.lit, lit.begin());
    if (b.cost.fixed) {
        lit[286] = lit[287] = 8;
    } else {
        const Header h = make_header(b.cost.len, 8);
        out.put(static_cast<uint32_t>(h.lits - 257), 5);
        out.put(static_cast<uint32_t>(h.dists - 1), 5);
        out.put(static_cast<uint32_t>(h.codes - 4), 4);
        for (size_t i = 0; i < h.codes; ++i) out.put(h.code[kOrder[i]], 3);
        const auto code = codes_of(h.code);
        for (const Run& r : h.runs) {
            out.put(code[r.symbol], h.code[r.symbol]);
            out.put(r.extra, kRunExtra[r.symbol]);
        }
    }
    std::array<uint8_t, 32> dist{};
    std::ranges::copy(b.cost.len.dist, dist.begin());
    if (b.cost.fixed) dist[30] = dist[31] = 5;
    const auto lits = codes_of(lit);
    const auto dists = codes_of(dist);
    const uint8_t* p = content + b.begin;
    for (const Token& t : b.tokens) {
        if (!t.length) {
            out.put(lits[*p], lit[*p]);
        } else {
            const size_t l = kLenSymbol[t.length], d = dist_symbol(uint32_t{t.dist} + 1);
            out.put(lits[kEnd + 1 + l], lit[kEnd + 1 + l]);
            out.put(static_cast<uint32_t>(t.length - kLenBase[l]), kLenExtra[l]);
            out.put(dists[d], dist[d]);
            out.put(static_cast<uint32_t>(uint32_t{t.dist} + 1 - kDistBase[d]), kDistExtra[d]);
        }
        p += t.size();
    }
    out.put(lits[kEnd], lit[kEnd]);
}

// everything there is to try on neighbouring blocks
void tune(std::vector<Block>& blocks, const uint8_t* content) {
    run_parallel(blocks.size(), [&](const size_t i) {
        Block& b = blocks[i];
        if (b.stored) return;
        b.counts = count(b.tokens, content + b.begin);
        b.cost = price(b.counts, true);
        improve(b, content);
    });
    blocks = merge(blocks, content);
    std::vector<std::vector<Block>> parts(blocks.size());
    run_parallel(blocks.size(), [&](const size_t i) {
        parts[i] = split(std::move(blocks[i]), content);
        run_parallel(parts[i].size(), [&](const size_t k) { improve(parts[i][k], content); });
    });
    blocks.clear();
    for (auto& p : parts) std::ranges::move(p, std::back_inserter(blocks));
    blocks = merge(blocks, content);
    run_parallel(blocks.size(), [&](const size_t i) { improve(blocks[i], content); });
}

} // namespace

std::vector<uint8_t> tune_deflate(const std::span<const uint8_t> stream, const std::span<const uint8_t> history) {
    // the tokens of this much content are held at once
    constexpr size_t kGroup = size_t{16} << 20;
    std::vector<uint8_t> content(history.begin(), history.end());
    Reader reader(stream);
    BitWriter out;
    // where each block starts, in the new stream and in the content
    std::vector<std::pair<uint64_t, size_t>> starts;
    while (!reader.last()) {
        std::vector<Block> blocks;
        const size_t begin = content.size();
        while (!reader.last() && content.size() - begin < kGroup) {
            Block b;
            b.begin = content.size();
            Collect sink{content, b};
            if (!reader.block(sink)) return {};
            b.end = content.size();
            if (b.end > b.begin) blocks.push_back(std::move(b));
        }
        if (reader.last() && !reader.finished()) return {};
        tune(blocks, content.data());
        for (size_t i = 0; i < blocks.size(); ++i) {
            starts.emplace_back(out.position(), blocks[i].begin);
            write_block(out, blocks[i], content.data(), reader.last() && i + 1 == blocks.size());
        }
        // an empty block with the fixed codes, when only empty ones were left
        if (reader.last() && blocks.empty()) {
            starts.emplace_back(out.position(), content.size());
            out.put(3, 10);
        }
    }
    std::vector<uint8_t> result = out.finish();
    if (result.size() >= stream.size()) return {};
    // read it back, every block from where the one before it ends: a stream that doesn't give the same content is no use
    std::atomic<bool> right{true};
    run_parallel(starts.size(), [&](const size_t i) {
        const bool last = i + 1 == starts.size();
        Reader check(result, starts[i].first);
        Compare same{content, starts[i].second};
        const uint64_t end = last ? 0 : starts[i + 1].first;
        do {
            if (!check.block(same)) {
                right = false;
                return;
            }
        } while (last ? !check.last() : !check.last() && check.position() < end);
        const bool ends = last ? same.at == content.size() && check.finished() : !check.last() && check.position() == end && same.at == starts[i + 1].second;
        if (!ends) right = false;
    });
    return right ? result : std::vector<uint8_t>{};
}

} // namespace chisel
