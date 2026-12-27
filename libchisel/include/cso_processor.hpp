//
// Created by Giuseppe Francione on 29/11/26.
//

/**
 * @file cso_processor.hpp
 * @brief Processor for CSO v1/v2 and ZSO compressed disc images.
 */

#ifndef CHISEL_CSO_PROCESSOR_HPP
#define CHISEL_CSO_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses CSO v1/v2 and ZSO blocks with libdeflate 12, zopfli, and LZ4HC at max level.
     * @details Keeps each CSO v2 block's codec, round-trip verifies every candidate in 64 MiB batches, and preserves header and layout.
     * @see https://github.com/Snesnopic/chisel/wiki/CsoProcessor
     */
    class CsoProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "CsoProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "cso"; }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "application/x-compressed-iso" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".cso", ".zso" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Archive;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        /// @brief Recompresses CSO/ZSO blocks with libdeflate 12, zopfli, or LZ4HC max and verifies the index.
        void recompress(const std::filesystem::path& input_path,
                        const std::filesystem::path& output_path, const ProcessingOptions& options) override;

        /// @brief Compares headers, gaps, trailing bytes, and decoded blocks of both CSO/ZSO images.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const override;
    };

} // namespace chisel

#endif // CHISEL_CSO_PROCESSOR_HPP
