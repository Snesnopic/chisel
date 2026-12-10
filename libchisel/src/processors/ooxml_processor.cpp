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

    ExtractedContent content;
    content.original_path = input_path;

    // choose a prefix based on extension for readability
    const auto ext = input_path.extension().string();
    const std::string prefix =
        (ext == ".docx" ? "docx_" :
         ext == ".xlsx" ? "xlsx_" :
         ext == ".pptx" ? "pptx_" : "ooxml_");

    content.format = parse_container_format(prefix.substr(0, prefix.size() - 1)).value_or(ContainerFormat::Unknown);

    const fs::path temp_dir = make_temp_dir_for(input_path, prefix);
    content.temp_dir = temp_dir;

    // rewritten with its headers as they were, which libarchive's writer can't do
    if (auto zip = read_zip_manifest(input_path, temp_dir, get_name())) {
        content.extracted_files = zip_manifest_files(*zip);
        content.extras = std::move(*zip);
        Logger::log(LogLevel::Debug, "Exiting prepare_extraction for " + input_path.string(), get_name());
        return content;
    }
    // libarchive would rebuild it from whatever entries it finds, leaving the rest out
    Logger::log(LogLevel::Warning, "Zip layout chisel can't read (damaged, split or holding records it doesn't handle), "
                                   "left as is: " + input_path.string(), get_name());
    cleanup_temp_dir(temp_dir, get_name());
    return std::nullopt;
}

std::filesystem::path OOXMLProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering finalize_extraction for " + content.original_path.filename().string(), get_name());

    namespace fs = std::filesystem;

    const fs::path src_path(content.original_path);
    const fs::path tmp_path = fs::temp_directory_path() / temp_name(src_path, "_tmp");

    if (const auto* zip = std::any_cast<ZipManifest>(&content.extras)) {
        try {
            // opc has no stored-entry requirement, so every part may be deflated
            rewrite_zip(*zip, tmp_path, options, {.deflate_stored = true}, get_name());
        } catch (const DamagedZip& e) {
            // nothing to write back: the original stays
            Logger::log(LogLevel::Warning, "Damaged zip (" + std::string(e.what()) + "), left as is: " +
                        content.original_path.string(), get_name());
            cleanup_temp_dir(content.temp_dir);
            return {};
        } catch (const std::exception&) {
            cleanup_temp_dir(content.temp_dir);
            throw;
        }
        cleanup_temp_dir(content.temp_dir);
        return tmp_path;
    }
    cleanup_temp_dir(content.temp_dir);
    throw std::runtime_error("OOXMLProcessor: nothing to rebuild the package from");
}

std::string OOXMLProcessor::get_raw_checksum(const std::filesystem::path& /*file_path*/) const {
    // TODO: implement checksum of core data if needed (optional for OOXML)
    return "";
}

bool OOXMLProcessor::is_signed(const std::filesystem::path& file_path) const {
    return archive_is_signed(file_path);
}

} // namespace chisel