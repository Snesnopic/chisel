//
// Created by Giuseppe Francione on 25/12/26.
//

#include "apng_frames.hpp"
#include "../../include/thread_pool.hpp"
#include "lodepng/lodepng.h"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <libdeflate.h>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>

namespace chisel::apng {

namespace {

using Bytes = std::vector<uint8_t>;

constexpr std::array<uint8_t, 8> kSignature = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
constexpr uint8_t kKeep = 0, kBackground = 1, kPrevious = 2;
constexpr uint8_t kSource = 0, kOver = 1;
constexpr uint64_t kOpaque = 0xffff;

uint32_t be32(const uint8_t* p) { return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3]; }

void put_be32(uint8_t* p, const uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (24 - 8 * i));
}

void put_chunk(Bytes& out, const std::string_view type, const std::span<const uint8_t> data) {
    const size_t at = out.size();
    out.resize(at + 8);
    put_be32(&out[at], static_cast<uint32_t>(data.size()));
    std::memcpy(&out[at + 4], type.data(), 4);
    out.insert(out.end(), data.begin(), data.end());
    const uint32_t crc = lodepng_crc32(&out[at + 4], data.size() + 4);
    out.resize(out.size() + 4);
    put_be32(&out[out.size() - 4], crc);
}

struct Chunk {
    std::string_view type;
    std::span<const uint8_t> data;
};

std::optional<std::vector<Chunk>> chunks_of(const std::span<const uint8_t> png) {
    if (png.size() < 8 || !std::equal(kSignature.begin(), kSignature.end(), png.begin())) return std::nullopt;
    std::vector<Chunk> out;
    for (size_t at = 8;;) {
        if (png.size() - at < 12) return std::nullopt;
        const size_t n = be32(&png[at]);
        if (n > png.size() - at - 12) return std::nullopt;
        out.push_back({std::string_view(reinterpret_cast<const char*>(&png[at + 4]), 4), png.subspan(at + 8, n)});
        at += 12 + n;
        if (out.back().type == "IEND") return at == png.size() ? std::optional(std::move(out)) : std::nullopt;
    }
}

struct Frame {
    uint32_t width = 0, height = 0, x = 0, y = 0;
    // both halves of the delay
    uint32_t delay = 0;
    uint8_t dispose = kKeep, blend = kSource;
    Bytes data{};
    // stored samples, those under 8 bits in a byte each
    Bytes pixels{};
};

struct Animation {
    uint32_t width = 0, height = 0, plays = 0;
    uint8_t depth = 0, color = 0, interlace = 0;
    Bytes palette, transparency;
    // the default image, when it's no part of the animation
    std::optional<Frame> still;
    std::vector<Frame> frames;
    // bytes of a pixel in pixels
    size_t unit = 1;
};

Bytes still_png(const Animation& a, const uint32_t width, const uint32_t height, const uint8_t interlace, const std::span<const uint8_t> data) {
    Bytes out(kSignature.begin(), kSignature.end());
    std::array<uint8_t, 13> header{};
    put_be32(header.data(), width);
    put_be32(header.data() + 4, height);
    header[8] = a.depth;
    header[9] = a.color;
    header[12] = interlace;
    put_chunk(out, "IHDR", header);
    if (!a.palette.empty()) put_chunk(out, "PLTE", a.palette);
    if (!a.transparency.empty()) put_chunk(out, "tRNS", a.transparency);
    put_chunk(out, "IDAT", data);
    put_chunk(out, "IEND", {});
    return out;
}

bool decode(const Animation& a, Frame& f) {
    lodepng::State state;
    state.decoder.color_convert = 0;
    Bytes packed;
    unsigned w = 0, h = 0;
    if (lodepng::decode(packed, w, h, state, still_png(a, f.width, f.height, a.interlace, f.data)) != 0 || w != f.width || h != f.height) return false;
    f.data = {};
    if (a.depth >= 8) {
        f.pixels = std::move(packed);
        return true;
    }
    // lodepng leaves no padding between the rows
    f.pixels.resize(size_t{w} * h);
    for (size_t i = 0; i < f.pixels.size(); ++i) {
        const size_t bit = i * a.depth;
        f.pixels[i] = static_cast<uint8_t>(packed[bit / 8] >> (8 - a.depth - bit % 8) & ((1 << a.depth) - 1));
    }
    return true;
}

