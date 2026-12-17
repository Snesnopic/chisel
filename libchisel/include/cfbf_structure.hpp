/**
 * @file cfbf_structure.hpp
 * @brief Reads the directory of a CFBF (OLE compound file) without the Windows storage API.
 */

#ifndef CHISEL_CFBF_STRUCTURE_HPP
#define CHISEL_CFBF_STRUCTURE_HPP

#include <compare>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace chisel::cfbf {

/**
 * @brief A stream or storage reachable from the root entry.
 */
struct Entry {
    /// names from the root's child down to this element
    std::vector<std::u16string> path;
    bool storage = false;
    /// 0 for storages
    std::uint64_t size = 0;

    auto operator<=>(const Entry&) const = default;
};

/**
 * @brief Lists every stream and storage reachable from the root entry, sorted.
 * @throws std::runtime_error naming the problem for a file that isn't a compound file chisel can read: bad header,
 *         sector chains past the end of the file or looping, entries referenced twice or of another type, names
 *         with a NUL inside or no terminator.
 */
std::vector<Entry> read_directory(const std::filesystem::path& file);

}

#endif
