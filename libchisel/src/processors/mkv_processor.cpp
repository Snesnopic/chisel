//
// Created by Giuseppe Francione on 19/10/25.
//

#include "../../include/mkv_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/audio_metadata_util.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/mkv_tracks.hpp"
#include <vector>
#include <string>
#include <stdexcept>
#include <system_error>
#include <filesystem>
#include <mutex>
#include <cstring>
#include <sstream>

#ifdef HAVE_MATROSKA
// forward declaration of mkclean API
extern "C" int mkclean_optimize_ex(int argc, char* argv[], char* messages, size_t messages_size);
#endif

namespace chisel {

void MkvProcessor::recompress(const std::filesystem::path& input,
                              const std::filesystem::path& output, const ProcessingOptions &) {
    Logger::log(LogLevel::Debug, "entering recompress for " + input.string(), get_name());
#ifdef HAVE_MATROSKA
    std::vector<std::string> args;
    args.emplace_back("mkclean");
    args.emplace_back("--optimize");

    // --unsafe drops elements that only help recover a *later corrupted*
    // file (redundant recovery aids), not decorative metadata -- title/tags
    // survive either way. It's unrelated to preserve_metadata; chisel has no
    // separate "resilience to future corruption" option, so always take the
    // smaller output here, consistent with every other processor's default.
    args.emplace_back("--unsafe");

    args.emplace_back("--quiet");

    // otherwise mkclean rewrites MuxingApp/WritingApp and stamps DateUTC with the current time
    args.emplace_back("--keep-info");

#ifdef _WIN32
    // mkclean takes utf-8 paths, string() would give the ansi code page
    std::error_code ec;
    const auto abs_input = std::filesystem::absolute(input, ec).u8string();
    const auto abs_output = std::filesystem::absolute(output, ec).u8string();
    args.emplace_back(abs_input.begin(), abs_input.end());
    args.emplace_back(abs_output.begin(), abs_output.end());
#else
    args.push_back(input.string());
    args.push_back(output.string());
#endif

    std::vector<char*> argv;
    argv.reserve(args.size());
    for (auto& s : args) {
        argv.push_back(s.data());
    }

    int return_code = -1;
    // mkclean's messages go to the log, not to the console
    std::string messages(16 * 1024, '\0');
    const auto run = [&] {
        return mkclean_optimize_ex(static_cast<int>(argv.size()), argv.data(), messages.data(), messages.size());
    };
    try {
        // the first run fills libmatroska2's global tables unguarded, so it runs alone
        static std::once_flag tables_ready;
        bool ran = false;
        std::call_once(tables_ready, [&] {
            return_code = run();
            ran = true;
        });
        if (!ran) return_code = run();
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Warning, "mkclean_optimize exception (likely corrupt): " + std::string(e.what()), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    }

    messages.resize(std::strlen(messages.c_str()));
    std::istringstream lines(messages);
    std::string line, last_line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        Logger::log(LogLevel::Debug, "mkclean on " + input.string() + ": " + line, get_name());
        last_line = line;
    }

    if (return_code != 0) {
        Logger::log(LogLevel::Warning, "mkclean failed (likely corrupt file) with exit code " + std::to_string(return_code) +
                    (last_line.empty() ? "" : ": " + last_line), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    }

    if (!raw_equal(input, output)) {
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    }
#endif
    Logger::log(LogLevel::Debug, "exiting recompress for " + output.string(), get_name());
}

std::optional<ExtractedContent> MkvProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "entering prepare_extraction for " + input_path.string(), get_name());

    ExtractedContent content;
    content.original_path = input_path;
    content.temp_dir = make_temp_dir_for(input_path, "mkv-processor");

    AudioExtractionState state = AudioMetadataUtil::extractCovers(input_path, content.temp_dir);

    if (state.extracted_covers.empty()) {
        Logger::log(LogLevel::Info, "no embedded cover art or image attachments found", get_name());
        cleanup_temp_dir(content.temp_dir, get_name());
        return std::nullopt;
    }

    for (const auto& cover_info : state.extracted_covers) {
        content.extracted_files.push_back(cover_info.temp_file_path);
    }

    content.extras = std::make_any<AudioExtractionState>(std::move(state));
    content.format = ContainerFormat::Mkv;

    Logger::log(LogLevel::Debug, "exiting prepare_extraction for " + input_path.string(), get_name());
    return content;
}

std::filesystem::path MkvProcessor::finalize_extraction(const ExtractedContent &content, const ProcessingOptions &) {
    Logger::log(LogLevel::Debug, "entering finalize_extraction for " + content.original_path.string(), get_name());

    const auto* state_ptr = std::any_cast<AudioExtractionState>(&content.extras);
    if (state_ptr == nullptr) {
        Logger::log(LogLevel::Error, "failed to retrieve extraction state", get_name());
        cleanup_temp_dir(content.temp_dir, get_name());
        return {};
    }

    // create a temporary file for the reconstruction
    const std::filesystem::path final_temp_path = std::filesystem::temp_directory_path() /
                                     temp_name(content.original_path, "_rebuilt", ".mkv");

    try {
        // we start from the original file, rebuildCovers will replace attachments
        std::filesystem::copy_file(content.original_path, final_temp_path, std::filesystem::copy_options::overwrite_existing);
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Error, "failed to copy mkv file: " + std::string(e.what()), get_name());
        cleanup_temp_dir(content.temp_dir, get_name());
        return {};
    }

    if (!AudioMetadataUtil::rebuildCovers(final_temp_path, *state_ptr)) {
        // a file whose tracks chisel's own reader can't read either is damaged, not a failure of ours
        if (!compare_mkv_tracks(content.original_path, content.original_path).source_read) {
            Logger::log(LogLevel::Warning, "Damaged Matroska (attachments can't be rewritten), left as is: " +
                        content.original_path.string(), get_name());
        } else {
            Logger::log(LogLevel::Error, "rebuildCovers failed", get_name());
        }
        cleanup_temp_dir(content.temp_dir, get_name());
        std::filesystem::remove(final_temp_path);
        return {};
    }

    // an empty result leaves the file as phase 2 made it, attachments included
    if (!raw_equal(content.original_path, final_temp_path)) {
        cleanup_temp_dir(content.temp_dir, get_name());
        std::filesystem::remove(final_temp_path);
        return {};
    }

    cleanup_temp_dir(content.temp_dir, get_name());
    Logger::log(LogLevel::Debug, "exiting finalize_extraction for " + final_temp_path.string(), get_name());

    // recompress() (mkclean) already ran in phase 2, on content.original_path,
    // before this attachment reinsertion - not after; the executor does not
    // call recompress() again on the path returned here
    return final_temp_path;
}

std::string MkvProcessor::get_raw_checksum(const std::filesystem::path&) const {
    return "";
}

bool MkvProcessor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    const auto [source_read, difference] = compare_mkv_tracks(a, b);
    if (!source_read) {
        Logger::log(LogLevel::Warning, "tracks can't be verified, file left as it is: " + a.string() + " - " + difference, get_name());
    } else if (!difference.empty()) {
        Logger::log(LogLevel::Error, "rewritten tracks differ, file left as it is: " + a.string() + " - " + difference, get_name());
    }
    return difference.empty();
}

} // namespace chisel