std::optional<Animation> read(const std::span<const uint8_t> png) {
    const auto chunks = chunks_of(png);
    if (!chunks || chunks->front().type != "IHDR" || chunks->front().data.size() != 13) return std::nullopt;
    Animation a;
    const auto header = chunks->front().data;
    a.width = be32(&header[0]);
    a.height = be32(&header[4]);
    a.depth = header[8];
    a.color = header[9];
    a.interlace = header[12];
    std::optional<uint32_t> count;
    uint32_t sequence = 0;
    bool image = false;
    Frame* open = nullptr;
    for (const Chunk& c : *chunks) {
        if (c.type == "PLTE") {
            a.palette.assign(c.data.begin(), c.data.end());
        } else if (c.type == "tRNS") {
            a.transparency.assign(c.data.begin(), c.data.end());
        } else if (c.type == "acTL") {
            if (count || image || c.data.size() != 8) return std::nullopt;
            count = be32(&c.data[0]);
            a.plays = be32(&c.data[4]);
        } else if (c.type == "fcTL") {
            if (!count || c.data.size() != 26 || be32(&c.data[0]) != sequence++) return std::nullopt;
            // a frame without data
            if (open && open->data.empty()) return std::nullopt;
            Frame f{.width = be32(&c.data[4]), .height = be32(&c.data[8]), .x = be32(&c.data[12]), .y = be32(&c.data[16]),
                    .delay = be32(&c.data[20]), .dispose = c.data[24], .blend = c.data[25]};
            if (f.width == 0 || f.height == 0 || f.x > a.width || f.y > a.height || f.width > a.width - f.x || f.height > a.height - f.y ||
                f.dispose > kPrevious || f.blend > kOver) return std::nullopt;
            a.frames.push_back(std::move(f));
            open = &a.frames.back();
        } else if (c.type == "IDAT") {
            if (!image) {
                image = true;
                if (!open) {
                    a.still = Frame{.width = a.width, .height = a.height};
                } else if (a.frames.size() != 1 || open->width != a.width || open->height != a.height) {
                    return std::nullopt;
                }
            } else if (a.frames.size() > (a.still ? 0u : 1u)) {
                return std::nullopt;
            }
            Bytes& data = a.still ? a.still->data : a.frames.front().data;
            data.insert(data.end(), c.data.begin(), c.data.end());
        } else if (c.type == "fdAT") {
            if (!image || !open || c.data.size() < 4 || be32(&c.data[0]) != sequence++) return std::nullopt;
            if (!a.still && a.frames.size() == 1) return std::nullopt;
            open->data.insert(open->data.end(), c.data.begin() + 4, c.data.end());
        }
    }
    if (!image || !count || a.frames.empty() || a.frames.size() != *count || a.frames.back().data.empty()) return std::nullopt;
    const size_t channels = a.color == 2 ? 3 : a.color == 4 ? 2 : a.color == 6 ? 4 : 1;
    a.unit = a.depth == 16 ? 2 * channels : channels;
    if (a.color == 3) {
        if (a.palette.empty() || a.palette.size() % 3 != 0 || a.palette.size() > 768) return std::nullopt;
        // opaque is what the entries past the end are
        while (!a.transparency.empty() && a.transparency.back() == 255) a.transparency.pop_back();
    }
    for (Frame& f : a.frames) {
        if (!decode(a, f)) return std::nullopt;
    }
    if (a.still && !decode(a, *a.still)) return std::nullopt;
    return a;
}

