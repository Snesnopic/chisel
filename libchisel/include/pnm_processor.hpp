//
// Created by Giuseppe Francione on 20/11/25.
//

/**
 * @file pnm_processor.hpp
 * @brief Declares PnmProcessor for Netpbm (PBM/PGM/PPM/PNM) image files.
 */

#ifndef CHISEL_PNM_PROCESSOR_HPP
#define CHISEL_PNM_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Converts PNM/PBM/PGM/PPM (P1-P6) images to binary P5 grayscale or P6 RGB (maxval 255).
     * @details Decodes P5/P6 via stb_image and P1-P4 via a built-in parser; drops alpha channels.
     * @see https://github.com/Snesnopic/chisel/wiki/PnmProcessor
     */
    class PnmProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "PnmProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 4> kMimes = {
                "image/x-portable-anymap", "image/x-portable-pixmap",
                "image/x-portable-graymap", "image/x-portable-bitmap"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 4> kExts = { ".ppm", ".pgm", ".pnm", ".pbm" };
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
         * @brief Decodes P5/P6 (stb_image) or P1-P4 (built-in parser) and writes binary P5 or P6 at maxval 255.
         * @param input Path to the source PNM file.
         * @param output Path to write the optimized PNM file.
         * @param options Processing options.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        // --- integrity check ---

        /// @brief Decodes both files via stb_image or P1-P4 parser and compares dimensions, channels, and pixels.
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_PNM_PROCESSOR_HPP