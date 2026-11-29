//
// Created by Giuseppe Francione on 29/11/26.
//

/**
 * @file zarchive_processor.hpp
 * @brief Processor for ZArchive files (Cemu's .wua, Xenia's .zar).
 */

#ifndef CHISEL_ZARCHIVE_PROCESSOR_HPP
#define CHISEL_ZARCHIVE_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses every 64 KiB block of a ZArchive with zstd's strongest levels.
     *
     * @details ZArchive's writer stores each block with zstd level 6, or raw when that doesn't shrink it. Each
     * block is decoded and encoded again at levels 19 and 22, keeping its own bytes unless a candidate is
     * smaller and decodes back to the same data. Names, file tree and metadata are copied as they are; the
     * offset records, section offsets and the footer's SHA-256 are written anew.
     */
    class ZarchiveProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "ZarchiveProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "application/x-zarchive" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".wua", ".zar" };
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

        /// Decodes every block of both files and compares the data, names, file tree and metadata.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const override;
    };

} // namespace chisel

#endif // CHISEL_ZARCHIVE_PROCESSOR_HPP