// red, green, blue and alpha of stored pixels, 16 bits each
class Colors {
public:
    explicit Colors(const Animation& a) : color_(a.color), depth_(a.depth) {
        const unsigned top = (1u << std::min<unsigned>(a.depth, 8)) - 1;
        const auto key = [&](const size_t i) { return static_cast<uint32_t>(a.transparency[2 * i] << 8 | a.transparency[2 * i + 1]); };
        if (color_ == 3) {
            for (size_t i = 0; i < 256; ++i) {
                const bool known = 3 * i < a.palette.size();
                const uint64_t alpha = i < a.transparency.size() ? a.transparency[i] : 255;
                table_[i] = known ? pack(a.palette[3 * i] * 257u, a.palette[3 * i + 1] * 257u, a.palette[3 * i + 2] * 257u, alpha * 257) : kOpaque;
            }
        } else if (color_ == 0) {
            if (a.transparency.size() >= 2) key_ = key(0);
            for (unsigned i = 0; i <= top; ++i) {
                const uint64_t v = i * 65535ull / top;
                table_[i] = pack(v, v, v, key_ == i ? 0 : kOpaque);
            }
        } else if (color_ == 2 && a.transparency.size() >= 6) {
            key_ = uint64_t{key(0)} << 32 | uint64_t{key(1)} << 16 | key(2);
        }
        // the pixel a cleared canvas holds, or any other that shows nothing
        blank_ = find([](const uint64_t v) { return v == 0; }, a.unit);
        clear_ = blank_ ? blank_ : find([](const uint64_t v) { return (v & kOpaque) == 0; }, a.unit);
    }

    [[nodiscard]] uint64_t operator()(const uint8_t* p) const {
        const auto two = [&](const size_t i) { return static_cast<uint64_t>(p[2 * i] << 8 | p[2 * i + 1]); };
        switch (color_) {
            case 0:
                if (depth_ == 16) return pack(two(0), two(0), two(0), key_ == two(0) ? 0 : kOpaque);
                [[fallthrough]];
            case 3:
                return table_[*p];
            case 2: {
                const uint64_t r = depth_ == 16 ? two(0) : p[0], g = depth_ == 16 ? two(1) : p[1], b = depth_ == 16 ? two(2) : p[2];
                const uint64_t alpha = key_ == (r << 32 | g << 16 | b) ? 0 : kOpaque;
                return depth_ == 16 ? pack(r, g, b, alpha) : pack(r * 257, g * 257, b * 257, alpha);
            }
            case 4:
                return depth_ == 16 ? pack(two(0), two(0), two(0), two(1)) : pack(p[0] * 257u, p[0] * 257u, p[0] * 257u, p[1] * 257u);
            default:
                return depth_ == 16 ? pack(two(0), two(1), two(2), two(3)) : pack(p[0] * 257u, p[1] * 257u, p[2] * 257u, p[3] * 257u);
        }
    }

    // ffmpeg draws no frame over another with gray or 16-bit samples
    [[nodiscard]] bool blends_anywhere() const { return depth_ <= 8 && color_ != 0 && color_ != 4; }
    [[nodiscard]] const std::optional<Bytes>& blank() const { return blank_; }
    [[nodiscard]] const std::optional<Bytes>& clear() const { return clear_; }

private:
    static uint64_t pack(const uint64_t r, const uint64_t g, const uint64_t b, const uint64_t alpha) { return r << 48 | g << 32 | b << 16 | alpha; }

    template <class Test>
    [[nodiscard]] std::optional<Bytes> find(const Test& test, const size_t unit) const {
        if (color_ == 3 || (color_ == 0 && depth_ < 16)) {
            for (unsigned i = 0; i < (color_ == 3 ? 256u : 1u << depth_); ++i) {
                if (test(table_[i])) return Bytes{static_cast<uint8_t>(i)};
            }
            return std::nullopt;
        }
        // all zeros with an alpha channel, else the color that tRNS makes transparent
        Bytes p(unit, 0);
        if (color_ < 4) {
            if (!key_) return std::nullopt;
            const size_t channels = color_ == 2 ? 3 : 1;
            for (size_t i = 0; i < channels; ++i) {
                const auto v = static_cast<uint16_t>(*key_ >> 16 * (channels - 1 - i));
                if (depth_ == 16) p[2 * i] = static_cast<uint8_t>(v >> 8);
                p[depth_ == 16 ? 2 * i + 1 : i] = static_cast<uint8_t>(v);
            }
        }
        return test((*this)(p.data())) ? std::optional(p) : std::nullopt;
    }

