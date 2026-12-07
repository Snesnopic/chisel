//
// Created by Giuseppe Francione on 20/11/25.
//

#include "../../include/pnm_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include "../../third_party/stb/stb_image.h"
#include <stdexcept>
#include <vector>
#include <fstream>
#include <cstring> // for memcmp
#include <cctype>
#include <optional>
#include <algorithm>
#include <cstdint>
#include <filesystem>


namespace chisel {

namespace {

struct PnmImage {
    int width = 0;
    int height = 0;
    int channels = 0; // 1 or 3
    bool bitmap = false; // P1/P4: pixels are 0 (black) or 255 (white)
    std::vector<uint8_t> pixels; // 8-bit, `channels` interleaved
};

// a file that doesn't hold the image its header describes: left as it is with a warning
class DamagedPnm final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

void pnm_skip_ws_and_comments(std::istream& is) {
    int c;
    while ((c = is.peek()) != EOF) {
        if (std::isspace(c)) { is.get(); continue; }
        if (c == '#') { std::string line; std::getline(is, line); continue; }
        break;
    }
}

int pnm_read_uint(std::istream& is) {
    pnm_skip_ws_and_comments(is);
    int val = 0;
    bool any = false;
    int c;
    while ((c = is.peek()) != EOF && std::isdigit(c)) {
        if (val > 99999999) throw DamagedPnm("number too large");
        val = val * 10 + (is.get() - '0');
        any = true;
    }
    if (!any) throw DamagedPnm("expected a number");
    return val;
}

struct PnmSampleFormat {
    bool binary = false;
    int maxval = 0;
};

// the digit after the 'P' of a P1-P6 file, or 0 for anything else
char pnm_kind(const std::filesystem::path& path) {
    std::ifstream is(path, std::ios::binary);
    char p = 0, digit = 0;
    if (!is.get(p) || !is.get(digit) || p != 'P' || digit < '1' || digit > '6') return 0;
    return digit;
}

// the sample format of a P2, P3, P5 or P6 file, when its header reads
std::optional<PnmSampleFormat> pnm_sample_format(const std::filesystem::path& path) {
    std::ifstream is(path, std::ios::binary);
    char p = 0, digit = 0;
    if (!is.get(p) || !is.get(digit) || p != 'P' || (digit != '2' && digit != '3' && digit != '5' && digit != '6')) {
        return std::nullopt;
    }
    try {
        pnm_read_uint(is);
        pnm_read_uint(is);
        return PnmSampleFormat{.binary = digit == '5' || digit == '6', .maxval = pnm_read_uint(is)};
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

// stb_image only recognizes binary P5/P6, so P1-P4 need to be parsed by hand here
std::optional<PnmImage> decode_ascii_or_bitmap_pnm(const std::filesystem::path& path) {
    std::ifstream is(path, std::ios::binary);
    if (!is) return std::nullopt;

    char p, digit;
    is.get(p);
    is.get(digit);
    if (p != 'P') return std::nullopt;

    PnmImage img;
    switch (digit) {
        case '1': case '4': img.channels = 1; img.bitmap = true; break;
        case '2': img.channels = 1; break;
        case '3': img.channels = 3; break;
        default: return std::nullopt; // P5/P6 handled by stb_image, anything else unsupported
    }

    img.width = pnm_read_uint(is);
    img.height = pnm_read_uint(is);
    if (img.width <= 0 || img.height <= 0) throw DamagedPnm("invalid dimensions");
    int maxval = 1;
    if (digit == '2' || digit == '3') {
        maxval = pnm_read_uint(is);
        if (maxval <= 0 || maxval > 65535) throw DamagedPnm("invalid maxval");
    }

    // the raster needs at least a char per P1 bit, a packed row per P4 line, a digit and a separator per P2/P3 sample
    const std::uint64_t pixel_count = std::uint64_t(img.width) * std::uint64_t(img.height);
    const std::uint64_t sample_count = pixel_count * std::uint64_t(img.channels);
    const std::uint64_t needed = digit == '1' ? pixel_count
                               : digit == '4' ? std::uint64_t((img.width + 7) / 8) * std::uint64_t(img.height)
                                              : 2 * sample_count - 1;
    const auto pos = is.tellg();
    const std::uintmax_t file_size = std::filesystem::file_size(path);
    if (pos < 0 || needed > file_size - std::min<std::uintmax_t>(file_size, static_cast<std::uintmax_t>(pos))) {
        throw DamagedPnm("the header promises more pixels than the file holds");
    }
    img.pixels.resize(static_cast<size_t>(sample_count));

    if (digit == '1') {
        // ascii bitmap: '0' (white) or '1' (black) per pixel, whitespace between them optional
        for (size_t i = 0; i < img.pixels.size(); ++i) {
            pnm_skip_ws_and_comments(is);
            const int bit = is.get();
            if (bit != '0' && bit != '1') throw DamagedPnm("expected 0 or 1 in P1 data");
            img.pixels[i] = (bit == '0') ? 255 : 0;
        }
    } else if (digit == '4') {
        // one whitespace after the height, then rows of packed bits: a first byte of 0x20 is already raster
        if (!std::isspace(is.get())) throw DamagedPnm("malformed P4 header");
        const int row_bytes = (img.width + 7) / 8;
        std::vector<uint8_t> row(static_cast<size_t>(row_bytes));
        for (int y = 0; y < img.height; ++y) {
            is.read(reinterpret_cast<char*>(row.data()), row_bytes);
            if (!is) throw DamagedPnm("truncated P4 data");
            for (int x = 0; x < img.width; ++x) {
                const int bit = (row[static_cast<size_t>(x / 8)] >> (7 - (x % 8))) & 1;
                img.pixels[static_cast<size_t>(y) * static_cast<size_t>(img.width) + static_cast<size_t>(x)] = bit ? 0 : 255;
            }
        }
    } else {
        // P2/P3: whitespace-separated decimal samples, linearly scaled to 0-255
        for (size_t i = 0; i < img.pixels.size(); ++i) {
            const int sample = pnm_read_uint(is);
            if (sample > maxval) throw DamagedPnm("sample above maxval");
            img.pixels[i] = (maxval == 255) ? static_cast<uint8_t>(sample)
                                             : static_cast<uint8_t>((sample * 255 + maxval / 2) / maxval);
        }
    }

    return img;
}

} // namespace

void PnmProcessor::recompress(const std::filesystem::path& input,
                              const std::filesystem::path& output, const ProcessingOptions &) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input.string(), get_name());

