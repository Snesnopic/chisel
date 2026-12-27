//
// Created by Giuseppe Francione on 19/10/25.
//

#include "../../include/mkv_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/audio_metadata_util.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/mkv_tracks.hpp"
#include "../../include/mkv_writer.hpp"
#include "../utils/mkv_audio.hpp"
#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>
#include <system_error>
#include <filesystem>
#include <set>

namespace chisel {

namespace {

std::vector<std::uint8_t> read_bytes(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace

void MkvProcessor::recompress(const std::filesystem::path& input,
                              const std::filesystem::path& output, const ProcessingOptions& options) {
    Logger::log(LogLevel::Debug, "entering recompress for " + input.string(), get_name());

    std::string problem;
    std::set<std::uint64_t> undividable;
    const auto pass = [&] {
        // the rewriter reads the files this makes, so it goes first
        MkvAudio audio(input, options, get_name(), undividable);
        MkvRewriter rewriter(input);
        bool written = rewriter.scan(MkvAudio::wants, [&](const MkvTrackInfo& track, const MkvFrame& frame) { audio.add(track, frame); });
        if (written) {
            std::vector<MkvTrackFrames> tracks = audio.finish();
            std::set<std::uint64_t> refused = audio.undividable();
            for (const auto& t : tracks) {
                if (!t.lengths.empty() && !rewriter.can_redivide(t.number)) refused.insert(t.number);
            }
            // tracks that only turn out at the end to need their blocks as they are
            if (refused.size() > undividable.size()) {
                undividable = std::move(refused);
                return false;
            }
            for (auto& t : tracks) rewriter.replace_track(std::move(t));
            written = rewriter.write(output, &options);
        }
        if (!written) problem = rewriter.problem().empty() ? "unreadable" : rewriter.problem();
        return true;
    };
    while (!pass()) Logger::log(LogLevel::Debug, "reading it again, to keep the blocks of a FLAC track: " + input.string(), get_name());
    if (!problem.empty()) {
        Logger::log(LogLevel::Warning, "Matroska file left as is (" + problem + "): " + input.string(), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    }

    // the executor compares the tracks itself, unless it was told not to
    if (!options.verify_checksums && !raw_equal(input, output)) {
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    }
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

    // only the data of the attachments changes: name, type, uid and description stay
    MkvRewriter rewriter(content.original_path);
    bool written = rewriter.scan();
    if (written) {
        for (const auto& info : state_ptr->extracted_covers) {
            const auto* attachment = std::any_cast<MatroskaAttachment>(&info.format_specific);
            std::vector<std::uint8_t> data = read_bytes(info.temp_file_path);
            if (attachment != nullptr && !data.empty()) {
                rewriter.replace_attachment(attachment->uid, attachment->file_name, attachment->media_type, std::move(data));
            }
        }
        written = rewriter.write(final_temp_path, nullptr);
    }
    if (!written) {
        // recompress() has already told why
        Logger::log(LogLevel::Debug, "attachments can't be rewritten (" + rewriter.problem() + ")", get_name());
        cleanup_temp_dir(content.temp_dir, get_name());
        std::error_code ec;
        std::filesystem::remove(final_temp_path, ec);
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

    // recompress() already ran in phase 2, on content.original_path,
    // before this attachment reinsertion - not after; the executor does not
    // call recompress() again on the path returned here
    return final_temp_path;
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