    uint8_t color_, depth_;
    std::array<uint64_t, 256> table_{};
    std::optional<uint64_t> key_;
    std::optional<Bytes> blank_, clear_;
};

// what a decoder shows, as far as every decoder agrees on it
struct Canvas {
    enum State : uint8_t { kKnown, kStored, kBlended };
    uint32_t width;
    std::vector<uint64_t> color;
    // stored: the pixel that gives this color is in pixel; blended: decoders may round it in their own way
    std::vector<uint8_t> state;
    Bytes pixel;
    size_t unit;

    Canvas(const Animation& a, const Colors& colors) : width(a.width), color(size_t{a.width} * a.height, 0), state(color.size(), kKnown), pixel(color.size() * a.unit), unit(a.unit) {
        for (size_t i = 0; i < color.size(); ++i) wipe(i, colors);
    }
    void set(const size_t at, const uint64_t v, const uint8_t* p) {
        color[at] = v;
        state[at] = kStored;
        std::memcpy(&pixel[at * unit], p, unit);
    }
    void wipe(const size_t at, const Colors& colors) {
        color[at] = 0;
        state[at] = colors.blank() ? kStored : kKnown;
        if (colors.blank()) std::memcpy(&pixel[at * unit], colors.blank()->data(), unit);
    }
};

// calls visit(place in the canvas, pixel of the frame, its color, same) and draws the frame, then clears up after it
template <class Visit>
void draw(Canvas& canvas, const Frame& f, const bool first, const Colors& colors, const Visit& visit) {
    struct Saved {
        uint64_t color;
        uint8_t state;
    };
    const uint8_t dispose = first && f.dispose == kPrevious ? kBackground : f.dispose;
    std::vector<Saved> saved;
    Bytes pixels;
    const size_t count = size_t{f.width} * f.height, unit = canvas.unit;
    if (dispose == kPrevious) {
        saved.reserve(count);
        pixels.reserve(count * unit);
    }
    for (size_t i = 0; i < count; ++i) {
        const size_t at = (f.y + i / f.width) * canvas.width + f.x + i % f.width;
        const uint8_t* p = &f.pixels[i * unit];
        const uint64_t v = colors(p), alpha = v & kOpaque;
        if (dispose == kPrevious) {
            saved.push_back({canvas.color[at], canvas.state[at]});
            pixels.insert(pixels.end(), &canvas.pixel[at * unit], &canvas.pixel[at * unit] + unit);
        }
        const bool through = f.blend == kOver && alpha == 0;
        const bool mixes = f.blend == kOver && alpha != 0 && alpha != kOpaque;
        const bool same = through || (!mixes && canvas.state[at] != Canvas::kBlended && canvas.color[at] == v);
        // clearing a place that wasn't clear shows after this frame
        const bool clears = dispose == kBackground && (canvas.state[at] == Canvas::kBlended || canvas.color[at] != 0);
        visit(i, at, p, v, same, clears);
        if (through) continue;
        if (mixes) {
            // any formula will do, as long as it's always the same
            const uint64_t under = canvas.color[at], rest = kOpaque - alpha, back = (under & kOpaque) * rest / kOpaque, whole = alpha + back;
            uint64_t mixed = whole;
            for (int shift = 16; shift < 64; shift += 16) mixed |= ((v >> shift & kOpaque) * alpha + (under >> shift & kOpaque) * back) / whole << shift;
            canvas.color[at] = mixed;
            canvas.state[at] = Canvas::kBlended;
        } else {
            canvas.set(at, v, p);
        }
    }
    if (dispose == kKeep) return;
    for (size_t i = 0; i < count; ++i) {
        const size_t at = (f.y + i / f.width) * canvas.width + f.x + i % f.width;
        if (dispose == kBackground) {
            canvas.wipe(at, colors);
        } else {
            canvas.color[at] = saved[i].color;
            canvas.state[at] = saved[i].state;
            std::memcpy(&canvas.pixel[at * unit], &pixels[i * unit], unit);
        }
    }
}

