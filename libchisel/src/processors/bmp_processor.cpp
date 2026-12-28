//
// Created by Giuseppe Francione on 20/11/25.
//

#include "../../include/bmp_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include <algorithm>
#include <array>
#include <fstream>
#include <stdexcept>
#include <vector>
#include <cstdio>
#include <string>
#include <cstdint>
#include <filesystem>

extern "C" {
#include "bmplib.h"

}

namespace {
    // Helper to convert bmplib result codes to readable strings
    std::string bmplib_result_to_string(const BMPRESULT res) {
        switch (res) {
            case BMP_RESULT_OK:        return "OK";
            case BMP_RESULT_INVALID:   return "Invalid pixel data";
            case BMP_RESULT_TRUNCATED: return "File truncated";
            case BMP_RESULT_INSANE:    return "Image dimensions too large (sanity check failed)";
            case BMP_RESULT_PNG:       return "Embedded PNG (unsupported)";
            case BMP_RESULT_JPEG:      return "Embedded JPEG (unsupported)";
            case BMP_RESULT_ERROR:     return "Generic error";
            case BMP_RESULT_ARRAY:     return "OS/2 Bitmap Array (unsupported)";
            default:                   return "Unknown result code (" + std::to_string(res) + ")";
        }
    }

    // a 32-bit BI_RGB pixel's 4th byte is unused for BMP, but Chrome and Firefox read it as alpha unless it's all 0
    bool unused_byte_carries_alpha(const std::filesystem::path& path) {
        using chisel::read_le16, chisel::read_le32;
        const auto data = chisel::read_file(path);
        if (data.size() < 34 || data[0] != 'B' || data[1] != 'M' || read_le32(data.data() + 14) < 40) return false;
        const uint32_t pixel_offset = read_le32(data.data() + 10);
        const auto width = static_cast<int32_t>(read_le32(data.data() + 18));
        const auto height = static_cast<int32_t>(read_le32(data.data() + 22));
        if (read_le16(data.data() + 28) != 32 || read_le32(data.data() + 30) != 0 || width <= 0 || height == 0) return false;
        const uint64_t rows = height < 0 ? static_cast<uint64_t>(-static_cast<int64_t>(height)) : static_cast<uint64_t>(height);
        const uint64_t size = static_cast<uint64_t>(width) * 4 * rows;
        if (pixel_offset > data.size() || size > data.size() - pixel_offset) return false;
        // all 0 or all 255 shows opaque, as the 24-bit rewrite does
        const uint8_t first = data[pixel_offset + 3];
        if (first != 0 && first != 255) return true;
        for (std::size_t i = pixel_offset + 3; i < pixel_offset + size; i += 4) {
            if (data[i] != first) return true;
        }
        return false;
    }

    // bmplib only knows whole dots per inch: the source's pixels per meter go back as they were
    void copy_resolution(const std::filesystem::path& from, FILE* to) {
        std::array<char, 46> head{};
        std::ifstream in(from, std::ios::binary);
        if (!in.read(head.data(), head.size()) || chisel::read_le32(reinterpret_cast<const uint8_t*>(head.data()) + 14) < 40) return;
        if (std::fseek(to, 38, SEEK_SET) != 0 || std::fwrite(head.data() + 38, 1, 8, to) != 8) {
            throw std::runtime_error("BmpProcessor: failed to write the resolution");
        }
    }

    // RAII wrapper for bmphandle to ensure free
    struct ScopedBmp {
        BMPHANDLE h = nullptr;
        FILE* f = nullptr;

        ScopedBmp(const std::filesystem::path& path, const char* mode) {
            // Use chisel::open_file for Unicode support on Windows
            f = chisel::open_file(path, mode);
        }

        ~ScopedBmp() {
            if (h) bmp_free(h);
            if (f) fclose(f);
        }

        // Disable copy
        ScopedBmp(const ScopedBmp&) = delete;
        ScopedBmp& operator=(const ScopedBmp&) = delete;
    };
}

namespace chisel {

void BmpProcessor::recompress(const std::filesystem::path& input,
                              const std::filesystem::path& output, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input.string(), get_name());

