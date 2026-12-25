//
// Created by Giuseppe Francione on 19/10/25.
//

#include "../../include/processor_executor.hpp"
#include "../../include/gpu.hpp"
#include "../../include/file_type.hpp"
#include "../../include/mime_detector.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/logger.hpp"
#include "../../include/events.hpp"
#include "../../include/event_bus.hpp"
#include <algorithm>
#include <set>
#include <filesystem>
#include <future>
#include <vector>
#include <string>
#include <chrono>
#include <fstream>
#include "random_utils.hpp"
#include "file_utils.hpp"
#include <zlib.h>


namespace fs = std::filesystem;

namespace chisel {
    namespace {
        // what a free worker takes first
        constexpr unsigned kRankRebuild = 0;
        constexpr unsigned kRankFile = 1;
        constexpr unsigned kRankOpenInput = 2;

        /**
         * @brief A file's size and two independent checksums, enough to tell different contents apart.
         */
        struct Fingerprint {
            std::uintmax_t size = 0;
            std::uint32_t crc = 0;
            std::uint64_t fnv = 1469598103934665603ull;
            auto operator<=>(const Fingerprint&) const = default;
        };

        std::optional<Fingerprint> fingerprint(const fs::path& path) {
            std::ifstream in(path, std::ios::binary);
            if (!in) return std::nullopt;
            Fingerprint f;
            std::vector<char> buffer(1 << 20);
            while (in) {
                in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const auto n = static_cast<std::size_t>(in.gcount());
                f.crc = static_cast<std::uint32_t>(crc32(f.crc, reinterpret_cast<const Bytef*>(buffer.data()), static_cast<uInt>(n)));
                for (std::size_t i = 0; i < n; ++i) {
                    f.fnv = (f.fnv ^ static_cast<unsigned char>(buffer[i])) * 1099511628211ull;
                }
                f.size += n;
            }
            return f;
        }

        /**
         * @brief Reads a rebuilt container back the way its contents were read, and compares them with what went in.
         * @return Empty when the same contents come out, otherwise how they differ.
         */
        std::string compare_reextraction(IProcessor& processor, const fs::path& rebuilt, std::vector<Fingerprint> before) {
            std::optional<ExtractedContent> again;
            try {
                again = processor.prepare_extraction(rebuilt);
            } catch (const std::exception& e) {
                return std::string("it can't be read back: ") + e.what();
            }
            if (!again) return before.empty() ? std::string{} : "it can't be read back";
            std::vector<Fingerprint> after;
            bool readable = true;
            for (const auto& file : again->extracted_files) {
                const auto f = fingerprint(file);
                readable = readable && f.has_value();
                if (f) after.push_back(*f);
            }
            cleanup_temp_dir(again->temp_dir, "Executor");
            if (!readable) return "what it holds can't be read back";
            if (after.size() != before.size()) {
                return std::to_string(after.size()) + " items read back instead of " + std::to_string(before.size());
            }
            std::ranges::sort(before);
            std::ranges::sort(after);
            const auto [b, a] = std::ranges::mismatch(before, after);
            if (b == before.end()) return {};
            return "an item of " + std::to_string(b->size) + " bytes read back as " + std::to_string(a->size) + " other bytes";
        }

        bool is_junk(const fs::path& path) {
            auto name = path.filename().string();
            std::transform(name.begin(), name.end(), name.begin(), ::tolower);
            return name == ".ds_store" || name == "desktop.ini" || name.starts_with("._");
        }

        fs::path normalized(const fs::path& path) {
            std::error_code ec;
            auto result = fs::absolute(path, ec);
            if (ec) result = path;
            result = result.lexically_normal();
            // drop a trailing separator
            if (!result.has_filename() && result.has_relative_path()) result = result.parent_path();
            return result;
        }

        // deepest folder holding every root, a folder root counting as itself
        fs::path common_parent(const std::vector<fs::path>& roots) {
            std::optional<fs::path> common;
            for (const auto& root : roots) {
                auto dir = normalized(root);
                if (!fs::is_directory(dir)) dir = dir.parent_path();
                if (!common) {
                    common = dir;
                    continue;
                }
                fs::path prefix;
                for (auto a = common->begin(), b = dir.begin(); a != common->end() && b != dir.end() && *a == *b; ++a, ++b) {
                    prefix /= *a;
                }
                common = prefix;
            }
            return common.value_or(fs::path{});
        }

        // writes source's bytes over target from the start and truncates it only at the end
        bool overwrite_contents(const fs::path& source, const fs::path& target) {
            std::ifstream in(source, std::ios::binary);
            std::fstream out(target, std::ios::binary | std::ios::in | std::ios::out);
            if (!in || !out) return false;
            std::vector<char> buffer(1 << 20);
            std::uintmax_t size = 0;
            while (in) {
                in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const auto got = in.gcount();
                if (got <= 0) break;
                out.write(buffer.data(), got);
                if (!out) return false;
                size += static_cast<std::uintmax_t>(got);
            }
            if (in.bad()) return false;
            out.close();
            if (out.fail()) return false;
            std::error_code ec;
            fs::resize_file(target, size, ec);
            return !ec;
        }

        // overwrites target in place, putting it back from a backup if that fails halfway
        std::error_code overwrite_keeping_backup(const fs::path& temp, const fs::path& target) {
            std::error_code ec;
            const auto backup = fs::temp_directory_path() / temp_name(target, ".chisel-backup-");
            if (!fs::copy_file(target, backup, fs::copy_options::overwrite_existing, ec) || ec) {
                std::error_code rm_ec;
                fs::remove(backup, rm_ec);
                return ec ? ec : std::make_error_code(std::errc::io_error);
            }
            if (overwrite_contents(temp, target)) {
                fs::remove(backup, ec);
                fs::remove(temp, ec);
                return {};
            }
            if (overwrite_contents(backup, target)) {
                fs::remove(backup, ec);
            } else {
                Logger::log(LogLevel::Error, "Can't restore " + target.string() + ", its original content is in " +
                            backup.string(), "Executor");
            }
            return std::make_error_code(std::errc::io_error);
        }

