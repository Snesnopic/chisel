//
// Created by Giuseppe Francione on 25/03/26.
//

#include "../../include/bzip2_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_utils.hpp"
#include <bzlib.h>
#include <algorithm>
#include <fstream>
#include <limits>
#include <vector>
#include <stdexcept>


namespace chisel {

// payload of all concatenated streams; nullopt, with the reason in why, when the input doesn't decode to its end
// (bzlib has no concatenation flag: BZ2_bzDecompress only ever handles one stream,
// so the caller must re-init after BZ_STREAM_END while input remains, same as bzip2/bunzip2 itself)
static std::optional<std::vector<uint8_t>> decode_bzip2(const std::vector<uint8_t>& compressed, std::string& why) {
    std::vector<uint8_t> decompressed;
    constexpr std::size_t chunk_size = 65536;
    std::vector<uint8_t> out_buf(chunk_size);

    std::size_t pos = 0;
    while (pos < compressed.size()) {
        bz_stream strm{};
        int ret = BZ2_bzDecompressInit(&strm, 0, 0);
        if (ret != BZ_OK) throw std::runtime_error("FAILED TO INIT BZIP2 DECODER");
        const bool first_stream = pos == 0;

        do {
            // bzlib takes at most UINT_MAX bytes a call, as char* instead of uint8_t*
            const auto given = static_cast<unsigned int>(
                std::min<std::size_t>(compressed.size() - pos, std::numeric_limits<unsigned int>::max()));
            strm.next_in = reinterpret_cast<char*>(const_cast<uint8_t*>(compressed.data() + pos));
            strm.avail_in = given;
            strm.next_out = reinterpret_cast<char*>(out_buf.data());
            strm.avail_out = static_cast<unsigned int>(out_buf.size());

            ret = BZ2_bzDecompress(&strm);
            pos += given - strm.avail_in;
            if (ret == BZ_DATA_ERROR || ret == BZ_DATA_ERROR_MAGIC) {
                BZ2_bzDecompressEnd(&strm);
                why = ret == BZ_DATA_ERROR ? "corrupt data" : first_stream ? "not a bzip2 stream" : "data after the last stream";
                return std::nullopt;
            }
            if (ret != BZ_OK && ret != BZ_STREAM_END) {
                BZ2_bzDecompressEnd(&strm);
                throw std::runtime_error("BZIP2 DECOMPRESSION FAILED: " + std::to_string(ret));
            }

            const std::size_t written = out_buf.size() - strm.avail_out;
            if (written > 0) {
                decompressed.insert(decompressed.end(), out_buf.data(), out_buf.data() + written);
            }

            // waiting for input with room left for output, as bzip2 itself tells an unexpected end of file
            if (ret == BZ_OK && pos == compressed.size() && strm.avail_out > 0) {
                BZ2_bzDecompressEnd(&strm);
                why = "stream ends early";
                return std::nullopt;
            }
        } while (ret != BZ_STREAM_END);

        BZ2_bzDecompressEnd(&strm);
    }

    return decompressed;
}

std::optional<ExtractedContent> Bzip2Processor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "STARTING BZIP2 EXTRACTION FOR " + input_path.string(), get_name());

    const auto input_data = read_file(input_path);
    std::string why;
    const auto raw_data = decode_bzip2(input_data, why);
    if (!raw_data) {
        Logger::log(LogLevel::Warning, "Damaged bzip2 stream (" + why + "), left as is: " + input_path.string(), get_name());
        return std::nullopt;
    }

    // the temp dir only once there's something to put in it
    ExtractedContent content;
    content.original_path = input_path;
    content.temp_dir = make_temp_dir_for(input_path, "bzip2");

    // strip extension to expose inner format
    std::filesystem::path inner_name = input_path.filename();
    if (inner_name.extension() == ".bz2") {
        inner_name.replace_extension();
    } else {
        inner_name = short_name(input_path) += ".dec";
    }

    std::filesystem::path inner_path = content.temp_dir / inner_name;

    if (!write_file(inner_path, *raw_data)) {
        cleanup_temp_dir(content.temp_dir, get_name());
        throw std::runtime_error("CANNOT CREATE INNER FILE FOR BZIP2");
    }

    content.extracted_files.push_back(inner_path);
    content.format = ContainerFormat::Unknown;

    return content;
}

std::filesystem::path Bzip2Processor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions&) {
    Logger::log(LogLevel::Debug, "STARTING BZIP2 FINALIZATION FOR " + content.original_path.string(), get_name());

    if (content.extracted_files.empty()) {
        throw std::runtime_error("NO FILES TO COMPRESS FOR BZIP2");
    }

    const auto& inner_path = content.extracted_files.front();
    const auto raw_data = read_file(inner_path);

    bz_stream strm{};
    // blocksize100k = 9 (max compression), verbosity = 0, workfactor = 0 (default)
    int ret = BZ2_bzCompressInit(&strm, 9, 0, 0);
    if (ret != BZ_OK) throw std::runtime_error("FAILED TO INIT BZIP2 ENCODER");

    std::vector<uint8_t> compressed;
    constexpr std::size_t chunk_size = 65536;
    std::vector<uint8_t> out_buf(chunk_size);

    constexpr std::size_t max_in = std::numeric_limits<unsigned int>::max();
    std::size_t pos = 0;
    do {
        // bzlib takes at most UINT_MAX bytes a call; only the last stretch finishes, and its size can't change once it does
        const std::size_t left = raw_data.size() - pos;
        const auto given = static_cast<unsigned int>(std::min(left, max_in));
        strm.next_in = reinterpret_cast<char*>(const_cast<uint8_t*>(raw_data.data() + pos));
        strm.avail_in = given;
        strm.next_out = reinterpret_cast<char*>(out_buf.data());
        strm.avail_out = static_cast<unsigned int>(out_buf.size());

        ret = BZ2_bzCompress(&strm, left > max_in ? BZ_RUN : BZ_FINISH);
        pos += given - strm.avail_in;
        if (ret != BZ_RUN_OK && ret != BZ_FINISH_OK && ret != BZ_STREAM_END) {
            BZ2_bzCompressEnd(&strm);
            throw std::runtime_error("BZIP2 COMPRESSION FAILED");
        }

        std::size_t written = out_buf.size() - strm.avail_out;
        if (written > 0) {
            compressed.insert(compressed.end(), out_buf.data(), out_buf.data() + written);
        }
    } while (ret != BZ_STREAM_END);

    BZ2_bzCompressEnd(&strm);

    std::filesystem::path output_path = std::filesystem::temp_directory_path() /
        temp_name(content.original_path, "_final", ".bz2");

    std::ofstream out_file(output_path, std::ios::binary);
    if (!out_file) throw std::runtime_error("CANNOT OPEN OUTPUT FILE: " + output_path.string());

    out_file.write(reinterpret_cast<const char*>(compressed.data()), static_cast<std::streamsize>(compressed.size()));
    out_file.close();

    if (out_file.fail()) {
        throw std::runtime_error("FAILED TO WRITE BZIP2 OUTPUT DATA");
    }

    cleanup_temp_dir(content.temp_dir, get_name());
    Logger::log(LogLevel::Debug, "FINISHED BZIP2 FINALIZATION", get_name());

    return output_path;
}

bool Bzip2Processor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    try {
        const auto data_a = read_file(a);
        const auto data_b = read_file(b);

        std::string why;
        const auto raw_a = decode_bzip2(data_a, why);
        const auto raw_b = decode_bzip2(data_b, why);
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