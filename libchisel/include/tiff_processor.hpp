//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file tiff_processor.hpp
 * @brief Defines the IProcessor implementation for TIFF image files.
 */

#ifndef CHISEL_TIFF_PROCESSOR_HPP
#define CHISEL_TIFF_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Implements IProcessor for TIFF files using libtiff.
     *
     * @details This processor standardizes TIFF files by decoding them
     * to a raw RGBA8 pixel buffer and re-encoding them using
     * maximum Deflate (Zip) compression. Since that conversion is only
     * bit-exact for already-8-bit-per-sample integer data, low-bit-depth
     * (1/2/4-bit) palette images are instead re-encoded keeping their
     * original indexed layout and colormap. Files with 16/32-bit samples,
     * floating point data, or CMYK color (which would be silently destroyed
     * by the forced RGBA8 round-trip) are detected upfront and copied
     * through unchanged instead.
     */
    class TiffProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "TiffProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "image/tiff", "image/tiff-fx" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".tif", ".tiff" };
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
         * @brief Recompresses the image data of a TIFF with Deflate, keeping every other entry byte for byte.
         *
         * See rewrite_tiff(). A file that can't be rewritten safely, or whose rewrite doesn't read back as
         * the original, is copied unchanged.
         *
         * @param input Path to the source TIFF file.
         * @param output Path to write the optimized TIFF file.
         * @param options Processing options.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Compares the decoded image data of every IFD, see compare_tiff().
         *
         * @param a First TIFF file.
         * @param b Second TIFF file.
         * @return true if every IFD holds the same samples.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;

        /**
         * @brief True when the image carries a C2PA manifest (tag 52545).
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_TIFF_PROCESSOR_HPP