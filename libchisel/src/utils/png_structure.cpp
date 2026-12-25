//
// Created by Giuseppe Francione on 24/09/26.
//

#include "../../include/png_structure.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/jpeg_structure.hpp"
#include <png.h>
#include <zlib.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>

namespace chisel::png {

namespace {

constexpr std::array<unsigned char, 8> kSignature = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};

struct ChunkRef {
    std::size_t offset = 0; // of the length field
    std::size_t size = 0;   // length, type, data and crc
    std::string_view type;
};

// every chunk up to IEND included, or nothing for a malformed stream
std::optional<std::vector<ChunkRef>> chunk_list(const std::span<const unsigned char> data) {
    if (data.size() < kSignature.size() || !std::equal(kSignature.begin(), kSignature.end(), data.begin())) {
        return std::nullopt;
    }
    std::vector<ChunkRef> chunks;
    for (std::size_t pos = kSignature.size();;) {
        if (data.size() - pos < 12) return std::nullopt;
        const std::uint32_t length = read_be32(data.data() + pos);
        if (length > data.size() - pos - 12) return std::nullopt;
        chunks.push_back({.offset=pos, .size=std::size_t{length} + 12,
                          .type=std::string_view(reinterpret_cast<const char*>(data.data() + pos + 4), 4)});
        pos += chunks.back().size;
        if (chunks.back().type == "IEND") return chunks;
    }
}

enum class Carry { Keep, Drop, Retyped, ColorBound, Block };

bool is_image_chunk(const std::string_view type) {
    return type == "IHDR" || type == "PLTE" || type == "tRNS" || type == "IDAT" || type == "IEND";
}

Carry classify(const std::string_view type, const bool preserve_metadata, const bool keep_animation) {
    using namespace std::string_view_literals;
    // encoders write these anew
    if (is_image_chunk(type)) return Carry::Drop;
    if (type == "acTL" || type == "fcTL" || type == "fdAT") return keep_animation ? Carry::Keep : Carry::Drop;
    // how the image looks or is used, kept without metadata too
    for (const auto kept : {"iCCP"sv, "sRGB"sv, "gAMA"sv, "cHRM"sv, "cICP"sv, "mDCV"sv, "cLLI"sv, "sTER"sv,
                            "npTc"sv, "npLb"sv, "npOl"sv}) {
        if (type == kept) return Carry::Keep;
    }
    if (!preserve_metadata) return Carry::Drop;
    // values given in terms of the source's color type, bit depth or palette: these two can be written for another
    if (type == "bKGD" || type == "sBIT") return Carry::Retyped;
    // these can't: a histogram follows the palette's entries, a calibration the stored sample values
    if (type == "hIST" || type == "pCAL") return Carry::ColorBound;
    // apple's index of offsets into the image data, stale once that's rewritten
    if (type == "iDOT") return Carry::Drop;
    for (const auto known : {"tEXt"sv, "zTXt"sv, "iTXt"sv, "eXIf"sv, "tIME"sv, "pHYs"sv, "oFFs"sv, "sCAL"sv,
                             "sPLT"sv, "gIFg"sv, "gIFx"sv, "dSIG"sv, "caBX"sv}) {
        if (type == known) return Carry::Keep;
    }
    // a lowercase last letter marks chunks that stay valid whatever happens to the image data
    return (static_cast<unsigned char>(type[3]) & 0x20) != 0 ? Carry::Keep : Carry::Block;
}

std::vector<unsigned char> make_chunk(const std::string_view type, const std::span<const unsigned char> data) {
    std::vector<unsigned char> chunk(8);
    write_be32(chunk.data(), static_cast<std::uint32_t>(data.size()));
    std::memcpy(chunk.data() + 4, type.data(), 4);
    chunk.insert(chunk.end(), data.begin(), data.end());
    chunk.resize(chunk.size() + 4);
    write_be32(chunk.data() + chunk.size() - 4,
               static_cast<std::uint32_t>(crc32(0, chunk.data() + 4, static_cast<uInt>(chunk.size() - 8))));
    return chunk;
}

/**
 * @brief Without metadata, what of a dropped chunk still changes how the image looks: the EXIF orientation
 *        and color space, and pixels that aren't square.
 * @return The chunk to carry instead, or nothing.
 */
std::optional<std::vector<unsigned char>> appearance_chunk(const std::string_view type,
                                                           const std::span<const unsigned char> data) {
    if (type == "eXIf") {
        const auto exif = jpeg::appearance_exif(data, false);
        return exif ? std::optional(make_chunk(type, *exif)) : std::nullopt;
    }
    if (type == "pHYs" && data.size() == 9 && read_be32(data.data()) != read_be32(data.data() + 4)) {
        return make_chunk(type, data);
    }
    return std::nullopt;
}

} // namespace

