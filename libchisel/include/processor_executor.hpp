//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file processor_executor.hpp
 * @brief Defines ProcessorExecutor, which runs the three-phase processing pipeline.
 *
 * This file contains the ProcessorExecutor class, which manages
 * the entire lifecycle of file analysis, recompression, and
 * container finalization.
 */

#ifndef CHISEL_PROCESSOR_EXECUTOR_HPP
#define CHISEL_PROCESSOR_EXECUTOR_HPP

#include "processor.hpp"
#include "processor_registry.hpp"
#include <cstdint>
#include <filesystem>
#include <vector>
#include <deque>
#include <map>
#include <atomic>
#include <optional>
#include <thread>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <utility>
#include "event_bus.hpp"
#include "thread_pool.hpp"

namespace chisel {
/**
 * @brief Coordinates parallel analysis, recompression, and container finalization across a ThreadPool.
 *
 * @details Every file goes through up to three phases, all on the same ThreadPool:
 * - Phase 1: Analysis of the file, which extracts what a container holds.
 * - Phase 2: Recompression if it's eligible, by every processor of its format
 * chained in registration order (the output of one is the input of the next).
 * - Phase 3: Finalization (re-assembly) if it's a container, as soon as the files and
 * containers found inside it, and its own recompression, are done.
 *
 * Files don't wait for each other: some are recompressed while others are still analyzed.
 * A free worker takes a container ready to be rebuilt first, then a file already extracted
 * or analyzed, and only then opens the next input, the largest first, so that few
 * containers are open at the same time.
 *
 * It uses a ProcessorRegistry to discover processors, a ThreadPool to
 * parallelize work, and an EventBus to publish progress and results.
 */
class ProcessorExecutor {
public:
    /**
     * @brief Constructs an executor bound to a registry, options, output target, event bus, and thread pool.
     *
     * @param registry Reference to a ProcessorRegistry with available processors.
     * @param options Processing options, such as metadata preservation, checksum verification and specific Processor settings.
     * @param dry_run If true, do not write or replace files.
     * @param output_dir If set, write optimized files here instead of in-place.
     * @param bus EventBus used to publish progress and results.
     * @param threads Number of worker threads to use.
     */
    explicit ProcessorExecutor(ProcessorRegistry& registry,
                               const ProcessingOptions &options,
                               bool dry_run,
                               std::filesystem::path output_dir,
                               EventBus& bus,
                               unsigned threads = std::thread::hardware_concurrency());

    /**
     * @brief Runs analysis, recompression, container finalization, and unchanged-file copying on inputs.
     *
     * This function executes the 3-phase processing pipeline. With an output path, it is the
     * output file when the only root is a file (unless it names a directory); otherwise it is a
     * directory where results keep their paths relative to the deepest folder holding all roots.
     * Inputs that aren't improved are copied there unchanged, unless ProcessingOptions::copy_unchanged is false.
     * @param inputs Vector of filesystem paths to process.
     * @param roots Files and folders the inputs were collected from; defaults to the inputs.
     */
    void process(const std::vector<std::filesystem::path>& inputs,
                 const std::vector<std::filesystem::path>& roots = {});

    /**
     * @brief Moves a temp output to its final path, preserving metadata, ACLs, and hard-link/symlink targets.
     * @param nested True for files extracted from a container: they are always replaced in place,
     *               since Phase 3 rebuilds their container from them.
     * @return The destination and whether the user-visible file was replaced, or std::nullopt on failure.
     */
    std::optional<std::pair<std::filesystem::path, bool>> move_to_destination(
        const std::filesystem::path &original_file, const std::filesystem::path &temp_file, bool nested);

