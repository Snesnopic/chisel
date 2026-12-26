//
// Created by Giuseppe Francione on 26/12/26.
//

/**
 * @file flac_check.hpp
 * @brief Tells damaged FLAC files from those that flacoutcpp fails on.
 */

#ifndef CHISEL_FLAC_CHECK_HPP
#define CHISEL_FLAC_CHECK_HPP

#include <filesystem>
#include <optional>
#include <string>

namespace chisel::flac {

/**
 * @brief Why flacoutcpp refuses @p file because of the file itself, if it does:
 * what `flac --test` rejects (a decoder error, a sample count other than
 * STREAMINFO's, an MD5 mismatch), frames STREAMINFO doesn't describe (another
 * bit depth, more samples than its maximum block size) or a STREAMINFO without
 * a sample count.
 */
[[nodiscard]] std::optional<std::string> input_problem(const std::filesystem::path& file);

} // namespace chisel::flac

#endif // CHISEL_FLAC_CHECK_HPP
