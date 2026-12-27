//
// Created by Giuseppe Francione on 20/09/25.
//

#include <CLI11.hpp>
#include "cli_parser.hpp"
#include "../../../libchisel/include/processor_registry.hpp"
#include <thread>
#include <algorithm>
#include <charconv>
#include <limits>
#include <cctype>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

// an option that takes a value takes the next argument too, so "--report --dry-run" would swallow the flag
CLI::Validator not_a_flag(const bool pattern) {
    return {[pattern](const std::string& value) {
        if (value.size() < 2 || value.front() != '-') return std::string();
        if (pattern) {
            return "'" + value + "' looks like an option, not a pattern; write [-]" + value.substr(1) +
                   " for a pattern that starts with a dash";
        }
        return "'" + value + "' looks like an option, not a file name; write ./" + value +
               " for a file with that name";
    }, ""};
}

CLI::Validator thread_count() {
    return {[](const std::string& value) {
        // every thread is started, so a mistyped count could take all the memory there is
        const unsigned long long most = std::max(64ULL, 4ULL * std::thread::hardware_concurrency());
        unsigned long long count = 0;
        const char* end = value.data() + value.size();
        const auto [last, ec] = std::from_chars(value.data(), end, count);
        if (ec != std::errc() || last != end || count == 0 || count > most) {
            return "must be a whole number of threads from 1 to " + std::to_string(most) + ", not '" + value + "'";
        }
        return std::string();
    }, "POSITIVE"};
}

// a whole number from 1 to 1,000,000; nothing for anything else
std::optional<std::size_t> parse_iterations(const std::string_view text) {
    std::size_t count = 0;
    const char* end = text.data() + text.size();
    const auto [last, ec] = std::from_chars(text.data(), end, count);
    if (ec != std::errc() || last != end || count == 0 || count > 1000000) return std::nullopt;
    return count;
}

// "pdf=150" or "png=35,12"; without the second number, large data gets a third of the first
void add_format_iterations(const std::string& text, const std::set<std::string_view>& formats, chisel::ProcessingOptions& options) {
    const auto eq = text.find('=');
    std::string format = text.substr(0, eq);
    std::ranges::transform(format, format.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (eq == std::string::npos || !formats.contains(format)) {
        std::string names;
        for (const auto name : formats) names += (names.empty() ? "" : ", ") + std::string(name);
        throw CLI::ValidationError("--iterations-for", "'" + text + "' should be FORMAT=N or FORMAT=N,LARGE, with one of these formats: " + names);
    }
    const auto counts = std::string_view(text).substr(eq + 1);
    const auto comma = counts.find(',');
    const auto count = parse_iterations(counts.substr(0, comma));
    const auto large = comma == std::string_view::npos ? std::optional<std::size_t>(0) : parse_iterations(counts.substr(comma + 1));
    if (!count || !large) {
        throw CLI::ValidationError("--iterations-for", "iterations are whole numbers from 1 to 1000000, not '" + std::string(counts) + "'");
    }
    options.format_iterations[format] = {.iterations = *count, .iterations_large = *large};
}

} // namespace

