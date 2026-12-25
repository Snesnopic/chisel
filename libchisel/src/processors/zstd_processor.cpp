//
// Created by Giuseppe Francione on 25/03/26.
//

#include "../../include/zstd_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include "../utils/stream_search.hpp"
// block-level calls: the only ones that take the input in pieces without copying it
#define ZSTD_STATIC_LINKING_ONLY
#define ZSTD_DISABLE_DEPRECATE_WARNINGS
#include <zstd.h>
#include <fstream>
#include <memory>
#include <span>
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

// one frame at level 22, with a look at the stop flag every 8 MB; up to there the bytes are ZSTD_compress's
static std::vector<uint8_t> encode_zstd(const std::vector<uint8_t>& raw) {
    const std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> ctx(ZSTD_createCCtx(), ZSTD_freeCCtx);
    if (!ctx) throw std::runtime_error("ZSTD_createCCtx FAILED");
    const auto checked = [](const std::size_t result) {
        if (ZSTD_isError(result)) throw std::runtime_error(std::string("ZSTD COMPRESSION FAILED: ") + ZSTD_getErrorName(result));
        return result;
    };
    checked(ZSTD_compressBegin_advanced(ctx.get(), nullptr, 0, ZSTD_getParams(22, raw.size(), 0), raw.size()));

    std::vector<uint8_t> out(ZSTD_compressBound(raw.size()));
    std::span<uint8_t> room(out);
    std::span<const uint8_t> left(raw);
    constexpr std::size_t piece = 8 * 1024 * 1024;
    while (left.size() > piece) {
        check_stop();
        room = room.subspan(checked(ZSTD_compressContinue(ctx.get(), room.data(), room.size(), left.data(), piece)));
        left = left.subspan(piece);
    }
    check_stop();
    room = room.subspan(checked(ZSTD_compressEnd(ctx.get(), room.data(), room.size(), left.data(), left.size())));
    out.resize(out.size() - room.size());
    return out;
}

std::filesystem::path ZstdProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions&) {
    Logger::log(LogLevel::Debug, "STARTING ZSTD FINALIZATION FOR " + content.original_path.string(), get_name());

    if (content.extracted_files.empty()) {
        throw std::runtime_error("NO FILES TO COMPRESS FOR ZSTD");
    }

    const auto& inner_path = content.extracted_files.front();
    const auto raw_data = read_file(inner_path);

    // on bigger contents the other settings gain next to nothing
    constexpr std::size_t search_limit = 8 * 1024 * 1024;
    const auto compressed = raw_data.size() <= search_limit ? smallest_zstd_file(raw_data) : encode_zstd(raw_data);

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

} // namespace chisel