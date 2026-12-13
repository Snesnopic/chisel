//
// Created by Giuseppe Francione on 26/03/26.
//

/**
 * @file rdb_processor.hpp
 * @brief Declares RdbProcessor for extracting and rebuilding RDB archives.
 */

#ifndef CHISEL_RDB_PROCESSOR_HPP
#define CHISEL_RDB_PROCESSOR_HPP

#include "file_type.hpp"
#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Extracts embedded payloads from RDB archives and rebuilds the archive with updated offsets and sizes.
     * @see https://github.com/Snesnopic/chisel/wiki/RdbProcessor
     */
    class RdbProcessor final : public ContainerProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "RdbProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "application/x-rdb" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".rdb" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Archive;
        }

        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        /// @brief Extracts all in-bounds, non-empty RDB entries to numbered .bin files in a temporary directory.
        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /// @brief Reassembles the RDB header, UTF-16 index with updated offsets and sizes, and processed payloads.
        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
    };

} // namespace chisel

#endif // CHISEL_RDB_PROCESSOR_HPP
