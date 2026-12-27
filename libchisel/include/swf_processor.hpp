//
// Created by Giuseppe Francione on 26/03/26.
//

/**
 * @file swf_processor.hpp
 * @brief Declares SwfProcessor for recompressing Flash SWF files.
 */

#ifndef CHISEL_SWF_PROCESSOR_HPP
#define CHISEL_SWF_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses FWS and CWS Flash files as CWS using Zopfli zlib; skips LZMA (ZWS) files.
     * @see https://github.com/Snesnopic/chisel/wiki/SwfProcessor
     */
    class SwfProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "SwfProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "swf"; }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = {
                "application/x-shockwave-flash"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".swf" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Video;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        /// @brief Recompresses FWS/CWS payloads into CWS with Zopfli zlib (large-payload threshold 200000 bytes).
        void recompress(const std::filesystem::path& input_path,
                        const std::filesystem::path& output_path, const ProcessingOptions &options) override;

        /// @brief Checks SWF version equality and compares uncompressed FWS/CWS payloads byte for byte.
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_SWF_PROCESSOR_HPP