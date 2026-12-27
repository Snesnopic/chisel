//
// Created by Giuseppe Francione on 24/02/26.
//

/**
 * @file options.hpp
 * @brief Defines ProcessingOptions passed to processors and the executor.
 */

#ifndef CHISEL_OPTIONS_HPP
#define CHISEL_OPTIONS_HPP

#include <cstddef>
#include <map>
#include <string>
#include <string_view>

namespace chisel {

    /// Zopfli iteration counts of one format, in place of the run's
    struct FormatIterations {
        size_t iterations = 0;       ///< For data under ProcessingOptions::kZopfliLargeData bytes; 0 for the run's
        size_t iterations_large = 0; ///< For the rest; 0 for a third of iterations, or the run's when that is 0 too

        /// These counts with nothing left at 0, given the run's
        [[nodiscard]] FormatIterations over(const FormatIterations& run) const noexcept {
            const size_t third = iterations == 0 ? run.iterations_large : iterations < 3 ? 1 : iterations / 3;
            return {.iterations = iterations != 0 ? iterations : run.iterations,
                    .iterations_large = iterations_large != 0 ? iterations_large : third};
        }

        bool operator==(const FormatIterations&) const = default;
    };

    /**
     * @brief Run-wide and per-file configuration flags passed to processors during execution.
     */
    struct ProcessingOptions {
        size_t iterations = 15;                  ///< Zopfli iteration count for normal-sized inputs (default: 15)
        size_t iterations_large = iterations / 3;///< Zopfli iteration count for data of kZopfliLargeData bytes or more (default: iterations / 3)
        std::map<std::string, FormatIterations, std::less<>> format_iterations; ///< Formats with their own iteration counts, by IProcessor::zopfli_format() ("pdf", "png")
        bool verify_checksums = true;            ///< Verify decoded content equivalence via IProcessor::raw_equal() after Phase 2
        bool preserve_metadata = true;           ///< Preserve non-essential metadata chunks, tags, and comments during recompression
        bool break_signatures = false;           ///< Allow processing digitally signed files, invalidating their signatures
        bool copy_unchanged = true;              ///< Copy unimproved inputs as-is into the output directory when one is set
        bool jpeg_progressive = true;            ///< Allow JPEGs to switch between baseline and progressive scans when smaller
        bool flac_exhaustive = false;            ///< Exhaustively encode every FLAC block size and predictor in flacoutcpp
        bool use_gpu = false;                    ///< Hand work to the GPU where there is one (Metal on Apple, OpenCL elsewhere); same output, only faster
        bool keep_modification_time = false;     ///< Give every file chisel replaces or writes its original's modification time
        bool keep_pixel_format = false;          ///< Internal flag set by ProcessorExecutor for images whose pixel format or JPEG scans are fixed by their container

        /// zopflipng's split between iterations and iterations_large, used for every zopfli stream
        static constexpr size_t kZopfliLargeData = 200000;

        /// Zopfli iteration count for @p size bytes of data
        [[nodiscard]] unsigned zopfli_iterations(const size_t size) const noexcept {
            return static_cast<unsigned>(size < kZopfliLargeData ? iterations : iterations_large);
        }

        /// These options with the iteration counts @p format has of its own, if any
        [[nodiscard]] ProcessingOptions for_format(const std::string_view format) const {
            ProcessingOptions options = *this;
            if (const auto own = format_iterations.find(format); own != format_iterations.end()) {
                const auto counts = own->second.over({.iterations = iterations, .iterations_large = iterations_large});
                options.iterations = counts.iterations;
                options.iterations_large = counts.iterations_large;
            }
            return options;
        }
    };

} // namespace chisel

#endif // CHISEL_OPTIONS_HPP