        // a symlink, or a file with more than one hard link: written over, its data is reached by other names too
        bool other_names_share(const fs::path& file) {
            std::error_code ec;
            if (fs::is_symlink(file, ec)) return true;
            const auto links = fs::hard_link_count(file, ec);
            return !ec && links > 1;
        }

        // copies temp next to target and renames it over target, so target is never left half-written;
        // where nothing can be created next to it (sandboxed apps on macOS), overwrites it in place instead
        std::error_code replace_via_copy(const fs::path& temp, const fs::path& target) {
            std::error_code ec;
            const auto sibling = target.parent_path() / (".chisel-" + RandomUtils::random_suffix() + ".tmp");
            if (fs::copy_file(temp, sibling, fs::copy_options::overwrite_existing, ec) && !ec) {
                copy_file_metadata(temp, sibling);
                fs::rename(sibling, target, ec);
                if (!ec) {
                    fs::remove(temp, ec);
                    return {};
                }
            }
            std::error_code rm_ec;
            fs::remove(sibling, rm_ec);
#ifdef __APPLE__
            if (fs::exists(target, rm_ec)) return overwrite_keeping_backup(temp, target);
#endif
            return ec ? ec : std::make_error_code(std::errc::io_error);
        }
    } // namespace

    ProcessorExecutor::ProcessorExecutor(ProcessorRegistry &registry,
                                         const ProcessingOptions &options,
                                         const bool dry_run,
                                         fs::path output_dir,
                                         EventBus &bus,
                                         const unsigned threads)
        : pool_(threads),
          m_options(options),
          output_dir_(std::move(output_dir)),
          event_bus_(bus),
          registry_(registry),
          dry_run_(dry_run),
          has_output_dir_(!output_dir_.empty())
           {
           }

    void ProcessorExecutor::process(const std::vector<fs::path> &inputs, const std::vector<fs::path> &roots) {
        // zopfli runs reach the GPU through this switch, for this run only
        struct GpuZopfliGuard {
            explicit GpuZopfliGuard(const bool on) { gpu::set_zopfli_enabled(on); }
            ~GpuZopfliGuard() { gpu::set_zopfli_enabled(false); }
        } gpu_zopfli_guard(m_options.use_gpu);
        // Phase 2 results that Phase 3 never took up (the run stopped early)
        struct KeptFilesGuard {
            std::unordered_set<std::string>& files;
            std::mutex& mutex;
            ~KeptFilesGuard() {
                std::lock_guard<std::mutex> lock(mutex);
                std::error_code ec;
                for (const auto& file : files) fs::remove(file, ec);
                files.clear();
            }
        } kept_files_guard{.files=kept_files_, .mutex=recompressed_paths_mutex_};
        // containers Phase 3 never took up (the run stopped early) still have their extracted files in temp
        struct PendingContainersGuard {
            std::deque<ContainerNode>& containers;
            ~PendingContainersGuard() {
                std::error_code ec;
                for (const auto& node : containers) {
                    if (!node.finalized && !node.content.temp_dir.empty()) fs::remove_all(node.content.temp_dir, ec);
                }
                containers.clear();
            }
        } pending_containers_guard{.containers=containers_};

        if (has_output_dir_ && !dry_run_) {
            const auto& layout_roots = roots.empty() ? inputs : roots;
            output_is_directory_ = layout_roots.size() != 1 || !fs::is_regular_file(layout_roots.front()) ||
                                   fs::is_directory(output_dir_) || !output_dir_.has_filename();
            std::error_code ec;
            if (output_is_directory_) {
                output_base_ = common_parent(layout_roots);
                fs::create_directories(output_dir_, ec);
                if (ec) {
                    Logger::log(LogLevel::Error, "Failed to create output directory: " + output_dir_.string(), "Executor");
                    return;
                }
                // once per folder: on Windows the call takes half a millisecond even when the folder is there
                std::set<fs::path> made;
                for (const auto &path: inputs) {
                    if (stop_flag_.load(std::memory_order_relaxed)) break;
                    auto folder = destination_for(path).parent_path();
                    if (made.contains(folder)) continue;
                    fs::create_directories(folder, ec);
                    made.insert(std::move(folder));
                }
            } else if (output_dir_.has_parent_path()) {
                fs::create_directories(output_dir_.parent_path(), ec);
            }
        }

        analysis_list_.clear();
        work_list_.clear();
        input_stamps_.clear();
        input_files_.clear();
        // each input goes through every phase on the pool by itself; a deque keeps the roots in place
        std::deque<AnalysisRoot> analysis_roots;
        for (const auto &path: inputs) {
            auto& root = analysis_roots.emplace_back();
            root.path = path;
            std::error_code ec;
            const auto size = fs::file_size(path, ec);
            schedule_analysis({.path=path, .root=&root, .size=ec ? 0 : size});
        }
        pool_.wait_idle();
        report_unprocessed_files();
        report_unfinished_containers();
        if (stop_flag_.load(std::memory_order_relaxed)) return;
        copy_unchanged_inputs(inputs);
    }

    std::optional<ProcessorExecutor::FileStamp> ProcessorExecutor::stamp_of(const fs::path& file) {
        std::error_code ec;
        const auto size = fs::file_size(file, ec);
        if (ec) return std::nullopt;
        const auto mtime = fs::last_write_time(file, ec);
        if (ec) return std::nullopt;
        return FileStamp{.size=size, .mtime=mtime};
    }

    std::optional<fs::path> ProcessorExecutor::earlier_name_of(const fs::path& file) {
        const auto identity = file_identity(file);
        if (!identity) return std::nullopt;
        fs::path first;
        {
            std::lock_guard lock(analysis_mutex_);
            const auto [it, added] = input_files_.try_emplace(*identity, file);
            if (added) return std::nullopt;
            first = it->second;
        }
        // some network drives number their files badly, so the number alone isn't enough
        std::error_code ec, first_ec;
        const bool same_path = fs::canonical(file, ec) == fs::canonical(first, first_ec) && !ec && !first_ec;
        return same_path || other_names_share(file) || other_names_share(first) ? std::optional{first} : std::nullopt;
    }

