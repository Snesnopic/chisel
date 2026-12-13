//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file jxl_processor.hpp
 * @brief Lossless JPEG XL (.jxl) recompressor using libjxl.
 */

#ifndef CHISEL_JXL_PROCESSOR_HPP
#define CHISEL_JXL_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Re-encodes lossless JPEG XL frames at effort 9 with libjxl, skipping lossy and jbrd files.
     * @details Preserves color profile/ICC and Exif/xml /jumb boxes when preserve_metadata is true.
     * @see https://github.com/Snesnopic/chisel/wiki/JxlProcessor
     */
    class JxlProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "JxlProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "image/jxl" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".jxl" };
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
         * @brief Decodes lossless JXL frames and re-encodes at effort 9; copies lossy and jbrd files unchanged.
         * @param input Path to the source JXL file.
         * @param output Path to write the optimized JXL file.
         * @param options Processing options (preserve_metadata).
         * @throws std::runtime_error if libjxl init or processing fails.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Decodes both JXL files to RGBA8 with libjxl and compares dimensions and pixel buffers.
         * @param a Path to the first JXL file.
         * @param b Path to the second JXL file.
         * @return true if pixel data and dimensions match, false otherwise.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;

        /**
         * @brief Returns true when the JXL container holds a C2PA manifest in a jumb or brob box.
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_JXL_PROCESSOR_HPP