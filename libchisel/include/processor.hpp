//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file processor.hpp
 * @brief Core IProcessor interface and ExtractedContent structure for format processors.
 */

#ifndef CHISEL_PROCESSOR_HPP
#define CHISEL_PROCESSOR_HPP

#include <any>
#include <filesystem>
#include <set>
#include <vector>
#include <string>
#include <optional>
#include <span>
#include <string_view>
#include <stdexcept>
#include "options.hpp"

/**
 * @namespace chisel
 * @brief Root namespace containing libchisel's public API, processors, executor, and utilities.
 *
 * @details This namespace encapsulates all core functionality of Chisel,
 * including the abstract IProcessor interface, concrete file processor
 * implementations (e.g., PngProcessor, ArchiveProcessor), the execution
 * engine (ProcessorExecutor), and various utility helpers.
 *
 * All internal classes and functions are contained within this namespace
 * to prevent symbol collisions.
 */
namespace chisel {

/**
 * @brief Forward declaration of the container format classification enum (defined in file_type.hpp).
 */
enum class ContainerFormat;

/**
 * @brief The kind of file a format is, for grouping files and formats in user interfaces.
 */
enum class FileCategory { Archive, Audio, Database, Document, Font, Image, Scientific, Video, Unknown };

/**
 * @brief Describes files extracted from a container in Phase 1 for reassembly in Phase 3.
 *
 * This structure is returned by processors that can extract container
 * contents (e.g. archives, multimedia containers). It provides the
 * temporary directory and the list of extracted files, which will later
 * be reassembled by finalize_extraction().
 */
struct ExtractedContent {
    /**
     * @brief Type-erased processor state passed from prepare_extraction() to finalize_extraction().
     *
     * Used to pass state from prepare_extraction() to
     * finalize_extraction() in a thread-safe, stateless way
     * (e.g., FlacState, PdfState).
     */
    std::any extras;
    std::filesystem::path original_path;                ///< Path to the original container file
    uintmax_t original_size = 0;                        ///< Original container size in bytes, populated by ProcessorExecutor
    uintmax_t rebuild_cost = 0;                         ///< Estimated bytes recompressed in finalize_extraction(); 0 falls back to original_size
    std::filesystem::path temp_dir;                     ///< Temporary directory holding extracted files
    std::vector<std::filesystem::path> extracted_files; ///< Paths to extracted child files scheduled for analysis
    std::set<std::filesystem::path> fixed_pixel_format; ///< Extracted images whose color type and bit depth, or JPEG scans, the container declares or limits
    ContainerFormat format;                             ///< Detected container format
};

/**
 * @brief Abstract interface implemented by all format-specific recompressors and container extractors.
 *
 * Each implementation targets a specific file format (or a group of related formats).
 * It must be self-descriptive about the formats it handles (MIME types, extensions)
 * and declare its capabilities (direct recompression, content extraction).
 *
 * Implementations should be stateless regarding the files being processed.
 * Any required state should be specific to a single operation. The ProcessorRegistry
 * owns processor instances and ensures they are reused safely.
 */
class IProcessor {
public:
    virtual ~IProcessor() = default;

    // --- self-description ---

    /// @brief Returns the human-readable processor name.
    /// @return Human-readable name of the processor (e.g. "PNG", "FLAC").
    [[nodiscard]] virtual std::string_view get_name() const noexcept = 0;

    /// @brief Returns the format's name in ProcessingOptions::format_iterations.
    /// @return A lowercase name (e.g. "png", "zip"), empty when the processor has no iterations of its own.
    [[nodiscard]] virtual std::string_view zopfli_format() const noexcept { return {}; }

    /// @brief Returns all MIME types handled by this processor.
    /// @return List of supported MIME types (e.g. "image/png").
    [[nodiscard]] virtual std::span<const std::string_view, std::dynamic_extent>
    get_supported_mime_types() const noexcept = 0;

    /// @brief Returns all leading-dot file extensions handled by this processor.
    /// @return List of supported file extensions (e.g. ".png").
    [[nodiscard]] virtual std::span<const std::string_view, std::dynamic_extent>
    get_supported_extensions() const noexcept = 0;

