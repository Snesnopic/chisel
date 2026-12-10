//
// Created by Giuseppe Francione on 09/12/25.
//

/**
 * @file chisel.hpp
 * @brief High-level blocking API and observer interface for libchisel.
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
 * @brief Callback interface for per-file progress, skip, error, and log notifications.
 * @note Callbacks are invoked concurrently from multiple worker threads during
 * the recompression phase (one per in-flight file), not serialized onto a
 * single thread. Implementations must synchronize any shared state they touch.
 */
struct ChiselObserver {
    virtual ~ChiselObserver() = default;

    /**
     * @brief Invoked when recompression of a file or finalization of a container begins.
     * @param path Path to the file.
     */
    virtual void onFileStart([[maybe_unused]] const std::filesystem::path& path) {}

    /**
     * @brief Invoked when a file finishes, is skipped in Phase 2 (with zero sizes), or a container finishes.
     * @param path Path to the file.
     * @param size_before Original file size.
     * @param size_after New file size.
     * @param replaced True if the file was updated/replaced.
     */
    virtual void onFileFinish([[maybe_unused]] const std::filesystem::path& path,
                              [[maybe_unused]] uintmax_t size_before,
                              [[maybe_unused]] uintmax_t size_after,
                              [[maybe_unused]] bool replaced) {}

    /**
     * @brief Invoked when recompression or container finalization fails with an error.
     * @param path Path to the file.
     * @param error Error message.
     */
    virtual void onFileError([[maybe_unused]] const std::filesystem::path& path,
                             [[maybe_unused]] const std::string& error) {}

    /**
     * @brief Invoked when a file is skipped during analysis or a container is skipped during finalization.
     * @param path Path to the file.
     * @param reason Why, e.g. "Digitally signed", "Empty file" or "Unsupported format".
     */
    virtual void onFileSkipped([[maybe_unused]] const std::filesystem::path& path,
                               [[maybe_unused]] const std::string& reason) {}

    /**
     * @brief Invoked for each library log message forwarded through an internal BridgeLogSink.
     * @param level Integer value of chisel::LogLevel.
     * @param msg Log message.
     * @param tag Log tag.
     */
    virtual void onLog([[maybe_unused]] int level, [[maybe_unused]] const std::string& msg,
                       [[maybe_unused]] const std::string& tag) {}
};

/**
 * @brief Blocking facade that configures and runs the three-phase lossless recompression pipeline.
 *
 * @details Wraps ProcessorRegistry, EventBus, and ProcessorExecutor behind a PIMPL interface.
 * On Windows the process must use UTF-8 as its code page (activeCodePage in its manifest, as chsl does): many of the
 * libraries underneath take narrow paths, and a file name outside the ANSI code page fails otherwise.
 */
class Chisel {
public:
    /// @brief Constructs a Chisel instance with default options and all built-in processors.
    Chisel();
    /// @brief Requests stop on any active run and destroys the instance.
    ~Chisel();

    Chisel(const Chisel&) = delete;
    Chisel& operator=(const Chisel&) = delete;
    Chisel(Chisel&&) noexcept;
    Chisel& operator=(Chisel&&) noexcept;

    // --- Configuration ---

    /**
     * @brief Controls whether processors preserve non-essential metadata (default: true).
     */
    Chisel& preserveMetadata(bool val);

    /**
     * @brief Controls post-recompression integrity verification via IProcessor::raw_equal() (default: true).
     */
    Chisel& verifyChecksums(bool val);

    /**
     * @brief Controls whether digitally signed files are processed, invalidating signatures (default: false).
     */
    Chisel& breakSignatures(bool val);

    /**
     * @brief Controls dry-run mode, running recompression without writing output files (default: false).
     */
    Chisel& dryRun(bool val);

    /**
     * @brief Sets the worker thread count; 0 selects hardware_concurrency() / 2, minimum 1.
     */
    Chisel& threads(unsigned val);

    /**
     * @brief Checks whether a regular file matches any registered processor by MIME type or extension.
     * @param path File to check.
     * @return True if the path is a regular file supported by MIME type or extension, false otherwise.
     */
    [[nodiscard]] bool isCompatible(const std::filesystem::path &path) const;

    /**
     * @brief Collects the sorted set of all file extensions supported by registered processors.
     * @return A set of string views with all supported extensions.
     */
    [[nodiscard]] std::set<std::string_view> supportedExtensions() const;

    /**
     * @brief The kind of file an extension is (image, audio, archive...), for grouping files and formats in a UI.
     * @param extension With or without its dot, in any case (e.g. "png", ".PNG").
     * @return FileCategory::Unknown when no processor supports the extension.
     */
    [[nodiscard]] FileCategory category(std::string_view extension) const;

    /**
     * @brief Collects the sorted set of all MIME types supported by registered processors.
     * @return A set of string views with all supported MIME types.
     */
    [[nodiscard]] std::set<std::string_view> supportedMimeTypes() const;

    /**
     * @brief Returns the libchisel version string from the CHISEL_VERSION build macro.
     * @return The current version of libchisel.
     */
    [[nodiscard]] static std::string_view version();
    /**
     * @brief Sets a separate output file or directory instead of replacing inputs in place (default: empty).
     * @note A single input file writes directly to this path unless it is an existing directory; otherwise the inputs' folder structure is mirrored below it.
     */
    Chisel& outputDirectory(const std::filesystem::path& dir);

    /**
     * @brief Controls copying unimproved inputs into the output directory (default: true).
     */
    Chisel& copyUnchanged(bool val);

    /**
     * @brief Allows JPEGs to switch between baseline and progressive scans when smaller (default: true).
     */
    Chisel& progressiveJpeg(bool val);

    /**
     * @brief Enables exhaustive FLAC block-size and predictor search in flacoutcpp (default: false).
     */
    Chisel& exhaustiveFlac(bool val);

    /**
     * @brief Give every replaced input, and every file written to the output directory, its original's modification
     * time. When false, a file whose content changed gets the time it was written.
     * Default: false.
     */
    Chisel& keepModificationTime(bool val);

    /**
     * @brief Hand work to the GPU where there is one (Metal on Apple platforms, OpenCL elsewhere): today the
     * exhaustive FLAC search and zopfli's longest match searches over blocks of 128 KB or more. The output is the
     * same; without a usable GPU everything runs
     * on the CPU. Default: false.
     */
    Chisel& useGpu(bool val);

    // --- Observability ---

    /**
     * @brief Registers a non-owning observer for file progress and log callbacks (nullptr disables).
     */
    void setObserver(ChiselObserver* observer) const;

    // --- Execution ---

    /**
     * @brief Runs the blocking three-phase pipeline on the given paths and waits for completion.
     * @param paths List of file paths to process.
     */
    void recompress(const std::vector<std::filesystem::path>& paths) const;

    /**
     * @brief Runs the blocking three-phase pipeline on a single file path.
     * @param path Path to the file to process.
     */
    void recompress(const std::filesystem::path& path) const;

    /**
     * @brief Converts string paths to filesystem paths and runs the blocking pipeline on them.
     * @param paths List of file paths (as strings) to process.
     */
    void recompress(const std::vector<std::string>& paths) const;

    // --- Control ---

    /**
     * @brief Requests cooperative cancellation of the currently running ProcessorExecutor (thread-safe).
     */
    void stop() const;

private:
    /**
     * @brief Holds internal registry, event bus, options, observer, and active executor pointer.
     */
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chisel

#endif // CHISEL_HPP