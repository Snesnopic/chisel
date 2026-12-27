//
// Created by Giuseppe Francione on 09/06/26.
//

/**
 * @file gz_processor.hpp
 * @brief Gzip (.gz, .tgz, .svgz, .emz, .wmz) DEFLATE recompressor.
 */

#ifndef CHISEL_GZ_PROCESSOR_HPP
#define CHISEL_GZ_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Recompresses gzip members with libdeflate level 12 and Zopfli, skipping FEXTRA streams.
 * @details Strips FHCRC, and drops FNAME, FCOMMENT, and MTIME when preserve_metadata is false.
 * @see https://github.com/Snesnopic/chisel/wiki/GzProcessor
 */
class GzProcessor final : public IProcessor {
public:
    // --- self-description ---

    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "GzProcessor";
    }
    [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "gzip"; }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 2> kMimes = {
            "application/gzip",
            "application/x-gzip"
        };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 5> kExts = {
            ".gz", ".tgz", ".svgz", ".emz", ".wmz"
        };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Archive;
    }

    // --- capabilities ---

    [[nodiscard]] bool can_recompress() const noexcept override { return true; }
    [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

    // --- operations ---

    /// @brief Recompresses each gzip member with libdeflate 12 and conditional Zopfli; skips FEXTRA files.
    void recompress(const std::filesystem::path& input_path,
                    const std::filesystem::path& output_path,
                    const ProcessingOptions& options) override;

    // --- integrity check ---

    /// @brief Decompresses all gzip members of both files with libdeflate and compares the raw bytes.
    [[nodiscard]] bool raw_equal(const std::filesystem::path& a,
                                 const std::filesystem::path& b) const override;
};

} // namespace chisel

#endif // CHISEL_GZ_PROCESSOR_HPP