// a rough idea of how small pixels get
size_t quick_size(const Bytes& pixels, const size_t row) {
    thread_local const std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)> compressor{libdeflate_alloc_compressor(6), &libdeflate_free_compressor};
    if (!compressor) return std::numeric_limits<size_t>::max();
    Bytes out(libdeflate_deflate_compress_bound(compressor.get(), pixels.size()));
    size_t best = libdeflate_deflate_compress(compressor.get(), pixels.data(), pixels.size(), out.data(), out.size());
    // also as differences from the row above
    Bytes up = pixels;
    for (size_t i = pixels.size(); i-- > row;) up[i] = static_cast<uint8_t>(pixels[i] - pixels[i - row]);
    best = std::min(best, libdeflate_deflate_compress(compressor.get(), up.data(), up.size(), out.data(), out.size()));
    return best;
}

// makes the frame cover only what it changes, in the way that looks the smallest, and says how small that is
size_t crop(Frame& f, Canvas& canvas, const bool first, const Colors& colors) {
    const size_t unit = canvas.unit, count = size_t{f.width} * f.height;
    uint32_t left = f.width, top = f.height, right = 0, bottom = 0;
    // the same picture with holes where nothing changes, and with everything filled in
    std::optional<Bytes> holes, filled;
    if (colors.clear() && (f.blend == kOver || colors.blends_anywhere())) holes = Bytes(f.pixels.size());
    filled = Bytes(f.pixels.size());
    std::vector<uint8_t> hole(count), fill(count);
    draw(canvas, f, first, colors, [&](const size_t i, const size_t at, const uint8_t* p, const uint64_t v, const bool same, const bool clears) {
        if (!same || clears) {
            const auto x = static_cast<uint32_t>(i % f.width), y = static_cast<uint32_t>(i / f.width);
            left = std::min(left, x);
            right = std::max(right, x + 1);
            top = std::min(top, y);
            bottom = std::max(bottom, y + 1);
        }
        const uint64_t alpha = v & kOpaque;
        if (holes) {
            std::memcpy(&(*holes)[i * unit], same ? colors.clear()->data() : p, unit);
            hole[i] = same || f.blend == kOver || alpha == kOpaque;
        }
        const bool through = f.blend == kOver && alpha == 0;
        std::memcpy(&(*filled)[i * unit], through ? &canvas.pixel[at * unit] : p, unit);
        fill[i] = through ? canvas.state[at] == Canvas::kStored : f.blend == kSource || alpha == kOpaque;
    });
    // a frame that changes nothing still needs a pixel
    if (right == 0) left = top = 0, right = bottom = 1;

    const uint32_t width = right - left, height = bottom - top;
    auto cut = [&](const Bytes& from) {
        Bytes out(size_t{width} * height * unit);
        for (size_t y = 0; y < height; ++y) std::memcpy(&out[y * width * unit], &from[((top + y) * f.width + left) * unit], width * unit);
        return out;
    };
    auto fits = [&](const std::vector<uint8_t>& ok) {
        for (size_t y = top; y < bottom; ++y) {
            for (size_t x = left; x < right; ++x) {
                if (!ok[y * f.width + x]) return false;
            }
        }
        return true;
    };
    Bytes best = cut(f.pixels);
    size_t size = quick_size(best, width * unit);
    uint8_t blend = f.blend;
    auto consider = [&](const Bytes& from, const uint8_t how) {
        Bytes other = cut(from);
        if (const size_t s = quick_size(other, width * unit); s < size) {
            best = std::move(other);
            size = s;
            blend = how;
        }
    };
    if (holes && fits(hole)) consider(*holes, kOver);
    if (fits(fill)) {
        if (f.blend == kOver && !colors.blends_anywhere()) size = std::numeric_limits<size_t>::max();
        consider(*filled, kSource);
    }
    f.pixels = std::move(best);
    f.blend = blend;
    f.x += left;
    f.y += top;
    f.width = width;
    f.height = height;
    return size;
}