std::optional<std::size_t> image_end(const std::span<const unsigned char> data) {
    const auto chunks = chunk_list(data);
    if (!chunks) return std::nullopt;
    return chunks->back().offset + chunks->back().size;
}

std::optional<std::vector<unsigned char>> image_only(const std::span<const unsigned char> png) {
    const auto chunks = chunk_list(png);
    if (!chunks) return std::nullopt;
    std::vector<unsigned char> image(kSignature.begin(), kSignature.end());
    image.reserve(png.size());
    for (const auto& chunk : *chunks) {
        if (!is_image_chunk(chunk.type)) continue;
        const auto bytes = png.subspan(chunk.offset, chunk.size);
        image.insert(image.end(), bytes.begin(), bytes.end());
    }
    return image;
}

std::optional<std::vector<unsigned char>> trailing_data(const std::filesystem::path& file) {
    std::vector<unsigned char> data;
    if (!read_file(file, data)) return std::nullopt;
    const auto end = image_end(data);
    if (!end) return std::nullopt;
    return std::vector<unsigned char>(data.begin() + static_cast<std::ptrdiff_t>(*end), data.end());
}

std::optional<CarriedChunks> carried_chunks(const std::vector<unsigned char>& png, const bool preserve_metadata,
                                            const bool keep_animation) {
    const auto chunks = chunk_list(png);
    if (!chunks) return std::nullopt;
    CarriedChunks carried;
    std::size_t group = 0;
    for (const auto& chunk : *chunks) {
        if (chunk.type == "PLTE") group = std::max<std::size_t>(group, 1);
        if (chunk.type == "IDAT") group = 2;
        const Carry carry = classify(chunk.type, preserve_metadata, keep_animation);
        switch (carry) {
            case Carry::Drop:
                if (!preserve_metadata) {
                    const auto data = std::span(png).subspan(chunk.offset + 8, chunk.size - 12);
                    if (auto kept = appearance_chunk(chunk.type, data)) carried.groups[group].push_back(std::move(*kept));
                }
                break;
            case Carry::Block:
                carried.blocked = true;
                break;
            case Carry::Retyped:
            case Carry::ColorBound:
                (carry == Carry::Retyped ? carried.retyped : carried.color_bound) = true;
                [[fallthrough]];
            case Carry::Keep:
                carried.groups[group].emplace_back(png.begin() + static_cast<std::ptrdiff_t>(chunk.offset),
                                                   png.begin() + static_cast<std::ptrdiff_t>(chunk.offset + chunk.size));
                break;
        }
    }
    return carried;
}

bool insert_chunks(std::vector<unsigned char>& png, const CarriedChunks& chunks) {
    const auto layout = chunk_list(png);
    if (!layout) return false;
    std::optional<std::size_t> palette, image, end;
    for (const auto& chunk : *layout) {
        if (chunk.type == "PLTE" && !palette) palette = chunk.offset;
        if ((chunk.type == "IDAT" || chunk.type == "fcTL") && !image) image = chunk.offset;
        if (chunk.type == "IEND") end = chunk.offset;
    }
    if (!image || !end) return false;
    const std::array<std::size_t, 3> at = {std::min(palette.value_or(*image), *image), *image, *end};
    // from the back, so the earlier offsets stay valid
    for (std::size_t g = at.size(); g-- > 0;) {
        std::vector<unsigned char> block;
        for (const auto& chunk : chunks.groups[g]) block.insert(block.end(), chunk.begin(), chunk.end());
        png.insert(png.begin() + static_cast<std::ptrdiff_t>(at[g]), block.begin(), block.end());
    }
    return true;
}

