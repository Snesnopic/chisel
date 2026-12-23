//
// Created by Giuseppe Francione on 18/09/25.
//

#include <iostream>
#include <filesystem>
#include <csignal>
#include <atomic>
#include <chrono>
#include <thread>
#include <iomanip>
#include <fstream>
#include <algorithm>
#include <map>
#include <optional>
#include <vector>
#include <unordered_map>
#include "utils/color.hpp"
#include <CLI11.hpp>
#include "cli/cli_parser.hpp"
#include "report/report_generator.hpp"
#include "report/trace_recorder.hpp"
#include "../../libchisel/include/processor_registry.hpp"
#include "../../libchisel/include/processor_executor.hpp"
#include "../../libchisel/include/event_bus.hpp"
#include "../../libchisel/include/events.hpp"
#include "utils/console_log_sink.hpp"
#include "utils/file_scanner.hpp"
#include "../../libchisel/include/logger.hpp"
#include "../../libchisel/include/file_type.hpp"
#include "../../libchisel/include/gpu.hpp"
#include "../../libchisel/include/mime_detector.hpp"
#include "utils/file_log_sink.hpp"

static std::vector<std::string> g_active_files;

// Global mutex to synchronize console output from multiple threads
std::mutex g_console_mtx;

// Guards results/container_results, mutated concurrently from ThreadPool worker threads via EventBus
std::mutex g_results_mtx;

// Helper to clear the current line
inline void clear_line_internal() {
    if (!chisel::color::terminal()) return;
    const unsigned term_width = get_terminal_width();
    std::cerr << "\r" << std::string(term_width - 1, ' ') << "\r";
}

// Updated Progress bar printer that accepts status text
inline void print_progress_bar_internal(const std::size_t done, const std::size_t total, const std::string& status_text) {
    if (!chisel::color::terminal()) return;
    const unsigned term_width = get_terminal_width();

    // Base info length estimation (~40 chars for stats)
    const unsigned int available_width = term_width > 50 ? term_width - 1 : 40;
    unsigned int bar_width = 20;

    // Dynamic adjustment
    if (available_width > 80) bar_width = 30;
    else if (available_width < 60) bar_width = 10;

    const double progress = (total != 0U) ? static_cast<double>(done) / static_cast<double>(total) : 0.0;
    const auto pos = static_cast<unsigned>(bar_width * progress);

    double percent = progress * 100.0;
    if (done < total && percent >= 99.95) percent = 99.9;
    if (done == total && total > 0) percent = 100.0;

    std::cerr << "\r[";
    for (unsigned i = 0; i < bar_width; ++i) {
        if (i < pos) std::cerr << "=";
        else if (i == pos && done < total) std::cerr << ">";
        else if (i == pos && done == total) std::cerr << "=";
        else std::cerr << " ";
    }
    std::cerr << "] "
              << std::setw(5) << std::fixed << std::setprecision(1) << percent << "% "
              << "(" << done << "/" << total << ")";

    if (!status_text.empty()) {
        std::cerr << " " << status_text;
    }

    std::cerr << "\033[K" << std::flush; // ANSI Clear Line to right
}

using namespace chisel;
namespace fs = std::filesystem;

static std::atomic<chisel::ProcessorExecutor*> g_executor{nullptr};
static std::atomic<bool> g_stop_requested{false};

// async-signal-safe: only sets a flag, a watcher thread does the real work
void signal_handler(int sig) {
    if (sig == SIGINT || sig == SIGTERM) {
        g_stop_requested.store(true);
    }
}

