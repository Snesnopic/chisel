//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file sqlite_processor.hpp
 * @brief Declares SqliteProcessor for compacting SQLite 3 databases.
 */

#ifndef CHISEL_SQLITE_PROCESSOR_HPP
#define CHISEL_SQLITE_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Compacts SQLite 3 databases with VACUUM INTO while preserving WAL mode and legacy schema format 1.
     *
     * @details Skips databases with -wal, -shm, or -journal sidecars and schema formats 2 or 3.
     * @see https://github.com/Snesnopic/chisel/wiki/SqliteProcessor
     */
    class SqliteProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "SqliteProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "application/x-sqlite3", "application/vnd.sqlite3" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 3> kExts = { ".sqlite", ".db", ".sqlite3" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Database;
        }

        // --- capabilities ---
        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        // --- operations ---

        /**
         * @brief Runs VACUUM INTO from an immutable read-only handle and restores WAL mode when set in the header.
         *
         * Copies the input unchanged if a -wal/-shm/-journal sidecar exists, the schema format is 2 or 3,
         * opening or vacuuming fails, or the input changes during the read.
         *
         * @param input Path to the source SQLite file.
         * @param output Path to write the optimized SQLite file.
         * @param options Processing options.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Compares SQLite header fields, integrity_check, sqlite_master schema, and sorted table rows.
         *
         * Opens both files read-only with `?immutable=1` and hex-encodes BLOBs so
         * row reordering from VACUUM still compares equal.
         *
         * @param a Path to the first SQLite file.
         * @param b Path to the second SQLite file.
         * @return true if header fields, schema, and sorted row data match.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_SQLITE_PROCESSOR_HPP