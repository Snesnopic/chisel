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
 * @brief Processor for standalone LZ4 compressed files.
 * @details Decompresses LZ4 frames and recompresses them using LZ4HC at the maximum compression level (12).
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

    std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

    std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
};

} // namespace chisel

#endif //CHISEL_LZ4_PROCESSOR_HPP
