//
// Created by Giuseppe Francione on 13/11/25.
//

/**
 * @file file_utils.hpp
 * @brief Endianness helpers, file I/O, temp paths, archive path sanitization, and OS metadata utilities.
 */

#ifndef CHISEL_FILE_UTILS_HPP
#define CHISEL_FILE_UTILS_HPP

#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace chisel {
    /**
     * @brief Custom deleter for std::unique_ptr<FILE> that closes non-null FILE handles.
     */
    struct FileCloser {
        void operator()(FILE *f) const { if (f) std::fclose(f); }
    };
    /// @brief Owning unique_ptr for C FILE handles using FileCloser.
    using unique_FILE = std::unique_ptr<FILE, FileCloser>;

    /// @brief Reads an unsigned 16-bit little-endian integer from p.
    uint16_t read_le16(const uint8_t* p);
    /// @brief Reads an unsigned 32-bit little-endian integer from p.
    uint32_t read_le32(const uint8_t* p);
    /// @brief Reads an unsigned 64-bit little-endian integer from p.
    uint64_t read_le64(const uint8_t* p);

    /// @brief Writes an unsigned 16-bit integer to p in little-endian byte order.
    void write_le16(uint8_t* p, uint16_t v);
    /// @brief Writes an unsigned 32-bit integer to p in little-endian byte order.
    void write_le32(uint8_t* p, uint32_t v);
    /// @brief Writes an unsigned 64-bit integer to p in little-endian byte order.
    void write_le64(uint8_t* p, uint64_t v);

    /// @brief Reads an unsigned 16-bit big-endian integer from p.
    uint16_t read_be16(const uint8_t* p);
    /// @brief Reads an unsigned 32-bit big-endian integer from p.
    uint32_t read_be32(const uint8_t* p);
    /// @brief Reads an unsigned 64-bit big-endian integer from p.
    uint64_t read_be64(const uint8_t* p);

    /// @brief Writes an unsigned 16-bit integer to p in big-endian byte order.
    void write_be16(uint8_t* p, uint16_t v);
    /// @brief Writes an unsigned 32-bit integer to p in big-endian byte order.
    void write_be32(uint8_t* p, uint32_t v);
    /// @brief Writes an unsigned 64-bit integer to p in big-endian byte order.
    void write_be64(uint8_t* p, uint64_t v);

    // n bytes, n from 1 to 8
    uint64_t read_le(const uint8_t* p, int n);
    uint64_t read_be(const uint8_t* p, int n);
    void write_le(uint8_t* p, uint64_t v, int n);
    void write_be(uint8_t* p, uint64_t v, int n);

    /// @brief Rounds v up to the next multiple of 4.
    uint32_t align4(uint32_t v);

    /// @brief Formats index as a zero-padded decimal string of at least 4 digits.
    std::string format_index(size_t index);
    /**
     * @brief Opens path with fopen semantics, using _wfopen and extended-length paths on Windows.
     * @param path The path to the file.
     * @param mode The standard C fopen mode string (e.g., "rb", "wb").
     * @return FILE* pointer or nullptr if open failed.
     */
    FILE *open_file(const std::filesystem::path &path, const char *mode);

    /// @brief Creates path for binary writing, returning nullptr if anything by that name is already there.
    unique_FILE create_new_file(const std::filesystem::path &path);

#ifdef _WIN32
    /// @brief Absolute path with the prefix that lifts the 260-character limit (\\?\ or, for a network share, \\?\UNC\).
    std::wstring long_path(const std::filesystem::path &path);