    bool ProcessorExecutor::changed_since_analysis(const fs::path& file) const {
        if (has_output_dir_ || dry_run_) return false;
        std::optional<FileStamp> before;
        {
            std::lock_guard lock(analysis_mutex_);
            const auto it = input_stamps_.find(file.string());
            if (it == input_stamps_.end()) return false;
            before = it->second;
        }
        return stamp_of(file) != before;
    }

    void ProcessorExecutor::report_unprocessed_files() {
        for (const auto& item : analysis_list_) {
            if (item.started) continue;
            event_bus_.publish(FileAnalyzeSkippedEvent{.path=item.path, .parent_container=item.parent,
                                                       .reason=SkipReason::Interrupted, .message="Interrupted"});
        }
        for (const auto& item : work_list_) {
            if (item.started) continue;
            event_bus_.publish(FileProcessSkippedEvent{.path=item.path, .parent_container=item.parent_container,
                                                       .reason=SkipReason::Interrupted, .message="Interrupted",
                                                       .is_container=item.is_container});
        }
    }

    void ProcessorExecutor::report_changed(const ContainerNode& node) {
        Logger::log(LogLevel::Warning, "Changed during the run, left as is: " + node.content.original_path.string(), "Executor");
        event_bus_.publish(ContainerFinalizeSkippedEvent{
            .path=node.content.original_path,
            .parent_container=node.parent ? std::optional{node.parent->content.original_path} : std::nullopt,
            .reason=SkipReason::ChangedDuringRun,
            .message="Changed during the run"
        });
    }

    void ProcessorExecutor::report_unfinished_containers() {
        for (const auto& node : containers_) {
            if (node.finalized) continue;
            event_bus_.publish(ContainerFinalizeSkippedEvent{
                .path=node.content.original_path,
                .parent_container=node.parent ? std::optional{node.parent->content.original_path} : std::nullopt,
                .reason=SkipReason::Interrupted,
                .message="Interrupted"
            });
        }
    }

    std::optional<std::pair<fs::path, bool>> ProcessorExecutor::move_to_destination(
        const fs::path& original_file,
        const fs::path& temp_file,
        const bool nested) {

        std::error_code ec;
        const auto new_size = fs::file_size(temp_file, ec);
        if (ec || new_size == 0) {
            Logger::log(LogLevel::Warning, "Temp file is invalid or empty: " + temp_file.string(), "Executor");
            fs::remove(temp_file, ec);
            return std::nullopt;
        }

        bool replaced = false;
        fs::path dest = original_file;

        // read before anything replaces the original
        std::optional<fs::file_time_type> keep_mtime;
        if (m_options.keep_modification_time && !nested && !dry_run_) {
            std::error_code mtime_ec;
            if (const auto mtime = fs::last_write_time(original_file, mtime_ec); !mtime_ec) keep_mtime = mtime;
        }

        if (dry_run_ && !nested) {
            Logger::log(LogLevel::Info, "[DRY-RUN] Would replace: " + original_file.string(), "Executor");
            fs::remove(temp_file, ec);
        } else if (has_output_dir_ && !nested) {
            dest = destination_for(original_file);

            int retries = 10;
            while (retries > 0) {
                fs::rename(temp_file, dest, ec);
                if (ec == std::errc::cross_device_link) ec = replace_via_copy(temp_file, dest);
                if (!ec) {
                    replaced = true;
                    break;
                }
#ifdef _WIN32
                if (ec.value() != 32 && ec.value() != 5 && ec.value() != 2) break;
#else
                // posix specific retry conditions or generic fallback
                if (ec.value() != EACCES && ec.value() != ETXTBSY) break;
#endif

                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                --retries;
            }
            if (ec) {
                Logger::log(LogLevel::Error, "Rename failed: " + dest.string() + " (" + ec.message() + ")", "Executor");
                fs::remove(temp_file, ec);
                return std::nullopt;
            }
            replaced = true;
            std::lock_guard<std::mutex> lock(recompressed_paths_mutex_);
            outputs_written_.insert(dest.string());
        } else if (other_names_share(original_file)) {
            // a rename would cut the other names off, leaving them the old bytes or replacing a symlink with a file
            ec = overwrite_keeping_backup(temp_file, original_file);
            if (ec) {
                Logger::log(LogLevel::Error, "Overwrite failed: " + original_file.string() + " (" + ec.message() + ")",
                            "Executor");
                fs::remove(temp_file, ec);
                return std::nullopt;
            }
            replaced = true;
        } else {
            // in-place: the new file takes the original's permissions, owner, attributes and access control list
            const auto restore_acl = keep_access_control_list(original_file);
            copy_file_metadata(original_file, temp_file);
            int retries = 10;
            while (retries > 0) {
                ec = replace_file(temp_file, original_file);
#ifdef __APPLE__
                // the temp file sits on the system volume, and sandboxed apps may not rename into the folder
                if (ec) ec = replace_via_copy(temp_file, original_file);
#else
                if (ec == std::errc::cross_device_link) ec = replace_via_copy(temp_file, original_file);
#endif

                if (!ec) {
                    replaced = true;
                    break;
                }
#ifdef _WIN32
                if (ec.value() != 32 && ec.value() != 5 && ec.value() != 2) break;
#else
                // posix specific retry conditions or generic fallback
                if (ec.value() != EACCES && ec.value() != ETXTBSY) break;
#endif

                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                --retries;
            }
            if (ec) {
                Logger::log(LogLevel::Error, "Rename failed: " + original_file.string() + " (" + ec.message() + ")", "Executor");
                fs::remove(temp_file, ec);
                return std::nullopt;
            }
            restore_acl(original_file);
        }

        if (keep_mtime && replaced) {
            fs::last_write_time(dest, *keep_mtime, ec);
            if (ec) {
                Logger::log(LogLevel::Warning, "Can't keep the modification time of " + dest.string() + " (" +
                            ec.message() + ")", "Executor");
            }
        }

        // a dry run still updates extracted files, so containers report their real size
        return std::make_pair(dest, replaced && !dry_run_);
    }

