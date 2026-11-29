//
// Created by Giuseppe Francione on 24/03/26.
//

#include "../../include/lzma_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_utils.hpp"
#include "lzma.h"
#include <fstream>
#include <vector>
#include <stdexcept>


namespace chisel {

// payload of all concatenated streams; nullopt, with the reason in why, when the input doesn't decode to its end
static std::optional<std::vector<uint8_t>> decode_lzma(const std::vector<uint8_t>& compressed, std::string& why) {
    lzma_stream strm = LZMA_STREAM_INIT;
    // auto_decoder handles both .xz and legacy .lzma; LZMA_CONCATENATED is required
    // to decode .xz files made of multiple concatenated streams (a standard, spec-mandated technique)
    lzma_ret ret = lzma_auto_decoder(&strm, UINT64_MAX, LZMA_CONCATENATED);
    if (ret != LZMA_OK) throw std::runtime_error("failed to init lzma decoder");

    std::vector<uint8_t> decompressed;
    constexpr std::size_t chunk_size = 65536;
    std::vector<uint8_t> out_buf(chunk_size);

    strm.next_in = compressed.data();
    strm.avail_in = compressed.size();

    do {
        strm.next_out = out_buf.data();
        strm.avail_out = out_buf.size();

        ret = lzma_code(&strm, LZMA_FINISH);
        if (ret == LZMA_FORMAT_ERROR || ret == LZMA_OPTIONS_ERROR || ret == LZMA_DATA_ERROR || ret == LZMA_BUF_ERROR) {
            lzma_end(&strm);
            why = ret == LZMA_FORMAT_ERROR ? "not an xz or lzma stream" :
                  ret == LZMA_OPTIONS_ERROR ? "unsupported options" :
                  ret == LZMA_DATA_ERROR ? "corrupt data" : "stream ends early";
            return std::nullopt;
        }
        if (ret != LZMA_OK && ret != LZMA_STREAM_END) {
            lzma_end(&strm);
            throw std::runtime_error("lzma decompression failed: " + std::to_string(ret));
        }

        const std::size_t written = out_buf.size() - strm.avail_out;
        if (written > 0) {
            decompressed.insert(decompressed.end(), out_buf.data(), out_buf.data() + written);
        }
    } while (ret != LZMA_STREAM_END);

    lzma_end(&strm);
    return decompressed;
}

std::optional<ExtractedContent> LzmaProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "starting lzma extraction for " + input_path.string(), get_name());

    const auto input_data = read_file(input_path);
    std::string why;
    const auto raw_data = decode_lzma(input_data, why);
    if (!raw_data) {
        Logger::log(LogLevel::Warning, "Damaged xz/lzma stream (" + why + "), left as is: " + input_path.string(), get_name());
        return std::nullopt;
    }

    // the temp dir only once there's something to put in it
    ExtractedContent content;
    content.original_path = input_path;
    content.temp_dir = make_temp_dir_for(input_path, "lzma");

    // strip extension to expose inner format
    std::filesystem::path inner_name = input_path.filename();
    if (inner_name.extension() == ".xz" || inner_name.extension() == ".lzma") {
        inner_name.replace_extension();
    } else {
        inner_name = short_name(input_path) += ".dec";
    }

    std::filesystem::path inner_path = content.temp_dir / inner_name;

    if (!write_file(inner_path, *raw_data)) {
        cleanup_temp_dir(content.temp_dir, get_name());
        throw std::runtime_error("cannot create inner file for lzma");
    }

    content.extracted_files.push_back(inner_path);
    content.format = ContainerFormat::Unknown;

    return content;
}

std::filesystem::path LzmaProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions&) {
    Logger::log(LogLevel::Debug, "starting lzma finalization for " + content.original_path.string(), get_name());

    if (content.extracted_files.empty()) {
        throw std::runtime_error("no files to compress for lzma");
    }

    const auto& inner_path = content.extracted_files.front();
    const auto raw_data = read_file(inner_path);

    lzma_stream strm = LZMA_STREAM_INIT;
    lzma_ret ret;

    // use appropriate encoder based on original extension
    bool is_legacy = content.original_path.extension().string() == ".lzma";
    if (is_legacy) {
        lzma_options_lzma opt;
        lzma_lzma_preset(&opt, 9 | LZMA_PRESET_EXTREME);
        ret = lzma_alone_encoder(&strm, &opt);
    } else {
        ret = lzma_easy_encoder(&strm, 9 | LZMA_PRESET_EXTREME, LZMA_CHECK_CRC64);
    }

    if (ret != LZMA_OK) throw std::runtime_error("failed to init lzma encoder");

    std::vector<uint8_t> compressed;
    constexpr std::size_t chunk_size = 65536;
    std::vector<uint8_t> out_buf(chunk_size);

    strm.next_in = raw_data.data();
    strm.avail_in = raw_data.size();

    do {
        strm.next_out = out_buf.data();
        strm.avail_out = out_buf.size();

        ret = lzma_code(&strm, LZMA_FINISH);
        if (ret != LZMA_OK && ret != LZMA_STREAM_END) {
            lzma_end(&strm);
            throw std::runtime_error("lzma compression failed");
        }

        std::size_t written = out_buf.size() - strm.avail_out;
        if (written > 0) {
            compressed.insert(compressed.end(), out_buf.data(), out_buf.data() + written);
        }
    } while (strm.avail_out == 0);

    lzma_end(&strm);

    std::filesystem::path output_path = std::filesystem::temp_directory_path() /
        temp_name(content.original_path, "_final");

    std::ofstream out_file(output_path, std::ios::binary);
    if (!out_file) throw std::runtime_error("cannot open output file: " + output_path.string());

    out_file.write(reinterpret_cast<const char*>(compressed.data()), compressed.size());
    out_file.close();

    if (out_file.fail()) {
        throw std::runtime_error("failed to write lzma output data");
    }

    cleanup_temp_dir(content.temp_dir);
    Logger::log(LogLevel::Debug, "finished lzma finalization", get_name());

    return output_path;
}

bool LzmaProcessor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    try {
        const auto data_a = read_file(a);
        const auto data_b = read_file(b);

        std::string why;
        const auto raw_a = decode_lzma(data_a, why);
        const auto raw_b = decode_lzma(data_b, why);
        if (!raw_a || !raw_b) {
            Logger::log(LogLevel::Error, "raw_equal comparison failed, stream doesn't decode: " + why, get_name());
            return false;
        }

        return *raw_a == *raw_b;
    } catch (...) {
        Logger::log(LogLevel::Error, "raw_equal comparison failed due to decoding error", get_name());
        return false;
    }
}

} // namespace chisel
