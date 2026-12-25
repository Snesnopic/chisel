//
// Created by Giuseppe Francione on 24/12/26.
//

#include "vorbis_reader.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <span>
#include <vector>

/**
 * @file vorbis_reader.cpp
 * @brief The Vorbis I setup header and audio packets, up to the inverse coupling.
 */

namespace chisel::vorbis {

namespace {

constexpr std::size_t kMostEntries = 1u << 20;  ///< in all codebooks: real ones have a few thousand
constexpr std::size_t kMostValues = 1u << 24;   ///< numbers in all codebooks
constexpr unsigned kFastBits = 10;

struct Invalid {};

void require(const bool ok) {
    if (!ok) throw Invalid{};
}

// bits come from the lowest of each byte on
class BitReader {
public:
    BitReader(const std::uint8_t* data, const std::size_t size) : data_(data), bits_(size * 8) {}

    std::uint32_t read(const unsigned n) {
        if (n > bits_ - pos_) {
            ended_ = true;
            pos_ = bits_;
            return 0;
        }
        const std::uint64_t v = peek() & ((std::uint64_t{1} << n) - 1);
        pos_ += n;
        return static_cast<std::uint32_t>(v);
    }

    bool flag() { return read(1) != 0; }

    // at least the next 32 bits, zeros after the end
    [[nodiscard]] std::uint64_t peek() const {
        std::uint64_t v = 0;
        const std::size_t at = pos_ / 8;
        const std::size_t n = std::min<std::size_t>(8, bits_ / 8 - at);
        for (std::size_t i = 0; i < n; ++i) v |= std::uint64_t{data_[at + i]} << 8 * i;
        return v >> pos_ % 8;
    }

    void skip(const unsigned n) { pos_ += n; }
    void end() {
        ended_ = true;
        pos_ = bits_;
    }
    [[nodiscard]] std::size_t left() const { return bits_ - pos_; }
    [[nodiscard]] bool ended() const { return ended_; }

private:
    const std::uint8_t* data_;
    std::size_t bits_;
    std::size_t pos_ = 0;
    bool ended_ = false;
};

// how many bits a number takes
unsigned width_of(const std::uint32_t v) { return static_cast<unsigned>(std::bit_width(v)); }

float unpack_float(const std::uint32_t v) {
    const double mantissa = v & 0x1fffff;
    return static_cast<float>(std::ldexp((v & 0x80000000) != 0 ? -mantissa : mantissa, static_cast<int>(v >> 21 & 0x3ff) - 788));
}

class Codebook {
public:
    Codebook(BitReader& in, std::size_t& entries_left, std::size_t& values_left) {
        require(in.read(24) == 0x564342);
        dimensions_ = in.read(16);
        const std::uint32_t entries = in.read(24);
        require(!in.ended() && entries <= entries_left);
        entries_left -= entries;
        std::vector<std::uint8_t> lengths(entries);
        if (in.flag()) {
            unsigned length = in.read(5) + 1;
            for (std::uint32_t at = 0; at < entries; ++length) {
                const std::uint32_t n = in.read(width_of(entries - at));
                require(!in.ended() && length <= 32 && n <= entries - at);
                std::fill_n(lengths.begin() + at, n, static_cast<std::uint8_t>(length));
                at += n;
            }
        } else {
            const bool sparse = in.flag();
            for (std::uint8_t& length : lengths) {
                if (!sparse || in.flag()) length = static_cast<std::uint8_t>(in.read(5) + 1);
            }
        }
        require(!in.ended());
        make_tree(lengths);
        read_values(in, entries, values_left);
    }

    [[nodiscard]] unsigned dimensions() const { return dimensions_; }
    [[nodiscard]] bool has_values() const { return !values_.empty(); }
    [[nodiscard]] const float* values(const std::uint32_t entry) const { return &values_[std::size_t{entry} * dimensions_]; }

    // the packet may end before a whole codeword: the caller has to look
    std::uint32_t decode(BitReader& in) const {
        std::uint64_t bits = in.peek();
        std::int32_t node = fast_[bits & ((1u << kFastBits) - 1)].node;
        unsigned length = fast_[bits & ((1u << kFastBits) - 1)].length;
        bits >>= length;
        while (node > 0) {
            node = nodes_[static_cast<std::size_t>(node)][bits & 1];
            bits >>= 1;
            ++length;
        }
        if (length > in.left()) {
            in.end();
            return 0;
        }
        require(node < 0);
        in.skip(length);
        return static_cast<std::uint32_t>(-(node + 1));
    }

private:
    struct Fast {
        std::int32_t node = 0;
        std::uint8_t length = 0;
    };