void setup_cli_parser(CLI::App& app, Settings& settings) {
    // //server/share is a path, not a windows-style option
    app.allow_windows_style_options(false);
    // setup standard help and version flags
    app.set_help_flag("-h,--help", "Show this help message and exit.");
    app.set_version_flag("--version", CHISEL_VERSION);

    // --- Flags (booleans) ---
    app.add_flag("--no-meta", [&](const int count) {
        settings.options.preserve_metadata = (count == 0);
    }, "Don't preserve files metadata.");

    app.add_flag("-r,--recursive", settings.recursive,
                 "Recursively scan input folders.");

    app.add_flag("--dry-run", settings.dry_run,
                 "Use chisel without replacing original files.");

    app.add_flag("-q,--quiet", settings.quiet,
                 "Suppress non-error console output (progress bar, results).");

    app.add_flag("--no-verify-checksums", [&](const int count) {
        settings.options.verify_checksums = (count == 0);
    }, "Don't check that each result decodes to its original's content before keeping it.");

    // the default since 2.3.0, still accepted for the scripts that pass it; with both flags the check stays on
    app.add_flag("--verify-checksums", [&](const int count) {
        settings.options.verify_checksums = settings.options.verify_checksums || count > 0;
    })->group("");

    app.add_flag("--no-progressive", [&](const int count) {
        settings.options.jpeg_progressive = (count == 0);
    }, "Keep each JPEG baseline or progressive as it was, even when switching would be smaller.");

    app.add_flag("--flac-exhaustive", settings.options.flac_exhaustive,
                 "Search FLAC encodings exhaustively: smaller files, at many times the time.");

    app.add_flag("--keep-mtime", settings.options.keep_modification_time,
                 "Give optimized files their original's modification time.");

    app.add_flag("--gpu", settings.options.use_gpu,
                 "Hand work to the GPU where there is one (Metal on Apple, OpenCL elsewhere): same output, faster.");

    app.add_flag("--break-signatures", settings.options.break_signatures,
                 "Optimize digitally signed files too, invalidating their signatures.");

    app.add_option("-o,--output", settings.output_path,
                   "Write optimized files to PATH instead of modifying in-place.\n"
                   "For stdin, PATH is the output file; so it is for a single input file, unless\n"
                   "PATH is an existing directory. Otherwise PATH is a directory mirroring the\n"
                   "inputs' folder structure. Files that can't be improved are copied unchanged,\n"
                   "unless --only-improved is given.")
                   ->check(not_a_flag(false));

    app.add_flag("--only-improved", [&](const int count) {
        settings.options.copy_unchanged = (count == 0);
    }, "With -o, write only the files that got smaller, without copying the others.");

    app.add_option("--report", settings.report_path,
                   "CSV report export filename.")
                   ->check(not_a_flag(false))
                   ->take_last(); // if used multiple times, take the last one

    app.add_option("--trace", settings.trace_path,
                   "Write a timeline of every task (Chrome trace JSON, for Perfetto) to FILE.")
                   ->check(not_a_flag(false))
                   ->take_last();

    app.add_option("--iterations", settings.options.iterations,
                   "Number of iterations for Zopfli based compression.")
                   ->default_val(settings.options.iterations);

    app.add_option("--iterations-large", settings.options.iterations_large,
                   "Number of iterations for Zopfli on large images.")
                   ->default_val(settings.options.iterations_large);

    app.add_option_function<std::vector<std::string>>("--iterations-for", [&settings](const std::vector<std::string>& values) {
        const auto formats = chisel::ProcessorRegistry().zopfli_formats();
        for (const auto& value : values) add_format_iterations(value, formats, settings.options);
    }, "Iterations of one format, in place of the two options above: pdf=150, or png=35,12 with\n"
       "the second number for large data (a third of the first when it's left out).\n"
       "Formats: cab, chd, cso, dmg, gcz, gzip, mkv, mng, pdf, png, swf, tiff, woff, zip.\n"
       "(Can be used multiple times).")
                   ->type_name("FORMAT=N[,LARGE]")
                   ->type_size(1)
                   ->allow_extra_args(false);

    // calculate default thread count
    settings.num_threads = std::max(1U, std::thread::hardware_concurrency() / 2);
    app.add_option("--threads", settings.num_threads,
                   "Threads to use for parallel encoding.")
                   ->default_val(settings.num_threads)
                   ->check(thread_count());

    app.add_option("--log-level", settings.log_level,
                   "Log level: ALL, DEBUG, INFO, WARNING, ERROR, OFF.")
                   ->default_val("ERROR")
                   ->check(CLI::IsMember({"ALL", "DEBUG", "INFO", "WARNING", "ERROR", "OFF"}, CLI::ignore_case));

    app.add_option("--log-file", settings.log_file,
                   "Write logs to a specific file (default: no file logging).")
                   ->check(not_a_flag(false));

    app.add_option("--include", settings.include_patterns,
                   "Process only files matching regex PATTERN. (Can be used multiple times).")
                   ->check(not_a_flag(true));

    app.add_option("--exclude", settings.exclude_patterns,
                   "Do not process files matching regex PATTERN. (Can be used multiple times).")
                   ->check(not_a_flag(true));

    // --- Positional Arguments ---
    app.add_option("inputs", settings.inputs, "One or more files or directories (use '-' for stdin)")
        ->required()
        ->check([](const std::string& str) {
            // allow stdin or an existing path
            if (str == "-") return std::string();
            if (!std::filesystem::exists(str)) return "Input path '" + str + "' not found.";
            return std::string(); // ok
        });

    // --- Cross-validation logic ---
    app.callback([&settings]() {
        // check for stdin '-'
        for (const auto& path : settings.inputs) {
            if (path == "-") {
                settings.is_pipe = true;
                break;
            }
        }

        if (settings.is_pipe && settings.inputs.size() > 1) {
             throw CLI::ValidationError("Cannot use stdin ('-') with other input files.");
        }

        if (settings.is_pipe && settings.output_path.empty()) {
            throw CLI::ValidationError("Option '-o, --output' is required when using stdin ('-').");
        }

        if (settings.is_pipe && !settings.output_path.empty() && std::filesystem::is_directory(settings.output_path)) {
            throw CLI::ValidationError("Output path ('-o') must be a file, not a directory, when using stdin ('-').");
        }

        if (settings.dry_run && !settings.output_path.empty()) {
            throw CLI::ValidationError("--dry-run and -o, --output cannot be used together.");
        }
    });
}