    /**
     * @param extension One of get_supported_extensions(), lowercase, with its dot.
     * @return The kind of file that extension is (a processor may handle more than one kind, e.g. audio and video).
     */
    [[nodiscard]] virtual FileCategory get_category(std::string_view extension) const noexcept = 0;

    // --- capabilities ---

    /// @brief Reports whether this processor implements direct Phase 2 recompression.
    /// @return True if this processor can perform direct recompression.
    [[nodiscard]] virtual bool can_recompress() const noexcept = 0;

    /// @brief Reports whether this processor extracts embedded items for recursive processing.
    /// @return True if this processor can extract container contents.
    [[nodiscard]] virtual bool can_extract_contents() const noexcept = 0;

    // --- operations ---

    /**
     * @brief Losslessly recompresses input_path to output_path when can_recompress() is true.
     * @param input_path Path to the original file.
     * @param output_path Path where the optimized file should be written.
     * @param options Processing options controlling metadata preservation, Zopfli iterations, and format flags.
     */
    virtual void recompress(const std::filesystem::path& input_path,
                            const std::filesystem::path& output_path, const ProcessingOptions &options) = 0;

    /**
     * @brief Extracts embedded processable items from a container into a temporary directory.
     *
     * Only called when can_extract_contents() is true; the default extracts nothing.
     * @param input_path Path to the container file.
     * @return ExtractedContent with details about extracted files and temp dir,
     *         or std::nullopt if no processable content was found.
     */
    virtual std::optional<ExtractedContent> prepare_extraction(
        [[maybe_unused]] const std::filesystem::path& input_path) {
        return std::nullopt;
    }

    /**
     * @brief Rebuild the original container file after its contents have been modified.
     *
     * Only called when can_extract_contents() is true; the default rebuilds nothing.
     * @param content The ExtractedContent struct returned by prepare_extraction().
     * @param options Processing options, such as metadata preservation and iteration count, if applicable. Can be expanded.
     * @return Path to the newly created optimized temporary container, or an
     * empty path if finalization failed or was skipped.
     */
    virtual std::filesystem::path finalize_extraction([[maybe_unused]] const ExtractedContent &content,
                                                      [[maybe_unused]] const ProcessingOptions &options) {
        return {};
    }

    // --- integrity check ---

    /**
     * @brief Whether a recompressed file holds the same content as the original (`--verify-checksums`).
     *
     * Every processor that recompresses must say how its content is compared; only the
     * first processor of a chain is asked.
     * @param a Original file.
     * @param b Recompressed file.
     * @return true if both hold the same content.
     */
    [[nodiscard]] virtual bool raw_equal(const std::filesystem::path& a,
                                         const std::filesystem::path& b) const = 0;

    /**
     * @brief Reports whether a file carries a digital signature invalidated by processing (default: false).
     *
     * Signed files are left untouched unless ProcessingOptions::break_signatures is set.
     * @param file_path Path to the file.
     */
    [[nodiscard]] virtual bool is_signed([[maybe_unused]] const std::filesystem::path& file_path) const {
        return false;
    }

    /**
     * @brief Reports whether finalize_extraction() verifies its own output (default: false).
     *
     * The executor reads every other rebuilt container back with prepare_extraction() and compares what
     * comes out with what went in, before the rebuilt file may replace the original.
     */
    [[nodiscard]] virtual bool checks_own_rebuild() const noexcept { return false; }
};

/**
 * @brief Base of the processors that only extract and rebuild containers.
 *
 * The executor never recompresses their files directly, so recompress() and raw_equal() are never called.
 */
class ContainerProcessor : public IProcessor {
public:
    [[nodiscard]] bool can_recompress() const noexcept final { return false; }

    void recompress([[maybe_unused]] const std::filesystem::path& input_path,
                    [[maybe_unused]] const std::filesystem::path& output_path,
                    [[maybe_unused]] const ProcessingOptions& options) final {
        throw std::logic_error(std::string(get_name()) + " only rebuilds containers");
    }

    [[nodiscard]] bool raw_equal([[maybe_unused]] const std::filesystem::path& a,
                                 [[maybe_unused]] const std::filesystem::path& b) const final {
        return false;
    }
};

} // namespace chisel

#endif // CHISEL_PROCESSOR_HPP