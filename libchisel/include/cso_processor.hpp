//
// Created by Giuseppe Francione on 29/11/26.
//

/**
 * @file cso_processor.hpp
 * @brief Processor for CSO (compressed ISO, v1 and v2) and ZSO disc images.
 */

#ifndef CHISEL_CSO_PROCESSOR_HPP
#define CHISEL_CSO_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses every block of a CSO or ZSO image in the codecs its format allows.
     *
     * @details CSO v1 blocks are raw deflate (libdeflate, zopfli), ZSO blocks LZ4 (LZ4HC at its highest level);
     * CSO v2 blocks keep their codec, deflate or LZ4. A block keeps its own bytes unless a candidate takes less room
     * and decodes back to the same data; blocks stored uncompressed become compressed when a candidate is smaller
     * than a block. Header, block size, index shift and block order stay as they are.
     */
    class CsoProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "CsoProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "application/x-compressed-iso" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".cso", ".zso" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        void recompress(const std::filesystem::path& input_path,
                        const std::filesystem::path& output_path, const ProcessingOptions& options) override;

        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path&) override {
            return std::nullopt;
        }

        std::filesystem::path finalize_extraction(const ExtractedContent&, const ProcessingOptions&) override {
            return {};
        }

        [[nodiscard]] std::string get_raw_checksum(const std::filesystem::path&) const override { return ""; }

        /// Decodes every block of both files and compares what a reader gets from them.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const override;
    };

} // namespace chisel

#endif // CHISEL_CSO_PROCESSOR_HPP