size_t crop_all(Animation& a) {
    const Colors colors(a);
    Canvas canvas(a, colors);
    size_t size = 0;
    for (size_t i = 0; i < a.frames.size(); ++i) {
        check_stop();
        // the default image fills the canvas, and ffmpeg wants the same from a first frame that comes after it
        if (i == 0) draw(canvas, a.frames[i], true, colors, [](auto&&...) {});
        else size += crop(a.frames[i], canvas, i == 0, colors);
    }
    return size;
}

// gives an opaque animation a color that shows nothing, for holes in its frames
bool add_clear(Animation& a) {
    if (a.depth != 8 || !a.transparency.empty() || (a.color != 2 && a.color != 3)) return false;
    std::vector<Frame*> all;
    if (a.still) all.push_back(&*a.still);
    for (Frame& f : a.frames) all.push_back(&f);
    if (a.color == 3) {
        if (a.palette.size() >= 768) return false;
        // in front, so that tRNS needs only one entry
        a.palette.insert(a.palette.begin(), 3, 0);
        a.transparency = {0};
        for (Frame* f : all) {
            for (uint8_t& p : f->pixels) ++p;
        }
        return true;
    }
    std::vector<bool> used(size_t{1} << 8 * a.unit);
    for (const Frame* f : all) {
        for (size_t i = 0; i < f->pixels.size(); i += a.unit) {
            size_t v = 0;
            for (size_t k = 0; k < a.unit; ++k) v = v << 8 | f->pixels[i + k];
            used[v] = true;
        }
    }
    const auto unused = std::ranges::find(used, false);
    if (unused == used.end()) return false;
    const auto v = static_cast<size_t>(unused - used.begin());
    for (size_t k = a.unit; k-- > 0;) {
        a.transparency.push_back(0);
        a.transparency.push_back(static_cast<uint8_t>(v >> 8 * k));
    }
    return true;
}

struct Written {
    // the compressed pixels of the default image, when it's no part of the animation, and of the frames
    std::vector<Bytes> data;
    size_t size = 0;
};

// the frame as a still PNG, written without much effort
std::optional<Bytes> plain_png(const Animation& a, const Frame& f) {
    Bytes rows;
    if (a.depth < 8) {
        const size_t row = (size_t{f.width} * a.depth + 7) / 8;
        rows.resize((row + 1) * f.height);
        for (size_t i = 0; i < f.pixels.size(); ++i) {
            const size_t bit = i % f.width * a.depth;
            rows[i / f.width * (row + 1) + 1 + bit / 8] |= static_cast<uint8_t>(f.pixels[i] << (8 - a.depth - bit % 8));
        }
    } else {
        const size_t row = f.width * a.unit;
        rows.reserve((row + 1) * f.height);
        for (size_t y = 0; y < f.height; ++y) {
            rows.push_back(0);
            rows.insert(rows.end(), f.pixels.begin() + static_cast<std::ptrdiff_t>(y * row), f.pixels.begin() + static_cast<std::ptrdiff_t>((y + 1) * row));
        }
    }
    const std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)> compressor{libdeflate_alloc_compressor(1), &libdeflate_free_compressor};
    if (!compressor) return std::nullopt;
    Bytes data(libdeflate_zlib_compress_bound(compressor.get(), rows.size()));
    data.resize(libdeflate_zlib_compress(compressor.get(), rows.data(), rows.size(), data.data(), data.size()));
    if (data.empty()) return std::nullopt;
    return still_png(a, f.width, f.height, 0, data);
}