    // a child is another node, 0 for none, or below zero the entry it stands for
    void put(const std::uint32_t code, const unsigned length, const std::uint32_t entry) {
        std::size_t at = 0;
        for (unsigned i = length; i-- > 1;) {
            const std::int32_t next = nodes_[at][code >> i & 1];
            require(next >= 0);
            if (next == 0) {
                nodes_[at][code >> i & 1] = static_cast<std::int32_t>(nodes_.size());
                at = nodes_.size();
                nodes_.push_back({});
            } else {
                at = static_cast<std::size_t>(next);
            }
        }
        require(nodes_[at][code & 1] == 0);
        nodes_[at][code & 1] = -static_cast<std::int32_t>(entry) - 1;
    }

    // every entry takes the lowest codeword still free at its length
    void make_tree(const std::vector<std::uint8_t>& lengths) {
        nodes_.assign(1, {});
        std::array<std::uint32_t, 33> next{};
        std::size_t used = 0;
        std::uint32_t last = 0;
        for (std::uint32_t entry = 0; entry < lengths.size(); ++entry) {
            const unsigned length = lengths[entry];
            if (length == 0) continue;
            std::uint32_t code = next[length];
            require(length == 32 || code >> length == 0);
            put(code, length, entry);
            ++used;
            last = entry;
            for (unsigned i = length; i > 0; --i) {
                if ((next[i] & 1) != 0) {
                    if (i == 1) ++next[1];
                    else next[i] = next[i - 1] << 1;
                    break;
                }
                ++next[i];
            }
            for (unsigned i = length + 1; i < next.size() && next[i] >> 1 == code; ++i) {
                code = next[i];
                next[i] = next[i - 1] << 1;
            }
        }
        if (used == 1 && lengths[last] == 1) {
            // a book with one entry: its only bit can be anything
            nodes_[0][1] = nodes_[0][0];
        } else {
            // decoders refuse a book that leaves codewords unused
            for (unsigned i = 1; i < next.size(); ++i) require(used == 0 || (next[i] & (0xffffffffu >> (32 - i))) == 0);
        }
        for (std::uint32_t prefix = 0; prefix < fast_.size(); ++prefix) {
            std::int32_t node = 0;
            unsigned length = 0;
            do {
                node = nodes_[static_cast<std::size_t>(node)][prefix >> length & 1];
                ++length;
            } while (node > 0 && length < kFastBits);
            fast_[prefix] = {.node = node, .length = static_cast<std::uint8_t>(length)};
        }
    }

    void read_values(BitReader& in, const std::uint32_t entries, std::size_t& values_left) {
        const unsigned type = in.read(4);
        require(!in.ended() && type <= 2);
        if (type == 0) return;
        const float least = unpack_float(in.read(32));
        const float step = unpack_float(in.read(32));
        const unsigned bits = in.read(4) + 1;
        const bool running = in.flag();
        const std::uint64_t total = std::uint64_t{entries} * dimensions_;
        require(!in.ended() && dimensions_ > 0 && total <= values_left);
        values_left -= static_cast<std::size_t>(total);

        // type 1 has one list for every dimension, type 2 every number of every entry
        std::uint64_t count = total;
        if (type == 1) {
            const auto fits = [&](const std::uint64_t n) {
                std::uint64_t power = 1;
                for (unsigned i = 0; i < dimensions_ && n > 1; ++i) {
                    power *= n;
                    if (power > entries) return false;
                }
                return entries > 0;
            };
            count = 0;
            for (std::uint64_t bit = 1u << 24; bit > 0; bit >>= 1) {
                if (fits(count + bit) && count + bit <= entries) count += bit;
            }
        }
        require(count * bits <= in.left());
        std::vector<std::uint32_t> list(static_cast<std::size_t>(count));
        for (std::uint32_t& v : list) v = in.read(bits);
        values_.resize(static_cast<std::size_t>(total));
        for (std::uint32_t entry = 0; entry < entries; ++entry) {
            float before = 0;
            std::uint64_t divisor = 1;
            for (unsigned d = 0; d < dimensions_; ++d) {
                const std::size_t at = type == 1 ? static_cast<std::size_t>(entry / divisor % count) : std::size_t{entry} * dimensions_ + d;
                const float v = static_cast<float>(list[at]) * step + least + before;
                values_[std::size_t{entry} * dimensions_ + d] = v;
                if (running) before = v;
                if (divisor <= entry) divisor *= count;
            }
        }
    }

