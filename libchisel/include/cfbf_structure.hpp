/**
 * @file cfbf_structure.hpp
 * @brief Reads and rewrites CFBF (OLE compound file) containers without the Windows storage API.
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

/**
 * @brief Writes source's streams and storages to dest with no free space left.
 * @details Every directory entry reachable from the root is copied byte for byte (names, tree links renumbered,
 *          colors, CLSIDs, state bits, times); only where the data lies and the sizes the layout needs change.
 *          Version 3 (512-byte sectors) unless a stream is larger than 2 GiB. The result is read back and compared
 *          with same_content before this returns.
 * @throws std::runtime_error for a file read_directory refuses, a stream whose sectors don't hold its size, or a
 *         failed write.
 */
void rewrite(const std::filesystem::path& source, const std::filesystem::path& dest);

/**
 * @brief True when both files hold the same storages and streams under the same names, with the same bytes,
 *        CLSIDs, state bits and times; false otherwise, unreadable files included.
 */
bool same_content(const std::filesystem::path& a, const std::filesystem::path& b);

}

#endif