    if (unused_byte_carries_alpha(input)) {
        Logger::log(LogLevel::Info, "32-bit BMP whose unused byte holds alpha, kept as it is: " + input.string(), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    }

    // 1. READ
    ScopedBmp in(input, "rb");
    if (!in.f) {
        Logger::log(LogLevel::Error, "Failed to open input BMP", get_name());
        throw std::runtime_error("BmpProcessor: cannot open input");
    }

    in.h = bmpread_new(in.f);
    if (!in.h) throw std::runtime_error("BmpProcessor: failed to create read handle");

    // what bmplib can't read is left as it is: embedded PNG or JPEG data is valid but unsupported, the rest is damage
    const auto keep_original = [&](const BMPRESULT r) {
        std::string err = bmp_errmsg(in.h);
        if (err.empty()) err = bmplib_result_to_string(r);
        if (r == BMP_RESULT_PNG || r == BMP_RESULT_JPEG) {
            Logger::log(LogLevel::Info, std::string("BMP holding ") + (r == BMP_RESULT_PNG ? "PNG" : "JPEG") +
                        " data, left as is: " + input.string(), get_name());
        } else if (r == BMP_RESULT_INSANE) {
            Logger::log(LogLevel::Warning, "BMP whose header claims more than bmplib's limit of " +
                        std::to_string(INSANITY_LIMIT) + " MB, left as is: " + input.string(), get_name());
        } else {
            Logger::log(LogLevel::Warning, "Damaged BMP (" + err + "), left as is: " + input.string(), get_name());
        }
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
    };

    // Load info
    BMPRESULT res = bmpread_load_info(in.h);
    if (res != BMP_RESULT_OK) {
        // If it's an array (BA), extraction should handle it, but recompress can't.
        if (res == BMP_RESULT_ARRAY) {
             Logger::log(LogLevel::Warning, "Input is a Bitmap Array (BA), skipping recompression.", get_name());
             // We stop here without throwing to avoid flagging it as a critical error in the batch
             std::error_code ec;
             std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing, ec);
             Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
             return;
        }

        keep_original(res);
        return;
    }

    // Get dimensions & properties
    int width, height, channels, bits;
    bmpread_dimensions(in.h, &width, &height, &channels, &bits, nullptr);

    // Check for 64-bit BMP
    const bool is_64bit = bmpread_is_64bit(in.h);

    // bmplib writes 8 bits per channel unless told otherwise, which would cut a 10-bit or 16-bit channel
    int channel_bits[4] = {0, 0, 0, 0};
    const bool deep_channels = !is_64bit &&
        bmpread_info_channel_bits(in.h, &channel_bits[0], &channel_bits[1], &channel_bits[2], &channel_bits[3]) == BMP_RESULT_OK &&
        std::ranges::any_of(channel_bits, [](const int b) { return b > 8; });

    // Handle Palette
    unsigned char* img_buffer = nullptr;
    unsigned char* palette = nullptr;
    const int num_colors = bmpread_num_palette_colors(in.h);
    const bool is_indexed = (num_colors > 0);

    if (is_indexed) {
        if (const BMPRESULT r = bmpread_load_palette(in.h, &palette); r != BMP_RESULT_OK) {
            if (palette) free(palette);
            keep_original(r);
            return;
        }
        // If palette loaded, bmplib returns 8-bit indices
        channels = 1;
        bits = 8;
    }

