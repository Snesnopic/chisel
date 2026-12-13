//
// Created by Giuseppe Francione on 19/10/25.
//

#include "../../include/odf_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_type.hpp"
#include "../../include/archive_manifest.hpp"
#include "../../include/zip_rewriter.hpp"
#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>
#include <algorithm>
#include "file_utils.hpp"


namespace chisel {

namespace fs = std::filesystem;

std::optional<ExtractedContent> OdfProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "Entering prepare_extraction for " + input_path.filename().string(), get_name());
    const auto ext = input_path.extension().string();
    const std::string prefix =
        (ext == ".odt" ? "odt_" :
         ext == ".ods" ? "ods_" :
         ext == ".odp" ? "odp_" :
         ext == ".odg" ? "odg_" : "odf_");
    return extract_zip_package(input_path, prefix, get_name());
}

std::filesystem::path OdfProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering finalize_extraction for " + content.original_path.filename().string(), get_name());
    return rebuild_zip_package(content, options, {.deflate_stored = false}, get_name());
}

bool OdfProcessor::is_signed(const std::filesystem::path& file_path) const {
    return archive_is_signed(file_path);
}

} // namespace chisel