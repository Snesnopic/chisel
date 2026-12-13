//
// Created by Giuseppe Francione on 04/06/26.
//

/**
 * @file jp2_processor.hpp
 * @brief JPEG 2000 (.jp2, .j2k, .j2c) lossless recompressor using OpenJPEG.
 */

#ifndef CHISEL_JP2_PROCESSOR_HPP
#define CHISEL_JP2_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Losslessly re-encodes JPEG 2000 codestreams with OpenJPEG 5/3 wavelets while preserving JP2 boxes.
 * @details Drops XML/UUID/IPR/association/resolution boxes and COM markers when preserve_metadata is false.
 * @see https://github.com/Snesnopic/chisel/wiki/Jp2Processor
 */
class Jp2Processor : public IProcessor {
public:
    // --- self-description ---

    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "Jp2Processor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 2> mimes = {
            "image/jp2",
            "image/jpx"
        };
        return {mimes.data(), mimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 3> exts = {
            ".jp2", ".j2k", ".j2c"
        };
        return {exts.data(), exts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Image;
    }

    // --- capabilities ---

    [[nodiscard]] bool can_recompress() const noexcept override { return true; }
    [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

    // --- operations ---

    /// @brief Decodes with OpenJPEG and re-encodes losslessly (5/3 wavelet), preserving JP2 container boxes.
    void recompress(const std::filesystem::path& input_path,
                    const std::filesystem::path& output_path, const ProcessingOptions &options) override;

    // --- integrity check ---

    /// @brief Decodes both JPEG 2000 files via OpenJPEG and compares area, component layout, and raw samples.
    [[nodiscard]] bool raw_equal(const std::filesystem::path& a,
                                 const std::filesystem::path& b) const override;
};

} // namespace chisel

#endif // CHISEL_JP2_PROCESSOR_HPP
