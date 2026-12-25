//
// Created by Giuseppe Francione on 19/10/25.
//

#include "../../include/zopflipng_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/png_structure.hpp"
#include "../../include/gpu.hpp"
#include "../../include/thread_pool.hpp"
#include "../utils/apng_frames.hpp"
#include "../utils/deflate_tune.hpp"
#include "zopflipng_lib.h"
#include "lodepng/lodepng.h"
#include "zlib_container.h"
#include <algorithm>
#include <array>
#include <climits>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <optional>
#include <vector>
#include <string>
#include <string_view>
#include <stdexcept>
#include <png.h>
#include <zlib.h>
#include <cstring>
#include <cstdint>
#include <memory>
#include <iostream>
#include "file_utils.hpp"

#ifdef HAVE_LASTPNG
extern "C" {
    int chisel_lastpng_encode(const unsigned char* pixels, size_t len, uint32_t width, uint32_t height, int color,
                              int depth, int preserve_color_space, int (*stop_requested)(void*), void* stop_context,
                              unsigned char** out, size_t* out_len);
    void chisel_lastpng_free(unsigned char* data, size_t len);
}
#endif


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
        const unique_FILE fp(chisel::open_file(file, "rb"));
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
    constexpr std::array<ZopfliPNGFilterStrategy, 9> kAllFilterStrategies = {
        kStrategyZero, kStrategyOne, kStrategyTwo, kStrategyThree, kStrategyFour,
        kStrategyMinSum, kStrategyEntropy, kStrategyPredefined, kStrategyIncremental
    };

    // matches ProcessingOptions' own default; above it the user already asked for slower/better
    constexpr size_t kIterationsThreshold = 15;

    // above the threshold, tries every strategy at full zopfli effort instead of zopflipng's single cheap-estimate pick
    void apply_filter_strategy_search(const ProcessingOptions& options, ZopfliPNGOptions& opts) {
        if (options.iterations <= kIterationsThreshold) return;
        opts.auto_filter_strategy = false;
        opts.filter_strategies.assign(kAllFilterStrategies.begin(), kAllFilterStrategies.end());
    }

    unsigned char paeth_predictor(const int a, const int b, const int c) noexcept {
        const int p = a + b - c;
        const int pa = std::abs(p - a);
        const int pb = std::abs(p - b);
        const int pc = std::abs(p - c);
        if (pa <= pb && pa <= pc) return static_cast<unsigned char>(a);
        if (pb <= pc) return static_cast<unsigned char>(b);
        return static_cast<unsigned char>(c);
    }

    void filter_scanline(const unsigned char type, const unsigned char* row,
                         const unsigned char* prev, unsigned char* dst,
                         const std::size_t row_bytes, const std::size_t bpp) noexcept {
        dst[0] = type;
        unsigned char* out = dst + 1;
        if (type == 0) {
            std::memcpy(out, row, row_bytes);
            return;
        }
        for (std::size_t x = 0; x < row_bytes; ++x) {
            const int a = x >= bpp ? row[x - bpp] : 0;
            const int b = prev != nullptr ? prev[x] : 0;
            const int c = (prev != nullptr && x >= bpp) ? prev[x - bpp] : 0;
            int pred = 0;
            if (type == 1) pred = a;
            else if (type == 2) pred = b;
            else if (type == 3) pred = (a + b) >> 1;
            else pred = paeth_predictor(a, b, c);
            out[x] = static_cast<unsigned char>((static_cast<int>(row[x]) - pred) & 0xFF);
        }
    }

    struct DeflateGuard {
        z_stream* strm = nullptr;
        ~DeflateGuard() {
            if (strm != nullptr) deflateEnd(strm);
        }
    };

    bool drain_deflate(z_stream& strm, const unsigned char* data, const std::size_t len,
                       const int flush, std::vector<unsigned char>& scratch) noexcept {
        strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data));
        strm.avail_in = static_cast<uInt>(len);
        while (true) {
            strm.next_out = reinterpret_cast<Bytef*>(scratch.data());
            strm.avail_out = static_cast<uInt>(scratch.size());
            const int ret = deflate(&strm, flush);
            if (flush == Z_FINISH) {
                if (ret == Z_STREAM_END) return true;
                if (ret != Z_OK && ret != Z_BUF_ERROR) return false;
            } else {
                if (ret != Z_OK && ret != Z_BUF_ERROR) return false;
                if (strm.avail_in == 0 && strm.avail_out > 0) return true;
            }
        }
    }

    /**
     * @brief zopflipng's choose_filters hook: each row takes the filter that adds the fewest bytes to a
     * streaming zlib level 2 compression of the rows before it, as ECT's incremental strategy does.
     */
    int choose_incremental_filters(void* /*ctx*/, const unsigned char* rows, const std::size_t h,
                                   const std::size_t linebytes, const unsigned bytewidth,
                                   unsigned char* filters) noexcept {
        const std::size_t stride = linebytes + 1;
        if (linebytes == 0 || stride > std::numeric_limits<uInt>::max()) return 0;
        const std::size_t raw_size = h * stride;

        int wbits = 15;
        while (wbits > 9 && (static_cast<std::size_t>(1) << (wbits - 1)) >= raw_size) --wbits;

        z_stream stream{};
        if (deflateInit2(&stream, 2, Z_DEFLATED, wbits, 8, Z_FILTERED) != Z_OK) return 0;
        DeflateGuard main_guard{&stream};
        deflateTune(&stream, 16, 258, 258, 200);

        try {
            struct Attempt {
                std::vector<unsigned char> row;
                std::vector<unsigned char> scratch;
                std::optional<uLong> size;
            };
            std::array<Attempt, 5> attempts;
            const std::size_t bound = static_cast<std::size_t>(deflateBound(&stream, static_cast<uLong>(stride))) + 64;
            for (Attempt& attempt : attempts) {
                attempt.row.resize(stride);
                attempt.scratch.resize(std::max<std::size_t>(65536, bound));
            }

            for (std::size_t y = 0; y < h; ++y) {
                // zopfli stops on its own and chisel then discards the result
                if (stop_requested()) return 0;
                const unsigned char* row = rows + y * stride + 1;
                const unsigned char* prev = y > 0 ? rows + (y - 1) * stride + 1 : nullptr;

                // each filter on its own copy of the stream, which none of them changes
                run_parallel(attempts.size(), [&](const std::size_t type) {
                    Attempt& attempt = attempts[type];
                    attempt.size.reset();
                    filter_scanline(static_cast<unsigned char>(type), row, prev, attempt.row.data(), linebytes, bytewidth);
                    z_stream test_strm{};
                    if (deflateCopy(&test_strm, &stream) != Z_OK) return;
                    DeflateGuard test_guard{&test_strm};
                    if (drain_deflate(test_strm, attempt.row.data(), stride, Z_FINISH, attempt.scratch)) {
                        attempt.size = test_strm.total_out;
                    }
                });
                std::size_t best = 0;
                for (std::size_t type = 0; type < attempts.size(); ++type) {
                    if (!attempts[type].size) return 0;
                    if (*attempts[type].size < *attempts[best].size) best = type;
                }
                filters[y] = static_cast<unsigned char>(best);
                if (!drain_deflate(stream, attempts[best].row.data(), stride, Z_NO_FLUSH, attempts[best].scratch)) return 0;
            }
        } catch (const std::bad_alloc&) {
            return 0;
        } catch (const Interrupted&) {
            return 0;
        }
        return 1;
    }

