//
// Created by Giuseppe Francione on 26/03/26.
//

#include "../../include/ico_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_utils.hpp"
#include <cstring>
#include <fstream>
#include <vector>
#include <stdexcept>
#include <iomanip>
#include <sstream>
#include <algorithm>
#include <memory>
#include <any>


namespace {

// only PNG entries are extracted: a DIB entry can't shrink without breaking the icon (a 32-bit one keeps its
// alpha in the byte a BMP leaves unused, and Windows reads no compressed icon bitmap), so it goes back as it is
struct IcoEntryMeta {
    bool png = false;
    std::vector<uint8_t> raw_payload; // a DIB entry's original bytes
};

} // namespace

namespace chisel {

std::optional<ExtractedContent> IcoProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "STARTING ICO EXTRACTION FOR " + input_path.string(), get_name());

    ExtractedContent content;
    content.original_path = input_path;
    content.temp_dir = make_temp_dir_for(input_path, "ico");

    // a damaged icon can't be rebuilt entry for entry, so it's left as it is
    const auto damaged = [&](const std::string& why) -> std::optional<ExtractedContent> {
        Logger::log(LogLevel::Warning, "Damaged ICO/CUR (" + why + "), left as is: " + input_path.string(), get_name());
        cleanup_temp_dir(content.temp_dir, get_name());
        return std::nullopt;
    };

    const auto data = read_file(input_path);
    if (data.size() < 6) return damaged("too small");

    const uint16_t reserved = read_le16(data.data());
    const uint16_t type = read_le16(data.data() + 2);
    const uint16_t count = read_le16(data.data() + 4);

    if (reserved != 0 || (type != 1 && type != 2) || count == 0) return damaged("invalid header");
    if (data.size() < 6 + static_cast<std::size_t>(count) * 16) return damaged("truncated directory");

    const uint8_t png_magic[] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    auto metas = std::make_shared<std::vector<IcoEntryMeta>>();

    for (uint16_t i = 0; i < count; ++i) {
        const size_t dir_offset = 6 + i * 16;
        const uint32_t bytes_in_res = read_le32(data.data() + dir_offset + 8);
        const uint32_t image_offset = read_le32(data.data() + dir_offset + 12);

        if (bytes_in_res == 0 || image_offset > data.size() || bytes_in_res > data.size() - image_offset) {
            return damaged("entry " + std::to_string(i) + " lies outside the file");
        }

        const uint8_t* payload = data.data() + image_offset;
        IcoEntryMeta meta;
        meta.png = bytes_in_res > 8 && std::memcmp(payload, png_magic, 8) == 0;
        if (!meta.png) {
            meta.raw_payload.assign(payload, payload + bytes_in_res);
            metas->push_back(std::move(meta));
            continue;
        }

        const std::filesystem::path out_path = content.temp_dir / (format_index(i) + ".png");
        std::ofstream out_file(out_path, std::ios::binary);
        if (!out_file) throw std::runtime_error("CANNOT CREATE FILE: " + out_path.string());
        out_file.write(reinterpret_cast<const char*>(payload), bytes_in_res);
        out_file.close();
        if (out_file.fail()) {
            cleanup_temp_dir(content.temp_dir, get_name());
            throw std::runtime_error("Can't write " + out_path.string());
        }

        content.extracted_files.push_back(out_path);
        metas->push_back(std::move(meta));
    }

    if (content.extracted_files.empty()) {
        Logger::log(LogLevel::Debug, "No PNG entry to optimize in " + input_path.string(), get_name());
        cleanup_temp_dir(content.temp_dir, get_name());
        return std::nullopt;
    }

    content.extras = metas;
    content.format = ContainerFormat::Unknown;
    return content;
}

std::filesystem::path IcoProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions&) {
    Logger::log(LogLevel::Debug, "STARTING ICO FINALIZATION FOR " + content.original_path.string(), get_name());

    const auto orig_data = read_file(content.original_path);
    if (orig_data.size() < 6) throw std::runtime_error("ORIGINAL ICO CORRUPTED");

    const uint16_t count = read_le16(orig_data.data() + 4);

    std::shared_ptr<std::vector<IcoEntryMeta>> metas;
    if (content.extras.has_value()) {
        metas = std::any_cast<std::shared_ptr<std::vector<IcoEntryMeta>>>(content.extras);
    }
    if (!metas || metas->size() != count) {
        throw std::runtime_error("MISSING OR MISMATCHED ICO ENTRY METADATA");
    }
    const auto png_entries = static_cast<std::size_t>(std::ranges::count_if(*metas, [](const IcoEntryMeta& m) { return m.png; }));
    if (png_entries != content.extracted_files.size()) {
        throw std::runtime_error("MISMATCH BETWEEN EXTRACTED FILES AND ICO DIRECTORY");
    }

    std::vector<uint8_t> new_ico;
    new_ico.reserve(orig_data.size()); // max possible size

    // copy 6-byte header
    new_ico.insert(new_ico.end(), orig_data.data(), orig_data.data() + 6);

    // allocate space for new directory entries (16 bytes each)
    const size_t dir_start = new_ico.size();
    new_ico.resize(new_ico.size() + count * 16);

    auto current_offset = static_cast<uint32_t>(new_ico.size());

    std::size_t next_png = 0;
    for (uint16_t i = 0; i < count; ++i) {
        const IcoEntryMeta& meta = (*metas)[i];
        const std::vector<uint8_t> payload = meta.png ? read_file(content.extracted_files[next_png++]) : meta.raw_payload;

        // copy original 16-byte entry to preserve width/height/planes/bpp metadata
        const size_t orig_dir_offset = 6 + i * 16;
        uint8_t entry[16];
        memcpy(entry, orig_data.data() + orig_dir_offset, 16);

        // update size and offset
        write_le32(entry + 8, static_cast<uint32_t>(payload.size()));
        write_le32(entry + 12, current_offset);

        // write updated entry back into new_ico directory space
        memcpy(new_ico.data() + dir_start + i * 16, entry, 16);

        // append payload
        new_ico.insert(new_ico.end(), payload.begin(), payload.end());
        current_offset += static_cast<uint32_t>(payload.size());
    }

    std::filesystem::path output_path = std::filesystem::temp_directory_path() /
        temp_name(content.original_path, "_final");

    std::ofstream out_file(output_path, std::ios::binary);
    if (!out_file) throw std::runtime_error("CANNOT OPEN OUTPUT FILE: " + output_path.string());

    out_file.write(reinterpret_cast<const char*>(new_ico.data()), static_cast<std::streamsize>(new_ico.size()));
    out_file.close();

    if (out_file.fail()) {
        throw std::runtime_error("FAILED TO WRITE ICO OUTPUT DATA");
    }

    cleanup_temp_dir(content.temp_dir, get_name());
    Logger::log(LogLevel::Debug, "FINISHED ICO FINALIZATION", get_name());

    return output_path;
}

} // namespace chisel