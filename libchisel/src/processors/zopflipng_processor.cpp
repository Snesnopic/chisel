//
// Created by Giuseppe Francione on 19/10/25.
//

#include "../../include/zopflipng_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/png_structure.hpp"
#include "../../include/gpu.hpp"
#include "../../include/thread_pool.hpp"
#include "zopflipng_lib.h"
#include "lodepng/lodepng.h"
#include "zlib_container.h"
#include <array>
#include <filesystem>
#include <fstream>
#include <vector>
#include <string>
#include <stdexcept>
#include <png.h>
#include <zlib.h>
#include <cstring>
#include <cstdint>
#include <memory>
#include <iostream>
#include "file_utils.hpp"


namespace chisel {

namespace fs = std::filesystem;

namespace {

    // wrapper for libpng structures (destroys in case of exceptions)
    struct PngRead {
        png_structp png = nullptr;
        png_infop info = nullptr;

        explicit PngRead() = default;

        ~PngRead() {
            if (png || info) png_destroy_read_struct(&png, &info, nullptr);
        }
    };

    // big-endian rgba16, so 16-bit samples are compared whole
    std::vector<unsigned char> decode_png_rgba16(const std::filesystem::path &file,
                                                 png_uint_32 &width,
                                                 png_uint_32 &height) {
        const unique_FILE fp(chisel::open_file(file.string().c_str(), "rb"));
        if (!fp) throw std::runtime_error("Cannot open PNG: " + file.string());

        PngRead rd;
        rd.png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
        if (!rd.png) {
            throw std::runtime_error("png_create_read_struct failed");
        }

        rd.info = png_create_info_struct(rd.png);
        if (!rd.info) {
            throw std::runtime_error("png_create_info_struct failed");
        }

        if (setjmp(png_jmpbuf(rd.png))) {
            throw std::runtime_error("libpng error while reading " + file.string());
        }

        png_init_io(rd.png, fp.get());
        png_read_info(rd.png, rd.info);

        int bit_depth, color_type;
        png_get_IHDR(rd.png, rd.info, &width, &height, &bit_depth, &color_type, nullptr, nullptr, nullptr);

        // configure transforms for consistent rgba16 output
        if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(rd.png);
        if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(rd.png);
        if (png_get_valid(rd.png, rd.info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(rd.png);
        if (!(color_type & PNG_COLOR_MASK_ALPHA)) png_set_filler(rd.png, 0xFFFF, PNG_FILLER_AFTER);
        if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(rd.png);
        if (bit_depth < 16) png_set_expand_16(rd.png);

        png_read_update_info(rd.png, rd.info);

        const std::size_t rowbytes = png_get_rowbytes(rd.png, rd.info);
        if (rowbytes != static_cast<std::size_t>(width) * 8) {
             throw std::runtime_error("Rowbytes mismatch, expected RGBA16");
        }

        std::vector<unsigned char> image(rowbytes * height);
        std::vector<png_bytep> row_pointers(height);
        for (png_uint_32 y = 0; y < height; ++y) {
            row_pointers[y] = image.data() + y * rowbytes;
        }

        png_read_image(rd.png, row_pointers.data());
        png_read_end(rd.png, rd.info);

        return image;
    }

    // walks the chunk table for acTL, present iff the png is animated
    bool has_actl_chunk(const std::vector<unsigned char>& png) {
        constexpr std::size_t kSigSize = 8;
        if (png.size() < kSigSize + 8) return false;

        std::size_t pos = kSigSize;
        while (pos + 8 <= png.size()) {
            const std::uint32_t length = (static_cast<std::uint32_t>(png[pos]) << 24) |
                                         (static_cast<std::uint32_t>(png[pos + 1]) << 16) |
                                         (static_cast<std::uint32_t>(png[pos + 2]) << 8) |
                                         static_cast<std::uint32_t>(png[pos + 3]);
            const char* type = reinterpret_cast<const char*>(&png[pos + 4]);

            if (std::memcmp(type, "acTL", 4) == 0) return true;
            if (std::memcmp(type, "IDAT", 4) == 0) return false; // acTL must precede IDAT

            pos += 8 + length + 4; // length + type + data + crc
        }
        return false;
    }

    // kStrategyBruteForce excluded, same as zopflipng's own heuristic search
    constexpr std::array<ZopfliPNGFilterStrategy, 8> kAllFilterStrategies = {
        kStrategyZero, kStrategyOne, kStrategyTwo, kStrategyThree, kStrategyFour,
        kStrategyMinSum, kStrategyEntropy, kStrategyPredefined
    };

    // matches ProcessingOptions' own default; above it the user already asked for slower/better
    constexpr size_t kIterationsThreshold = 15;

    // above the threshold, tries every strategy at full zopfli effort instead of zopflipng's single cheap-estimate pick
    void apply_filter_strategy_search(const ProcessingOptions& options, ZopfliPNGOptions& opts) {
        if (options.iterations <= kIterationsThreshold) return;
        opts.auto_filter_strategy = false;
        opts.filter_strategies.assign(kAllFilterStrategies.begin(), kAllFilterStrategies.end());
    }

} // namespace

void ZopfliPngProcessor::recompress(const fs::path& input,
                                    const fs::path& output, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input.string(), get_name());

    try {
        std::vector<unsigned char> origpng;
        try {
            origpng = chisel::read_file(input);
        } catch (const std::exception& e) {
            Logger::log(LogLevel::Error, std::string("Failed to open input file: ") + e.what(), get_name());
            throw std::runtime_error("ZopflipngProcessor: cannot open input");
        }

        const auto end = png::image_end(origpng);
        const auto check = end ? png::check_image(std::span(origpng).first(*end))
                               : png::ImageCheck{.error = "chunks end before IEND"};
        // PngProcessor, which comes first, already warned about these
        if (!check.readable || check.palette_out_of_range) {
            Logger::log(LogLevel::Debug, (check.readable ? std::string("Palette index out of range") :
                        "Damaged PNG data (" + check.error + ")") + ", left as is: " + input.filename().string(),
                        get_name());
            fs::copy_file(input, output, fs::copy_options::overwrite_existing);
            return;
        }
        // data after IEND isn't part of the image, but it's kept
        const std::vector<unsigned char> tail(origpng.begin() + static_cast<std::ptrdiff_t>(*end), origpng.end());
        origpng.resize(*end);

        // fdAT frames are only ever copied byte-for-byte, never re-encoded, so a new color type would desync them
        const bool animated = has_actl_chunk(origpng);
        const auto carried = png::carried_chunks(origpng, options.preserve_metadata, animated);
        if (!carried) throw std::runtime_error("ZopflipngProcessor: malformed PNG");
        if (carried->blocked) {
            Logger::log(LogLevel::Debug, "Unknown chunk that can't outlive a re-encoding, left as is: " +
                        input.filename().string(), get_name());
            fs::copy_file(input, output, fs::copy_options::overwrite_existing);
            return;
        }

        // configure options
        ZopfliPNGOptions opts;
        opts.lossy_transparent = false;
        opts.lossy_8bit = false;
        opts.use_zopfli = true;
        opts.num_iterations = options.iterations;
        opts.num_iterations_large = options.iterations_large;
        apply_filter_strategy_search(options, opts);

        // chunks such as bKGD or sBIT are written in terms of the source's color type, and a container may declare it
        opts.keep_colortype = animated || carried->color_bound || options.keep_pixel_format;
        // on a pool worker, the filter strategies and zopfli's master blocks share the pool; the output stays the same
        ThreadPool* pool = ThreadPool::current();
        if (pool && pool->size() > 1) {
            opts.parallel_for = ThreadPool::parallel_for_c;
            opts.parallel_ctx = pool;
            opts.parallel_width = pool->size();
        }
        if (pool) {
            opts.stop_requested = ThreadPool::stop_requested_c;
            opts.stop_ctx = pool;
        }
        // --gpu: the longest match searches of big blocks run on the GPU; the output stays the same
        if (gpu::zopfli_enabled()) opts.fill_cache = gpu::zopfli_fill_cache;

        // optimize
        std::vector<unsigned char> resultpng;
        const int error = ZopfliPNGOptimize(origpng, opts, false, &resultpng);
        // zopfli stopped early: the result is incomplete
        if (pool && pool->stop_requested()) throw Interrupted{};
        if (error != 0) {
            // lodepng refuses some images libpng reads
            std::vector<unsigned char> pixels;
            unsigned width = 0, height = 0;
            if (const unsigned decode_error = lodepng::decode(pixels, width, height, origpng)) {
                Logger::log(LogLevel::Warning, std::string("PNG lodepng can't read (") +
                            lodepng_error_text(decode_error) + "), left as is: " + input.filename().string(), get_name());
                fs::copy_file(input, output, fs::copy_options::overwrite_existing);
                return;
            }
            Logger::log(LogLevel::Error, "Zopflipng optimization failed for: " + input.string(), get_name());
            throw std::runtime_error("ZopflipngProcessor: optimization failed");
        }

        // the source's ancillary chunks go back verbatim, in their original places
        if (!png::insert_chunks(resultpng, *carried)) {
            throw std::runtime_error("ZopflipngProcessor: cannot insert the PNG chunks");
        }
        resultpng.insert(resultpng.end(), tail.begin(), tail.end());
        if (!write_file(output, resultpng)) {
            throw std::runtime_error("ZopflipngProcessor: cannot write " + output.string());
        }

        Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
    }
    catch (const std::exception& e) {
        Logger::log(LogLevel::Error, std::string("Exception during zopflipng optimization: ") + e.what(), get_name());
        throw;
    }
}

std::string ZopfliPngProcessor::get_raw_checksum(const std::filesystem::path&) const {
    // TODO: implement checksum of raw PNG data
    return "";
}

bool ZopfliPngProcessor::raw_equal(const std::filesystem::path &a,
                                 const std::filesystem::path &b) const {
    png_uint_32 wa, ha, wb, hb;
    std::vector<unsigned char> imgA, imgB;

    try {
        imgA = decode_png_rgba16(a, wa, ha);
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Warning, std::string("Raw_equal: Failed to decode png (a): ") + a.string() + " (" + e.what() + ")", get_name());
        return false;
    }

    try {
        imgB = decode_png_rgba16(b, wb, hb);
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Warning, std::string("Raw_equal: Failed to decode png (b): ") + b.string() + " (" + e.what() + ")", get_name());
        return false;
    }

    if (wa != wb || ha != hb) {
        Logger::log(LogLevel::Debug, "Raw_equal: dimension mismatch", get_name());
        return false;
    }

    if (imgA != imgB) {
        Logger::log(LogLevel::Debug, "Raw_equal: pixel data mismatch", get_name());
        return false;
    }

    const auto tail_a = png::trailing_data(a);
    const auto tail_b = png::trailing_data(b);
    return tail_a && tail_b && *tail_a == *tail_b;
}

} // namespace chisel