    // the output has maxval 255: a wider one would lose precision, and stb reads binary samples below 255 unscaled
    if (const auto format = pnm_sample_format(input);
        format && format->maxval != 255 && (format->maxval > 255 || format->binary)) {
        Logger::log(LogLevel::Info, "maxval " + std::to_string(format->maxval) + " kept as it is: " + input.string(), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    }

    int width, height, channels, desired_channels;
    bool bitmap = false;
    std::vector<uint8_t> owned_pixels;
    unsigned char* data = nullptr;

    // force loading as grey (1) or rgb (3); alpha not supported in standard pnm
    try {
        // stb also reads TGA, BMP and others: only a P5/P6 header goes to it, or another format would become a PNM
        const char kind = pnm_kind(input);
        if (kind == 0) throw DamagedPnm("not a PNM file");
        if (kind == '5' || kind == '6') {
            FILE* f_in = chisel::open_file(input, "rb");
            if (!f_in) throw std::runtime_error("PnmProcessor: cannot open input");
            if (!stbi_info_from_file(f_in, &width, &height, &channels)) {
                fclose(f_in);
                throw DamagedPnm("P5/P6 header doesn't read");
            }
            desired_channels = (channels == 1) ? 1 : 3;
            data = stbi_load_from_file(f_in, &width, &height, &channels, desired_channels);
            fclose(f_in);

            if (!data) throw DamagedPnm("P5/P6 data doesn't decode");
        } else {
            // P1-P4: not recognized by stb_image at all, parse by hand
            auto img = decode_ascii_or_bitmap_pnm(input);
            if (!img) {
                Logger::log(LogLevel::Error, "Failed to parse pnm header", get_name());
                throw std::runtime_error("PnmProcessor: invalid input");
            }
            width = img->width;
            height = img->height;
            desired_channels = img->channels;
            bitmap = img->bitmap;
            owned_pixels = std::move(img->pixels);
            if (bitmap) {
                // a bitmap stays a bitmap: P4 rows, 1 for black, padded to a byte
                const auto w = static_cast<size_t>(width);
                const size_t row_bytes = (w + 7) / 8;
                std::vector<uint8_t> packed(row_bytes * static_cast<size_t>(height), 0);
                for (size_t y = 0; y < static_cast<size_t>(height); ++y) {
                    for (size_t x = 0; x < w; ++x) {
                        if (owned_pixels[y * w + x] == 0) {
                            packed[y * row_bytes + x / 8] |= static_cast<uint8_t>(0x80u >> (x % 8));
                        }
                    }
                }
                owned_pixels = std::move(packed);
            }
            data = owned_pixels.data();
        }
    } catch (const DamagedPnm& e) {
        Logger::log(LogLevel::Warning, "Damaged PNM (" + std::string(e.what()) + "), left as is: " + input.string(), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    }

    FILE* f_out = chisel::open_file(output, "wb");
    if (!f_out) {
        if (owned_pixels.empty()) stbi_image_free(data);
        throw std::runtime_error("PnmProcessor: cannot open output");
    }

    // write header: p4 (bitmap), p5 (grey binary) or p6 (rgb binary)
    const int header = bitmap ? fprintf(f_out, "P4\n%d %d\n", width, height)
                              : fprintf(f_out, "%s\n%d %d\n255\n", desired_channels == 1 ? "P5" : "P6", width, height);
    if (header < 0) {
        if (owned_pixels.empty()) stbi_image_free(data);
        fclose(f_out);
        throw std::runtime_error("PnmProcessor: write header failed");
    }

    // write raw binary data
    const size_t data_size = bitmap ? owned_pixels.size()
                                    : static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * static_cast<std::size_t>(desired_channels);
    if (fwrite(data, 1, data_size, f_out) != data_size) {
        if (owned_pixels.empty()) stbi_image_free(data);
        fclose(f_out);
        throw std::runtime_error("PnmProcessor: write data failed");
    }

    const bool closed = fclose(f_out) == 0;
    if (owned_pixels.empty()) stbi_image_free(data);
    if (!closed) throw std::runtime_error("PnmProcessor: write data failed");

    Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
}

std::string PnmProcessor::get_raw_checksum(const std::filesystem::path& /*file_path*/) const {
    return "";
}

bool PnmProcessor::raw_equal(const std::filesystem::path& a,
                             const std::filesystem::path& b) const {
    // helper to load data via stb_image (P5/P6) or the manual parser (P1-P4)
    auto load = [](const std::filesystem::path& p, int& w, int& h, int& c) -> std::vector<uint8_t> {
        FILE* f = (pnm_kind(p) == '5' || pnm_kind(p) == '6') ? chisel::open_file(p, "rb") : nullptr;
        if (f) {
            unsigned char* d = stbi_load_from_file(f, &w, &h, &c, 0);
            fclose(f);
            if (d) {
                std::vector<uint8_t> out(d, d + static_cast<size_t>(w) * static_cast<size_t>(h) * static_cast<size_t>(c));
                stbi_image_free(d);
                return out;
            }
        }
        try {
            auto img = decode_ascii_or_bitmap_pnm(p);
            if (!img) return {};
            w = img->width; h = img->height; c = img->channels;
            return std::move(img->pixels);
        } catch (const std::exception&) {
            return {};
        }
    };

    int w1, h1, c1, w2, h2, c2;
    const auto d1 = load(a, w1, h1, c1);
    const auto d2 = load(b, w2, h2, c2);

    if (d1.empty() || d2.empty()) return false;
    return w1 == w2 && h1 == h2 && c1 == c2 && d1 == d2;
}

} // namespace chisel
