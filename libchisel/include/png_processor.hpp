//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file png_processor.hpp
 * @brief Declares PngProcessor for PNG and APNG image files.
 */

#ifndef CHISEL_PNG_PROCESSOR_HPP
#define CHISEL_PNG_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Re-encodes 8-bit PNG/APNG images via libpng (level 9, all filters) with optimal color type.
     * @details Preserves APNG frames, carried ancillary chunks, and post-IEND tail; skips true 16-bit and color-bound chunks.
     * @see https://github.com/Snesnopic/chisel/wiki/PngProcessor
     */
    class PngProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "PngProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "image/png", "image/apng" };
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
         * @brief Decodes PNG/APNG, picks Palette (<=256)/Gray/GA/RGB/RGBA, re-encodes via libpng 9 + all filters.
         * @param input Path to the source PNG file.
         * @param output Path to write the optimized PNG file.
         * @param options Processing options.
         * @throws std::runtime_error if libpng encounters a fatal error.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief True when the PNG contains a caBX (C2PA) or dSIG (digital signature) chunk before IEND.
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;

        /**
         * @brief Decodes both files to RGBA16 and compares canvas, APNG metadata, frame pixels, and post-IEND tail.
         * @param a First PNG file.
         * @param b Second PNG file.
         * @return true if decoded RGBA16 frames, APNG metadata, and trailing bytes match.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_PNG_PROCESSOR_HPP