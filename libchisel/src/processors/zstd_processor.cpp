//
// Created by Giuseppe Francione on 25/03/26.
//

#include "../../include/zstd_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_utils.hpp"
#include <zstd.h>
#include <fstream>
#include <vector>
#include <stdexcept>


namespace chisel {

// payload of all concatenated frames; nullopt, with zstd's reason in why, when the stream doesn't decode to its end
static std::optional<std::vector<uint8_t>> decode_zstd(const std::vector<uint8_t>& compressed, std::string& why) {
    ZSTD_DStream* dstream = ZSTD_createDStream();
    if (!dstream) throw std::runtime_error("ZSTD_createDStream FAILED");

    size_t const init_result = ZSTD_initDStream(dstream);
    if (ZSTD_isError(init_result)) {
        ZSTD_freeDStream(dstream);
        throw std::runtime_error(std::string("ZSTD_initDStream FAILED: ") + ZSTD_getErrorName(init_result));
    }

    std::vector<uint8_t> decompressed;
    std::vector<uint8_t> out_buf(ZSTD_DStreamOutSize());
    ZSTD_inBuffer in = { .src=compressed.data(), .size=compressed.size(), .pos=0 };

    // nonzero until a frame ends exactly where the input does
    size_t last_result = 1;
    while (in.pos < in.size) {
        ZSTD_outBuffer out = { .dst=out_buf.data(), .size=out_buf.size(), .pos=0 };
        last_result = ZSTD_decompressStream(dstream, &out, &in);
        if (ZSTD_isError(last_result)) {
            why = ZSTD_getErrorName(last_result);
            ZSTD_freeDStream(dstream);
            return std::nullopt;
        }
        decompressed.insert(decompressed.end(), out_buf.data(), out_buf.data() + out.pos);
    }
    ZSTD_freeDStream(dstream);

    if (last_result != 0) {
        why = "stream ends inside a frame";
        return std::nullopt;
    }
    return decompressed;
}

std::optional<ExtractedContent> ZstdProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "STARTING ZSTD EXTRACTION FOR " + input_path.string(), get_name());

    const auto input_data = read_file(input_path);
    std::string why;
    const auto raw_data = decode_zstd(input_data, why);
    if (!raw_data) {
        Logger::log(LogLevel::Warning, "Damaged zstd stream (" + why + "), left as is: " + input_path.string(), get_name());
        return std::nullopt;
    }

    // the temp dir only once there's something to put in it
    ExtractedContent content;
    content.original_path = input_path;
    content.temp_dir = make_temp_dir_for(input_path, "zstd");

    // strip extension to expose inner format
    std::filesystem::path inner_name = input_path.filename();
    if (inner_name.extension() == ".zst") {
        inner_name.replace_extension();
    } else {
        inner_name = short_name(input_path) += ".dec";
    }

    std::filesystem::path inner_path = content.temp_dir / inner_name;

    if (!write_file(inner_path, *raw_data)) {
        cleanup_temp_dir(content.temp_dir, get_name());
        throw std::runtime_error("CANNOT CREATE INNER FILE FOR ZSTD");
    }

    content.extracted_files.push_back(inner_path);
    content.format = ContainerFormat::Unknown;

    return content;
}

std::filesystem::path ZstdProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions&) {
    Logger::log(LogLevel::Debug, "STARTING ZSTD FINALIZATION FOR " + content.original_path.string(), get_name());

    if (content.extracted_files.empty()) {
        throw std::runtime_error("NO FILES TO COMPRESS FOR ZSTD");
    }

    const auto& inner_path = content.extracted_files.front();
    const auto raw_data = read_file(inner_path);

    size_t const max_out_size = ZSTD_compressBound(raw_data.size());
    std::vector<uint8_t> compressed(max_out_size);

    // force extreme compression level 22
    size_t const result = ZSTD_compress(compressed.data(), max_out_size, raw_data.data(), raw_data.size(), 22);

    if (ZSTD_isError(result)) {
        throw std::runtime_error(std::string("ZSTD COMPRESSION FAILED: ") + ZSTD_getErrorName(result));
    }
    compressed.resize(result);

    std::filesystem::path output_path = std::filesystem::temp_directory_path() /
        temp_name(content.original_path, "_final", ".zst");

    std::ofstream out_file(output_path, std::ios::binary);
    if (!out_file) throw std::runtime_error("CANNOT OPEN OUTPUT FILE: " + output_path.string());

    out_file.write(reinterpret_cast<const char*>(compressed.data()), static_cast<std::streamsize>(compressed.size()));
    out_file.close();

    if (out_file.fail()) {
        throw std::runtime_error("FAILED TO WRITE ZSTD OUTPUT DATA");
    }

    cleanup_temp_dir(content.temp_dir, get_name());
    Logger::log(LogLevel::Debug, "FINISHED ZSTD FINALIZATION", get_name());

    return output_path;
}

bool ZstdProcessor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    try {
        const auto data_a = read_file(a);
        const auto data_b = read_file(b);

        std::string why;
        const auto raw_a = decode_zstd(data_a, why);
        const auto raw_b = decode_zstd(data_b, why);
        if (!raw_a || !raw_b) {
            Logger::log(LogLevel::Error, "RAW_EQUAL COMPARISON FAILED, STREAM DOESN'T DECODE: " + why, get_name());
            return false;
        }

        return *raw_a == *raw_b;
    } catch (...) {
        Logger::log(LogLevel::Error, "RAW_EQUAL COMPARISON FAILED DUE TO DECODING ERROR", get_name());
        return false;
    }
}

} // namespace chisel