#ifdef HAVE_LASTPNG
    bool carries_chunk(const png::CarriedChunks& carried, const std::string_view type) {
        for (const auto& group : carried.groups) {
            for (const auto& chunk : group) {
                if (chunk.size() >= 8 && std::string_view(reinterpret_cast<const char*>(chunk.data() + 4), 4) == type) {
                    return true;
                }
            }
        }
        return false;
    }

    /**
     * @brief The source re-encoded by lastpng at its strongest level, colors under alpha 0 kept, or nothing when it
     * fails or doesn't decode back to the source's pixels.
     *
     * Pixels go in with the source's channels (palettes and tRNS expanded) and depth (8 or 16 bits), so with
     * keep_color_space lastpng keeps gray images gray and color ones in color, as an ICC profile needs.
     */
    std::vector<unsigned char> lastpng_candidate(const std::vector<unsigned char>& png, const bool keep_color_space,
                                                 const std::string& name) {
        lodepng::State source;
        source.decoder.color_convert = 0;
        std::vector<unsigned char> native;
        unsigned width = 0, height = 0;
        if (lodepng::decode(native, width, height, source, png) != 0) return {};
        const LodePNGColorMode& mode = source.info_png.color;

        bool alpha = mode.colortype == LCT_GREY_ALPHA || mode.colortype == LCT_RGBA || mode.key_defined;
        if (mode.colortype == LCT_PALETTE) {
            for (std::size_t i = 0; i < mode.palettesize; ++i) alpha = alpha || mode.palette[4 * i + 3] != 255;
        }
        const bool gray = mode.colortype == LCT_GREY || mode.colortype == LCT_GREY_ALPHA;
        const LodePNGColorType type = gray ? (alpha ? LCT_GREY_ALPHA : LCT_GREY) : (alpha ? LCT_RGBA : LCT_RGB);
        const unsigned depth = mode.bitdepth == 16 ? 16 : 8;
        native.clear();

        std::vector<unsigned char> pixels;
        if (lodepng::decode(pixels, width, height, png, type, depth) != 0) return {};
        unsigned char* encoded = nullptr;
        std::size_t encoded_size = 0;
        ThreadPool* const pool = ThreadPool::current();
        const int status = chisel_lastpng_encode(pixels.data(), pixels.size(), width, height, static_cast<int>(type),
                                                 static_cast<int>(depth), keep_color_space ? 1 : 0,
                                                 pool ? ThreadPool::stop_requested_c : nullptr, pool, &encoded,
                                                 &encoded_size);
        if (status != 0) {
            check_stop();
            Logger::log(LogLevel::Debug, "lastpng declined (" + std::to_string(status) + "): " + name, "ZopflipngProcessor");
            return {};
        }
        std::vector<unsigned char> candidate(encoded, encoded + encoded_size);
        chisel_lastpng_free(encoded, encoded_size);

        // lastpng is young, so its output only counts if it decodes to the same pixels
        std::vector<unsigned char> before, after;
        unsigned wa = 0, ha = 0, wb = 0, hb = 0;
        if (lodepng::decode(before, wa, ha, png, LCT_RGBA, 16) != 0 ||
            lodepng::decode(after, wb, hb, candidate, LCT_RGBA, 16) != 0 || wa != wb || ha != hb || before != after) {
            Logger::log(LogLevel::Warning, "lastpng's output doesn't decode to the source's pixels, not used: " + name,
                        "ZopflipngProcessor");
            return {};
        }
        return candidate;
    }