    fs::path ProcessorExecutor::temp_dir_for([[maybe_unused]] const fs::path& file, const bool nested) const {
        if (has_output_dir_ && !nested && !dry_run_) {
            return destination_for(file).parent_path();
        }
#ifdef __APPLE__
        return fs::temp_directory_path(); // use system temp to bypass sandbox restrictions
#else
        // keep the temp file on the same mount point; a dry run never writes next to the inputs
        return dry_run_ ? fs::temp_directory_path() : file.parent_path();
#endif
    }

    fs::path ProcessorExecutor::destination_for(const fs::path& input) const {
        if (!output_is_directory_) return output_dir_;
        const auto path = normalized(input);
        auto relative = path.lexically_relative(output_base_);
        if (relative.empty() || *relative.begin() == "..") {
            // no common parent (inputs on different drives): keep the whole path under the drive's name
            auto root = path.root_name().string();
            std::erase_if(root, [](const char c) { return c == ':' || c == '/' || c == '\\'; });
            relative = fs::path(root) / path.relative_path();
        }
        return output_dir_ / relative;
    }

    std::optional<fs::path> ProcessorExecutor::keep_for_finalize(const fs::path& file, const fs::path& temp_file) {
        // a rename can't cross file systems, and the temp file may sit next to the input; finalizers may pick the format from the extension
        fs::path kept_name = ".chisel-kept-" + RandomUtils::random_suffix() + "-";
        kept_name += short_name(file);
        const auto kept = temp_file.parent_path() / kept_name;
        std::error_code ec;
        fs::rename(temp_file, kept, ec);
        if (ec) {
            Logger::log(LogLevel::Warning, "Failed to keep the Phase 2 result of " + file.string() + " (" + ec.message() + ")", "Executor");
            fs::remove(temp_file, ec);
            return std::nullopt;
        }
        std::lock_guard<std::mutex> lock(recompressed_paths_mutex_);
        kept_files_.insert(kept.string());
        return kept;
    }

    void ProcessorExecutor::drop_kept(const fs::path& file) {
        std::lock_guard<std::mutex> lock(recompressed_paths_mutex_);
        const auto it = recompressed_paths_.find(file.string());
        if (it == recompressed_paths_.end()) return;
        std::error_code ec;
        fs::remove(it->second, ec);
        kept_files_.erase(it->second.string());
        recompressed_paths_.erase(it);
    }

    void ProcessorExecutor::copy_unchanged_inputs(const std::vector<fs::path>& inputs) const {
        if (!has_output_dir_ || dry_run_ || !m_options.copy_unchanged) return;
        for (const auto &input: inputs) {
            if (stop_flag_.load(std::memory_order_relaxed)) return;
            const auto dest = destination_for(input);
            if (is_junk(input) || outputs_written_.contains(dest.string())) continue;
            std::error_code ec;
            if (fs::equivalent(input, dest, ec)) continue;
            fs::copy_file(input, dest, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                Logger::log(LogLevel::Error, "Failed to copy " + input.string() + " to " + dest.string() + " (" + ec.message() + ")", "Executor");
            } else {
                if (m_options.keep_modification_time) {
                    if (const auto mtime = fs::last_write_time(input, ec); !ec) fs::last_write_time(dest, mtime, ec);
                }
                Logger::log(LogLevel::Debug, "Copied unchanged: " + input.string(), "Executor");
            }
        }
    }

    void ProcessorExecutor::schedule_analysis(AnalysisItem item) {
        AnalysisItem* queued = nullptr;
        {
            std::lock_guard lock(analysis_mutex_);
            queued = &analysis_list_.emplace_back(std::move(item));
        }
        auto* container = queued->parent_node;
        auto& root = *queued->root;
        ++root.outstanding;
        if (container) ++container->pending;
        // a file found inside a container goes with those to recompress: opening the next input would take more disk
        const TaskOrder order{.rank=container ? kRankFile : kRankOpenInput, .cost=container ? container->path_cost : 0,
                              .size=queued->size};
        try {
            pool_.enqueue([this, queued, container, &root](const stop_token st) {
                // whatever happens to the file, its container stops waiting for it once nothing is left to do on it
                Hold hold(this, container);
                if (st.stop_requested() || stop_flag_.load(std::memory_order_relaxed)) return;
                queued->started = true;
                try {
                    analyze_path(*queued, hold);
                } catch (const std::exception& e) {
                    Logger::log(LogLevel::Error, "Analysis error on " + queued->path.string() + ": " + e.what(), "Executor");
                } catch (...) {
                    Logger::log(LogLevel::Error, "Unknown analysis error on " + queued->path.string(), "Executor");
                }
                // the input's last analysis, after every one it queued
                if (--root.outstanding == 0 && !st.stop_requested()) {
                    event_bus_.publish(InputAnalyzeCompleteEvent{root.path});
                }
            }, order);
        } catch (const std::runtime_error&) {
            // the pool is stopping: the file is reported at the end of the run
        }
    }

