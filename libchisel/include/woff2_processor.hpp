//
// Created by Giuseppe Francione on 23/03/26.
//

/**
 * @file woff2_processor.hpp
 * @brief Declares Woff2Processor for WOFF2 font recompression.
 */

#ifndef CHISEL_WOFF2_PROCESSOR_HPP
#define CHISEL_WOFF2_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>
#include "file_utils.hpp"

namespace chisel {

    /**
     * @brief Decodes WOFF2 fonts to TTF and re-encodes them with libwoff2 at Brotli quality 11.
     * @see https://github.com/Snesnopic/chisel/wiki/Woff2Processor
     */
    class Woff2Processor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "Woff2Processor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "font/woff2" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".woff2" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Font;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        /// @brief Converts WOFF2 to TTF and re-encodes at brotli_quality 11, keeping extended metadata when enabled.
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        /// @brief Decodes both WOFF2 files to TTF with libwoff2 and compares the resulting bytes.
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_WOFF2_PROCESSOR_HPP