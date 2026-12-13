//
// Created by Giuseppe Francione on 26/03/26.
//

/**
 * @file icns_processor.hpp
 * @brief Processor for ICNS files.
 */

#ifndef CHISEL_ICNS_PROCESSOR_HPP
#define CHISEL_ICNS_PROCESSOR_HPP

#include "file_type.hpp"
#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Processor implementation for Icns files.
     */
    class IcnsProcessor final : public ContainerProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "IcnsProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = {
                "image/x-icns"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".icns" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Image;
        }

        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
    };

} // namespace chisel

#endif //CHISEL_ICNS_PROCESSOR_HPP