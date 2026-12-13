//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file webp_processor.hpp
 * @brief Declares WebpProcessor for lossless static and animated WebP recompression.
 */

#ifndef CHISEL_WEBP_PROCESSOR_HPP
#define CHISEL_WEBP_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses lossless static and animated WebP images with libwebp lossless preset 9.
     *
     * @details Decodes and re-encodes only lossless WebP files (static or animated)
     * with WebPConfigLosslessPreset(..., 9), carrying ICCP always and EXIF/XMP per
     * preserve_metadata. Lossy files, animations with any lossy frame, and malformed
     * containers are copied unchanged.
     * @see https://github.com/Snesnopic/chisel/wiki/WebpProcessor
     */
    class WebpProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "WebpProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "image/webp", "image/x-webp" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".webp" };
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
         * @brief Re-encodes lossless static/animated WebP at preset 9, copying lossy or malformed inputs unchanged.
         *
         * Lossy files, animations with any lossy frame, and malformed containers are
         * copied unchanged. Static lossless files use WebPConfigLosslessPreset level 9;
         * animated lossless files use WebPAnimEncoder with minimize_size = 1 and
         * allow_mixed = 0. ICCP is always kept; EXIF and XMP follow preserve_metadata.
         *
         * @param input Path to the source WebP file.
         * @param output Path to write the optimized WebP file.
         * @param options Processing options.
         * @throws std::runtime_error if libwebp init or processing fails.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Compares decoded RGBA8 pixels for static WebP, or composited frames, timestamps, and loop count.
         *
         * For static images, decodes both into a raw RGBA8 buffer and
         * compares dimensions and pixels. For animations, decodes both
         * via WebPAnimDecoder and compares canvas size, loop count, and
         * every frame's timestamp and fully-composited pixel data.
         *
         * @param a Path to the first WebP file.
         * @param b Path to the second WebP file.
         * @return true if pixel data and dimensions match, false otherwise.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;

        /**
         * @brief Returns true when the WebP RIFF container carries a top-level C2PA chunk.
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_WEBP_PROCESSOR_HPP