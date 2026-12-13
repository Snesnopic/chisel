//
// Created by Giuseppe Francione on 05/06/26.
//

/**
 * @file pcx_processor.hpp
 * @brief Declares PcxProcessor for PCX, PCC, and multi-page DCX image files.
 */

#ifndef CHISEL_PCX_PROCESSOR_HPP
#define CHISEL_PCX_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Decodes PCX/PCC and multi-page DCX images and re-encodes scanlines with canonical 63-byte RLE.
 * @details Preserves 256-color VGA palettes; zeroes header filler and sets DPI to 72 when !preserve_metadata.
 * @see https://github.com/Snesnopic/chisel/wiki/PcxProcessor
 */
class PcxProcessor final : public IProcessor {
public:
    // --- self-description ---
    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "PcxProcessor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 2> kMimes = {
            "image/x-pcx", "image/vnd.zbrush.pcx"
        };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 3> kExts = { ".pcx", ".dcx", ".pcc" };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Image;
    }

    // --- capabilities ---
    [[nodiscard]] bool can_recompress() const noexcept override { return true; }
    [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

    // --- operations ---
    /// @brief Re-encodes single PCX or multi-page DCX (up to 1024 pages) scanlines with canonical 63-byte RLE.
    void recompress(const std::filesystem::path& input,
                    const std::filesystem::path& output, const ProcessingOptions &options) override;

    // --- integrity check ---

    /// @brief Decodes all PCX/DCX pages and compares their interleaved pixel buffers and 256-color palettes.
    [[nodiscard]] bool raw_equal(const std::filesystem::path& a,
                                 const std::filesystem::path& b) const override;
};

} // namespace chisel

#endif // CHISEL_PCX_PROCESSOR_HPP
