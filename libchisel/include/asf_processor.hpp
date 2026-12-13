//
// Created by Giuseppe Francione on 25/08/26.
//

/**
 * @file asf_processor.hpp
 * @brief Processor for ASF, WMA, and WMV container files.
 */

#ifndef CHISEL_ASF_PROCESSOR_HPP
#define CHISEL_ASF_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Strips ASF header padding and optional description objects and extracts cover art.
 * @see https://github.com/Snesnopic/chisel/wiki/AsfProcessor
 */
class AsfProcessor final : public IProcessor {
public:
    // --- self-description ---
    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "AsfProcessor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 3> kMimes = {
            "audio/x-ms-wma", "video/x-ms-wmv", "video/x-ms-asf"
        };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 3> kExts = { ".wma", ".wmv", ".asf" };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(const std::string_view extension) const noexcept override {
        return extension == ".wma" ? FileCategory::Audio : FileCategory::Video;
    }

    // --- capabilities ---
    [[nodiscard]] bool can_recompress() const noexcept override { return true; }

    /**
     * @brief Reports that cover art extraction via AudioMetadataUtil is supported.
     * @return true
     */
    [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

    // --- operations ---

    /**
     * @brief Strips Header/Extension Padding Objects and, without metadata, Content Description objects.
     * @param input Path to the source ASF/WMA/WMV file.
     * @param output Path to write the rewritten file.
     * @param options Processing options (preserve_metadata keeps Content/Extended Content Description).
     * @throws std::runtime_error on a malformed or unreadable ASF object structure.
     */
    void recompress(const std::filesystem::path& input,
                    const std::filesystem::path& output, const ProcessingOptions &options) override;

    /**
     * @brief Extracts embedded WM/Picture cover art via AudioMetadataUtil.
     * @param input_path Path to the source file.
     * @return ExtractedContent with cover art files, or std::nullopt if none found.
     */
    std::optional<ExtractedContent> prepare_extraction(
        const std::filesystem::path& input_path) override;

    /**
     * @brief Reinserts extracted WM/Picture cover art via AudioMetadataUtil.
     * @param content Content descriptor from prepare_extraction.
     * @param options Unused.
     * @return Path to the finalized file, or an empty path on failure.
     */
    std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

    // --- integrity check ---

    /**
     * @brief Compares the top-level ASF Data Object bytes of both files in 1 MiB chunks.
     * @param a First file.
     * @param b Second file.
     * @return true if both files have identical Data Object bytes.
     */
    [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
};

} // namespace chisel

#endif //CHISEL_ASF_PROCESSOR_HPP