// polls the flag set by signal_handler and runs the actual stop logic on a
// normal thread, since mutexes/iostreams aren't safe to touch from a handler
void stop_watcher_loop() {
    while (!g_stop_requested.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::scoped_lock lock(g_console_mtx);
    std::cerr << color::cyan()
              << "\n[INTERRUPT] Stop detected. Waiting for threads to finish..."
              << color::reset() << std::endl;
    auto* executor_ptr = g_executor.load();
    if (executor_ptr != nullptr) {
        executor_ptr->request_stop();
    }
}

inline void init_utf8_locale() {
    std::setlocale(LC_ALL, "");
    try {
        std::locale::global(std::locale(""));
    } catch (...) {}

    const char *cur = std::setlocale(LC_CTYPE, nullptr);
    if (cur && std::string(cur).find("UTF-8") != std::string::npos) {
        Logger::log(LogLevel::Debug, std::string("Current locale: ") + cur, "LocaleInit");
        return; // ok
    }

    constexpr const char *fallbacks[] = {"C.UTF-8", "en_US.UTF-8", ".UTF-8" /* Windows */};
    for (const auto fb: fallbacks) {
        if (std::setlocale(LC_ALL, fb)) {
            try {
                std::locale::global(std::locale(fb));
            } catch(...) {}

            Logger::log(LogLevel::Info, std::string("Locale set to ") + fb, "LocaleInit");
            return;
        }
    }

    // no UTF-8 available
    Logger::log(LogLevel::Warning, "UTF-8 locale not available; non-ASCII file names may be problematic.",
                "LocaleInit");
}

int main(int argc, char* argv[]) {

    CLI::App app{"chisel: Cross-platform tool for lossless recompression."};
    Settings settings;
    setup_cli_parser(app, settings);

    // run with no arguments at all, chsl shows how to use it
    if (argc <= 1) {
        // parse() is what names the program in the usage line
        app.name(argc == 1 ? argv[0] : "chsl");
        std::cout << app.help();
        return 0;
    }

    try {
        app.parse(argc, argv);
    }
    catch (const CLI::CallForHelp &e) {
        return app.exit(e);
    }
    catch (const CLI::CallForVersion &e) {
        return app.exit(e);
    }
    catch (const CLI::ParseError &e) {
        std::cerr << color::red() << "Parse error: " << e.what() << color::reset() << std::endl;
        return app.exit(e);
    }

    // set console logger
    // auto sink = std::make_unique<ConsoleLogSink>();
    // sink->log_level = Logger::string_to_level(settings.log_level);
    // Logger::set_sink(std::move(sink));

    // set file logger
    Logger::clear_sinks();
    if (!settings.log_file.empty()) {
        auto fileSink = std::make_unique<FileLogSink>(settings.log_file, false);
        fileSink->log_level = Logger::string_to_level(settings.log_level);
        Logger::add_sink(std::move(fileSink));
    }

    if (!settings.quiet) {
        auto consoleSink = std::make_unique<ConsoleLogSink>(g_console_mtx);
        consoleSink->log_level = Logger::string_to_level(settings.log_level);
        Logger::add_sink(std::move(consoleSink));
    }

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
    std::thread(stop_watcher_loop).detach();

    // the driver may take seconds to compile the kernels on a first run
    if (settings.options.use_gpu) {
        const bool usable = gpu::available();
        if (g_stop_requested.load()) return 130;
        if (usable) {
            Logger::log(LogLevel::Info, "GPU: " + gpu::device_name(), "main");
        } else {
            settings.options.use_gpu = false;
            Logger::log(LogLevel::Warning, "No GPU this build can use: --gpu has no effect", "main");
            if (!settings.quiet) std::cerr << color::yellow() << "No GPU this build can use: --gpu has no effect" << color::reset() << std::endl;
        }
    }

    init_utf8_locale();

    // registry of processors and event bus
    ProcessorRegistry registry;
    EventBus bus;

    std::optional<TraceRecorder> trace;
    if (!settings.trace_path.empty()) {
        trace.emplace();
        trace->subscribe(bus);
    }

    // results collected for reporting
    std::vector<Result> results;
    std::vector<ContainerResult> container_results;
    // the container each extracted container came from, so a report can name the whole chain
    std::unordered_map<std::string, std::filesystem::path> container_parents;
    // a file the run leaves as it is still gets its row, with the reason
    const auto add_skipped = [&](const std::filesystem::path& path,
                                 const std::optional<std::filesystem::path>& parent, const std::string& message) {
        Result r;
        r.path = path;
        r.container_origin = parent;
        r.mime = MimeDetector::detect(path);
        std::error_code ec;
        r.size_before = std::filesystem::file_size(path, ec);
        r.size_after = r.size_before;
        r.success = true;
        r.skip_reason = message;
        std::scoped_lock lock(g_results_mtx);
        results.push_back(std::move(r));
    };
    // a container's own row: phase 2 may have made it already, or it was never recompressed
    const auto container_row = [&](const std::filesystem::path& path,
                                   const std::optional<std::filesystem::path>& parent) -> Result& {
        const auto it = std::ranges::find_if(results, [&](const Result& r) { return r.path == path; });
        if (it != results.end()) return *it;
        Result r;
        r.path = path;
        r.container_origin = parent;
        r.mime = MimeDetector::detect(path);
        return results.emplace_back(std::move(r));
    };

    // collect input files
    auto inputs = collect_input_files(settings.inputs, settings, settings.is_pipe);
    if (inputs.empty()) {
        Logger::log(LogLevel::Error, "No valid input files.", "main");
        return EXIT_FAILURE;
    }

    // progress tracking
    // overall discovered-file count (scheduled + extracted), used only for the
    // phase-1 "N files found" summary
    std::size_t total = 0;
    // recompressions (phase 2) and container rebuilds (phase 3) run together and share one bar
    std::size_t work_total = 0;
    std::atomic<std::size_t> work_done{0};
    auto start_total = std::chrono::steady_clock::now();

    // builds the "Processing: x.jpg" / "Processing: N files" status text from the
    // currently active file/container list; caller holds g_console_mtx
    auto make_status_text = [&]() -> std::string {
        if (g_active_files.empty()) return "";
        if (g_active_files.size() > 1) {
            return "Processing: " + std::to_string(g_active_files.size()) + " files";
        }
        return "Processing: " + g_active_files.front();
    };

    // prints the "N files found" summary and the "Processing files..." header
    // once, before the first file or container starts; caller holds g_console_mtx
    bool processing_header_printed = false;
    auto ensure_processing_header = [&]() {
        if (processing_header_printed) return;
        processing_header_printed = true;
        std::cerr << "\n" << total << " files found\n\nProcessing files...\n\n";
    };

    // subscribe to events: print progress and collect results

    // phase 1 (analysis): a permanent line for every container found (regular
    // files print nothing here), indented by nesting depth so containers found
    // inside another container are visually distinguishable from direct input;
    // inputs are analyzed in parallel, so each input's lines wait for the input
    // to be done and are printed together, each container above its contents
    struct FoundContainer {
        std::filesystem::path path;
        std::size_t num_children = 0;
    };
    // per input, the containers found under each parent (an empty path for the input itself)
    std::map<std::filesystem::path, std::map<std::filesystem::path, std::vector<FoundContainer>>> found_by_input;
    bus.subscribe<FileAnalyzeCompleteEvent>([&](const FileAnalyzeCompleteEvent& e) {
        if (e.parent_container) {
            std::scoped_lock lock(g_results_mtx);
            container_parents[e.path.string()] = *e.parent_container;
        }
        std::scoped_lock lock(g_console_mtx);
        if (e.scheduled) {
            total++;
            work_total++;
        }
        if (e.extracted) {
            total++;
            work_total++;
        }

        if (settings.quiet || !(e.extracted && e.num_children > 0)) return;
        found_by_input[e.root][e.parent_container.value_or(std::filesystem::path{})].push_back(
            {.path=e.path, .num_children=e.num_children});
    });

    bus.subscribe<InputAnalyzeCompleteEvent>([&](const InputAnalyzeCompleteEvent& e) {
        std::scoped_lock lock(g_console_mtx);
        const auto it = found_by_input.find(e.path);
        if (it == found_by_input.end()) return;
        auto& children = it->second;
        std::vector<std::pair<const FoundContainer*, unsigned>> stack;
        const auto push_children = [&](const std::filesystem::path& parent, const unsigned depth) {
            const auto c = children.find(parent);
            if (c == children.end()) return;
            std::ranges::sort(c->second, std::ranges::greater{}, [](const FoundContainer& f) { return f.path.filename(); });
            for (const auto& f : c->second) stack.emplace_back(&f, depth);
        };
        push_children({}, 0);
        while (!stack.empty()) {
            const auto [f, depth] = stack.back();
            stack.pop_back();
            std::cerr << std::string(2 + 2 * depth, ' ') << f->path.filename().string()
                      << " -> found " << f->num_children << " files inside" << std::endl;
            push_children(f->path, depth + 1);
        }
        found_by_input.erase(it);
    });

    // Process Start: Update the "Processing: ..." text dynamically
    bus.subscribe<FileProcessStartEvent>([&](const FileProcessStartEvent& e) {
        if (settings.quiet || e.is_container) return;

        std::scoped_lock lock(g_console_mtx);
        ensure_processing_header();
        g_active_files.push_back(e.path.filename().string());

        // Force an immediate redraw of the bar with the new status
        print_progress_bar_internal(work_done.load(), work_total, make_status_text());
    });

    // generic handler for "finished" events of files and containers alike, to update the progress bar
    auto on_finish = [&](const std::string& finished_filename) {
        const std::size_t current = ++work_done;
        if (settings.quiet) return;

        std::scoped_lock lock(g_console_mtx);

        const auto it = std::find(g_active_files.begin(), g_active_files.end(), finished_filename);
        if (it != g_active_files.end()) {
            g_active_files.erase(it);
        }

        print_progress_bar_internal(current, work_total, make_status_text());
    };

    // phase 3 (finalization): rebuilding a container shows up like a file being processed
    bus.subscribe<ContainerFinalizeStartEvent>([&](const ContainerFinalizeStartEvent& e) {
        if (settings.quiet) return;

        std::scoped_lock lock(g_console_mtx);
        ensure_processing_header();
        g_active_files.push_back(e.path.filename().string());
        print_progress_bar_internal(work_done.load(), work_total, make_status_text());
    });

    bus.subscribe<FileProcessCompleteEvent>([&](const FileProcessCompleteEvent& e) {
        if (!settings.quiet && !e.is_container) {
            std::string status_msg;
            if (!e.replaced) {
                status_msg = settings.dry_run ? " [DRY-RUN]" : " [kept]";
            } else {
                status_msg = settings.dry_run ? " [DRY-RUN]" :
                             (settings.output_path.empty() ? " [replaced]" : " [OK]");
            }

            {
                std::scoped_lock lock(g_console_mtx);
                clear_line_internal();

                std::cerr
                    << (e.replaced ? color::green() : color::yellow())
                    << "[DONE] " << e.path.filename().string()
                    << " (" << e.original_size << " -> " << e.new_size << " bytes)"
                    << status_msg
                    << color::reset() << std::endl;
            }
        }
        Result r;
        r.path = e.path;
        r.container_origin = e.parent_container;
        r.mime = MimeDetector::detect(e.path);
        r.size_before = e.original_size;
        r.size_after = e.new_size;
        r.success = true;
        r.replaced = e.replaced;
        r.seconds = static_cast<double>(e.duration.count()) / 1000.0;
        {
            std::scoped_lock lock(g_results_mtx);
            results.push_back(std::move(r));
        }

        on_finish(e.path.filename().string());
    });

    bus.subscribe<FileProcessErrorEvent>([&](const FileProcessErrorEvent& e) {
        // the console sink takes g_console_mtx itself and clears the progress bar line
        Logger::log(LogLevel::Error, e.path.filename().string() + " " + e.error_message, "main");

        Result r;
        r.path = e.path;
        r.container_origin = e.parent_container;
        r.mime = MimeDetector::detect(e.path);
        r.success = false;
        r.error_msg = e.error_message;
        {
            std::scoped_lock lock(g_results_mtx);
            results.push_back(std::move(r));
        }

        on_finish(e.path.filename().string());
    });

    bus.subscribe<FileProcessSkippedEvent>([&](const FileProcessSkippedEvent& e) {
        add_skipped(e.path, e.parent_container, e.message);
        on_finish(e.path.filename().string());
    });

    bus.subscribe<ContainerFinalizeSkippedEvent>([&](const ContainerFinalizeSkippedEvent& e) {
        {
            std::scoped_lock lock(g_results_mtx);
            Result& row = container_row(e.path, e.parent_container);
            row.success = true;
            row.replaced = false;
            row.skip_reason = e.message;
            std::error_code ec;
            row.size_before = std::filesystem::file_size(e.path, ec);
            row.size_after = row.size_before;

            ContainerResult c;
            c.filename = e.path;
            c.parent = e.parent_container;
            c.format = MimeDetector::detect(e.path);
            c.success = true;
            c.size_before = row.size_before;
            c.size_after = row.size_before;
            c.skip_reason = e.message;
            container_results.push_back(std::move(c));
        }
        on_finish(e.path.filename().string());
    });

    bus.subscribe<FileAnalyzeSkippedEvent>([&](const FileAnalyzeSkippedEvent& e) {
        if (e.reason != SkipReason::Signed) {
            add_skipped(e.path, e.parent_container, e.message);
            return;
        }
        if (!settings.quiet) {
            std::scoped_lock lock(g_console_mtx);
            clear_line_internal();
            std::cerr << color::yellow() << "[SKIP] " << e.path.filename().string()
                      << " (digitally signed, --break-signatures to optimize it anyway)" << color::reset() << std::endl;
        }

        add_skipped(e.path, e.parent_container, "Digitally signed, left untouched");
    });

    bus.subscribe<ContainerFinalizeCompleteEvent>([&](const ContainerFinalizeCompleteEvent& e) {
        if (!settings.quiet) {
            std::string status_msg;
            if (!e.replaced) {
                status_msg = settings.dry_run ? " [DRY-RUN]" : " [kept]";
            } else {
                status_msg = settings.dry_run ? " [DRY-RUN]" :
                             (settings.output_path.empty() ? " [replaced]" : " [OK]");
            }

            {
                std::scoped_lock lock(g_console_mtx);
                clear_line_internal();

                std::cerr
                    << (e.replaced ? color::green() : color::yellow())
                    << "[DONE] " << e.path.filename().string()
                    << " (" << e.original_size << " -> " << e.final_size << " bytes)"
                    << status_msg
                    << color::reset() << std::endl;
            }
        }

        {
            std::scoped_lock lock(g_results_mtx);
            Result& row = container_row(e.path, e.parent_container);
            // a phase 2 row keeps its own starting size, before the container was recompressed
            if (row.size_before == 0) row.size_before = e.original_size;
            row.size_after = e.final_size;
            row.success = true;
            row.replaced = e.replaced;
            row.skip_reason.clear();
            row.seconds += static_cast<double>(e.duration.count()) / 1000.0;

            ContainerResult c;
            c.filename = e.path;
            c.parent = e.parent_container;
            c.format = MimeDetector::detect(e.path);
            c.success = true;
            c.size_before = e.original_size;
            c.size_after = e.final_size;
            container_results.push_back(std::move(c));
        }
        on_finish(e.path.filename().string());
    });

    bus.subscribe<ContainerFinalizeErrorEvent>([&](const ContainerFinalizeErrorEvent& e) {
        Logger::log(LogLevel::Error, e.path.filename().string() + " " + e.error_message, "main");

        ContainerResult c;
        c.filename = e.path;
        c.parent = e.parent_container;
        c.format = MimeDetector::detect(e.path);
        c.success = false;
        c.error_msg = e.error_message;
        {
            std::scoped_lock lock(g_results_mtx);
            Result& row = container_row(e.path, e.parent_container);
            row.success = false;
            row.replaced = false;
            row.error_msg = e.error_message;
            container_results.push_back(std::move(c));
        }

        on_finish(e.path.filename().string());
    });

    std::filesystem::path executor_output_dir;
    if (!settings.is_pipe && !settings.output_path.empty()) {
        executor_output_dir = settings.output_path;
    }

    // build executor
    ProcessorExecutor executor(registry,
                               settings.options,
                               settings.dry_run,
                               executor_output_dir,
                               bus,
                               settings.num_threads);
    g_executor.store(&executor);
    // a stop that came while the files were being collected found no executor
    if (g_stop_requested.load()) executor.request_stop();

    if (!settings.quiet) {
        std::cerr << "\nCollecting files...\n\n" << std::flush;
    }

    // results under -o keep their paths relative to the input arguments
    std::vector<fs::path> roots;
    for (const auto& in : settings.inputs) {
        if (in != "-" && fs::exists(in)) roots.push_back(in);
    }

    // run processing
    executor.process(inputs, roots);
    g_executor.store(nullptr);

    // Final cleanup of the progress bar line
    if (!settings.quiet) {
        std::lock_guard<std::mutex> lock(g_console_mtx);
        print_progress_bar_internal(work_total, work_total, "Completed.");
        std::cerr << std::endl;
    }

    auto end_total = std::chrono::steady_clock::now();
    double total_seconds = std::chrono::duration<double>(end_total - start_total).count();

    if (settings.is_pipe && !inputs.empty() && !settings.dry_run) {
        const fs::path& temp_file = inputs.front();

        // in pipe mode, executor_output_dir is empty, so the
        // optimized file is the temp_file itself (replaced in-place)
        std::ifstream infile(temp_file, std::ios::binary);
        if (infile) {
            std::cout << infile.rdbuf();
        }

        std::error_code ec_rename;
        fs::rename(temp_file, settings.output_path, ec_rename);
        if (ec_rename) {
            // fallback to copy if rename fails (e.g., different devices)
            std::error_code ec_copy;
            fs::copy_file(temp_file, settings.output_path, fs::copy_options::overwrite_existing, ec_copy);
            if (ec_copy) {
                std::cerr << color::red() << "Error: Failed to write final output to: "
                          << settings.output_path.string() << color::reset() << std::endl;
            } else {
                fs::remove(temp_file, ec_rename); // clean up temp
            }
        }

    } else if (settings.is_pipe && !inputs.empty()) {
        // pipe mode but with --dry-run, just clean up the temp file
        std::error_code ec;
        fs::remove(inputs.front(), ec);
    }

    if (trace && !trace->write(settings.trace_path)) {
        Logger::log(LogLevel::Error, "Failed to write the trace to " + settings.trace_path.string(), "main");
    }

    // export CSV if requested
    if (!settings.report_path.empty()) {
        const auto chain = [&](std::optional<std::filesystem::path> container) {
            std::string label;
            for (std::size_t depth = 0; container && depth < 64; ++depth) {
                label = container->filename().string() + (label.empty() ? "" : " > " + label);
                const auto it = container_parents.find(container->string());
                container = it == container_parents.end() ? std::nullopt : std::optional(it->second);
            }
            return label;
        };
        for (auto& r : results) r.inside = chain(r.container_origin);
        for (auto& c : container_results) c.inside = chain(c.parent);
        export_csv_report(results,
                          container_results,
                          settings.report_path,
                          total_seconds);
    }

    if (executor.is_stopped()) {
        return 130; // standard exit code for SIGINT
    }
    return EXIT_SUCCESS;
}