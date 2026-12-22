//
// Created by Giuseppe Francione on 25/03/26.
//

#include "../../include/lz4_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#define LZ4F_STATIC_LINKING_ONLY
#include <lz4frame.h>
#include <algorithm>
#include <fstream>
#include <memory>
#include <span>
#include <vector>
#include <stdexcept>

namespace chisel {

// payload of all concatenated frames; nullopt, with lz4's reason in why, when the input doesn't decode to its end
static std::optional<std::vector<uint8_t>> decode_lz4(const std::vector<uint8_t>& compressed, std::string& why) {
    LZ4F_dctx* dctx;
    const LZ4F_errorCode_t err = LZ4F_createDecompressionContext(&dctx, LZ4F_VERSION);
    if (LZ4F_isError(err)) {
        throw std::runtime_error("CANNOT CREATE LZ4 DECOMPRESSION CONTEXT");
    }

    std::vector<uint8_t> decompressed;
    const std::size_t srcSize = compressed.size();
    std::size_t srcPtr = 0;
    
    // Decompress chunk by chunk since output size is unknown
    constexpr std::size_t dstCapacity = 64 * 1024; // 64 KB initial chunk
    std::vector<uint8_t> dstBuf(dstCapacity);

    // nonzero until a frame ends exactly where the input does
    std::size_t ret = 1;
    while (srcPtr < srcSize) {
        std::size_t srcRemaining = srcSize - srcPtr;
        std::size_t dstSize = dstCapacity;

        ret = LZ4F_decompress(dctx, dstBuf.data(), &dstSize, compressed.data() + srcPtr, &srcRemaining, nullptr);

        if (LZ4F_isError(ret)) {
            LZ4F_freeDecompressionContext(dctx);
            if (LZ4F_getErrorCode(ret) == LZ4F_ERROR_allocation_failed) {
                throw std::runtime_error(std::string("LZ4 DECOMPRESSION FAILED: ") + LZ4F_getErrorName(ret));
            }
            why = LZ4F_getErrorName(ret);
            return std::nullopt;
        }
        
        if (dstSize > 0) {
            decompressed.insert(decompressed.end(), dstBuf.begin(), dstBuf.begin() + static_cast<std::ptrdiff_t>(dstSize));
        }
        srcPtr += srcRemaining;

        // ret == 0 means the current frame is done; the same dctx can decode
        // a concatenated next frame directly, so only stop once input is exhausted
    }
    
    LZ4F_freeDecompressionContext(dctx);

    if (ret != 0) {
        why = "stream ends inside a frame";
        return std::nullopt;
    }
    return decompressed;
}

std::optional<ExtractedContent> Lz4Processor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "STARTING LZ4 EXTRACTION FOR " + input_path.string(), get_name());

    const auto input_data = read_file(input_path);
    std::string why;
    const auto raw_data = decode_lz4(input_data, why);
    if (!raw_data) {
        Logger::log(LogLevel::Warning, "Damaged lz4 stream (" + why + "), left as is: " + input_path.string(), get_name());
        return std::nullopt;
    }

    // the temp dir only once there's something to put in it
    ExtractedContent content;
    content.original_path = input_path;
    content.temp_dir = make_temp_dir_for(input_path, "lz4");

    // strip extension to expose inner format
    std::filesystem::path inner_name = input_path.filename();
    if (inner_name.extension() == ".lz4") {
        inner_name.replace_extension();
    } else {
        inner_name = short_name(input_path) += ".dec";
    }

    std::filesystem::path inner_path = content.temp_dir / inner_name;

    if (!write_file(inner_path, *raw_data)) {
        cleanup_temp_dir(content.temp_dir, get_name());
        throw std::runtime_error("CANNOT CREATE INNER FILE FOR LZ4");
    }

    content.extracted_files.push_back(inner_path);
    content.format = ContainerFormat::Unknown;

    return content;
}

// what LZ4F_compressFrame writes, with a look at the stop flag every 4 MB
static std::vector<uint8_t> encode_lz4(const std::vector<uint8_t>& raw, LZ4F_preferences_t prefs) {
    const auto checked = [](const std::size_t result) {
        if (LZ4F_isError(result)) throw std::runtime_error(std::string("LZ4 COMPRESSION FAILED: ") + LZ4F_getErrorName(result));
        return result;
    };
    LZ4F_cctx* created = nullptr;
    checked(LZ4F_createCompressionContext(&created, LZ4F_VERSION));
    const std::unique_ptr<LZ4F_cctx, decltype(&LZ4F_freeCompressionContext)> ctx(created, LZ4F_freeCompressionContext);
    prefs.autoFlush = 1;
    if (raw.size() <= LZ4F_getBlockSize(prefs.frameInfo.blockSizeID)) prefs.frameInfo.blockMode = LZ4F_blockIndependent;
    LZ4F_compressOptions_t options{};
    options.stableSrc = 1;

    std::vector<uint8_t> out(LZ4F_compressFrameBound(raw.size(), &prefs));
    std::span<uint8_t> room(out);
    room = room.subspan(checked(LZ4F_compressBegin(ctx.get(), room.data(), room.size(), &prefs)));
    // whole blocks, whatever their size, so the pieces don't change the output
    for (std::span<const uint8_t> left(raw); !left.empty();) {
        check_stop();
        const std::size_t piece = std::min<std::size_t>(left.size(), 4 * 1024 * 1024);
        room = room.subspan(checked(LZ4F_compressUpdate(ctx.get(), room.data(), room.size(), left.data(), piece, &options)));
        left = left.subspan(piece);
    }
    room = room.subspan(checked(LZ4F_compressEnd(ctx.get(), room.data(), room.size(), &options)));
    out.resize(out.size() - room.size());
    return out;
}

std::filesystem::path Lz4Processor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) {
    Logger::log(LogLevel::Debug, "STARTING LZ4 FINALIZATION FOR " + content.original_path.string(), get_name());

    if (content.extracted_files.empty()) {
        throw std::runtime_error("NO FILES TO COMPRESS FOR LZ4");
    }

    const auto& inner_path = content.extracted_files.front();
    const auto raw_data = read_file(inner_path);

    LZ4F_preferences_t prefs = LZ4F_INIT_PREFERENCES;
    prefs.compressionLevel = 12; // LZ4HC maximum level
    if (!options.preserve_metadata) {
        prefs.frameInfo.contentChecksumFlag = LZ4F_noContentChecksum;
        prefs.frameInfo.blockChecksumFlag = LZ4F_noBlockChecksum;
    }

    const auto compressed = encode_lz4(raw_data, prefs);

    std::filesystem::path output_path = std::filesystem::temp_directory_path() /
        temp_name(content.original_path, "_final", ".lz4");

    std::ofstream out_file(output_path, std::ios::binary);
    if (!out_file) throw std::runtime_error("CANNOT OPEN OUTPUT FILE: " + output_path.string());

    out_file.write(reinterpret_cast<const char*>(compressed.data()), static_cast<std::streamsize>(compressed.size()));
    out_file.close();

    if (out_file.fail()) {
        throw std::runtime_error("FAILED TO WRITE LZ4 OUTPUT DATA");
    }

    cleanup_temp_dir(content.temp_dir, get_name());
    Logger::log(LogLevel::Debug, "FINISHED LZ4 FINALIZATION", get_name());

    return output_path;
}

} // namespace chisel
