//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file mseed_processor.hpp
 * @brief Declares MseedProcessor for MiniSEED seismic data files.
 */

#ifndef CHISEL_MSEED_PROCESSOR_HPP
#define CHISEL_MSEED_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

/**
 * @brief Forward declaration of libmseed's MiniSEED record struct.
 */
struct MS3Record; // forward declaration

namespace chisel {

    /**
     * @brief Recompresses MiniSEED 2/3 files with mseedout and verifies decoded traces with libmseed.
     * @details Copies the input unchanged if mseedout fails or produces an empty file.
     * @see https://github.com/Snesnopic/chisel/wiki/MseedProcessor
     */
    class MseedProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "MseedProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view,1> kMimes = { "application/vnd.fdsn.mseed" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view,3> kExts = { ".mseed", ".mseed2", ".mseed3" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Scientific;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        /**
         * @brief Calls mseedout::recompress_mseed(), copying the input unchanged on failure or empty output.
         * @param input Path to the source MiniSEED file.
         * @param output Path to write the optimized MiniSEED file.
         * @param options Processing options.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        /**
         * @brief Unpacks traces with libmseed and compares IDs, segments, rates, and samples (1e-6 float, 1e-9 double).
         * @param a First MiniSEED file.
         * @param b Second MiniSEED file.
         * @return true if all traces and sample data are identical.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;

    private:
        /**
         * @brief Computes a power-of-two record length in [256, 131072] (always 131072 for v3); currently unused.
         * @param original_version The MiniSEED format version (2 or 3).
         * @param sampleType The libmseed sample type char (e.g., 'i', 'f', 'd').
         * @param sample_count The number of samples in the record.
         * @return Power-of-two record length between 256 and 131072.
         */
        static int choose_reclen(uint8_t original_version, char sampleType,  int64_t sample_count);
    };

} // namespace chisel

#endif // CHISEL_MSEED_PROCESSOR_HPP