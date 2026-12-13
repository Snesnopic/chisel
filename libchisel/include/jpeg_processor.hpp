//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file jpeg_processor.hpp
 * @brief Lossless JPEG recompressor using mozjpeg and jpegultrascan.
 */

#ifndef CHISEL_JPEG_PROCESSOR_HPP
#define CHISEL_JPEG_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Losslessly recompresses JPEG coefficients with mozjpeg and jpegultrascan, preserving MPF/XMP links.
     * @details Compares baseline, mozjpeg progressive, and jpegultrascan scans; handles gain maps and motion photos.
     * @see https://github.com/Snesnopic/chisel/wiki/JpegProcessor
     */
    class JpegProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "JpegProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "image/jpeg", "image/jpg" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 7> kExts = { ".jpg", ".jpeg", ".jpe", ".jif", ".jfif", ".jfi", ".thm" };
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
         * @brief Losslessly transcodes primary and MPF secondary JPEGs, picking the smallest allowed scan layout.
         * @param input Path to the source JPEG file.
         * @param output Path to write the optimized JPEG file.
         * @param options Processing options (preserve_metadata, jpeg_progressive).
         * @throws std::runtime_error if file I/O or libjpeg encounters a fatal error.
         * @note This operation is lossless regarding image data.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Decodes primary and MPF images via libjpeg and checks pixels, gaps, trailing data, and XMP media.
         * @param a Path to the first JPEG file.
         * @param b Path to the second JPEG file.
         * @return true if pixel data, MPF images, and trailing/XMP-linked media match.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;

        /**
         * @brief Returns true when the JPEG header carries a C2PA manifest (JUMBF in APP11).
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_JPEG_PROCESSOR_HPP