    // the color profile is part of how the image looks, kept without metadata too
    unsigned char* icc_profile = nullptr;
    size_t icc_size = bmpread_iccprofile_size(in.h);
    if (icc_size > 0) {
         // buffer is allocated by bmplib
         if (bmpread_load_iccprofile(in.h, &icc_profile) != BMP_RESULT_OK) {
             // without its profile the image would look different
             if (icc_profile) free(icc_profile);
             if (palette) free(palette);
             Logger::log(LogLevel::Warning, "Unreadable ICC profile, leaving " + input.filename().string() +
                         " unchanged", get_name());
             std::error_code ec;
             std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing, ec);
             if (ec) throw std::runtime_error("BmpProcessor: cannot copy input");
             return;
         }
    }

    // Allocate image buffer
    const size_t buf_size = bmpread_buffersize(in.h);
    img_buffer = static_cast<unsigned char*>(malloc(buf_size));
    if (!img_buffer) {
        if (palette) free(palette);
        if (icc_profile) free(icc_profile);
        throw std::runtime_error("BmpProcessor: malloc failed");
    }

    // Cleanup helper
    auto free_resources = [&]() {
        free(img_buffer);
        if (palette) free(palette);
        if (icc_profile) free(icc_profile);
    };

    // Load Pixels
    res = bmpread_load_image(in.h, &img_buffer);
    if (res != BMP_RESULT_OK) {
        free_resources();
        keep_original(res);
        return;
    }

    // 2. WRITE
    ScopedBmp out(output, "wb");
    if (!out.f) {
        free_resources();
        Logger::log(LogLevel::Error, "Failed to open output BMP", get_name());
        throw std::runtime_error("BmpProcessor: cannot open output");
    }

    out.h = bmpwrite_new(out.f);
    if (!out.h) {
        free_resources();
        throw std::runtime_error("BmpProcessor: failed to create write handle");
    }

    // Basic Setup
    bmpwrite_set_dimensions(out.h, static_cast<unsigned>(width), static_cast<unsigned>(height),
                            static_cast<unsigned>(channels), static_cast<unsigned>(bits));

    // the same bits per channel as the source: its values go into a wider buffer and come back exactly
    if (deep_channels && !is_indexed &&
        bmpwrite_set_output_bits(out.h, channel_bits[0], channel_bits[1], channel_bits[2], channel_bits[3]) != BMP_RESULT_OK) {
        free_resources();
        throw std::runtime_error("BmpProcessor: can't keep the source's bits per channel: " + std::string(bmp_errmsg(out.h)));
    }

    // 64-bit Handling
    if (is_64bit) {
        bmpwrite_set_64bit(out.h);
        Logger::log(LogLevel::Debug, "Encoding as 64-bit BMP", get_name());
    }

    if (icc_size > 0 && icc_profile) {
        bmpwrite_set_iccprofile(out.h, icc_size, icc_profile);
    }

    // Compression Logic
    if (is_indexed) {
        bmpwrite_set_palette(out.h, num_colors, palette);

        // 1-bit / 2-color optimization (Huffman 1D)
        if (num_colors <= 2) {
             // Huffman requires explicit allowance
             bmpwrite_allow_huffman(out.h);
             // Set foreground index optimization (optional but good practice)
             bmpwrite_set_huffman_img_fg_idx(out.h, 1);
             Logger::log(LogLevel::Debug, "Allowed Huffman 1D compression for 1-bit image", get_name());
        }

        // Auto RLE handles RLE8, RLE4 and Huffman if allowed
        bmpwrite_set_rle(out.h, BMP_RLE_AUTO);
        Logger::log(LogLevel::Debug, "Encoding as indexed with auto RLE/Huffman", get_name());
    } else {
        // RGB: RLE24 deliberately not enabled, its compression code collides with BI_JPEG
        Logger::log(LogLevel::Debug, "Encoding as uncompressed RGB/RGBA", get_name());
    }

    // Save
    if (bmpwrite_save_image(out.h, img_buffer) != BMP_RESULT_OK) {
        const std::string err = bmp_errmsg(out.h);
        free_resources();
        Logger::log(LogLevel::Error, "Bmplib write error: " + err, get_name());
        throw std::runtime_error("BmpProcessor: failed to write image");
    }

    free_resources();
    if (options.preserve_metadata) copy_resolution(input, out.f);
    Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
}

bool BmpProcessor::raw_equal(const std::filesystem::path& a,
                             const std::filesystem::path& b) const {
    // indexed images must be loaded via bmpread_load_palette() before bmpread_load_image(), same as
    // recompress(): bmplib's auto-expand-to-RGB(A) path reports a different channel count depending on
    // whether the source was RLE-compressed, which would make an otherwise-identical image compare unequal
    auto load_bytes = [](const std::filesystem::path& path, std::vector<unsigned char>& buf,
                          std::vector<unsigned char>& palette) -> bool {
        ScopedBmp sb(path, "rb");
        if (!sb.f) return false;
        sb.h = bmpread_new(sb.f);
        if (!sb.h) return false;

        if (bmpread_load_info(sb.h) != BMP_RESULT_OK) return false;

        const int num_colors = bmpread_num_palette_colors(sb.h);
        if (num_colors > 0) {
            unsigned char* pal_ptr = nullptr;
            if (bmpread_load_palette(sb.h, &pal_ptr) != BMP_RESULT_OK) return false;
            palette.assign(pal_ptr, pal_ptr + static_cast<size_t>(num_colors) * 4);
        }

        const size_t sz = bmpread_buffersize(sb.h);
        if (sz == 0) return false;

        buf.resize(sz);
        unsigned char* ptr = buf.data();
        return bmpread_load_image(sb.h, &ptr) == BMP_RESULT_OK;
    };

    std::vector<unsigned char> buf_a, buf_b, pal_a, pal_b;
    if (!load_bytes(a, buf_a, pal_a) || !load_bytes(b, buf_b, pal_b)) {
        return false;
    }

    return buf_a == buf_b && pal_a == pal_b;
}

} // namespace chisel