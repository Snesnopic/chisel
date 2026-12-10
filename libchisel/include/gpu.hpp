//
// Created by Giuseppe Francione on 01/12/26.
//

/**
 * @file gpu.hpp
 * @brief Work handed to the GPU when the caller asks for it (ProcessingOptions::use_gpu).
 *
 * Metal on Apple platforms that have it, OpenCL elsewhere (the library the GPU driver installs, opened
 * at run time); without either everything runs on the CPU. Whatever runs here gives exactly the CPU's
 * results, so the output never depends on it.
 */

#ifndef CHISEL_GPU_HPP
#define CHISEL_GPU_HPP

#include <cstddef>
#include <cstdint>
#include <string>

namespace chisel::gpu {

/// @brief One quantized LPC predictor of a FLAC subframe, laid out as the kernel reads it.
struct LpcCandidate {
    int32_t qc[32]; ///< coefficients; the first @c order are used
    int32_t order;  ///< 1-32
    int32_t shift;  ///< right shift of every prediction
};

/// @brief Whether this build found a GPU it can use; the first call sets it up.
bool available();

/// @brief The GPU's name, empty without one.
std::string device_name();

/// @brief Whether CHISEL_GPU_VERIFY asks for every GPU result to be checked against the CPU's (development).
bool verify_requested();

/**
 * @brief Rice costs of FLAC LPC predictors over one subframe, as flacoutcpp's
 *        Optimizer::price_candidates computes them.
 * @param shifted Samples with their wasted bits shifted out.
 * @param max_sum_abs_qc Bound on the sum of a predictor's absolute coefficients under which its dot
 *        products fit an int32; 0 for none.
 * @return false when there is no GPU or the work failed, leaving @p rice_out to the CPU.
 */
bool price_lpc(const int32_t* shifted, uint32_t bsize, int64_t max_sum_abs_qc,
               const LpcCandidate* candidates, std::size_t count, uint32_t* rice_out);

/// @brief Lets the zopfli runs of a run hand their longest match searches to the GPU (ProcessingOptions::use_gpu);
///        has no effect without a GPU.
void set_zopfli_enabled(bool on);

/// @brief Whether zopfli runs should set ZopfliOptions::fill_cache to zopfli_fill_cache.
bool zopfli_enabled();

/**
 * @brief ZopfliOptions::fill_cache on the GPU: zopfli's longest match cache of the master block [instart, inend),
 *        every position as ZopfliFindLongestMatch would store it.
 * @return 0, changing nothing, when there is no GPU, the block is small, every slot is taken or the work failed:
 *         zopfli then searches on the CPU as usual.
 */
int zopfli_fill_cache(void* ctx, const unsigned char* in, std::size_t instart, std::size_t inend,
                      unsigned short* length, unsigned short* dist, unsigned char* sublen);

} // namespace chisel::gpu

#endif // CHISEL_GPU_HPP