    unsigned dimensions_ = 0;
    std::vector<std::array<std::int32_t, 2>> nodes_;
    std::array<Fast, 1u << kFastBits> fast_{};
    std::vector<float> values_;
};

struct Floor {
    struct Class {
        unsigned dimensions = 0;
        unsigned subclass_bits = 0;
        unsigned master = 0;
        std::array<int, 8> books{};
    };
    std::vector<std::uint8_t> partitions;
    std::array<Class, 16> classes{};
    unsigned range = 0;
    mkv::Digest shape;  ///< where the points of its curve are
};

struct Residue {
    unsigned type = 0;
    std::size_t begin = 0;
    std::size_t end = 0;
    std::size_t partition = 0;
    unsigned classifications = 0;
    unsigned classbook = 0;
    std::vector<std::array<int, 8>> books;
};

struct Mapping {
    std::vector<std::array<std::uint8_t, 2>> coupling;
    std::vector<std::uint8_t> submap;  ///< of every channel
    std::vector<std::array<std::uint8_t, 2>> parts;  ///< floor and residue of every submap
};

struct Mode {
    bool long_block = false;
    unsigned mapping = 0;
};

bool has_signature(const Bytes& packet, const std::uint8_t type) {
    return packet.size() > 7 && packet[0] == type && std::memcmp(&packet[1], "vorbis", 6) == 0;
}

} // namespace

struct Reader::Setup {
    unsigned channels = 0;
    std::array<std::size_t, 2> blocks{};
    std::vector<Codebook> books;
    std::vector<Floor> floors;
    std::vector<Residue> residues;
    std::vector<Mapping> mappings;
    std::vector<Mode> modes;

    // of the packet being read
    std::vector<std::vector<float>> spectra;
    std::vector<float> interleaved;
    std::vector<std::vector<std::uint8_t>> classes;

    explicit Setup(const Headers& h) {
        const Bytes& id = h.identification;
        require(has_signature(id, 1) && id.size() >= 30 && has_signature(h.setup, 5));
        channels = id[11];
        blocks = {std::size_t{1} << (id[28] & 15), std::size_t{1} << (id[28] >> 4)};
        require(channels > 0 && blocks[0] >= 64 && blocks[0] <= blocks[1] && blocks[1] <= 8192);
        spectra.resize(channels);
        classes.resize(channels);

        BitReader in(h.setup.data() + 7, h.setup.size() - 7);
        std::size_t entries_left = kMostEntries, values_left = kMostValues;
        const unsigned book_count = in.read(8) + 1;
        books.reserve(book_count);
        for (unsigned i = 0; i < book_count; ++i) books.emplace_back(in, entries_left, values_left);
        for (unsigned i = in.read(6) + 1; i > 0; --i) require(in.read(16) == 0);
        for (unsigned i = in.read(6) + 1; i > 0; --i) read_floor(in);
        for (unsigned i = in.read(6) + 1; i > 0; --i) read_residue(in);
        for (unsigned i = in.read(6) + 1; i > 0; --i) read_mapping(in);
        for (unsigned i = in.read(6) + 1; i > 0; --i) {
            const bool long_block = in.flag();
            require(in.read(16) == 0 && in.read(16) == 0);
            modes.push_back({.long_block = long_block, .mapping = in.read(8)});
            require(modes.back().mapping < mappings.size());
        }
        require(in.flag() && !in.ended());
    }

    int read_book(BitReader& in, const bool optional) const {
        const int book = static_cast<int>(in.read(8)) - (optional ? 1 : 0);
        require(!in.ended() && book < static_cast<int>(books.size()));
        return book;
    }

    void read_floor(BitReader& in) {
        require(in.read(16) == 1);
        Floor f;
        f.partitions.resize(in.read(5));
        for (std::uint8_t& c : f.partitions) c = static_cast<std::uint8_t>(in.read(4));
        const unsigned class_count = f.partitions.empty() ? 0 : *std::ranges::max_element(f.partitions) + 1u;
        for (Floor::Class& c : std::span(f.classes).first(class_count)) {
            c.dimensions = in.read(3) + 1;
            c.subclass_bits = in.read(2);
            if (c.subclass_bits != 0) c.master = static_cast<unsigned>(read_book(in, false));
            for (int& book : std::span(c.books).first(std::size_t{1} << c.subclass_bits)) book = read_book(in, true);
        }
        static constexpr unsigned kRanges[] = {256, 128, 86, 64};
        f.range = kRanges[in.read(2)];
        const unsigned bits = in.read(4);
        f.shape.add_number(f.range);
        f.shape.add_number(std::uint64_t{1} << bits);
        for (const std::uint8_t c : f.partitions) {
            for (unsigned i = 0; i < f.classes[c].dimensions; ++i) f.shape.add_number(in.read(bits));
        }
        require(!in.ended());
        floors.push_back(std::move(f));
    }