std::optional<Written> write_frames(const Animation& a, const Compress& compress) {
    std::vector<const Frame*> all;
    if (a.still) all.push_back(&*a.still);
    for (const Frame& f : a.frames) all.push_back(&f);
    Written out;
    out.data.resize(all.size());
    run_parallel(all.size(), [&](const size_t i) {
        const auto plain = plain_png(a, *all[i]);
        if (!plain) return;
        const Bytes small = compress(*plain);
        const auto before = chunks_of(*plain), after = chunks_of(small);
        if (!after) return;
        // the frames share one header, palette and transparency
        Bytes data;
        size_t same = 0, wanted = 0;
        for (const Chunk& c : *before) wanted += c.type == "IHDR" || c.type == "PLTE" || c.type == "tRNS";
        for (const Chunk& c : *after) {
            if (c.type == "IDAT") data.insert(data.end(), c.data.begin(), c.data.end());
            else if (c.type == "IHDR" || c.type == "PLTE" || c.type == "tRNS") {
                same += std::ranges::any_of(*before, [&](const Chunk& b) { return b.type == c.type && std::ranges::equal(b.data, c.data); }) ? 1 : wanted + 1;
            }
        }
        if (same == wanted) out.data[i] = std::move(data);
    });
    for (const Bytes& d : out.data) {
        if (d.empty()) return std::nullopt;
        out.size += d.size();
    }
    return out;
}

} // namespace

std::optional<std::vector<uint8_t>> rewrite(const std::span<const uint8_t> png, const Compress& compress) {
    auto a = read(png);
    if (!a) return std::nullopt;
    const auto chunks = *chunks_of(png);
    bool shifted = false;
    // a histogram has a value for each palette entry
    if (std::ranges::none_of(chunks, [](const Chunk& c) { return c.type == "hIST"; })) {
        Animation other = *a;
        const bool added = add_clear(other);
        // what the chunk and the palette entry take
        const size_t size = crop_all(*a), extra = 24;
        if (added && crop_all(other) + extra < size) {
            a = std::move(other);
            shifted = a->color == 3;
        }
    } else {
        crop_all(*a);
    }
    a->interlace = 0;
    auto written = write_frames(*a, compress);
    if (!written) return std::nullopt;
    if (a->color == 3 && a->depth == 8 && a->palette.size() <= 48) {
        // few colors fit in fewer bits, which isn't always smaller
        const uint8_t depth = std::exchange(a->depth, static_cast<uint8_t>(a->palette.size() <= 6 ? 1 : a->palette.size() <= 12 ? 2 : 4));
        auto packed = write_frames(*a, compress);
        if (packed && packed->size < written->size) written = std::move(packed);
        else a->depth = depth;
    }

    Bytes out(kSignature.begin(), kSignature.end());
    uint32_t sequence = 0;
    size_t next = 0;
    bool image = false;
    auto control = [&](const Frame& f) {
        std::array<uint8_t, 26> d{};
        put_be32(&d[0], sequence++);
        put_be32(&d[4], f.width);
        put_be32(&d[8], f.height);
        put_be32(&d[12], f.x);
        put_be32(&d[16], f.y);
        put_be32(&d[20], f.delay);
        d[24] = f.dispose;
        d[25] = f.blend;
        put_chunk(out, "fcTL", d);
    };
    bool pending = false;
    auto transparency = [&] {
        if (!a->transparency.empty()) put_chunk(out, "tRNS", a->transparency);
        a->transparency.clear();
    };
    for (const Chunk& c : chunks) {
        // after the palette and before everything that may follow it
        if (c.type == "bKGD" || c.type == "IDAT") transparency();
        if (c.type == "IHDR") {
            Bytes header(c.data.begin(), c.data.end());
            header[8] = a->depth;
            header[12] = 0;
            put_chunk(out, "IHDR", header);
        } else if (c.type == "PLTE") {
            put_chunk(out, "PLTE", a->palette);
        } else if (c.type == "tRNS") {
            transparency();
        } else if (c.type == "bKGD" && shifted && c.data.size() == 1) {
            put_chunk(out, "bKGD", std::array{static_cast<uint8_t>(c.data[0] + 1)});
        } else if (c.type == "fcTL") {
            control(a->frames[next++]);
            pending = true;
        } else if (c.type == "IDAT") {
            if (!std::exchange(image, true)) put_chunk(out, "IDAT", written->data.front());
            pending = false;
        } else if (c.type == "fdAT") {
            if (!std::exchange(pending, false)) continue;
            const Bytes& data = written->data[next - 1 + (a->still ? 1 : 0)];
            Bytes numbered(4);
            put_be32(numbered.data(), sequence++);
            numbered.insert(numbered.end(), data.begin(), data.end());
            put_chunk(out, "fdAT", numbered);
        } else {
            put_chunk(out, c.type, c.data);
        }
    }
    return out;
}

