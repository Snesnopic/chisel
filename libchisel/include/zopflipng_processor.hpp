//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file zopflipng_processor.hpp
 * @brief Declares ZopfliPngProcessor for PNG recompression with ZopfliPNG.
 */

#ifndef CHISEL_ZOPFLIPNG_PROCESSOR_HPP
#define CHISEL_ZOPFLIPNG_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses PNG IDAT streams losslessly via ZopfliPNG, preserving ancillary chunks and tail data.
     *
     * @details Runs ZopfliPNGOptimize with options.iterations and options.iterations_large
     * (searching all 8 non-brute-force filter strategies when iterations > 15), carries
     * ancillary chunks verbatim, and preserves data after IEND.
     * @see https://github.com/Snesnopic/chisel/wiki/ZopfliPngProcessor
     */
    class ZopfliPngProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "ZopflipngProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "png"; }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "image/png" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".png", ".apng" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Image;
        }

        // --- capabilities ---
        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        // --- operations ---

        /**
         * @brief Losslessly recompresses a PNG via ZopfliPNGOptimize, keeping ancillary chunks and post-IEND tail.
         *
         * Uses options.iterations and options.iterations_large, searches all 8 heuristic
         * filter strategies when iterations > 15, keeps colortype for APNG/color-bound
         * chunks/keep_pixel_format, and copies damaged or unsupported files unchanged.
         *
         * @param input Path to the source PNG file.
         * @param output Path to write the optimized PNG file.
         * @param options Processing options.
         * @throws std::runtime_error if optimization fails.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Decodes both PNGs to RGBA16 via libpng and compares dimensions, pixels, and post-IEND tail bytes.
         *
         * Decodes both images to big-endian RGBA16 via libpng so 16-bit samples are
         * compared whole, then compares dimensions, pixels, and bytes after IEND.
         *
         * @param a Path to the first PNG file.
         * @param b Path to the second PNG file.
         * @return true if dimensions, pixels, and trailing data match, false otherwise.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_ZOPFLIPNG_PROCESSOR_HPP