//
// Created by Giuseppe Francione on 26/03/26.
//

/**
 * @file woff_processor.hpp
 * @brief Declares WoffProcessor for WOFF 1.0 font recompression.
 */

#ifndef CHISEL_WOFF_PROCESSOR_HPP
#define CHISEL_WOFF_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses WOFF 1.0 font tables and XML metadata with zlib level 9 and Zopfli.
     * @see https://github.com/Snesnopic/chisel/wiki/WoffProcessor
     */
    class WoffProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "WoffProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "woff"; }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = {
                "font/woff",
                "application/font-woff"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".woff" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Font;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        /// @brief Recompresses WOFF tables and metadata with zlib 9 and Zopfli, keeping whichever is smaller.
        void recompress(const std::filesystem::path& input_path,
                        const std::filesystem::path& output_path, const ProcessingOptions &options) override;

        /// @brief Compares inflated WOFF table tags, lengths, and bytes, plus inflated metadata if both have it.
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_WOFF_PROCESSOR_HPP
