//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file lossless_steps.hpp
 * @brief A file rewritten by several tools in turn, and the check that follows them one by one.
 */
#ifndef CHISEL_LOSSLESS_STEPS_HPP
#define CHISEL_LOSSLESS_STEPS_HPP

#include "../../include/file_utils.hpp"
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace chisel {

/**
 * @brief One tool's pass over a file.
 */
struct LosslessStep {
    /// @brief Writes the result, over the input too when both are the same file; false when it changes nothing.
    std::function<bool(const std::filesystem::path& input, const std::filesystem::path& output)> run;
    /// @brief Whether both files hold the same but for what this step alone changes.
    std::function<bool(const std::filesystem::path& a, const std::filesystem::path& b)> same;
};

/// @brief Runs every step on what the ones before it left; the output is a copy of the input when none changes it.
inline void run_steps(const std::vector<LosslessStep>& steps, const std::filesystem::path& input, const std::filesystem::path& output) {
    bool written = false;
    for (const auto& step : steps) written = step.run(written ? output : input, output) || written;
    if (!written) std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
}

inline bool same_bytes(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(a, ec);
    if (ec || size != std::filesystem::file_size(b, ec) || ec) return false;
    std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
    std::vector<char> ba(1 << 20), bb(1 << 20);
    for (auto left = size; left > 0;) {
        const auto n = static_cast<std::streamsize>(std::min<std::uintmax_t>(ba.size(), left));
        if (!fa.read(ba.data(), n) || !fb.read(bb.data(), n) || !std::equal(ba.begin(), ba.begin() + n, bb.begin())) return false;
        left -= static_cast<std::uintmax_t>(n);
    }
    return true;
}

/**
 * @brief Whether the steps turn the first file into the second without a change that one of them doesn't vouch for.
 *
 * @details A step only knows its own changes, so the first file is taken through them again until nothing else
 * tells it from the second.
 */
inline bool same_after_steps(const std::vector<LosslessStep>& steps, const std::filesystem::path& a, const std::filesystem::path& b,
                             const std::string_view tag) {
    struct TempDir {
        std::filesystem::path path;
        std::string_view tag;
        ~TempDir() { cleanup_temp_dir(path, tag); }
    } const dir{.path = make_temp_dir_for(a, "steps-verify"), .tag = tag};

    std::filesystem::path at = a;
    for (std::size_t i = 0; i < steps.size(); ++i) {
        if (steps[i].same(at, b)) return true;
        const auto next = dir.path / (std::to_string(i) + a.extension().string());
        if (!steps[i].run(at, next)) {
            std::error_code ec;
            std::filesystem::remove(next, ec);
            continue;
        }
        if (!steps[i].same(at, next)) return false;
        if (at != a) std::filesystem::remove(at);
        at = next;
    }
    return same_bytes(at, b);
}

} // namespace chisel

#endif // CHISEL_LOSSLESS_STEPS_HPP
