//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file tiff_processor.hpp
 * @brief Declares TiffProcessor for lossless Deflate recompression of TIFF files.
 */

#ifndef CHISEL_TIFF_PROCESSOR_HPP
#define CHISEL_TIFF_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses TIFF/BigTIFF strips and tiles with Deflate via tiff_rewriter, preserving IFD structure.
     *
     * @details Decodes uncompressed, LZW, PackBits, or Deflate strips (and Deflate
     * tiles) via libtiff, chooses predictor 1 or 2 with libdeflate level 12, encodes
     * with the smaller of libdeflate 12 and Zopfli, keeps all other IFD entries byte
     * for byte, and verifies read-back before keeping the output.
     * @see https://github.com/Snesnopic/chisel/wiki/TiffProcessor
     */
    class TiffProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "TiffProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "tiff"; }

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
         * @brief Rewrites TIFF image data via rewrite_tiff(), copying input unchanged on skip or read-back mismatch.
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
         * @brief Compares all TIFF IFDs' decoded samples and stored sub-IFD/thumbnail bytes via compare_tiff().
         *
         * @param a First TIFF file.
         * @param b Second TIFF file.
         * @return true if every IFD holds the same samples.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;

        /**
         * @brief Returns true when any main-chain TIFF/BigTIFF IFD contains C2PA tag 52545.
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_TIFF_PROCESSOR_HPP