namespace {

struct ColorMode {
    unsigned type = 0;
    unsigned depth = 0;
    std::span<const unsigned char> palette;
};

std::optional<ColorMode> color_mode(const std::span<const unsigned char> png,
                                    const std::vector<ChunkRef>& chunks) {
    if (chunks.empty() || chunks.front().type != "IHDR" || chunks.front().size != 25) return std::nullopt;
    ColorMode mode{.type=png[chunks.front().offset + 17], .depth=png[chunks.front().offset + 16]};
    for (const auto& chunk : chunks) {
        if (chunk.type == "PLTE") {
            mode.palette = png.subspan(chunk.offset + 8, chunk.size - 12);
            break;
        }
    }
    return mode;
}

std::string_view chunk_type(const std::vector<unsigned char>& chunk) {
    return std::string_view(reinterpret_cast<const char*>(chunk.data() + 4), 4);
}

std::span<const unsigned char> chunk_data(const std::vector<unsigned char>& chunk) {
    return std::span(chunk).subspan(8, chunk.size() - 12);
}

bool has_color(const unsigned type) { return type == 2 || type == 3 || type == 6; }

// the color space in an iCCP chunk's profile header
IccSpace profile_space(const std::span<const unsigned char> data) {
    const auto name_end = std::find(data.begin(), data.end(), 0);
    if (name_end == data.end() || data.end() - name_end < 2) return IccSpace::Other;
    const std::span<const unsigned char> stream(name_end + 2, data.end());
    std::array<unsigned char, 20> header{};
    z_stream z{};
    if (inflateInit(&z) != Z_OK) return IccSpace::Other;
    z.next_in = const_cast<Bytef*>(stream.data());
    z.avail_in = static_cast<uInt>(std::min<std::size_t>(stream.size(), UINT32_MAX));
    z.next_out = header.data();
    z.avail_out = static_cast<uInt>(header.size());
    inflate(&z, Z_SYNC_FLUSH);
    const bool full = z.avail_out == 0;
    inflateEnd(&z);
    if (!full) return IccSpace::Other;
    const std::string_view space(reinterpret_cast<const char*>(header.data() + 16), 4);
    return space == "RGB " ? IccSpace::Rgb : space == "GRAY" ? IccSpace::Gray : IccSpace::Other;
}

IccSpace profile_space(const std::span<const unsigned char> png, const std::vector<ChunkRef>& chunks) {
    for (const auto& chunk : chunks) {
        if (chunk.type == "iCCP") return profile_space(png.subspan(chunk.offset + 8, chunk.size - 12));
    }
    return IccSpace::None;
}

// a gray profile goes with gray color types, an rgb one with the others
bool fits_profile(const IccSpace space, const unsigned type) {
    if (space == IccSpace::Rgb) return has_color(type);
    if (space == IccSpace::Gray) return !has_color(type);
    return true;
}
bool has_alpha(const unsigned type) { return type == 4 || type == 6; }

// the largest value a sample can hold, 8 bits for a palette's entries
unsigned sample_max(const ColorMode& mode) { return (1u << (mode.type == 3 ? 8 : mode.depth)) - 1; }

// a background color as 16-bit samples, from a bKGD written for mode
std::optional<std::array<unsigned, 3>> read_background(const std::span<const unsigned char> data,
                                                       const ColorMode& mode) {
    const unsigned max = sample_max(mode);
    // every bit depth divides 16, so the scaling is exact
    const unsigned scale = 65535 / max;
    std::array<unsigned, 3> color{};
    if (mode.type == 3) {
        if (data.size() != 1 || std::size_t{data[0]} * 3 + 3 > mode.palette.size()) return std::nullopt;
        for (std::size_t c = 0; c < 3; ++c) color[c] = mode.palette[std::size_t{data[0]} * 3 + c] * scale;
        return color;
    }
    const std::size_t samples = has_color(mode.type) ? 3 : 1;
    if (data.size() != samples * 2) return std::nullopt;
    for (std::size_t c = 0; c < 3; ++c) {
        const unsigned value = read_be16(data.data() + 2 * (samples == 3 ? c : 0));
        if (value > max) return std::nullopt;
        color[c] = value * scale;
    }
    return color;
}

// the bKGD data for mode, or nothing when mode can't hold the color exactly; a palette may gain the color
std::optional<std::vector<unsigned char>> write_background(const std::array<unsigned, 3>& color, const ColorMode& mode,
                                                           std::vector<unsigned char>& palette_entry) {
    const unsigned scale = 65535 / sample_max(mode);
    for (const unsigned value : color) {
        if (value % scale != 0) return std::nullopt;
    }
    if (!has_color(mode.type)) {
        if (color[0] != color[1] || color[1] != color[2]) return std::nullopt;
        std::vector<unsigned char> data(2);
        write_be16(data.data(), static_cast<std::uint16_t>(color[0] / scale));
        return data;
    }
    if (mode.type != 3) {
        std::vector<unsigned char> data(6);
        for (std::size_t c = 0; c < 3; ++c) write_be16(data.data() + 2 * c, static_cast<std::uint16_t>(color[c] / scale));
        return data;
    }
    const std::size_t entries = mode.palette.size() / 3;
    for (std::size_t i = 0; i < entries; ++i) {
        if (mode.palette[3 * i] * scale == color[0] && mode.palette[3 * i + 1] * scale == color[1] &&
            mode.palette[3 * i + 2] * scale == color[2]) {
            return std::vector<unsigned char>{static_cast<unsigned char>(i)};
        }
    }
    // a new entry no pixel uses, if the indices of this bit depth reach it
    if (entries >= std::min<std::size_t>(256, std::size_t{1} << mode.depth)) return std::nullopt;
    palette_entry = {static_cast<unsigned char>(color[0] / scale), static_cast<unsigned char>(color[1] / scale),
                     static_cast<unsigned char>(color[2] / scale)};
    return std::vector<unsigned char>{static_cast<unsigned char>(entries)};
}

// the sBIT data for mode: gray takes the most significant of the color channels, and an alpha channel the source
// lacked counts as fully significant
std::optional<std::vector<unsigned char>> retype_significant_bits(const std::span<const unsigned char> data,
                                                                  const ColorMode& from, const ColorMode& to) {
    const std::size_t color_samples = has_color(from.type) ? 3 : 1;
    if (data.size() != color_samples + (has_alpha(from.type) ? 1 : 0)) return std::nullopt;
    for (const unsigned char bits : data) {
        if (bits == 0 || bits > (from.type == 3 ? 8 : from.depth)) return std::nullopt;
    }
    const unsigned limit = to.type == 3 ? 8 : to.depth;
    std::array<unsigned, 3> color{};
    for (std::size_t c = 0; c < 3; ++c) color[c] = data[color_samples == 3 ? c : 0];
    const unsigned alpha = has_alpha(from.type) ? data[color_samples] : limit;
    std::vector<unsigned char> out;
    if (has_color(to.type)) {
        for (const unsigned bits : color) out.push_back(static_cast<unsigned char>(std::min(bits, limit)));
    } else {
        out.push_back(static_cast<unsigned char>(std::min(std::max({color[0], color[1], color[2]}), limit)));
    }
    if (has_alpha(to.type)) out.push_back(static_cast<unsigned char>(std::min(alpha, limit)));
    return out;
}

} // namespace

