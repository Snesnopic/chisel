//
// Created by Giuseppe Francione on 24/03/26.
//

#include "../../include/brotli_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "file_utils.hpp"
#include <brotli/decode.h>
#include <brotli/encode.h>
#include <fstream>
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

    const std::size_t max_out_size = BrotliEncoderMaxCompressedSize(raw_data.size());
    std::vector<uint8_t> output_data(max_out_size);
    std::size_t out_size = max_out_size;

    const BROTLI_BOOL ok = BrotliEncoderCompress(
        11,
        24,
        BROTLI_DEFAULT_MODE,
        raw_data.size(),
        raw_data.data(),
        &out_size,
        output_data.data()
    );

    if (!ok) {
        throw std::runtime_error("Brotli compression failed");
    }
    output_data.resize(out_size);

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

bool BrotliProcessor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    try {
        const auto data_a = read_file(a);
        const auto data_b = read_file(b);

        std::string why;
        const auto raw_a = decode_brotli(data_a, why);
        const auto raw_b = decode_brotli(data_b, why);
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