    void read_residue(BitReader& in) {
        Residue r;
        r.type = in.read(16);
        require(r.type <= 2);
        r.begin = in.read(24);
        r.end = in.read(24);
        r.partition = in.read(24) + 1;
        r.classifications = in.read(6) + 1;
        r.classbook = static_cast<unsigned>(read_book(in, false));
        require(books[r.classbook].dimensions() > 0);
        std::vector<unsigned> cascade(r.classifications);
        for (unsigned& bits : cascade) {
            bits = in.read(3);
            if (in.flag()) bits |= in.read(5) << 3;
        }
        for (const unsigned bits : cascade) {
            std::array<int, 8> stages{};
            for (unsigned s = 0; s < 8; ++s) {
                stages[s] = (bits >> s & 1) != 0 ? read_book(in, false) : -1;
                require(stages[s] < 0 || books[static_cast<std::size_t>(stages[s])].has_values());
            }
            r.books.push_back(stages);
        }
        residues.push_back(std::move(r));
    }

    void read_mapping(BitReader& in) {
        require(in.read(16) == 0);
        Mapping m;
        const unsigned parts = in.flag() ? in.read(4) + 1 : 1;
        if (in.flag()) {
            m.coupling.resize(in.read(8) + 1);
            const unsigned bits = width_of(channels - 1);
            for (auto& pair : m.coupling) {
                for (std::uint8_t& c : pair) c = static_cast<std::uint8_t>(in.read(bits));
                require(pair[0] != pair[1] && pair[0] < channels && pair[1] < channels);
            }
        }
        require(in.read(2) == 0);
        m.submap.resize(channels);
        if (parts > 1) {
            for (std::uint8_t& s : m.submap) {
                s = static_cast<std::uint8_t>(in.read(4));
                require(s < parts);
            }
        }
        for (unsigned i = 0; i < parts; ++i) {
            in.read(8);
            const std::uint8_t floor = static_cast<std::uint8_t>(in.read(8));
            const std::uint8_t residue = static_cast<std::uint8_t>(in.read(8));
            require(!in.ended() && floor < floors.size() && residue < residues.size());
            m.parts.push_back({floor, residue});
        }
        mappings.push_back(std::move(m));
    }

    // false for a channel without a curve, silent unless it's coupled
    bool read_curve(BitReader& in, const Floor& f, mkv::Digest& audio) const {
        if (!in.flag() || in.ended()) return false;
        std::array<std::uint32_t, 2 + 31 * 8> y{};
        std::size_t n = 0;
        const unsigned bits = width_of(f.range - 1);
        y[n++] = in.read(bits);
        y[n++] = in.read(bits);
        for (const std::uint8_t p : f.partitions) {
            const Floor::Class& c = f.classes[p];
            std::uint32_t choice = c.subclass_bits != 0 ? books[c.master].decode(in) : 0;
            for (unsigned i = 0; i < c.dimensions; ++i) {
                const int book = c.books[choice & ((1u << c.subclass_bits) - 1)];
                choice >>= c.subclass_bits;
                y[n++] = book >= 0 ? books[static_cast<std::size_t>(book)].decode(in) : 0;
            }
        }
        if (in.ended()) return false;
        audio.add_number(std::uint64_t{f.shape.crc} << 32 | f.shape.adler);
        for (const std::uint32_t v : std::span(y).first(n)) audio.add_number(v);
        return true;
    }

    // adds to as many vectors as there are, those without a pointer being left out
    void read_values(BitReader& in, const Residue& r, const std::vector<float*>& to, const std::size_t size) {
        const std::size_t begin = std::min(r.begin, size), end = std::min(r.end, size);
        if (end <= begin) return;
        const std::size_t count = (end - begin) / r.partition;
        const Codebook& classbook = books[r.classbook];
        const std::size_t together = classbook.dimensions();
        for (std::size_t v = 0; v < to.size(); ++v) {
            if (to[v] != nullptr) classes[v].assign(count + together, 0);
        }
        for (unsigned stage = 0; stage < 8; ++stage) {
            for (std::size_t first = 0; first < count; first += together) {
                for (std::size_t v = 0; stage == 0 && v < to.size(); ++v) {
                    if (to[v] == nullptr) continue;
                    std::uint32_t word = classbook.decode(in);
                    if (in.ended()) return;
                    for (std::size_t i = together; i-- > 0;) {
                        classes[v][first + i] = static_cast<std::uint8_t>(word % r.classifications);
                        word /= r.classifications;
                    }
                }
                for (std::size_t p = first; p < std::min(first + together, count); ++p) {
                    for (std::size_t v = 0; v < to.size(); ++v) {
                        if (to[v] == nullptr) continue;
                        const int book = r.books[classes[v][p]][stage];
                        if (book < 0) continue;
                        if (!read_partition(in, books[static_cast<std::size_t>(book)], r, to[v] + begin + p * r.partition)) return;
                    }
                }
            }
        }
    }