IccSpace icc_space(const std::span<const unsigned char> png) {
    const auto chunks = chunk_list(png);
    return chunks ? profile_space(png, *chunks) : IccSpace::None;
}

std::optional<CarriedChunks> retype_chunks(const CarriedChunks& carried, const std::span<const unsigned char> source,
                                           std::vector<unsigned char>& result) {
    const auto source_chunks = chunk_list(source);
    const auto result_chunks = chunk_list(result);
    if (!source_chunks || !result_chunks) return std::nullopt;
    const auto from = color_mode(source, *source_chunks);
    const auto to = color_mode(result, *result_chunks);
    if (!from || !to) return std::nullopt;
    // the carried profile must still suit the image, if it did
    const IccSpace icc = profile_space(source, *source_chunks);
    if (fits_profile(icc, from->type) && !fits_profile(icc, to->type)) return std::nullopt;
    if (!carried.retyped) return carried;
    if (to->type == 3 && to->palette.empty()) return std::nullopt;

    CarriedChunks retyped = carried;
    std::vector<unsigned char> palette_entry;
    for (auto& group : retyped.groups) group.clear();
    std::array<std::vector<std::vector<unsigned char>>, 3> moved;
    for (std::size_t g = 0; g < carried.groups.size(); ++g) {
        for (const auto& chunk : carried.groups[g]) {
            const auto type = chunk_type(chunk);
            // one of each at most
            if ((type == "bKGD" && !moved[1].empty()) || (type == "sBIT" && !moved[0].empty())) return std::nullopt;
            if (type == "bKGD") {
                const auto color = read_background(chunk_data(chunk), *from);
                if (!color) return std::nullopt;
                const auto data = write_background(*color, *to, palette_entry);
                if (!data) return std::nullopt;
                // after the palette, if the result has one
                moved[1].push_back(make_chunk(type, *data));
            } else if (type == "sBIT") {
                const auto data = retype_significant_bits(chunk_data(chunk), *from, *to);
                if (!data) return std::nullopt;
                // before the palette
                moved[0].push_back(make_chunk(type, *data));
            } else {
                retyped.groups[g].push_back(chunk);
            }
        }
    }
    for (std::size_t g = 0; g < moved.size(); ++g) {
        retyped.groups[g].insert(retyped.groups[g].end(), moved[g].begin(), moved[g].end());
    }
    if (!palette_entry.empty()) {
        for (const auto& chunk : *result_chunks) {
            if (chunk.type != "PLTE") continue;
            std::vector<unsigned char> palette(result.begin() + static_cast<std::ptrdiff_t>(chunk.offset + 8),
                                               result.begin() + static_cast<std::ptrdiff_t>(chunk.offset + chunk.size - 4));
            palette.insert(palette.end(), palette_entry.begin(), palette_entry.end());
            const auto rebuilt = make_chunk("PLTE", palette);
            const auto at = result.begin() + static_cast<std::ptrdiff_t>(chunk.offset);
            result.erase(at, at + static_cast<std::ptrdiff_t>(chunk.size));
            result.insert(result.begin() + static_cast<std::ptrdiff_t>(chunk.offset), rebuilt.begin(), rebuilt.end());
            break;
        }
    }
    return retyped;
}

