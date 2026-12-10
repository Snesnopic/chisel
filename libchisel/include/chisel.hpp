//
// Created by Giuseppe Francione on 09/12/25.
//

/**
 * @file chisel.hpp
 * @brief Public API for the Chisel library.
 */

#ifndef CHISEL_HPP
#define CHISEL_HPP

#include <string>
#include <vector>
#include <filesystem>
#include <memory>
#include <cstdint>
#include "processor_executor.hpp"
#include "processor_registry.hpp"
#include "mime_detector.hpp"
#include "processor_executor.hpp"
#include "event_bus.hpp"
#include "logger.hpp"
#include "log_sink.hpp"
#include "options.hpp"
#include <mutex>
#include <thread>
#include <algorithm>
#include <set>
#include "events.hpp"
#include "file_type.hpp"

namespace chisel {

/**
 * @brief Interface for receiving progress and status events during execution.
 * @note Callbacks are invoked concurrently from multiple worker threads during
 * the recompression phase (one per in-flight file), not serialized onto a
 * single thread. Implementations must synchronize any shared state they touch.
 */
struct ChiselObserver {
    virtual ~ChiselObserver() = default;

    /**
     * @brief Called when processing of a file begins.
     * @param path Path to the file.
     */
    virtual void onFileStart(const std::filesystem::path& path) {}

    /**
     * @brief Called when processing of a file finishes.
     * @param path Path to the file.
     * @param size_before Original file size.
     * @param size_after New file size.
     * @param replaced True if the file was updated/replaced.
     */
    virtual void onFileFinish(const std::filesystem::path& path,
                              uintmax_t size_before,
                              uintmax_t size_after,
                              bool replaced) {}

    /**
     * @brief Called when an error occurs during processing.
     * @param path Path to the file.
     * @param error Error message.
     */
    virtual void onFileError(const std::filesystem::path& path,
                             const std::string& error) {}

    /**
     * @brief Called when a file is left untouched without being processed.
     * @param path Path to the file.
     * @param reason Why, e.g. "Digitally signed", "Empty file" or "Unsupported format".
     */
    virtual void onFileSkipped(const std::filesystem::path& path,
                               const std::string& reason) {}

    /**
     * @brief Called to log a message.
     * @param level Log level.
     * @param msg Log message.
     * @param tag Log tag.
     */
    virtual void onLog(int level, const std::string& msg, const std::string& tag) {}
};

/**
 * @brief Main interface for the Chisel library.
 *
 * @details Wraps the optimization pipeline into a simple, blocking API.
 * Uses PIMPL idiom to hide internal dependencies.
 */
class Chisel {
public:
    Chisel();
    ~Chisel();

    Chisel(const Chisel&) = delete;
    Chisel& operator=(const Chisel&) = delete;
    Chisel(Chisel&&) noexcept;
    Chisel& operator=(Chisel&&) noexcept;

    // --- Configuration ---

    /**
     * @brief Enable or disable metadata preservation.
     * Default: true.
     */
    Chisel& preserveMetadata(bool val);

    /**
     * @brief Enable or disable raw checksum verification.
     * Default: false.
     */
    Chisel& verifyChecksums(bool val);

    /**
     * @brief Enable or disable the optimization of digitally signed files, which invalidates their signatures.
     * Default: false (signed files are left untouched).
     */
    Chisel& breakSignatures(bool val);

    /**
     * @brief Enable or disable dry-run mode.
     * Default: false.
     */
    Chisel& dryRun(bool val);

    /**
     * @brief Set the number of worker threads to use.
     * Default: hardware concurrency / 2.
     */
    Chisel& threads(unsigned val);

    /**
     * @brief Checks whether the input file is processable by any of the currently registered Processors.
     * @param path File to check
     * @return True if the file is compatible with any of the processors, false otherwise
     */
    [[nodiscard]] bool isCompatible(const std::filesystem::path &path) const;

    /**
     * @brief Returns an std::set of string_views, containing all file extensions that have at least
     * one Processor that support it.
     * @return A set of string views with all supported extensions.
     */
    [[nodiscard]] std::set<std::string_view> supportedExtensions() const;

    /**
     * @brief Returns an std::set of string_views, containing all mime types that have at least
     * one Processor that support it.
     * @return A set of string views with all supported mime types.
     */
    [[nodiscard]] std::set<std::string_view> supportedMimeTypes() const;

    /**
     * @brief Returns the current version of the library as a string_view.
     * @return The current version of libchisel.
     */
    [[nodiscard]] static std::string_view version();
    /**
     * @brief Set the encoding strategy.
     * Default: PIPE.
     */
    Chisel& mode(EncodeMode m);

    /**
     * @brief Set a separate output directory, mirroring the inputs' folder structure.
     * A single input file is written to this path as a file, unless it's an existing directory.
     * Files that can't be improved are copied unchanged, unless copyUnchanged(false).
     * Default: empty (in-place).
     */
    Chisel& outputDirectory(const std::filesystem::path& dir);

    /**
     * @brief With an output directory, copy the files that can't be improved there as they are.
     * When false, the output directory gets only the files that got smaller.
     * Default: true.
     */
    Chisel& copyUnchanged(bool val);

    /**
     * @brief Let a JPEG switch between baseline and progressive, whichever is smaller.
     * When false, each JPEG keeps its scan type: baseline stays baseline, progressive stays progressive.
     * Default: true.
     */
    Chisel& progressiveJpeg(bool val);

    /**
     * @brief Search FLAC encodings exhaustively, encoding every block size and predictor exactly.
     * Smaller files, at many times the time. When false, flacoutcpp works from its estimates.
     * Default: false.
     */
    Chisel& exhaustiveFlac(bool val);

    /**
     * @brief Hand work to the GPU where there is one (Metal on Apple platforms, OpenCL elsewhere): today the
     * exhaustive FLAC search and zopfli's longest match searches over blocks of 128 KB or more. The output is the
     * same; without a usable GPU everything runs
     * on the CPU. Default: false.
     */
    Chisel& useGpu(bool val);

    // --- Observability ---

    /**
     * @brief Sets the observer for progress events.
     * The caller retains ownership of the observer.
     */
    void setObserver(ChiselObserver* observer) const;

    // --- Execution ---

    /**
     * @brief Recompresses a list of files. Blocks until completion.
     * @param paths List of file paths to process.
     */
    void recompress(const std::vector<std::filesystem::path>& paths) const;

    /**
     * @brief Recompresses a single file. Blocks until completion.
     * @param path Path to the file to process.
     */
    void recompress(const std::filesystem::path& path) const;

    /**
     * @brief Recompresses a list of files. Blocks until completion.
     * @param paths List of file paths (as strings) to process.
     */
    void recompress(const std::vector<std::string>& paths) const;

    // --- Control ---

    /**
     * @brief Requests cancellation. Thread-safe.
     */
    void stop() const;

private:
    /**
     * @brief Represents Impl.
     */
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chisel

#endif // CHISEL_HPP