#endif

    /**
     * @brief Truncates a file's stem to <= 32 UTF-8 bytes and drops extensions longer than 16 bytes.
     *
     * The first 32 bytes of the stem, cut on a UTF-8 boundary, and the extension if it's at most
     * 16 bytes: a temporary name then stays far below the 255-byte limit of a file name, leaving
     * room for what libraries append to it (a -journal, their own temporary suffix).
     */
    std::filesystem::path short_name(const std::filesystem::path &file);

    /**
     * @brief Builds a unique temporary filename from a file's short stem, tag, random suffix, and extension.
     * @return The short stem, the tag, random digits and the extension (the file's own when none is given).
     */
    std::filesystem::path temp_name(const std::filesystem::path &file, std::string_view tag,
                                    std::string_view extension = {});

    /**
     * @brief Creates a unique temp directory at `<temp>/chisel-<prefix>/<prefix>_<short_stem>_<random>`.
     *
     * @param input_path The input file path (used for its shortened stem).
     * @param prefix A short prefix (e.g., "flac", "pdf").
     * @return Filesystem path to the newly created temporary directory.
     */
    std::filesystem::path make_temp_dir_for(const std::filesystem::path &input_path,
                                            const std::string &prefix);

    /**
     * @brief Recursively removes dir via remove_all(), logging a warning on failure or debug on success.
     * @param dir The path to the directory to be removed.
     * @param tag The logger tag (e.g., "FlacoutProcessor").
     */
    void cleanup_temp_dir(const std::filesystem::path &dir,
                          std::string_view tag = "file_utils");

    /**
     * @brief Returns an ASCII-lowercased copy of s.
     * @param s The input string.
     * @return Lowercase version of the string.
     */
    std::string to_lower_copy(std::string s);

    /**
     * @brief Normalizes an archive entry path under dest_dir, rejecting null bytes and path traversal.
     * @param entry_name The raw entry name from the archive.
     * @param dest_dir The extraction destination.
     * @param out_path [Output] The resulting safe absolute path.
     * @return True if safe, false if malicious or invalid.
     */
    bool sanitize_archive_entry_path(const std::string& entry_name, const std::filesystem::path& dest_dir, std::filesystem::path& out_path);

    /**
     * @brief Checks whether a lexically normalized path equals base or lies strictly inside it.
     *
     * A plain string-prefix check (e.g. "starts_with") would incorrectly accept a
     * sibling directory that merely shares a prefix with base (e.g. "/tmp/extract-evil"
     * vs "/tmp/extract"); this additionally requires a path separator (or exact
     * equality) at the boundary.
     *
     * @param normalized The lexically-normalized candidate path.
     * @param base The lexically-normalized containing directory.
     * @return True if normalized is base or a genuine descendant of it.
     */
    bool path_is_within(const std::filesystem::path& normalized, const std::filesystem::path& base);

    /**
     * @brief Overwrites path with all bytes in buf, returning false on open, write, or close error.
     *
     * @param path The destination file path (parent directory must already exist).
     * @param buf The buffer containing the bytes to write.
     * @return True if every byte was written and closed without error, false otherwise.
     */
    bool write_file(const std::filesystem::path& path, const std::vector<uint8_t>& buf);

    /**
     * @brief Overwrites path with size bytes from data, checking flush/close status.
     * @return false unless every byte got written and the file was closed without errors.
     */
    bool write_file(const std::filesystem::path& path, const void* data, std::size_t size);

    /**
     * @brief Reads the entire binary contents of path into buf, returning false if open fails.
     *
     * @param path The path to the file to be read.
     * @param buf [Output] The vector that will receive the file's bytes.
     * @return True if the file was successfully opened and read, false otherwise.
     */
    bool read_file(const std::filesystem::path &path, std::vector<uint8_t> &buf);

    /**
     * @brief Reads the entire binary contents of path into a vector, throwing std::runtime_error on failure.
     * @param path The path to the file to be read.
     * @return A vector containing the file's raw bytes.
     */
    std::vector<uint8_t> read_file(const std::filesystem::path& path);

    /**
     * @brief Whether two files hold the same bytes, read 1 MiB at a time.
     * @throws std::filesystem::filesystem_error if either size can't be read.
     */
    bool same_file_content(const std::filesystem::path& a, const std::filesystem::path& b);

    /**
     * @brief Whether @p size bytes from @p start_a in @p a equal @p size bytes from @p start_b in @p b, read 1 MiB at a time.
     */
    bool same_file_range(const std::filesystem::path& a, uint64_t start_a,
                         const std::filesystem::path& b, uint64_t start_b, uint64_t size);

    /**
     * @brief Searches path in chunks of at least 1 MiB for the exact byte sequence needle.
     * @return false if the file can't be read.
     */
    bool file_contains(const std::filesystem::path& path, std::string_view needle);

    /**
     * @brief Searches up to limit bytes of path in chunks for any non-empty sequence in needles.
     * @return false if the file can't be read.
     */
    bool file_contains(const std::filesystem::path& path, std::initializer_list<std::string_view> needles,
                       std::uint64_t limit = std::numeric_limits<std::uint64_t>::max());

    /**
     * @brief Checks whether file can be replaced in place: the file can be written and its folder can take new files.
     */
    bool replaceable_in_place(const std::filesystem::path& file);

    /**
     * @brief Tells which file a path leads to: volume and file number, the same through every hard link and symlink.
     * @return std::nullopt if the file can't be opened.
     */
    std::optional<std::pair<std::uint64_t, std::uint64_t>> file_identity(const std::filesystem::path& file);

    /**
     * @brief Copies POSIX mode/owner, Linux/macOS xattrs, and macOS birthtime from @p from to @p to.
     * @details The modification time is left alone: a file whose content changes gets a new one. On macOS access
     *          control lists aren't copied: one that denies deleting would keep the copy from being cleaned up, see
     *          keep_access_control_list().
     */
    void copy_file_metadata(const std::filesystem::path& from, const std::filesystem::path& to);

    /**
     * @brief Captures a file's macOS extended ACL and returns a closure that reapplies it (no-op elsewhere).
     * @return What puts it on a path; does nothing for a file without one, and on other systems.
     */
    std::function<void(const std::filesystem::path&)> keep_access_control_list(const std::filesystem::path& file);

    /**
     * @brief Replaces @p replaced with @p replacement via ReplaceFileW on Windows or rename.
     */
    std::error_code replace_file(const std::filesystem::path& replacement, const std::filesystem::path& replaced);

    /**
     * @brief Whether a folder walk should leave @p dir out: version control data (.git, .svn, .hg, .bzr) and package
     *        caches whose files are checked against hashes or shared through hard links (.yarn, .pnpm-store, npm's
     *        _cacache, __pycache__, node_modules/.cache and node_modules/.pnpm).
     */
    [[nodiscard]] bool is_skipped_folder(const std::filesystem::path& dir);

} // namespace chisel

#endif // CHISEL_FILE_UTILS_HPP
