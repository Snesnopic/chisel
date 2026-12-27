//
// Created by Giuseppe Francione on 04/06/26.
//

/**
 * @file mng_processor.hpp
 * @brief Declares MngProcessor for MNG and JNG image files.
 */

#ifndef CHISEL_MNG_PROCESSOR_HPP
#define CHISEL_MNG_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses MNG/JNG IDAT streams with Zopfli and JDAT/JDAA streams with mozjpeg.
     * @details Skips files with indexed SAVE chunks and keeps each re-encoded stream only when smaller.
     * @see https://github.com/Snesnopic/chisel/wiki/MngProcessor
     */
    class MngProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "MngProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "mng"; }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = {
                "video/x-mng", "image/x-jng"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".mng", ".jng" };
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
         * @brief Re-encodes IDAT runs via Zopfli and JDAT/JDAA via jpeg::transcode (AsSource), skipping indexed SAVE.
         * @param input Path to the source file.
         * @param output Path to write the optimized file.
         * @param options Processing options (Zopfli iterations and metadata policy).
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        // --- integrity check ---

        /// @brief Compares non-stream chunks verbatim, IDAT runs inflated, and JDAT/JDAA as decoded JPEG pixels.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a,
                                     const std::filesystem::path& b) const override;
    };

} // namespace chisel

#endif // CHISEL_MNG_PROCESSOR_HPP
