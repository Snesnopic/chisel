//
// Created by Giuseppe Francione on 26/08/26.
//

/**
 * @file avi_processor.hpp
 * @brief Processor for AVI (RIFF) video container files.
 */

#ifndef CHISEL_AVI_PROCESSOR_HPP
#define CHISEL_AVI_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Strips AVI JUNK chunks and optional INFO lists while preserving movi data and idx1 offsets.
 * @see https://github.com/Snesnopic/chisel/wiki/AviProcessor
 */
class AviProcessor final : public IProcessor {
public:
    // --- self-description ---
    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "AviProcessor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 2> kMimes = { "video/x-msvideo", "video/avi" };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 1> kExts = { ".avi" };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Video;
    }

    // --- capabilities ---
    [[nodiscard]] bool can_recompress() const noexcept override { return true; }
    [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

    // --- operations ---

    /**
     * @brief Strips top-level and hdrl JUNK chunks and optional INFO lists, patching RIFF and absolute idx1.
     * @param input Path to the source AVI file.
     * @param output Path to write the rewritten AVI file.
     * @param options Processing options (preserve_metadata keeps the top-level INFO list).
     * @throws std::runtime_error on a malformed or unreadable RIFF structure.
     */
    void recompress(const std::filesystem::path& input,
                    const std::filesystem::path& output, const ProcessingOptions &options) override;

    // --- integrity check ---

    /**
     * @brief Compares the top-level movi LIST payload bytes of both AVI files in 1 MiB chunks.
     * @param a First file.
     * @param b Second file.
     * @return true if both files have identical movi payload bytes.
     */
    [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;

    /**
     * @brief Checks whether the RIFF file contains a top-level C2PA manifest chunk.
     */
    [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
};

} // namespace chisel

#endif //CHISEL_AVI_PROCESSOR_HPP
