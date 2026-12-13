//
// Created by Giuseppe Francione on 12/11/25.
//

/**
 * @file tga_processor.hpp
 * @brief Declares TgaProcessor for RLE recompression of TGA images.
 */

#ifndef CHISEL_TGA_PROCESSOR_HPP
#define CHISEL_TGA_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Decodes TGA images with stb_image and re-encodes them with RLE enabled, keeping TGA 2.0 trailers.
     *
     * @details Decodes the image with stb_image and re-encodes with RLE enabled via
     * stb_image_write, carrying over any TGA 2.0 developer/extension trailer when
     * preserve_metadata is true.
     * @see https://github.com/Snesnopic/chisel/wiki/TgaProcessor
     */
    class TgaProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "TgaProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "image/tga", "image/x-tga" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 5> kExts = { ".tga", ".targa", ".icb", ".vda", ".vst" };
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
         * @brief Decodes a TGA with stb_image, writes RLE via stb_image_write, and preserves TGA 2.0 trailers.
         *
         * Uses `stbi_load_from_file` to decode the image and `stbi_write_tga_to_func`
         * with `stbi_write_tga_with_rle = 1` to re-encode it with Run-Length Encoding,
         * then appends any TGA 2.0 trailer with adjusted footer offsets if preserving metadata.
         *
         * @param input Path to the source TGA file.
         * @param output Path to write the optimized TGA file.
         * @param options Processing options.
         * @throws std::runtime_error if stb_image fails to load or write.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Decodes both TGA files to RGBA8 with stb_image and compares dimensions and pixels.
         *
         * Uses `stbi_load_from_file` to force decoding to 4 channels (RGBA) for
         * a consistent pixel-by-pixel comparison.
         *
         * @param a First TGA file.
         * @param b Second TGA file.
         * @return true if the decoded pixel data and dimensions are identical.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_TGA_PROCESSOR_HPP