    void ProcessorExecutor::analyze_path(const AnalysisItem& item, Hold& hold) {
        const auto& path = item.path;
        const auto& parent = item.parent;
        const unsigned depth = item.depth;
        ContainerNode* parent_node = item.parent_node;

        if (depth > kMaxNestingDepth) {
            Logger::log(LogLevel::Error,
                        "Maximum container nesting depth (" + std::to_string(kMaxNestingDepth) +
                        ") exceeded, refusing to descend further into: " + path.string(),
                        "Executor");
            event_bus_.publish(FileAnalyzeSkippedEvent{.path=path, .parent_container=parent, .reason=SkipReason::NestingTooDeep, .message="Maximum nesting depth exceeded"});
            return;
        }

        if (is_junk(path)) {
            event_bus_.publish(FileAnalyzeSkippedEvent{.path=path, .parent_container=parent, .reason=SkipReason::Junk, .message="Junk file"});

            return;
        }

        // nothing can shrink an empty file, and processors take an empty output for a failure
        std::error_code size_ec;
        const auto found_size = fs::file_size(path, size_ec);
        const std::uintmax_t size = size_ec ? 0 : found_size;
        if (size == 0 && !size_ec) {
            event_bus_.publish(FileAnalyzeSkippedEvent{.path=path, .parent_container=parent, .reason=SkipReason::Empty, .message="Empty file"});
            return;
        }

        // a file the run would write over must be one its owner lets it write
        if (depth == 0 && !has_output_dir_ && !dry_run_) {
            if (!replaceable_in_place(path)) {
                Logger::log(LogLevel::Warning, "Read-only, left as is: " + path.string(), "Executor");
                event_bus_.publish(FileAnalyzeSkippedEvent{.path=path, .parent_container=parent, .reason=SkipReason::ReadOnly, .message="Read-only"});
                return;
            }
            // its data is written over through one name only, never while another one reads it
            if (const auto first = earlier_name_of(path)) {
                event_bus_.publish(FileAnalyzeSkippedEvent{.path=path, .parent_container=parent, .reason=SkipReason::NothingToDo, .message="Same file as " + first->string()});
                return;
            }
            // taken before anything reads it, so a change made at any later point is caught before replacing it
            if (const auto stamp = stamp_of(path)) {
                std::lock_guard lock(analysis_mutex_);
                input_stamps_[path.string()] = *stamp;
            }
        }

        event_bus_.publish(FileAnalyzeStartEvent{.path=path, .parent_container=parent});

        const auto mime = MimeDetector::detect(path);
        auto procs = registry_.find_by_mime(mime);
        if (procs.empty()) {
            procs = registry_.find_by_extension(path.extension().string());
        }

        if (procs.empty()) {
            Logger::log(LogLevel::Debug, "No processor for " + path.string(), "Executor");
            event_bus_.publish(FileAnalyzeSkippedEvent{.path=path, .parent_container=parent, .reason=SkipReason::Unsupported, .message="Unsupported format"});
            return;
        }

        IProcessor *processor = procs.front();

        if (!m_options.break_signatures &&
            std::ranges::any_of(procs, [&path](const IProcessor* p) { return p->is_signed(path); })) {
            Logger::log(LogLevel::Warning, "Digitally signed, left untouched: " + path.string(), "Executor");
            event_bus_.publish(FileAnalyzeSkippedEvent{.path=path, .parent_container=parent, .reason=SkipReason::Signed, .message="Digitally signed"});
            return;
        }

        std::optional<ExtractedContent> content;
        if (processor->can_extract_contents()) {
            std::optional<std::string> extraction_error;
            try {
                content = processor->prepare_extraction(path);
            } catch (const Interrupted&) {
                event_bus_.publish(FileAnalyzeSkippedEvent{.path=path, .parent_container=parent, .reason=SkipReason::Interrupted, .message="Interrupted"});
                return;
            } catch (const std::exception& e) {
                Logger::log(LogLevel::Error, "Exception during prepare_extraction for " + path.string() + ": " + e.what(), "Executor");
                extraction_error = e.what();
                content = std::nullopt;
            } catch (...) {
                Logger::log(LogLevel::Error, "Unknown exception during prepare_extraction for " + path.string(), "Executor");
                extraction_error = "Unknown non-standard exception";
                content = std::nullopt;
            }
            if (content) {
                std::error_code ec;
                content->original_size = fs::file_size(content->original_path, ec);
                if (ec) content->original_size = 0;
                std::vector<std::uintmax_t> sizes;
                sizes.reserve(content->extracted_files.size());
                std::uintmax_t contents_size = 0;
                for (const auto& child : content->extracted_files) {
                    const auto child_size = fs::file_size(child, ec);
                    contents_size += sizes.emplace_back(ec ? 0 : child_size);
                }
                ContainerNode* node = nullptr;
                {
                    std::lock_guard lock(analysis_mutex_);
                    node = &containers_.emplace_back();
                    node->content = *content;
                    node->nested = parent.has_value();
                    node->parent = parent_node;
                    // what waits on a file inside it: rebuilding it, then each container around it
                    node->path_cost = (content->rebuild_cost ? content->rebuild_cost : content->original_size) +
                                      (parent_node ? parent_node->path_cost : 0);
                }
                // the container around it now waits for its rebuild, which can't start before the end of this block
                hold.hand_on();
                const Hold contents_hold(this, node);
                // announced before its contents, whose analysis starts on other threads right away
                event_bus_.publish(FileAnalyzeCompleteEvent{.path=path, .parent_container=parent, .extracted=true, .scheduled=processor->can_recompress(), .num_children=content->extracted_files.size(), .depth=depth, .root=item.root->path, .size=size, .contents_size=contents_size});
                for (std::size_t i = 0; i < sizes.size(); ++i) {
                    const auto& child = content->extracted_files[i];
                    schedule_analysis({.path=child, .parent=path, .depth=depth + 1,
                                       .keep_pixel_format=content->fixed_pixel_format.contains(child),
                                       .parent_node=node, .root=item.root, .size=sizes[i]});
                }
                if (processor->can_recompress()) {
                    // it's rebuilt on its own recompressed bytes
                    ++node->pending;
                    schedule_work({.path=path, .parent_container=parent, .is_container=true,
                                   .keep_pixel_format=item.keep_pixel_format, .waiting=node}, size);
                }
                return;
            }
            if (processor->can_recompress()) {
                // not a skip: the file itself is still recompressed below
                Logger::log(LogLevel::Debug, "Prepare_extraction resulted in no elements for " + path.string(), "Executor");
            } else if (extraction_error) {
                event_bus_.publish(FileAnalyzeErrorEvent{.path=path, .parent_container=parent, .error_message="Extraction failed: " + *extraction_error});
                return;
            } else {
                // nothing inside it, e.g. a WAV without cover art: skipped below like any file with nothing to do
                Logger::log(LogLevel::Debug, "Prepare_extraction resulted in no elements for " + path.string(), "Executor");
            }
        }
        if (processor->can_recompress()) {
            event_bus_.publish(FileAnalyzeCompleteEvent{.path=path, .parent_container=parent, .extracted=false, .scheduled=true, .num_children=0, .depth=depth, .root=item.root->path, .size=size});
            schedule_work({.path=path, .parent_container=parent, .keep_pixel_format=item.keep_pixel_format,
                           .waiting=hold.hand_on()}, size);
        } else {
            Logger::log(LogLevel::Debug, "File ignored: " + path.string(), "Executor");
            event_bus_.publish(FileAnalyzeSkippedEvent{.path=path, .parent_container=parent, .reason=SkipReason::NothingToDo, .message="No operations available"});
        }
    }

