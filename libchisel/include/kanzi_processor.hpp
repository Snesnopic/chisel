//
// Created by Giuseppe Francione on 20/05/2026.
//

/**
 * @file kanzi_processor.hpp
 * @brief Stream container processor for Kanzi (.knz) files.
 */

#ifndef CHISEL_KANZI_PROCESSOR_HPP
#define CHISEL_KANZI_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Decompresses Kanzi (.knz) streams for inner optimization and repacks at level 9 with autoBlock.
     * @see https://github.com/Snesnopic/chisel/wiki/KanziProcessor
     */
    class KanziProcessor : public ContainerProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "KanziProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> mimes = {
                "application/x-kanzi"
            };
            return mimes;
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> exts = {
                ".knz"
            };
            return exts;
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Archive;
        }

        [[nodiscard]] bool can_extract_contents() const noexcept override {
            return true;
        }

        /// @brief Decompresses the .knz stream to stream.raw with kanzi::BlockDecompressor (jobs=1).
        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /// @brief Compresses the inner file to .knz via kanzi::BlockCompressor (level 9, autoBlock, 64-bit checksum).
        std::filesystem::path finalize_extraction(const ExtractedContent& content,
                                                  const ProcessingOptions& options) override;
    };

} // namespace chisel

#endif // CHISEL_KANZI_PROCESSOR_HPP
