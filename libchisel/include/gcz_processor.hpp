//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file gcz_processor.hpp
 * @brief Processor for GCZ compressed GameCube and Wii disc images.
 */

#ifndef CHISEL_GCZ_PROCESSOR_HPP
#define CHISEL_GCZ_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses GCZ blocks with libdeflate 12 and zopfli.
     * @details Round-trip verifies every block in 64 MiB batches, and keeps the CRC-32 that NKit gives its GCZ files.
     */
    class GczProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "GczProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "gcz"; }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "application/x-gcz" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".gcz" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Archive;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        /// @brief Recompresses GCZ blocks with libdeflate 12 or zopfli and verifies the block table.
        void recompress(const std::filesystem::path& input_path,
                        const std::filesystem::path& output_path, const ProcessingOptions& options) override;

        /// @brief Compares headers, trailing bytes, and decoded blocks of both GCZ images.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const override;
    };

} // namespace chisel

#endif // CHISEL_GCZ_PROCESSOR_HPP