    void ProcessorExecutor::schedule_work(WorkItem item, const std::uintmax_t size) {
        // what waits on it: its containers' rebuilds, or its own size
        const TaskOrder order{.rank=kRankFile, .cost=item.waiting ? item.waiting->path_cost : size, .size=size};
        WorkItem* queued = nullptr;
        {
            std::lock_guard lock(analysis_mutex_);
            queued = &work_list_.emplace_back(std::move(item));
        }
        try {
            pool_.enqueue([this, queued](const stop_token st) {
                queued->started = true;
                // the container waiting for this file can go on once it's done, whatever happened to it
                const Hold hold(this, queued->waiting);
                recompress_file(*queued, st);
            }, order);
        } catch (const std::runtime_error&) {
            // the pool is stopping: the file is reported at the end of the run
        }
    }

    void ProcessorExecutor::recompress_file(const WorkItem& item, const stop_token st) {
        const auto& file = item.path;
        const auto& parent_container = item.parent_container;
        const bool nested = parent_container.has_value();
        ProcessingOptions options = m_options;
        options.keep_pixel_format = item.keep_pixel_format;
        if (st.stop_requested()) {
            event_bus_.publish(FileProcessSkippedEvent{.path=file, .parent_container=parent_container, .reason=SkipReason::Interrupted, .message="Interrupted", .is_container=item.is_container});
            return;
        }
        event_bus_.publish(FileProcessStartEvent{.path=file, .parent_container=parent_container, .is_container=item.is_container});

        // collect all candidates
        auto candidates = registry_.find_by_mime(MimeDetector::detect(file));
        if (candidates.empty()) {
            candidates = registry_.find_by_extension(file.extension().string());
        }
        if (candidates.empty()) {
            Logger::log(LogLevel::Warning, "No processor for " + file.string(), "Executor");
            event_bus_.publish(FileProcessSkippedEvent{.path=file, .parent_container=parent_container, .reason=SkipReason::Unsupported, .message="Unsupported format", .is_container=item.is_container});
            return;
        }

        auto safe_size = [](const fs::path &p) {
            std::error_code ec;
            const auto s = fs::file_size(p, ec);
            return ec ? 0ull : s;
        };

        try {
            const auto orig_size = safe_size(file);
            auto start = std::chrono::steady_clock::now();
            const std::string job_suffix = RandomUtils::random_suffix();

            fs::path final_temp_path;
            uintmax_t new_size = 0;
            bool success = false;

            fs::path current = file;
            fs::path last_tmp;
            bool pipeline_ok = true;
            struct LastTmpGuard {
                fs::path& path;
                bool release = false;
                ~LastTmpGuard() {
                    if (!release && !path.empty()) {
                        std::error_code ec;
                        fs::remove(path, ec);
                    }
                }
            } last_tmp_guard{.path=last_tmp, .release=false};

            for (std::size_t i = 0; i < candidates.size(); ++i) {
                if (st.stop_requested()) {
                    pipeline_ok = false;
                    break;
                }

                fs::path tmp = temp_dir_for(file, nested) / (short_name(file) += "_" + job_suffix + ".pipe." + std::to_string(i) + ".tmp");
                struct TempFileGuard {
                    fs::path path;
                    bool release = false;
                    ~TempFileGuard() {
                        if (!release && !path.empty()) {
                            std::error_code ec;
                            fs::remove(path, ec);
                        }
                    }
                } tmp_guard{.path=tmp, .release=false};

                bool stage_ok;
                try {
                    candidates[i]->recompress(current, tmp, options);
                    stage_ok = safe_size(tmp) > 0;
                } catch (const Interrupted&) {
                    throw;
                } catch (const std::exception& e) {
                    Logger::log(LogLevel::Warning, "Pipeline stage " + std::to_string(i) + " (" +
                                std::string(candidates[i]->get_name()) + ") failed for " + file.string() +
                                ": " + e.what(), "Executor");
                    stage_ok = false;
                } catch (...) {
                    Logger::log(LogLevel::Warning, "Pipeline stage " + std::to_string(i) + " (" +
                                std::string(candidates[i]->get_name()) + ") failed for " + file.string() +
                                " with a non-standard exception", "Executor");
                    stage_ok = false;
                }

                if (!stage_ok) {
                    // a later stage failing still leaves the previous stage's
                    // (already smaller) output usable; only bail out entirely
                    // if nothing has succeeded yet
                    if (last_tmp.empty()) {
                        pipeline_ok = false;
                    } else {
                        Logger::log(LogLevel::Debug, "Falling back to stage " + std::to_string(i - 1) +
                                    "'s output for " + file.string(), "Executor");
                    }
                    break;
                }

                tmp_guard.release = true; // file is good, don't delete yet
                if (current != file) {
                    std::error_code ec;
                    fs::remove(current, ec);
                }
                current = tmp;
                last_tmp = tmp;
            }

            if (pipeline_ok && !last_tmp.empty()) {
                new_size = safe_size(last_tmp);
                // accept the recompressed file only if it is smaller than the original
                // and, if checksum verification is enabled, the raw checksums match
                const bool size_improved = (new_size > 0 && new_size < orig_size);
                // only a result that gets kept needs checking
                const bool checksum_ok = !size_improved || !m_options.verify_checksums ||
                    candidates[0]->raw_equal(file, last_tmp);

                if (size_improved && checksum_ok) {
                    final_temp_path = last_tmp;
                    success = true;
                    last_tmp_guard.release = true; // ownership transferred to final_temp_path
                } else {
                    std::error_code ec;
                    fs::remove(last_tmp, ec);
                    if (!checksum_ok && !nested && changed_since_analysis(file)) {
                        // the check read the file as it is now, not as it was analyzed
                        Logger::log(LogLevel::Warning, "Changed during the run, left as is: " + file.string(), "Executor");
                        event_bus_.publish(FileProcessSkippedEvent{.path=file, .parent_container=parent_container, .reason=SkipReason::ChangedDuringRun, .message="Changed during the run", .is_container=item.is_container});
                    } else if (!checksum_ok) {
                        event_bus_.publish(FileProcessErrorEvent{.path=file, .parent_container=parent_container, .error_message="Integrity check failed: the result doesn't match the original, which is kept", .is_container=item.is_container});
                    } else {
                        Logger::log(LogLevel::Debug, "No size improvement, keeping original: " + file.string(), "Executor");
                        event_bus_.publish(FileProcessSkippedEvent{.path=file, .parent_container=parent_container, .reason=SkipReason::NoImprovement, .message="No size improvement", .is_container=item.is_container});
                    }
                }
            } else if (!st.stop_requested()) {
                auto err = std::error_code{};
                if (!last_tmp.empty()) fs::remove(last_tmp, err);
                event_bus_.publish(FileProcessErrorEvent{.path=file, .parent_container=parent_container, .error_message="Pipeline failed", .is_container=item.is_container});
            }

            auto end = std::chrono::steady_clock::now();
            auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start);

            if (success) {
                std::optional<std::pair<fs::path, bool>> move_result;
                fs::path result_path;
                bool changed = false;
                if (item.is_container) {
                    // Phase 3 rebuilds on it and decides what, if anything, replaces the original
                    if (auto kept = keep_for_finalize(file, final_temp_path)) {
                        result_path = *kept;
                        move_result.emplace(file, false);
                    }
                } else if (!nested && changed_since_analysis(file)) {
                    changed = true;
                    std::error_code rm_ec;
                    fs::remove(final_temp_path, rm_ec);
                } else if ((move_result = move_to_destination(file, final_temp_path, nested))) {
                    result_path = move_result->first;
                }
                if (changed) {
                    Logger::log(LogLevel::Warning, "Changed during the run, left as is: " + file.string(), "Executor");
                    event_bus_.publish(FileProcessSkippedEvent{.path=file, .parent_container=parent_container, .reason=SkipReason::ChangedDuringRun, .message="Changed during the run", .is_container=item.is_container});
                } else if (move_result) {
                    {
                        std::lock_guard<std::mutex> lock(recompressed_paths_mutex_);
                        recompressed_paths_[file.string()] = result_path;
                    }
                    event_bus_.publish(FileProcessCompleteEvent{
                        .path=file,
                        .parent_container=parent_container,
                        .destination=move_result->first,
                        .original_size=orig_size,
                        .new_size=new_size,
                        .replaced=move_result->second,
                        .duration=duration,
                        .is_container=item.is_container
                    });
                } else {
                    event_bus_.publish(FileProcessErrorEvent{.path=file, .parent_container=parent_container, .error_message="Failed to move optimized file", .is_container=item.is_container});
                }
            } else if (st.stop_requested()) {
                event_bus_.publish(FileProcessSkippedEvent{.path=file, .parent_container=parent_container, .reason=SkipReason::Interrupted, .message="Interrupted", .is_container=item.is_container});
            }
        } catch (const Interrupted&) {
            event_bus_.publish(FileProcessSkippedEvent{.path=file, .parent_container=parent_container, .reason=SkipReason::Interrupted, .message="Interrupted", .is_container=item.is_container});
        } catch (const std::exception &e) {
            Logger::log(LogLevel::Error, "Error on " + file.string() + ": " + std::string(e.what()), "Executor");
            event_bus_.publish(FileProcessErrorEvent{.path=file, .parent_container=parent_container, .error_message=e.what(), .is_container=item.is_container});
        } catch (...) {
            Logger::log(LogLevel::Error, "Unknown error on " + file.string(), "Executor");
            event_bus_.publish(FileProcessErrorEvent{.path=file, .parent_container=parent_container, .error_message="Unknown non-standard exception", .is_container=item.is_container});
        }
    }

    void ProcessorExecutor::schedule_finalize(ContainerNode& node) {
        try {
            // a container ready to be rebuilt is what its parent, and the end of the run, wait for
            pool_.enqueue([this, &node](const stop_token st) {
                // files a stop left out count as done too
                if (st.stop_requested() || stop_flag_.load(std::memory_order_relaxed)) return;
                finalize_container(node);
                release(node.parent);
            }, {.rank=kRankRebuild, .cost=node.path_cost});
        } catch (const std::runtime_error&) {
            // the pool is stopping: the containers left are cleaned up at the end of the run
        }
    }

    void ProcessorExecutor::release(ContainerNode* node) {
        if (node && node->pending.fetch_sub(1) == 1) schedule_finalize(*node);
    }

    void ProcessorExecutor::finalize_container(ContainerNode& node) {
        node.finalized = true;
        const auto& content = node.content;
        const bool nested = node.nested;
        const auto parent_container = node.parent ? std::optional{node.parent->content.original_path} : std::nullopt;

        event_bus_.publish(ContainerFinalizeStartEvent{.path=content.original_path, .parent_container=parent_container});

        auto procs = registry_.find_by_mime(MimeDetector::detect(content.original_path));
        if (procs.empty()) {
            procs = registry_.find_by_extension(content.original_path.extension().string());
        }
        // a container that fails to rebuild still has its extracted files in temp, which nothing else removes
        const auto discard_temp_dir = [&content] {
            std::error_code ec;
            if (!content.temp_dir.empty()) fs::remove_all(content.temp_dir, ec);
        };
        if (procs.empty()) {
            discard_temp_dir();
            Logger::log(LogLevel::Warning, "No processor to finalize: " + content.original_path.string(), "Executor");
            event_bus_.publish(ContainerFinalizeErrorEvent{.path=content.original_path, .parent_container=parent_container, .error_message="Unsupported format"});
            return;
        }

        try {
            // if Phase 2 already recompressed this same file, rebuild on top of
            // those bytes instead of the (possibly stale, with --output-dir) original
            ExtractedContent effective_content = content;
            bool recompressed = false;
            {
                std::lock_guard<std::mutex> lock(recompressed_paths_mutex_);
                auto it = recompressed_paths_.find(content.original_path.string());
                if (it != recompressed_paths_.end()) {
                    effective_content.original_path = it->second;
                    recompressed = true;
                }
            }

            // what goes in, to compare with what the rebuilt file gives back
            std::vector<Fingerprint> contents;
            bool checkable = !procs.front()->checks_own_rebuild();
            for (const auto& file : effective_content.extracted_files) {
                if (!checkable) break;
                const auto f = fingerprint(file);
                checkable = f.has_value();
                if (f) contents.push_back(*f);
            }

            auto start = std::chrono::steady_clock::now();
            std::filesystem::path new_temp_file = procs.front()->finalize_extraction(effective_content, m_options);
            auto end = std::chrono::steady_clock::now();
            auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start);

            std::error_code ec;
            auto orig_size = content.original_size;

            if (new_temp_file.empty()) {
                Logger::log(LogLevel::Debug, "Container finalize skipped (empty): " + content.original_path.string(), "Executor");
                // nothing to put back: Phase 2's result, already smaller, is the final one
                if (!recompressed) {
                    event_bus_.publish(ContainerFinalizeCompleteEvent{.path=content.original_path, .parent_container=parent_container, .destination=content.original_path, .original_size=orig_size, .final_size=orig_size, .replaced=false, .duration=duration});
                    return;
                }
                const auto final_size = std::filesystem::file_size(effective_content.original_path, ec);
                if (!nested && changed_since_analysis(content.original_path)) {
                    drop_kept(content.original_path);
                    report_changed(node);
                    return;
                }
                const auto moved = move_to_destination(content.original_path, effective_content.original_path, nested);
                drop_kept(content.original_path);
                if (!moved) {
                    event_bus_.publish(ContainerFinalizeErrorEvent{.path=content.original_path, .parent_container=parent_container, .error_message="Failed to finalize container file"});
                    return;
                }
                event_bus_.publish(ContainerFinalizeCompleteEvent{.path=content.original_path, .parent_container=parent_container, .destination=moved->first, .original_size=orig_size, .final_size=final_size, .replaced=moved->second, .duration=duration});
                return;
            }

            auto new_size = std::filesystem::file_size(new_temp_file, ec);

            // the rebuilt file has to beat the original itself; Phase 2's result alone may lack what Phase 3 puts back
            if (!ec && new_size >= orig_size) {
                Logger::log(LogLevel::Debug,
                            "Container finalize discarded (no size improvement): " + content.original_path.string(),
                            "Executor");
                std::filesystem::remove(new_temp_file, ec);
                drop_kept(content.original_path);
                event_bus_.publish(ContainerFinalizeCompleteEvent{.path=content.original_path, .parent_container=parent_container, .destination=content.original_path, .original_size=orig_size, .final_size=orig_size, .replaced=false, .duration=duration});
                return;
            }

            // only a file that reads back as what went in may replace the original
            if (checkable) {
                const auto check_start = std::chrono::steady_clock::now();
                if (const std::string diff = compare_reextraction(*procs.front(), new_temp_file, std::move(contents)); !diff.empty()) {
                    Logger::log(LogLevel::Error, "Rebuilt container differs from its source, original kept: " +
                                content.original_path.string() + " - " + diff, "Executor");
                    std::filesystem::remove(new_temp_file, ec);
                    drop_kept(content.original_path);
                    event_bus_.publish(ContainerFinalizeErrorEvent{.path=content.original_path, .parent_container=parent_container, .error_message="the rebuilt file differs from its source: " + diff});
                    return;
                }
                Logger::log(LogLevel::Debug, "Rebuild check of " + content.original_path.string() + " took " +
                            std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - check_start).count()) + " ms", "Executor");
            }

            if (!nested && changed_since_analysis(content.original_path)) {
                std::filesystem::remove(new_temp_file, ec);
                drop_kept(content.original_path);
                report_changed(node);
                return;
            }
            // use the helper and publish the specific Phase 3 event
            auto move_result = move_to_destination(content.original_path, new_temp_file, nested);
            drop_kept(content.original_path);
            if (move_result) {
                event_bus_.publish(ContainerFinalizeCompleteEvent{
                    .path=content.original_path,
                    .parent_container=parent_container,
                    .destination=move_result->first,
                    .original_size=orig_size,
                    .final_size=ec ? 0 : new_size,
                    .replaced=move_result->second,
                    .duration=duration
                });
            } else {
                event_bus_.publish(ContainerFinalizeErrorEvent{.path=content.original_path, .parent_container=parent_container, .error_message="Failed to finalize container file"});
            }

        } catch (const Interrupted&) {
            // left to be cleaned up with the containers the run didn't get to
            node.finalized = false;
        } catch (const std::exception &e) {
            drop_kept(content.original_path);
            discard_temp_dir();
            Logger::log(LogLevel::Error, "Finalize error: " + content.original_path.string() + " - " + std::string(e.what()), "Executor");
            event_bus_.publish(ContainerFinalizeErrorEvent{.path=content.original_path, .parent_container=parent_container, .error_message=e.what()});
        } catch (...) {
            drop_kept(content.original_path);
            discard_temp_dir();
            Logger::log(LogLevel::Error, "Unknown finalize error: " + content.original_path.string(), "Executor");
            event_bus_.publish(ContainerFinalizeErrorEvent{.path=content.original_path, .parent_container=parent_container, .error_message="Unknown non-standard exception"});
        }
    }

    void ProcessorExecutor::request_stop() {
        stop_flag_.store(true, std::memory_order_relaxed);
        pool_.request_stop();
    }

} // namespace chisel