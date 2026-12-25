//
// Created by Giuseppe Francione on 25/12/26.
//

/**
 * @file apng_frames.hpp
 * @brief The frames of an animated PNG after its default image: cropping, recompression and comparison.
 */

#ifndef CHISEL_APNG_FRAMES_HPP
#define CHISEL_APNG_FRAMES_HPP

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace chisel::apng {

/**
 * @brief Compresses a still PNG again with the same color type, bit depth and palette; nothing when it can't.
 */
using Compress = std::function<std::vector<uint8_t>(const std::vector<uint8_t>& image)>;

/**
 * @brief Writes an animation with frames that cover only what they change, each compressed with @p compress.
 *
 * Every frame still shows the same canvas for the same time. The default image keeps its pixels, though a palette
 * of at most 16 colors may get a lower bit depth.
 * @param png The whole animation, without trailing data.
 * @return Nothing when the file isn't a plain animation or a frame can't be written.
 */
[[nodiscard]] std::optional<std::vector<uint8_t>> rewrite(std::span<const uint8_t> png, const Compress& compress);

/**
 * @brief Puts the frames of @p source back together from still images of one format, in the order of the file.
 *
 * Only the animation's own chunks come from the source. The default image comes first even when it's no frame.
 * @return Nothing when the source isn't a plain animation or the images aren't as many as its own.
 */
[[nodiscard]] std::optional<std::vector<uint8_t>> join(std::span<const uint8_t> source, const std::vector<std::vector<uint8_t>>& images);

/**
 * @brief Whether two animations show the same canvases, for the same times, as many times.
 *
 * The default image isn't looked at when it's no part of the animation.
 */
[[nodiscard]] bool same_animation(std::span<const uint8_t> a, std::span<const uint8_t> b);

} // namespace chisel::apng

#endif // CHISEL_APNG_FRAMES_HPP
