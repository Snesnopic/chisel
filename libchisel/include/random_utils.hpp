//
// Created by Giuseppe Francione on 07/10/25.
//

/**
 * @file random_utils.hpp
 * @brief Thread-local 64-bit random number and filename suffix helpers.
 */

#ifndef CHISEL_RANDOM_UTILS_H
#define CHISEL_RANDOM_UTILS_H

#include <random>
#include <string>



/**
 * @brief Thread-local PRNG helpers (std::mt19937_64 seeded from std::random_device) for unique names.
 *
 * This namespace contains helper functions for generating random numbers
 * and random string suffixes, typically used for creating unique
 * temporary file or directory names. The underlying generator
 * (std::mt19937_64) is thread-local for safety.
 */
namespace chisel::RandomUtils {

    /**
     * @brief Generates a uniformly distributed 64-bit unsigned integer from the thread-local mt19937_64.
     * @return A random unsigned long long.
     */
    unsigned long long next_u64();

    /**
     * @brief Formats next_u64() as a decimal string for unique temporary filenames.
     *
     * This is typically appended to filenames to ensure uniqueness.
     * @return A string representation of a random 64-bit integer.
     */
    std::string random_suffix();

} // namespace chisel::RandomUtils



#endif //CHISEL_RANDOM_UTILS_H