//
// Created by Giuseppe Francione on 26/12/26.
//

#include "jpeg_huffman.hpp"
#include "file_utils.hpp"
#include <algorithm>
#include <array>
#include <vector>

namespace chisel::jpeg {

namespace {

// for every 16 bits the code they start with, as length << 8 | symbol, 0 for none
using Table = std::vector<uint16_t>;

struct Component {
    uint8_t id = 0;
    unsigned h = 1, v = 1;
    // per block, the coefficients that aren't zero yet: refinement scans depend on them
    std::vector<uint64_t> filled;
};

struct ScanPart {
    Component* component = nullptr;
    const Table* dc = nullptr;
    const Table* ac = nullptr;
};

enum class State { Fine, Invalid, Ended };

// the bits up to the next marker
class Bits {
public:
    Bits(const std::span<const uint8_t> data, const std::size_t at) : data_(data), at_(at) {}

    State state = State::Fine;

    unsigned take(const unsigned n) {
        fill();
        if (n > held_) state = State::Ended;
        if (n == 0 || n > held_) return 0;
        const auto v = static_cast<unsigned>(bits_ >> (64 - n));
        drop(n);
        return v;
    }

    unsigned symbol(const Table& table) {
        fill();
        const uint16_t code = table[bits_ >> 48];
        const unsigned length = code >> 8;
        if (code == 0 && held_ >= 16) state = State::Invalid;
        else if (code == 0 || length > held_) state = State::Ended;
        if (state != State::Fine) return 0;
        drop(length);
        return code & 0xFF;
    }

    // leaves out the rest of the current byte, and what comes before the marker
    bool restart(const unsigned number) {
        bits_ = 0;
        held_ = 0;
        while (at_ + 1 < data_.size() && (data_[at_] != 0xFF || data_[at_ + 1] == 0 || data_[at_ + 1] == 0xFF)) ++at_;
        if (at_ + 1 >= data_.size() || data_[at_ + 1] != 0xD0 + number % 8) return false;
        at_ += 2;
        return true;
    }

    [[nodiscard]] std::size_t position() const { return at_; }

private:
    void fill() {
        while (held_ <= 56 && at_ + 1 < data_.size()) {
            const uint8_t byte = data_[at_];
            if (byte == 0xFF) {
                if (data_[at_ + 1] == 0xFF) {
                    ++at_;
                    continue;
                }
                if (data_[at_ + 1] != 0) return;
                ++at_;
            }
            ++at_;
            bits_ |= uint64_t{byte} << (56 - held_);
            held_ += 8;
        }
    }
    void drop(const unsigned n) {
        bits_ <<= n;
        held_ -= n;
    }

    std::span<const uint8_t> data_;
    std::size_t at_ = 0;
    uint64_t bits_ = 0;
    unsigned held_ = 0;
};

class Checker {
public:
    explicit Checker(const std::span<const uint8_t> image) : data_(image) {}

    bool finds_invalid() {
        std::size_t p = 2;
        while (p + 4 <= data_.size() && data_[p] == 0xFF) {
            const uint8_t marker = data_[p + 1];
            if (marker == 0xFF) {
                ++p;
                continue;
            }
            const std::size_t length = read_be16(&data_[p + 2]);
            if (marker == 0xD9 || length < 2 || data_.size() - p - 2 < length) return false;
            const auto segment = data_.subspan(p + 4, length - 2);
            p += 2 + length;
            if (marker == 0xC4) {
                if (!tables(segment)) return false;
            } else if (marker >= 0xC0 && marker <= 0xC2) {
                if (!frame(segment)) return false;
                progressive_ = marker == 0xC2;
            } else if (marker > 0xC2 && marker < 0xD0) {
                // lossless, hierarchical, arithmetic
                return false;
            } else if (marker == 0xDD && segment.size() >= 2) {
                interval_ = read_be16(segment.data());
            } else if (marker == 0xDA) {
                Bits bits(data_, p);
                const State state = scan(segment, bits);
                if (state != State::Fine) return state == State::Invalid;
                p = bits.position();
                // what's left before the marker is libjpeg's to judge
                while (p + 1 < data_.size() && (data_[p] != 0xFF || data_[p + 1] == 0)) ++p;
            }
        }
        return false;
    }

private:
    bool tables(std::span<const uint8_t> s) {
        while (!s.empty()) {
            const unsigned slot = s[0];
            if (s.size() < 17 || (slot & 0xEF) > 3) return false;
            Table table(1 << 16);
            std::size_t next = 17;
            uint32_t from = 0;
            for (unsigned length = 1; length <= 16; ++length) {
                for (unsigned i = 0; i < s[length]; ++i, ++next) {
                    const uint32_t to = from + (0x10000u >> length);
                    if (next >= s.size() || to > table.size()) return false;
                    std::fill(table.begin() + from, table.begin() + to, static_cast<uint16_t>(length << 8 | s[next]));
                    from = to;
                }
            }
            tables_[slot >> 4][slot & 3] = std::move(table);
            s = s.subspan(next);
        }
        return true;
    }

    bool frame(const std::span<const uint8_t> s) {
        if (!components_.empty() || s.size() < 6 || s.size() < 6 + std::size_t{3} * s[5]) return false;
        height_ = read_be16(&s[1]);
        width_ = read_be16(&s[3]);
        for (std::size_t i = 0; i < s[5]; ++i) {
            const uint8_t* c = &s[6 + 3 * i];
            Component component{.id = c[0], .h = unsigned{c[1]} >> 4, .v = unsigned{c[1]} & 15, .filled = {}};
            if (component.h - 1 > 3 || component.v - 1 > 3) return false;
            h_ = std::max(h_, component.h);
            v_ = std::max(v_, component.v);
            components_.push_back(std::move(component));
        }
        return true;
    }

