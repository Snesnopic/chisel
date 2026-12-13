//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file processor.hpp
 * @brief Processor for PROCESSOR files.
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
 * @brief The main namespace for the Chisel library.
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
 * @brief Enumeration for ContainerFormat.
 */
enum class ContainerFormat;

/**
 * @brief The kind of file a format is, for grouping files and formats in user interfaces.
 */
enum class FileCategory { Archive, Audio, Database, Document, Font, Image, Scientific, Video, Unknown };

/**
 * @brief Holds information about content extracted by a processor.
 *
 * This structure is returned by processors that can extract container
 * contents (e.g. archives, multimedia containers). It provides the
 * temporary directory and the list of extracted files, which will later
 * be reassembled by finalize_extraction().
 */
struct ExtractedContent {
    /**
     * @brief Type-erased storage for processor-specific state.
     *
     * Used to pass state from prepare_extraction() to
     * finalize_extraction() in a thread-safe, stateless way
     * (e.g., FlacState, PdfState).
     */
    std::any extras;
    std::filesystem::path original_path;                ///< Path to the original container file
    uintmax_t original_size = 0;                        ///< Original size before any processing
    uintmax_t rebuild_cost = 0;                         ///< Rough work of finalize_extraction(), in bytes it recompresses; 0 if unknown
    std::filesystem::path temp_dir;                     ///< Temporary directory holding extracted files
    std::vector<std::filesystem::path> extracted_files; ///< Absolute paths to extracted files
    std::set<std::filesystem::path> fixed_pixel_format; ///< Extracted images whose color type and bit depth the container declares
    ContainerFormat format;                             ///< Format of the container
};

/**
 * @brief Interface for a file processing module in chisel.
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

    /// @return Human-readable name of the processor (e.g. "PNG", "FLAC").
    [[nodiscard]] virtual std::string_view get_name() const noexcept = 0;

    /// @return List of supported MIME types (e.g. "image/png").
    [[nodiscard]] virtual std::span<const std::string_view, std::dynamic_extent>
    get_supported_mime_types() const noexcept = 0;

    /// @return List of supported file extensions (e.g. ".png").
    [[nodiscard]] virtual std::span<const std::string_view, std::dynamic_extent>
    get_supported_extensions() const noexcept = 0;

    /**
     * @param extension One of get_supported_extensions(), lowercase, with its dot.
     * @return The kind of file that extension is (a processor may handle more than one kind, e.g. audio and video).
     */
    [[nodiscard]] virtual FileCategory get_category(std::string_view extension) const noexcept = 0;

    // --- capabilities ---

    /// @return True if this processor can perform direct recompression.
    [[nodiscard]] virtual bool can_recompress() const noexcept = 0;

    /// @return True if this processor can extract container contents.
    [[nodiscard]] virtual bool can_extract_contents() const noexcept = 0;

    // --- operations ---

    /**
     * @brief Perform direct, lossless recompression if supported.
     * @param input_path Path to the original file.
     * @param output_path Path where the optimized file should be written.
     * @param options Processing options, such as metadata preservation and iteration count, if applicable. Can be expanded.
     */
    virtual void recompress(const std::filesystem::path& input_path,
                            const std::filesystem::path& output_path, const ProcessingOptions &options) = 0;

    /**
     * @brief Extract processable internal contents if supported.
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
     * @brief Whether the file carries a digital signature that processing would invalidate.
     *
     * Signed files are left untouched unless ProcessingOptions::break_signatures is set.
     * @param file_path Path to the file.
     */
    [[nodiscard]] virtual bool is_signed([[maybe_unused]] const std::filesystem::path& file_path) const {
        return false;
    }

    /**
     * @brief Whether finalize_extraction() reads its own result back before returning it.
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