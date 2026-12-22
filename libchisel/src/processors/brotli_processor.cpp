//
// Created by Giuseppe Francione on 24/03/26.
//

#include "../../include/brotli_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "file_utils.hpp"
#include "thread_pool.hpp"
#include <brotli/decode.h>
#include <brotli/encode.h>
#include <algorithm>
#include <fstream>
#include <memory>
#include <vector>
#include <stdexcept>


namespace chisel {

// payload of the stream; nullopt, with the reason in why, when the input doesn't decode to its end
static std::optional<std::vector<uint8_t>> decode_brotli(const std::vector<uint8_t>& compressed, std::string& why) {
    BrotliDecoderState* state = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
    if (!state) throw std::runtime_error("Failed to create brotli decoder");

    std::vector<uint8_t> decompressed;
    std::size_t available_in = compressed.size();
    const uint8_t* next_in = compressed.data();

    constexpr std::size_t chunk_size = 65536;
    std::vector<uint8_t> chunk(chunk_size);

    BrotliDecoderResult result;
    do {
        std::size_t available_out = chunk_size;
        uint8_t* next_out = chunk.data();

        result = BrotliDecoderDecompressStream(
            state, &available_in, &next_in, &available_out, &next_out, nullptr);

        if (result == BROTLI_DECODER_RESULT_ERROR) {
            const BrotliDecoderErrorCode code = BrotliDecoderGetErrorCode(state);
            BrotliDecoderDestroyInstance(state);
            // invalid arguments, failed allocations and unreachable states are chisel's, the rest the stream's
            if (code <= BROTLI_DECODER_ERROR_INVALID_ARGUMENTS) {
                throw std::runtime_error(std::string("Brotli decompression failed: ") + BrotliDecoderErrorString(code));
            }
            why = BrotliDecoderErrorString(code);
            return std::nullopt;
        }

        const std::size_t written = chunk_size - available_out;
        if (written > 0) {
            decompressed.insert(decompressed.end(), chunk.data(), chunk.data() + written);
        }
    } while (result == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT);

    // NEEDS_MORE_INPUT here means the stream is truncated (no more input will ever come);
    // leftover available_in after SUCCESS means trailing garbage after the end of the stream.
    // Brotli has no concatenation support, so both cases indicate a corrupt/malformed file.
    const bool truncated = (result == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT);
    const bool trailing_garbage = (result == BROTLI_DECODER_RESULT_SUCCESS && available_in > 0);
    BrotliDecoderDestroyInstance(state);

    if (truncated || trailing_garbage) {
        why = truncated ? "stream ends early" : "data after the end of the stream";
        return std::nullopt;
    }
    return decompressed;
}

// what BrotliEncoderCompress writes, with a look at the stop flag between pieces
static std::vector<uint8_t> encode_brotli(const std::vector<uint8_t>& raw) {
    if (raw.empty()) return {6};
    const std::unique_ptr<BrotliEncoderState, decltype(&BrotliEncoderDestroyInstance)> state(
        BrotliEncoderCreateInstance(nullptr, nullptr, nullptr), BrotliEncoderDestroyInstance);
    if (!state) throw std::runtime_error("Failed to create brotli encoder");
    BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_QUALITY, 11);
    BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_LGWIN, 24);
    BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_MODE, BROTLI_DEFAULT_MODE);
    BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_SIZE_HINT, static_cast<uint32_t>(raw.size()));

    std::vector<uint8_t> out(BrotliEncoderMaxCompressedSize(raw.size()));
    std::size_t available_out = out.size();
    uint8_t* next_out = out.data();
    const uint8_t* next_in = raw.data();
    std::size_t left = raw.size();
    do {
        check_stop();
        // the encoder works on 256 KB blocks, so the pieces don't change its output
        std::size_t piece = std::min<std::size_t>(left, 256 * 1024);
        left -= piece;
        const auto op = left == 0 ? BROTLI_OPERATION_FINISH : BROTLI_OPERATION_PROCESS;
        if (!BrotliEncoderCompressStream(state.get(), op, &piece, &next_in, &available_out, &next_out, nullptr) || piece != 0) {
            throw std::runtime_error("Brotli compression failed");
        }
    } while (left > 0);
    if (!BrotliEncoderIsFinished(state.get())) throw std::runtime_error("Brotli compression failed");
    out.resize(out.size() - available_out);
    return out;
}

std::optional<ExtractedContent> BrotliProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "Starting brotli extraction for " + input_path.string(), get_name());

    const auto input_data = read_file(input_path);
    std::string why;
    const auto raw_data = decode_brotli(input_data, why);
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

    const auto output_data = encode_brotli(raw_data);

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