//
// Created by Giuseppe Francione on 24/03/26.
//

#include "../../include/brotli_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "file_utils.hpp"
#include "../utils/stream_search.hpp"
#include <fstream>
#include <vector>
#include <stdexcept>


namespace chisel {

std::optional<ExtractedContent> BrotliProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "Starting brotli extraction for " + input_path.string(), get_name());

    const auto input_data = read_file(input_path);
    std::string why;
    const auto raw_data = decode_brotli_stream(input_data, why);
    if (!raw_data) {
        Logger::log(LogLevel::Warning, "Damaged brotli stream (" + why + "), left as is: " + input_path.string(), get_name());
        return std::nullopt;
    }

    // the temp dir only once there's something to put in it
    ExtractedContent content;
    content.original_path = input_path;
    content.temp_dir = make_temp_dir_for(input_path, "brotli");

    // strip .br to expose inner extension to mime detector
    std::filesystem::path inner_name = input_path.filename();
    if (inner_name.extension() == ".br") {
        inner_name.replace_extension();
    } else {
        inner_name = short_name(input_path) += ".dec";
    }

    std::filesystem::path inner_path = content.temp_dir / inner_name;

    if (!write_file(inner_path, *raw_data)) {
        cleanup_temp_dir(content.temp_dir, get_name());
        throw std::runtime_error("Can't create inner file for brotli");
    }

    content.extracted_files.push_back(inner_path);
    content.format = ContainerFormat::Unknown;

    return content;
}

std::filesystem::path BrotliProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions& /*options*/) {
    Logger::log(LogLevel::Debug, "Starting brotli finalization for " + content.original_path.string(), get_name());

    if (content.extracted_files.empty()) {
        throw std::runtime_error("No files to compress for brotli");
    }

    // single file stream
    const auto& inner_path = content.extracted_files.front();
    const auto raw_data = read_file(inner_path);

    const auto output_data = smallest_brotli(raw_data);

    std::filesystem::path output_path = std::filesystem::temp_directory_path() /
        temp_name(content.original_path, "_final", ".br");

    std::ofstream out_file(output_path, std::ios::binary);
    if (!out_file) throw std::runtime_error("Can't open output file: " + output_path.string());

    out_file.write(reinterpret_cast<const char*>(output_data.data()), static_cast<std::streamsize>(output_data.size()));
    out_file.close();

    if (out_file.fail()) {
        throw std::runtime_error("Failed to write brotli output data");
    }

    cleanup_temp_dir(content.temp_dir);

    Logger::log(LogLevel::Debug, "Finished brotli finalization for " + output_path.string(), get_name());
    return output_path;
}

} // namespace chisel