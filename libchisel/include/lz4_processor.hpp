//
// Created by Giuseppe Francione on 10/06/26.
//

#ifndef CHISEL_LZ4_PROCESSOR_HPP
#define CHISEL_LZ4_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>
#include "file_type.hpp"

namespace chisel {

/**
 * @brief Decompresses LZ4 frames for inner optimization and repacks at LZ4HC level 12.
 * @details Disables frame content and block checksums when preserve_metadata is false.
 * @see https://github.com/Snesnopic/chisel/wiki/Lz4Processor
 */
class Lz4Processor final : public ContainerProcessor {
public:
    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "Lz4Processor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 1> kMimes = { "application/x-lz4" };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 1> kExts = { ".lz4" };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Archive;
    }

    [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

    /// @brief Decompresses all concatenated LZ4 frames into a temporary file, or returns std::nullopt if damaged.
    std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

    /// @brief Recompresses the extracted file into an LZ4HC level 12 frame via LZ4F_compressFrame.
    std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
};

} // namespace chisel

#endif //CHISEL_LZ4_PROCESSOR_HPP