    State scan(const std::span<const uint8_t> s, Bits& bits) {
        // a table that isn't there is one libjpeg knows by heart, or an error
        if (s.empty() || s.size() < 4 + std::size_t{2} * s[0]) return State::Ended;
        std::vector<ScanPart> parts;
        for (std::size_t i = 0; i < s[0]; ++i) {
            const uint8_t which = s[2 + 2 * i];
            const auto c = std::ranges::find(components_, s[1 + 2 * i], &Component::id);
            if (c == components_.end()) return State::Ended;
            // libjpeg doesn't look at the one the scan has no use for
            if ((which & 0xCC) != 0) return State::Invalid;
            parts.push_back({.component = &*c, .dc = &tables_[0][which >> 4], .ac = &tables_[1][which & 3]});
        }
        const uint8_t* end = &s[1 + 2 * std::size_t{s[0]}];
        first_ = progressive_ ? end[0] : 0;
        last_ = progressive_ ? end[1] : 63;
        refines_ = progressive_ && end[2] >> 4 != 0;
        if (parts.empty() || last_ > 63 || first_ > last_ || (progressive_ && first_ > 0 && parts.size() != 1)) return State::Ended;
        for (const ScanPart& part : parts) {
            if (first_ == 0 && !refines_ && part.dc->empty()) return State::Ended;
            if (last_ > 0 && part.ac->empty()) return State::Ended;
        }

        // one component on its own has no blocks past the picture's edge
        Component& lone = *parts[0].component;
        const bool alone = parts.size() == 1;
        const auto count = [](const unsigned size, const unsigned part, const unsigned whole) { return (size * part + 8 * whole - 1) / (8 * whole); };
        const std::size_t across = count(width_, alone ? lone.h : 1, h_), down = count(height_, alone ? lone.v : 1, v_);
        if (first_ > 0) lone.filled.resize(across * down);
        run_ = 0;
        for (std::size_t i = 0; i < across * down; ++i) {
            if (interval_ != 0 && i != 0 && i % interval_ == 0) {
                if (!bits.restart(static_cast<unsigned>(i / interval_ - 1))) return State::Ended;
                run_ = 0;
            }
            if (first_ > 0) {
                refines_ ? refine(bits, *parts[0].ac, lone.filled[i]) : fill(bits, *parts[0].ac, lone.filled[i]);
            } else {
                for (const ScanPart& part : parts) {
                    for (unsigned n = alone ? 1 : part.component->h * part.component->v; n > 0; --n) block(bits, part);
                }
            }
            if (bits.state != State::Fine) return bits.state;
        }
        return State::Fine;
    }

    // a sequential block, or the first coefficient of a progressive one
    void block(Bits& bits, const ScanPart& part) const {
        bits.take(refines_ ? 1 : bits.symbol(*part.dc) & 15);
        if (progressive_) return;
        for (unsigned k = 1; k < 64 && bits.state == State::Fine; ++k) {
            const unsigned symbol = bits.symbol(*part.ac), size = symbol & 15;
            if (size == 0 && symbol != 0xF0) break;
            k += symbol >> 4;
            if (size != 0 && k > 63) bits.state = State::Invalid;
            bits.take(size);
        }
    }

    void end_run(Bits& bits, const unsigned size) { run_ = (1u << size) + bits.take(size); }

    void fill(Bits& bits, const Table& ac, uint64_t& filled) {
        for (unsigned k = first_; run_ == 0 && k <= last_ && bits.state == State::Fine; ++k) {
            const unsigned symbol = bits.symbol(ac), size = symbol & 15;
            if (size == 0 && symbol != 0xF0) {
                end_run(bits, symbol >> 4);
                break;
            }
            k += symbol >> 4;
            // no more zeros can be skipped than what a coefficient follows
            if (k > last_ || (size == 0 && k == last_)) {
                bits.state = State::Invalid;
                return;
            }
            if (size == 0) continue;
            bits.take(size);
            filled |= uint64_t{1} << k;
        }
        if (run_ > 0) --run_;
    }

    void refine(Bits& bits, const Table& ac, uint64_t& filled) {
        unsigned k = first_;
        for (; run_ == 0 && k <= last_ && bits.state == State::Fine; ++k) {
            const unsigned symbol = bits.symbol(ac);
            const bool adds = (symbol & 15) != 0;
            if (!adds && symbol != 0xF0) {
                end_run(bits, symbol >> 4);
                break;
            }
            if (adds) bits.take(1);
            // past that many zeros, with a bit more for each coefficient already there
            for (unsigned zeros = symbol >> 4; k <= last_; ++k) {
                if (filled >> k & 1) bits.take(1);
                else if (zeros-- == 0) break;
            }
            if (k > last_ || (!adds && k == last_)) {
                bits.state = State::Invalid;
                return;
            }
            if (adds) filled |= uint64_t{1} << k;
        }
        if (run_ == 0) return;
        for (; k <= last_; ++k) {
            if (filled >> k & 1) bits.take(1);
        }
        --run_;
    }

    std::span<const uint8_t> data_;
    std::array<std::array<Table, 4>, 2> tables_;
    std::vector<Component> components_;
    unsigned width_ = 0, height_ = 0, h_ = 1, v_ = 1, interval_ = 0;
    bool progressive_ = false;
    // of the current scan
    unsigned first_ = 0, last_ = 63, run_ = 0;
    bool refines_ = false;
};

} // namespace

bool has_invalid_codes(const std::span<const uint8_t> image) {
    return Checker(image).finds_invalid();
}

} // namespace chisel::jpeg
