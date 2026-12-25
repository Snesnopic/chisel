//
// Created by Giuseppe Francione on 25/12/26.
//

/**
 * @file deflate_tune.hpp
 * @brief Makes a finished DEFLATE stream smaller without searching for new matches.
 */

#ifndef CHISEL_DEFLATE_TUNE_HPP
#define CHISEL_DEFLATE_TUNE_HPP

#include <cstdint>
#include <span>
#include <vector>

namespace chisel {

/**
 * @brief Rewrites a raw DEFLATE stream with better tokens, codes and block borders, whichever encoder made it.
 * @param stream The whole stream, and nothing after it.
 * @param history What the reader already has when the stream starts.
 * @return A smaller stream with the same content, checked by decoding it, or nothing.
 */
[[nodiscard]] std::vector<uint8_t> tune_deflate(std::span<const uint8_t> stream, std::span<const uint8_t> history = {});

} // namespace chisel

#endif // CHISEL_DEFLATE_TUNE_HPP