#endif

    /**
     * @brief Takes a last look at the compressed pixels of a finished PNG; its IDAT chunks become one.
     */
    void tune_pixels(std::vector<unsigned char>& png) {
        std::vector<unsigned char> data;
        std::size_t first = 0, end = 0;
        for (std::size_t at = 8; at + 12 <= png.size();) {
            const std::size_t n = lodepng_chunk_length(&png[at]);
            if (n > png.size() - at - 12) return;
            if (lodepng_chunk_type_equals(&png[at], "IDAT")) {
                if (!first) first = at;
                data.insert(data.end(), png.begin() + static_cast<std::ptrdiff_t>(at + 8), png.begin() + static_cast<std::ptrdiff_t>(at + 8 + n));
                end = at + 12 + n;
            } else if (first) {
                break;
            }
            at += 12 + n;
        }
        // around the stream are two bytes of zlib header and the checksum
        if (data.size() <= 6 || data.size() > INT_MAX) return;
        const auto stream = tune_deflate(std::span<const unsigned char>(data).subspan(2, data.size() - 6));
        if (stream.empty()) return;
        data.erase(std::ranges::copy(stream, data.begin() + 2).out, data.end() - 4);

        unsigned char* chunk = nullptr;
        std::size_t size = 0;
        if (lodepng_chunk_create(&chunk, &size, static_cast<unsigned>(data.size()), "IDAT", data.data()) == 0 && size < end - first) {
            const auto after = std::copy_n(chunk, size, png.begin() + static_cast<std::ptrdiff_t>(first));
            png.erase(after, png.begin() + static_cast<std::ptrdiff_t>(end));
        }
        std::free(chunk);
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

        ZopfliPNGOptions opts;
        opts.lossy_transparent = false;
        opts.lossy_8bit = false;
        opts.use_zopfli = true;
        opts.num_iterations = static_cast<int>(std::min<std::size_t>(options.iterations, INT_MAX));
        opts.num_iterations_large = static_cast<int>(std::min<std::size_t>(options.iterations_large, INT_MAX));
        apply_filter_strategy_search(options, opts);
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
        // one more filter strategy, rows filtered by what a streaming deflate of the rows before them prefers
        opts.choose_filters = choose_incremental_filters;
        // --gpu: the longest match searches of big blocks run on the GPU; the output stays the same
        if (gpu::zopfli_enabled()) opts.fill_cache = gpu::zopfli_fill_cache;

        // the frames share one color type and palette, so each of them keeps it
        const bool animated = has_actl_chunk(origpng);
        if (animated) {
            opts.keep_colortype = true;
            auto frames = apng::rewrite(origpng, [&](const std::vector<unsigned char>& frame) {
                std::vector<unsigned char> small;
                if (ZopfliPNGOptimize(frame, opts, false, &small) != 0) return std::vector<unsigned char>{};
                check_stop();
                tune_pixels(small);
                return small;
            });
            check_stop();
            if (!frames) {
                Logger::log(LogLevel::Debug, "Animation that can't be written again, left as is: " + input.filename().string(), get_name());
                fs::copy_file(input, output, fs::copy_options::overwrite_existing);
                return;
            }
            origpng = std::move(*frames);
        }
        const auto carried = png::carried_chunks(origpng, options.preserve_metadata, animated);
        if (!carried) throw std::runtime_error("ZopflipngProcessor: malformed PNG");
        if (carried->blocked) {
            Logger::log(LogLevel::Debug, "Unknown chunk that can't outlive a re-encoding, left as is: " +
                        input.filename().string(), get_name());
            fs::copy_file(input, output, fs::copy_options::overwrite_existing);
            return;
        }

        // lodepng refuses a whole image for an ancillary chunk it can't parse, though zopflipng uses none of them
        const auto image = png::image_only(origpng);
        if (!image) throw std::runtime_error("ZopflipngProcessor: malformed PNG");

        // hIST and pCAL are written in terms of the source's palette and samples, and a container may declare them
        const bool keep_colortype = animated || carried->color_bound || options.keep_pixel_format;
        opts.keep_colortype = keep_colortype;
        std::vector<unsigned char> resultpng, candidate;
        int error = 0;
        // an animation's default image is ready, like its frames
        if (animated) resultpng = *image;
        else run_parallel(2, [&](const std::size_t i) {
            if (i == 0) error = ZopfliPNGOptimize(*image, opts, false, &resultpng);
#ifdef HAVE_LASTPNG
            else if (!keep_colortype) {
                candidate = lastpng_candidate(*image, carries_chunk(*carried, "iCCP"), input.filename().string());
            }
#endif
        });
        // zopfli stopped early: the result is incomplete
        if (pool && pool->stop_requested()) throw Interrupted{};
        // bKGD and sBIT follow the color type zopflipng chose, which must also suit the ICC profile
        std::optional<png::CarriedChunks> chunks;
        if (error == 0) {
            chunks = opts.keep_colortype ? carried : png::retype_chunks(*carried, origpng, resultpng);
            if (!chunks) {
                Logger::log(LogLevel::Debug, "bKGD, sBIT or ICC profile the new color type doesn't suit, source's kept: " +
                            input.filename().string(), get_name());
                opts.keep_colortype = true;
                resultpng.clear();
                error = ZopfliPNGOptimize(*image, opts, false, &resultpng);
                if (pool && pool->stop_requested()) throw Interrupted{};
                chunks = carried;
            }
        }
        if (error != 0) {
            // lodepng refuses some images libpng reads
            std::vector<unsigned char> pixels;
            unsigned width = 0, height = 0;
            if (const unsigned decode_error = lodepng::decode(pixels, width, height, *image)) {
                Logger::log(LogLevel::Warning, std::string("PNG lodepng can't read (") +
                            lodepng_error_text(decode_error) + "), left as is: " + input.filename().string(), get_name());
                fs::copy_file(input, output, fs::copy_options::overwrite_existing);
                return;
            }
            Logger::log(LogLevel::Error, "Zopflipng optimization failed for: " + input.string(), get_name());
            throw std::runtime_error("ZopflipngProcessor: optimization failed");
        }

        // the source's ancillary chunks go back in their original places
        if (!png::insert_chunks(resultpng, *chunks)) {
            throw std::runtime_error("ZopflipngProcessor: cannot insert the PNG chunks");
        }
        // lastpng picks its own color type too, which bKGD, sBIT and the ICC profile must suit in the same way
        if (!candidate.empty()) {
            const auto candidate_chunks = png::retype_chunks(*carried, origpng, candidate);
            if (!candidate_chunks || !png::insert_chunks(candidate, *candidate_chunks)) {
                Logger::log(LogLevel::Debug, "lastpng's color type doesn't suit bKGD, sBIT or the ICC profile: " +
                            input.filename().string(), get_name());
            } else {
                Logger::log(LogLevel::Debug, "lastpng " + std::to_string(candidate.size()) + " bytes, zopflipng " +
                            std::to_string(resultpng.size()) + ": " + input.filename().string(), get_name());
                if (candidate.size() < resultpng.size()) resultpng.swap(candidate);
            }
        }
        if (!animated) tune_pixels(resultpng);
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

    try {
        const auto da = read_file(a), db = read_file(b);
        if (const bool animated = has_actl_chunk(da); animated || has_actl_chunk(db)) {
            const auto ea = png::image_end(da), eb = png::image_end(db);
            if (!ea || !eb || !apng::same_animation(std::span(da).first(*ea), std::span(db).first(*eb))) {
                Logger::log(LogLevel::Debug, "Raw_equal: the animations differ", get_name());
                return false;
            }
        }
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Warning, std::string("Raw_equal: Failed to read png: ") + e.what(), get_name());
        return false;
    }

    const auto tail_a = png::trailing_data(a);
    const auto tail_b = png::trailing_data(b);
    return tail_a && tail_b && *tail_a == *tail_b;
}

} // namespace chisel
