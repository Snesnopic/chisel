//
// Created by Giuseppe Francione on 24/02/26.
//

/**
 * @file options.hpp
 * @brief Utility definitions for OPTIONS.
 */

#ifndef CHISEL_OPTIONS_HPP
#define CHISEL_OPTIONS_HPP

#include <cstddef>

namespace chisel {

    /**
     * @brief Configuration context passed to processors during execution.
     */
    struct ProcessingOptions {
        size_t iterations = 15;                  /// Iteration count (Zopfli)
        size_t iterations_large = iterations / 3;/// Iteration count on data of kZopfliLargeData bytes or more (Zopfli)
        bool verify_checksums = false;           /// Verify original files are semantically equal to processed files
        bool preserve_metadata = true;           /// Don't discard metadata during recompression
        bool break_signatures = false;           /// Optimize digitally signed files too, invalidating their signatures
        bool copy_unchanged = true;              /// With an output directory, copy the inputs that weren't improved there as they are
        bool jpeg_progressive = true;            /// A JPEG may switch between baseline and progressive, whichever is smaller; false keeps each one's scan type
        bool flac_exhaustive = false;            /// FLAC: encode every block size and predictor exactly (far slower) instead of from flacoutcpp's estimates
        bool keep_pixel_format = false;          /// Set by the executor, not by users: keep an image's color type and bit depth, which its container declares (e.g. a PDF image)

        /// zopflipng's split between iterations and iterations_large, used for every zopfli stream
        static constexpr size_t kZopfliLargeData = 200000;

        /// Zopfli iteration count for @p size bytes of data
        [[nodiscard]] unsigned zopfli_iterations(const size_t size) const noexcept {
            return static_cast<unsigned>(size < kZopfliLargeData ? iterations : iterations_large);
        }
    };

} // namespace chisel

#endif // CHISEL_OPTIONS_HPP