    static bool read_partition(BitReader& in, const Codebook& book, const Residue& r, float* to) {
        const std::size_t dimensions = book.dimensions();
        require(r.partition % dimensions == 0);
        const std::size_t steps = r.partition / dimensions;
        for (std::size_t i = 0; i < steps; ++i) {
            const std::uint32_t entry = book.decode(in);
            if (in.ended()) return false;
            const float* values = book.values(entry);
            if (r.type == 0) {
                for (std::size_t d = 0; d < dimensions; ++d) to[i + d * steps] += values[d];
            } else {
                for (std::size_t d = 0; d < dimensions; ++d) to[i * dimensions + d] += values[d];
            }
        }
        return true;
    }

    // the size of the block it decodes to
    std::size_t read_packet(BitReader& in, mkv::Digest& audio) {
        const std::uint32_t number = in.read(width_of(static_cast<std::uint32_t>(modes.size() - 1)));
        require(!in.ended() && number < modes.size());
        const Mode& mode = modes[number];
        const Mapping& mapping = mappings[mode.mapping];
        audio.add_number(mode.long_block ? 4u | in.read(2) : 0u);
        require(!in.ended());
        const std::size_t size = blocks[mode.long_block ? 1 : 0] / 2;

        std::vector<std::uint8_t> heard(channels);
        for (unsigned c = 0; c < channels; ++c) {
            heard[c] = read_curve(in, floors[mapping.parts[mapping.submap[c]][0]], audio) ? 1 : 0;
            audio.add_number(heard[c]);
        }
        for (const auto& [magnitude, angle] : mapping.coupling) {
            audio.add_number(static_cast<std::uint64_t>(magnitude << 8 | angle));
            if (heard[magnitude] | heard[angle]) heard[magnitude] = heard[angle] = 1;
        }
        for (std::vector<float>& s : spectra) s.assign(size, 0.0f);
        for (std::size_t part = 0; part < mapping.parts.size() && !in.ended(); ++part) {
            const Residue& r = residues[mapping.parts[part][1]];
            std::vector<unsigned> members;
            for (unsigned c = 0; c < channels; ++c) {
                if (mapping.submap[c] == part) members.push_back(c);
            }
            if (members.empty()) continue;
            std::vector<float*> to;
            if (r.type != 2) {
                for (const unsigned c : members) to.push_back(heard[c] != 0 ? spectra[c].data() : nullptr);
                read_values(in, r, to, size);
                continue;
            }
            if (std::ranges::none_of(members, [&](const unsigned c) { return heard[c] != 0; })) continue;
            interleaved.assign(size * members.size(), 0.0f);
            to.push_back(interleaved.data());
            read_values(in, r, to, interleaved.size());
            for (std::size_t i = 0; i < interleaved.size(); ++i) spectra[members[i % members.size()]][i / members.size()] = interleaved[i];
        }
        for (std::vector<float>& s : spectra) {
            // 0 and -0 sound the same
            for (float& v : s) v += 0.0f;
            audio.add(reinterpret_cast<const std::uint8_t*>(s.data()), s.size() * sizeof(float));
        }
        require(!in.ended());
        return size * 2;
    }
};

Reader::Reader(const Headers& headers) {
    try {
        setup_ = std::make_unique<Setup>(headers);
    } catch (const Invalid&) {
    }
}

Reader::~Reader() = default;

bool Reader::add(const std::uint8_t* packet, const std::size_t size, mkv::Digest& audio) {
    if (!setup_) return false;
    if (skips(packet, size)) {
        audio.add_number(~std::uint64_t{0});
        return true;
    }
    BitReader in(packet, size);
    in.skip(1);
    try {
        const std::size_t block = setup_->read_packet(in, audio);
        // the second half of a block overlaps the next one
        if (block_ != 0) samples_ += (block_ + block) / 4;
        block_ = block;
    } catch (const Invalid&) {
        return false;
    }
    return true;
}

} // namespace chisel::vorbis
