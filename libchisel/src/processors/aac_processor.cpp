//
// Created by Giuseppe Francione on 24/12/26.
//

#include "../../include/aac_processor.hpp"
#include "../../include/audio_metadata_util.hpp"
#include "../../include/c2pa_manifest.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/logger.hpp"
#include "../utils/aac_config.hpp"
#include "../utils/id3v2_edit.hpp"
#include <stdexcept>
#include <string>

/**
 * @file aac_processor.cpp
 * @brief Hands ADTS files to aacpacker.
 */

namespace chisel {

namespace fs = std::filesystem;

void AacProcessor::recompress(const fs::path& input_path, const fs::path& output_path, const ProcessingOptions& options) {
    aacpacker::Stats stats;
    const bool packed = aacpacker::pack_file(input_path, output_path, aac_config(get_name()), &stats);
    if (!packed) {
        // damaged, or not ADTS
        fs::copy_file(input_path, output_path, fs::copy_options::overwrite_existing);
        return;
    }
    Logger::log(LogLevel::Info, "AAC: " + std::to_string(stats.frames_shrunk) + " of " + std::to_string(stats.frames_total) + " frames smaller, " +
                std::to_string(stats.frames_skipped) + " not read: " + input_path.string(), get_name());
    if (!options.preserve_metadata && !AudioMetadataUtil::removeTextTags(output_path)) {
        throw std::runtime_error("AacProcessor: cannot remove the tags");
    }
    id3v2::trim_padding(output_path);
}

std::optional<ExtractedContent> AacProcessor::prepare_extraction(const fs::path& input_path) {
    return AudioMetadataUtil::prepareCoverExtraction(input_path, "aac-processor", get_name());
}

fs::path AacProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions&) {
    return AudioMetadataUtil::finalizeCoverExtraction(content, get_name());
}

bool AacProcessor::raw_equal(const fs::path& a, const fs::path& b) const {
    const auto messages = aac_config(get_name()).on_message;
    if (aacpacker::verify_equal(a, b, messages)) return true;

    // the new file may have lost its tag's padding, and its text tags: take them away from the old one and look again
    struct TempDir {
        fs::path path;
        std::string_view tag;
        ~TempDir() { cleanup_temp_dir(path, tag); }
    } const dir{.path = make_temp_dir_for(a, "aac-verify"), .tag = get_name()};
    const fs::path plain = dir.path / "plain.aac";
    fs::copy_file(a, plain, fs::copy_options::overwrite_existing);
    id3v2::trim_padding(plain);
    if (aacpacker::verify_equal(plain, b, messages)) return true;
    if (!AudioMetadataUtil::removeTextTags(plain)) return false;
    id3v2::trim_padding(plain);
    return aacpacker::verify_equal(plain, b, messages);
}

bool AacProcessor::is_signed(const fs::path& file_path) const {
    return c2pa::id3_has_manifest(file_path);
}

} // namespace chisel