namespace {

// owned through a pointer taken before setjmp, so a longjmp leaves it intact
struct ImageScan {
    std::span<const unsigned char> data;
    std::size_t pos = 0;
    std::string error;
    std::vector<unsigned char> row;
    std::vector<png_bytep> rows;
};

void image_scan_read(png_structp png, png_bytep out, const png_size_t size) {
    auto* scan = static_cast<ImageScan*>(png_get_io_ptr(png));
    if (size > scan->data.size() - scan->pos) png_error(png, "truncated");
    std::memcpy(out, scan->data.data() + scan->pos, size);
    scan->pos += size;
}

[[noreturn]] void image_scan_error(png_structp png, png_const_charp msg) {
    static_cast<ImageScan*>(png_get_error_ptr(png))->error = msg ? msg : "unknown error";
    png_longjmp(png, 1);
}

void image_scan_warning(png_structp, png_const_charp) {}

} // namespace

ImageCheck check_image(const std::span<const unsigned char> data) {
    ImageCheck result;
    const auto scan = std::make_unique<ImageScan>();
    scan->data = data;
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, scan.get(), image_scan_error, image_scan_warning);
    if (!png) {
        result.error = "out of memory";
        return result;
    }
    png_infop info = png_create_info_struct(png);
    struct Destroy {
        png_structp& png;
        png_infop& info;
        ~Destroy() { png_destroy_read_struct(&png, info ? &info : nullptr, nullptr); }
    } destroy{png, info};
    if (!info) {
        result.error = "out of memory";
        return result;
    }
    if (setjmp(png_jmpbuf(png))) {
        result.error = scan->error;
        return result;
    }

    png_set_read_fn(png, scan.get(), image_scan_read);
    png_set_benign_errors(png, 1);
    png_set_crc_action(png, PNG_CRC_ERROR_QUIT, PNG_CRC_ERROR_QUIT);
    // libpng tracks the largest index itself, as long as no transform expands the palette first
    png_set_check_for_invalid_index(png, 1);
    png_read_info(png, info);
    png_set_interlace_handling(png);
    png_read_update_info(png, info);
    // every row lands in the same buffer: only the reading and the indices matter
    scan->row.resize(png_get_rowbytes(png, info));

    png_uint_32 images = 1;
    bool animated = false;
#ifdef PNG_APNG_SUPPORTED
    if (png_get_valid(png, info, PNG_INFO_acTL)) {
        png_uint_32 frames = 0, plays = 0;
        png_get_acTL(png, info, &frames, &plays);
        animated = true;
        // a hidden default image is already among them
        images = frames;
    }
#endif
    for (png_uint_32 i = 0; i < images; ++i) {
        png_uint_32 height = png_get_image_height(png, info);
#ifdef PNG_READ_APNG_SUPPORTED
        if (animated) {
            png_read_frame_head(png, info);
            if (png_get_valid(png, info, PNG_INFO_fcTL)) height = png_get_next_frame_height(png, info);
        }
#endif
        scan->rows.assign(height, scan->row.data());
        png_read_image(png, scan->rows.data());
    }
    png_read_end(png, nullptr);

    png_colorp palette = nullptr;
    int palette_size = 0;
    result.readable = true;
    result.palette_out_of_range = png_get_color_type(png, info) == PNG_COLOR_TYPE_PALETTE &&
                                  png_get_PLTE(png, info, &palette, &palette_size) &&
                                  png_get_palette_max(png, info) >= palette_size;
    return result;
}

} // namespace chisel::png
