//
// Created by Giuseppe Francione on 20/10/25.
//

/**
 * @file events.hpp
 * @brief Defines SkipReason and EventBus notification structs for all three pipeline phases.
 *
 * These lightweight structs are used with EventBus to notify subscribers
 * about progress, errors, and results during processing.
 */

#ifndef CHISEL_EVENTS_HPP
#define CHISEL_EVENTS_HPP

#include <filesystem>
#include <string>
#include <chrono>
#include <optional>

namespace chisel {

/*
 * Events published during the three main phases of processing.
 *
 * These lightweight structs are used with EventBus to notify subscribers
 * (e.g. CLI, report generator, GUI) about progress, errors, and results.
 * They are simple data carriers without behavior.
 */

/**
 * @brief Classifies why a file or container was left unmodified by the pipeline.
 */
enum class SkipReason {
    Junk,           ///< System metadata file (.DS_Store, desktop.ini, or ._ AppleDouble prefix)
    Empty,          ///< Zero bytes long
    Unsupported,    ///< No processor handles its format
    Signed,         ///< Left untouched to keep its digital signature valid
    NestingTooDeep, ///< Found inside more containers than allowed
    NothingToDo,    ///< Its processor can't recompress it and found nothing inside it
    NoImprovement,  ///< Recompressing it gave nothing smaller
    Interrupted,    ///< A stop was requested before it was done
    ReadOnly,       ///< It, or the folder it's in, can't be written, and it would be replaced in place
    ChangedDuringRun ///< Something else changed it while it was being processed
};

/**
 * @return True when the file is nothing chisel works on (junk, empty, unsupported, nested too deep, nothing inside),
 *         false when chisel handles it but left it as it is; user interfaces may hide the former.
 */
constexpr bool is_unsupported(const SkipReason reason) noexcept {
    switch (reason) {
        case SkipReason::Junk:
        case SkipReason::Empty:
        case SkipReason::Unsupported:
        case SkipReason::NestingTooDeep:
        case SkipReason::NothingToDo:
            return true;
        case SkipReason::Signed:
        case SkipReason::NoImprovement:
        case SkipReason::Interrupted:
        case SkipReason::ReadOnly:
        case SkipReason::ChangedDuringRun:
            break;
    }
    return false;
}

// --- Phase 1: Analysis ---

/**
 * @brief Published when Phase 1 begins analyzing a file after initial skip checks pass.
 */
struct FileAnalyzeStartEvent {
    std::filesystem::path path; ///< Path of the file being analyzed
    std::optional<std::filesystem::path> parent_container; ///< Container the file was extracted from, if any
};

/**
 * @brief Published when Phase 1 extracts a container or schedules a file for Phase 2.
 */
struct FileAnalyzeCompleteEvent {
    std::filesystem::path path;     ///< Path of the analyzed file
    std::optional<std::filesystem::path> parent_container; ///< Container the file was extracted from, if any
    bool extracted = false;         ///< True if the file was a container and extracted
    bool scheduled = false;         ///< True if the file was scheduled for recompression
    std::size_t num_children = 0;   ///< Number of files found if extracted
    unsigned depth = 0;              ///< Nesting depth (0 = direct input, >0 = found inside another container)
    std::filesystem::path root;      ///< Top-level input the file was found in
    std::uintmax_t size = 0;          ///< Size of the analyzed file in bytes
    std::uintmax_t contents_size = 0; ///< Total size in bytes of the files found if extracted
};

/**
 * @brief Published once a top-level input and every nested file extracted from it have been analyzed.
 *
 * The recompression of its files, and even of the whole input, may have started already.
 */
struct InputAnalyzeCompleteEvent {
    std::filesystem::path path; ///< The top-level input
};

/**
 * @brief Published when Phase 1 extraction fails on a container processor that cannot recompress.
 */
struct FileAnalyzeErrorEvent {
    std::filesystem::path path; ///< Path of the file
    std::optional<std::filesystem::path> parent_container; ///< Container the file was extracted from, if any
    std::string error_message;  ///< Error description
};

/**
 * @brief Published when Phase 1 skips a file (junk, empty, read-only, unsupported, signed, or no-op), or a stop
 * comes before its analysis.
 */
struct FileAnalyzeSkippedEvent {
    std::filesystem::path path; ///< Path of the skipped file
    std::optional<std::filesystem::path> parent_container; ///< Container the file was extracted from, if any
    SkipReason reason;          ///< Why it was skipped
    std::string message;        ///< The reason as text, for display
};

// --- Phase 2: Processing ---

/**
 * @brief Published when a Phase 2 worker starts recompressing a work item.
 */
struct FileProcessStartEvent {
    std::filesystem::path path; ///< Path of the file being processed
    std::optional<std::filesystem::path> parent_container; ///< Container the file was extracted from, if any
    bool is_container = false;                                            ///< True if this event refers to the intermediate recompression of a container
};

/**
 * @brief Published when Phase 2 produces a smaller verified file and moves or keeps it.
 */
struct FileProcessCompleteEvent {
    std::filesystem::path path;             ///< Path of the processed file
    std::optional<std::filesystem::path> parent_container; ///< Container the file was extracted from, if any
    std::filesystem::path destination;      ///< Final path where the file was saved
    uintmax_t original_size = 0;            ///< Original file size in bytes
    uintmax_t new_size = 0;                 ///< New file size in bytes
    bool replaced = false;                  ///< True if the original file was replaced/written
    std::chrono::milliseconds duration{0};  ///< Processing duration
    bool is_container = false;                                            ///< True if this event refers to the intermediate recompression of a container
};

/**
 * @brief Published when Phase 2 fails due to pipeline, integrity, move, or exception error.
 */
struct FileProcessErrorEvent {
    std::filesystem::path path; ///< Path of the file
    std::optional<std::filesystem::path> parent_container; ///< Container the file was extracted from, if any
    std::string error_message;                                            ///< Error description
    bool is_container = false;                                            ///< True if this event refers to the intermediate recompression of a container
};

/**
 * @brief Published when Phase 2 skips a file (no improvement, interrupted, unsupported, or changed).
 */
struct FileProcessSkippedEvent {
    std::filesystem::path path; ///< Path of the skipped file
    std::optional<std::filesystem::path> parent_container; ///< Container the file was extracted from, if any
    SkipReason reason;          ///< Why it was skipped
    std::string message;        ///< The reason as text, for display
    bool is_container = false;                                            ///< True if this event refers to the intermediate recompression of a container
};

// --- Phase 3: Finalization ---

/**
 * @brief Published when Phase 3 begins rebuilding a container from its processed contents.
 */
struct ContainerFinalizeStartEvent {
    std::filesystem::path path; ///< Path of the container being finalized
    std::optional<std::filesystem::path> parent_container; ///< Container the file was extracted from, if any
};

/**
 * @brief Published when Phase 3 finishes a container, whether replaced with a smaller rebuild or kept.
 */
struct ContainerFinalizeCompleteEvent {
    std::filesystem::path path;             ///< Path of the container (input)
    std::optional<std::filesystem::path> parent_container; ///< Container the file was extracted from, if any
    std::filesystem::path destination;      ///< Final path where the container was written (or original path if unchanged)
    uintmax_t original_size = 0;            ///< Original container size in bytes
    uintmax_t final_size = 0;               ///< Final container size in bytes
    bool replaced = false;                  ///< True if the container was replaced or written to the output path
    std::chrono::milliseconds duration{0};///< Time spent in finalize_extraction()
};

/**
 * @brief Published when Phase 3 fails to rebuild, verify, or move a container.
 */
struct ContainerFinalizeErrorEvent {
    std::filesystem::path path; ///< Path of the container
    std::optional<std::filesystem::path> parent_container; ///< Container the file was extracted from, if any
    std::string error_message;  ///< Error description
};

/**
 * @brief Published when Phase 3 skips rebuilding a container (interrupted or changed during run).
 *
 * Every container that was extracted ends with exactly one of ContainerFinalizeCompleteEvent,
 * ContainerFinalizeErrorEvent or this event.
 */
struct ContainerFinalizeSkippedEvent {
    std::filesystem::path path; ///< Path of the container
    std::optional<std::filesystem::path> parent_container; ///< Container it was extracted from, if any
    SkipReason reason;          ///< Why it wasn't rebuilt
    std::string message;        ///< The reason as text, for display
};

} // namespace chisel

#endif // CHISEL_EVENTS_HPP