    /**
     * @brief Reports whether cooperative cancellation has been requested via request_stop().
     * @return true if the internal stop flag is set, false otherwise.
     * @note This reads the atomic stop flag with relaxed memory order.
     */
    [[nodiscard]] bool is_stopped() const {
        return stop_flag_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Sets the stop flag and requests the ThreadPool to discard pending tasks and cancel active ones.
     *
     * This is thread-safe and can be called from signal handlers
     * or other threads to request a graceful shutdown.
     */
    void request_stop();

private:
    struct ContainerNode;
    struct AnalysisItem;
    struct WorkItem;

    /**
     * @brief Counts as one thing its container waits for, until it's destroyed or handed on.
     */
    struct Hold {
        ProcessorExecutor* executor;
        ContainerNode* node;
        Hold(ProcessorExecutor* e, ContainerNode* n) : executor(e), node(n) {}
        Hold(const Hold&) = delete;
        Hold& operator=(const Hold&) = delete;
        ~Hold() { executor->release(node); }
        /// @brief Hands the count on to what the container waits for next.
        ContainerNode* hand_on() { return std::exchange(node, nullptr); }
    };

    /**
     * @brief Maximum allowed container recursion depth (256) to prevent stack or temp-space exhaustion.
     *
     * Guards against maliciously crafted or accidental deeply-nested archives
     * exhausting the call stack or disk space (temp dirs accumulate until
     * Phase 3 finalization).
     */
    static constexpr unsigned kMaxNestingDepth = 256;

    /**
     * @brief Phase 1: validates a file, extracts container children, or queues it for Phase 2 recompression.
     *
     * If it's a container, its contents are extracted, the container is added to containers_,
     * and each extracted file is queued for analysis on the ThreadPool.
     *
     * @param item The file to analyze.
     * @param hold What makes its container wait for it, handed on to its recompression or its own rebuild.
     */
    void analyze_path(const AnalysisItem& item, Hold& hold);

    /**
     * @brief Enqueues analyze_path(), which its container waits for from now on.
     *
     * Emits InputAnalyzeCompleteEvent when a root's tree finishes.
     */
    void schedule_analysis(AnalysisItem item);

    /**
     * @brief Enqueues recompress_file() for a file whose container already waits for it.
     *
     * The files that the most rebuilding work waits on go first, and among them the largest.
     */
    void schedule_work(WorkItem item, std::uintmax_t size);

    /// @brief Phase 2: recompresses a file through its processors in registration order.
    void recompress_file(const WorkItem& item, stop_token st);

    /// @brief Enqueues finalize_container() for a ready container and releases its parent on completion.
    void schedule_finalize(ContainerNode& node);

    /// @brief Decrements a container's pending count and enqueues finalization when it reaches zero.
    void release(ContainerNode* node);

    /// @brief Rebuilds a container, checks size and re-extraction integrity, and moves the result into place.
    void finalize_container(ContainerNode& node);

    /// @brief Snapshot of a file's byte size and last modification time for change detection.
    struct FileStamp {
        std::uintmax_t size = 0;
        std::filesystem::file_time_type mtime{};
        bool operator==(const FileStamp&) const = default;
    };

    /// @brief Reads a file's size and last-write timestamp, returning std::nullopt on error.
    static std::optional<FileStamp> stamp_of(const std::filesystem::path& file);

    /**
     * @brief Records an input to replace in place, unless another name of the same file came first.
     * @return The name that came first, std::nullopt if this one did.
     */
    std::optional<std::filesystem::path> earlier_name_of(const std::filesystem::path& file);

    /// @brief Checks whether an in-place input's size or mtime changed since Phase 1 analysis.
    [[nodiscard]] bool changed_since_analysis(const std::filesystem::path& file) const;

    /// @brief Emits skipped events (Interrupted) for the files whose analysis or recompression never started.
    void report_unprocessed_files();

    /// @brief Logs and emits ContainerFinalizeSkippedEvent (ChangedDuringRun) for a modified container.
    void report_changed(const ContainerNode& node);

    /// @brief Emits ContainerFinalizeSkippedEvent (Interrupted) for containers Phase 3 did not finalize.
    void report_unfinished_containers();

    /// @brief Chooses the temporary output directory for a Phase 2 job (same mount or system temp on macOS).
    [[nodiscard]] std::filesystem::path temp_dir_for(const std::filesystem::path& file, bool nested) const;

    /// @brief Resolves a top-level input's destination path under output_dir_ relative to output_base_.
    [[nodiscard]] std::filesystem::path destination_for(const std::filesystem::path& input) const;

    /**
     * @brief Renames a container's Phase 2 temp output into a kept file for Phase 3 to rebuild upon.
     * @return The kept file, or std::nullopt on failure.
     */
    std::optional<std::filesystem::path> keep_for_finalize(const std::filesystem::path& file,
                                                           const std::filesystem::path& temp_file);
    /// @brief Deletes and forgets a container's kept Phase 2 file once Phase 3 no longer needs it.
    void drop_kept(const std::filesystem::path& file);

    /// @brief Copies non-junk inputs not already written under output_dir_ when copy_unchanged is true.
    void copy_unchanged_inputs(const std::vector<std::filesystem::path>& inputs) const;

    ThreadPool pool_;                            ///< Thread pool for all three phases
    ProcessingOptions m_options;
    /// @brief Tracks an extracted container, its pending child/self count, and rebuild priority.
    struct ContainerNode {
        ExtractedContent content;
        bool nested = false;                 ///< True if the container was itself extracted from another container
        ContainerNode* parent = nullptr;     ///< The container this one was extracted from, if any
        /// What it still waits for: its own analysis, the files and containers inside it from the moment
        /// they're queued for analysis, and its own recompression. Only what is counted can add to it.
        std::atomic<std::size_t> pending{1};
        std::uintmax_t path_cost = 0;        ///< Estimated work of rebuilding it and every container it's in
        bool finalized = false;              ///< Set once Phase 3 has taken it up
    };
    std::deque<ContainerNode> containers_; ///< (Phase 1->3) Containers to be re-assembled; a deque keeps nodes in place
    /// @brief Tracks a top-level input path and its remaining in-flight Phase 1 analysis tasks.
    struct AnalysisRoot {
        std::filesystem::path path;
        std::atomic<std::size_t> outstanding{0}; ///< Analyses of this input not finished yet
    };
    /// @brief Describes a single Phase 1 analysis task.
    struct AnalysisItem {
        std::filesystem::path path;                  ///< Path to the file to analyze
        std::optional<std::filesystem::path> parent; ///< Path of the container this file was extracted from, if any
        unsigned depth = 0;                          ///< Container nesting depth (0 for top-level inputs)
        bool keep_pixel_format = false;              ///< True if its container declares the image's color type and bit depth
        ContainerNode* parent_node = nullptr;        ///< The container this file was extracted from, if any
        AnalysisRoot* root = nullptr;                ///< The top-level input the file was found in
        std::uintmax_t size = 0;                     ///< Size of the file, for its place in the queue
        bool started = false;                        ///< Set once its task runs
    };
    mutable std::mutex analysis_mutex_; ///< Guards containers_, analysis_list_, work_list_, input_stamps_ and input_files_
    /// @brief Describes a single Phase 2 recompression task and its scheduling priority.
    struct WorkItem {
        std::filesystem::path path;                            ///< Path to the file to be processed
        std::optional<std::filesystem::path> parent_container; ///< Path of the container this file was extracted from, if any
        bool is_container = false;                             ///< True if this item is the intermediate recompression of a container
        bool keep_pixel_format = false;                        ///< True if its container declares the image's color type and bit depth
        ContainerNode* waiting = nullptr;                      ///< The container that waits for it: its own if is_container, else its parent
        bool started = false;                                  ///< Set once its task runs
    };
    std::deque<AnalysisItem> analysis_list_; ///< (Phase 1) Every file queued for analysis; a deque keeps items in place
    std::deque<WorkItem> work_list_;         ///< (Phase 2) Every file queued for recompression; a deque keeps items in place
    std::unordered_map<std::string, FileStamp> input_stamps_; ///< (Phase 1->3) Inputs to replace in place, as analysis found them
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::filesystem::path> input_files_; ///< (Phase 1) The files behind those inputs

    /**
     * @brief Maps pre-recompression paths to their Phase 2 output (or kept) locations for Phase 3.
     *
     * For "mixed" processors (can_recompress() && can_extract_contents(), e.g.
     * FlacoutProcessor, ApeProcessor, OggProcessor, MkvProcessor, XmlProcessor),
     * Phase 3's finalize_extraction() rebuilds on Phase 2's result, which waits in kept_files_
     * instead of replacing the original: only what Phase 3 makes of it, read back and smaller
     * than the original, may replace it. Without this map, Phase 3 would rebuild from the
     * untouched original, discarding Phase 2's recompression outright.
     */
    std::unordered_map<std::string, std::filesystem::path> recompressed_paths_;
    std::unordered_set<std::string> outputs_written_; ///< Destinations already written under the output path
    std::unordered_set<std::string> kept_files_;  ///< Phase 2 results of containers waiting for Phase 3, removed at the end
    mutable std::mutex recompressed_paths_mutex_; ///< Guards recompressed_paths_, kept_files_ and outputs_written_ (written concurrently by Phase 2's thread pool)

    std::filesystem::path output_dir_;            ///< Optional output directory
    std::filesystem::path output_base_;           ///< Folder the output directory mirrors
    EventBus& event_bus_;                         ///< Bus for publishing events
    ProcessorRegistry& registry_;                 ///< Reference to the processor registry
    bool dry_run_;                                ///< If true, no files are written
    bool has_output_dir_;                         ///< Convenience flag for !output_dir_.empty()
    bool output_is_directory_ = true;             ///< True if the output path refers to a directory
    std::atomic<bool> stop_flag_{false};       ///< Flag to signal interruption

};

} // namespace chisel

#endif // CHISEL_PROCESSOR_EXECUTOR_HPP