std::optional<std::vector<uint8_t>> join(const std::span<const uint8_t> source, const std::vector<std::vector<uint8_t>>& images) {
    const auto chunks = chunks_of(source);
    if (!read(source) || images.empty()) return std::nullopt;
    std::vector<Bytes> data;
    for (const Bytes& image : images) {
        const auto parts = chunks_of(image);
        if (!parts) return std::nullopt;
        Bytes& all = data.emplace_back();
        for (const Chunk& c : *parts) {
            if (c.type == "IDAT") all.insert(all.end(), c.data.begin(), c.data.end());
        }
    }
    Bytes out(kSignature.begin(), kSignature.end());
    uint32_t sequence = 0;
    size_t next = 0;
    const auto format = *chunks_of(images.front());
    for (const Chunk& c : format) {
        if (c.type == "IHDR" || c.type == "PLTE" || c.type == "tRNS") put_chunk(out, c.type, c.data);
    }
    bool image = false, pending = false;
    for (const Chunk& c : *chunks) {
        if (c.type == "acTL") {
            put_chunk(out, "acTL", c.data);
        } else if (c.type == "fcTL") {
            if (c.data.size() != 26) return std::nullopt;
            Bytes control(c.data.begin(), c.data.end());
            put_be32(control.data(), sequence++);
            put_chunk(out, "fcTL", control);
            pending = true;
        } else if (c.type == "IDAT") {
            if (std::exchange(image, true)) continue;
            put_chunk(out, "IDAT", data[next++]);
            pending = false;
        } else if (c.type == "fdAT") {
            if (!std::exchange(pending, false)) continue;
            if (next == data.size()) return std::nullopt;
            Bytes numbered(4);
            put_be32(numbered.data(), sequence++);
            numbered.insert(numbered.end(), data[next].begin(), data[next].end());
            put_chunk(out, "fdAT", numbered);
            ++next;
        }
    }
    if (next != data.size()) return std::nullopt;
    put_chunk(out, "IEND", {});
    return out;
}

bool same_animation(const std::span<const uint8_t> a, const std::span<const uint8_t> b) {
    const auto x = read(a), y = read(b);
    if (!x || !y || x->width != y->width || x->height != y->height || x->plays != y->plays || x->frames.size() != y->frames.size() ||
        x->still.has_value() != y->still.has_value()) return false;
    const Colors cx(*x), cy(*y);
    Canvas px(*x, cx), py(*y, cy);
    std::vector<uint64_t> shown_x = px.color, shown_y = py.color;
    for (size_t i = 0; i < x->frames.size(); ++i) {
        const Frame &fx = x->frames[i], &fy = y->frames[i];
        if (fx.delay != fy.delay) return false;
        // a frame's own pixels win over what the canvas holds once it's cleared up
        auto show = [](std::vector<uint64_t>& shown, Canvas& canvas, const Frame& f, const bool first, const Colors& colors) {
            Frame kept = f;
            kept.dispose = kKeep;
            Canvas copy = canvas;
            draw(copy, kept, first, colors, [](auto&&...) {});
            shown = std::move(copy.color);
            draw(canvas, f, first, colors, [](auto&&...) {});
        };
        show(shown_x, px, fx, i == 0, cx);
        show(shown_y, py, fy, i == 0, cy);
        if (shown_x != shown_y) return false;
    }
    return true;
}

} // namespace chisel::apng
