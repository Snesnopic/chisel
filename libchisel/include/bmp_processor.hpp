//
// Created by Giuseppe Francione on 20/11/25.
//

/**
 * @file bmp_processor.hpp
 * @brief Processor for BMP and DIB image files using bmplib.
 */

#ifndef CHISEL_BMP_PROCESSOR_HPP
#define CHISEL_BMP_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <vector>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses BMP/DIB images with bmplib using RLE4/RLE8 and 1-bit Huffman 1D for indexed data.
     * @details Keeps ICC profiles, optional DPI metadata, and 64-bit layout; writes non-indexed RGB/RGBA uncompressed.
     * @see https://github.com/Snesnopic/chisel/wiki/BmpProcessor
     */
    class BmpProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "BmpProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "image/bmp", "image/x-ms-bmp" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".bmp", ".dib" };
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
         * @brief Re-encodes BMP via bmplib with BMP_RLE_AUTO (plus Huffman 1D for <=2 colors) or uncompressed RGB.
         * @param input Path to the source BMP file.
         * @param output Path to write the recompressed BMP file.
         * @param options Processing options (preserve_metadata controls DPI resolution preservation).
         * @throws std::runtime_error if reading or writing fails.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Decodes both BMP files with bmplib and compares their pixel buffers and color palettes.
         * @param a First BMP file.
         * @param b Second BMP file.
         * @return true if both files decode to identical pixel and palette buffers.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_BMP_PROCESSOR_HPP