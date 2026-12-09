//
// Created by Giuseppe Francione on 26/03/26.
//

#include "../../include/rdb_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_utils.hpp"
#include <fstream>
#include <iomanip>
#include <sstream>


namespace chisel {


std::optional<ExtractedContent> RdbProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "starting rdb extraction for " + input_path.string(), get_name());

    const auto data = read_file(input_path);
    // the header ends with the 8-byte content size at 0x1C
    if (data.size() < 0x24) return std::nullopt;

    const uint8_t magic[] = { 0x35, 0x33, 0x31, 0x45, 0x39, 0x38, 0x32, 0x30, 0x34, 0x46, 0x38, 0x35, 0x34, 0x32, 0x46, 0x30 };
    for (size_t i = 0; i < 16; i++) {
        if (data[i] != magic[i]) return std::nullopt;
    }

    uint32_t file_num = read_le32(data.data() + 0x10);
    uint64_t index_offset = read_le64(data.data() + 0x14);
    uint64_t content_offset = index_offset + read_le64(data.data() + 0x1C);

    // the index can't start inside the header: a rebuild from it would hold nothing
    if (index_offset < 0x24 || content_offset < index_offset || content_offset > data.size()) {
        Logger::log(LogLevel::Warning, "Damaged RDB (index offsets out of bounds), left as is: " + input_path.string(), get_name());
        return std::nullopt;
    }

    ExtractedContent content;
    content.original_path = input_path;
    content.temp_dir = make_temp_dir_for(input_path, "rdb");
    content.format = ContainerFormat::Unknown;

    size_t p_index = index_offset;

    for (uint32_t i = 0; i < file_num; i++) {
        // skip UTF-16 filename (search for 0x0000)
        while (p_index + 1 < content_offset && (data[p_index] != 0 || data[p_index + 1] != 0)) {
            p_index += 2;
        }
        p_index += 2; // skip the null terminator itself

        if (p_index + 16 > content_offset) break;

        uint64_t file_offset = read_le64(data.data() + p_index); // Absolute offset in file
        uint64_t file_size = read_le64(data.data() + p_index + 8);

        if (file_size > 0 && file_offset <= data.size() && file_size <= data.size() - file_offset) {
            std::filesystem::path inner_path = content.temp_dir / (format_index(i) + ".bin");
            if (!write_file(inner_path, data.data() + file_offset, file_size)) {
                cleanup_temp_dir(content.temp_dir, get_name());
                throw std::runtime_error("Can't write " + inner_path.string());
            }

            content.extracted_files.push_back(inner_path);
        }

        p_index += 16;
    }

    return content;
}

std::filesystem::path RdbProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions&) {
    Logger::log(LogLevel::Debug, "starting rdb finalization for " + content.original_path.string(), get_name());

    const auto orig_data = read_file(content.original_path);
    if (orig_data.size() < 0x24) throw std::runtime_error("RdbProcessor: original file is no longer an RDB");
    uint32_t file_num = read_le32(orig_data.data() + 0x10);
    uint64_t index_offset = read_le64(orig_data.data() + 0x14);
    uint64_t content_offset = index_offset + read_le64(orig_data.data() + 0x1C);
    if (content_offset < index_offset || content_offset > orig_data.size()) {
        throw std::runtime_error("RdbProcessor: rdb offsets out of bounds");
    }

    // copy header and index section
    std::vector<uint8_t> new_rdb;
    new_rdb.insert(new_rdb.end(), orig_data.begin(), orig_data.begin() + static_cast<std::ptrdiff_t>(content_offset));

    size_t p_index = index_offset;
    uint64_t current_write_offset = content_offset;
    size_t extracted_idx = 0;

    for (uint32_t i = 0; i < file_num; i++) {
        while (p_index + 1 < content_offset && (new_rdb[p_index] != 0 || new_rdb[p_index + 1] != 0)) {
            p_index += 2;
        }
        p_index += 2;

        if (p_index + 16 > content_offset) break;

        uint64_t orig_offset = read_le64(new_rdb.data() + p_index);
        uint64_t orig_size = read_le64(new_rdb.data() + p_index + 8);

        // must match prepare_extraction()'s exact skip condition, or the two
        // passes disagree on which index slots were actually extracted and
        // extracted_idx drifts out of sync with content.extracted_files
        const bool was_extracted = orig_size > 0 && orig_offset <= orig_data.size() &&
                                    orig_size <= orig_data.size() - orig_offset;

        if (was_extracted) {
            if (extracted_idx >= content.extracted_files.size()) {
                Logger::log(LogLevel::Error,
                            "rdb: index/extracted-file count mismatch, aborting finalization", get_name());
                cleanup_temp_dir(content.temp_dir, get_name());
                return {};
            }

            const auto opt_payload = read_file(content.extracted_files[extracted_idx++]);

            // update offset and size in the index
            write_le64(new_rdb.data() + p_index, current_write_offset);
            write_le64(new_rdb.data() + p_index + 8, static_cast<uint64_t>(opt_payload.size()));

            // append payload
            new_rdb.insert(new_rdb.end(), opt_payload.begin(), opt_payload.end());
            current_write_offset += opt_payload.size();
        }

        p_index += 16;
    }

    std::filesystem::path output_path = std::filesystem::temp_directory_path() /
        temp_name(content.original_path, "_final", ".rdb");

    const bool written = write_file(output_path, new_rdb);
    cleanup_temp_dir(content.temp_dir, get_name());
    if (!written) {
        std::error_code ec;
        std::filesystem::remove(output_path, ec);
        throw std::runtime_error("Can't write " + output_path.string());
    }
    return output_path;
}

} // namespace chisel
