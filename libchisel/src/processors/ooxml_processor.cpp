//
// Created by Giuseppe Francione on 19/10/25.
//

#include "../../include/ooxml_processor.hpp"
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

std::optional<ExtractedContent> OOXMLProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "Entering prepare_extraction for " + input_path.filename().string(), get_name());

    // encrypted office documents are ole storages, not zips
    std::array<char, 4> magic{};
    std::ifstream probe(input_path, std::ios::binary);
    if (!probe.read(magic.data(), magic.size()) || std::string_view(magic.data(), magic.size()) != "PK\x03\x04") {
        Logger::log(LogLevel::Info, "Not a zip package, skipped: " + input_path.filename().string(), get_name());
        return std::nullopt;
    }
    probe.close();

    // choose a prefix based on extension for readability
    const auto ext = input_path.extension().string();
    const std::string prefix =
        (ext == ".docx" ? "docx_" :
         ext == ".xlsx" ? "xlsx_" :
         ext == ".pptx" ? "pptx_" : "ooxml_");
    return extract_zip_package(input_path, prefix, get_name());
}

std::filesystem::path OOXMLProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering finalize_extraction for " + content.original_path.filename().string(), get_name());
    // opc has no stored-entry requirement, so every part may be deflated
    return rebuild_zip_package(content, options, {.deflate_stored = true}, get_name());
}

bool OOXMLProcessor::is_signed(const std::filesystem::path& file_path) const {
    return archive_is_signed(file_path);
}

} // namespace chisel