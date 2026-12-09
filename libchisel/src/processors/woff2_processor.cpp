//
// Created by Giuseppe Francione on 23/03/26.
//

#include "../../include/woff2_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include <woff2/decode.h>
#include <woff2/encode.h>
#include <woff2/output.h>
#include <brotli/decode.h>
#include <fstream>
#include <string>
#include <vector>
#include <stdexcept>


namespace chisel {

// a file the woff2 decoder rejects: left as it is with a warning
class DamagedWoff2 final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// decode woff2 container to raw ttf payload
static std::vector<uint8_t> decode_to_ttf(const std::vector<uint8_t>& woff2_data) {
    const size_t ttf_size = woff2::ComputeWOFF2FinalSize(woff2_data.data(), woff2_data.size());
    if (ttf_size == 0) {
        throw DamagedWoff2("invalid header");
    }
    // the header's size isn't checked against the data: grow with what decodes, as woff2_decompress does
    std::string ttf;
    woff2::WOFF2StringOut out(&ttf);
    out.SetMaxSize(ttf_size);
    if (!woff2::ConvertWOFF2ToTTF(woff2_data.data(), woff2_data.size(), &out)) {
        throw DamagedWoff2("font data doesn't decode");
    }
    return std::vector<uint8_t>(ttf.begin(), ttf.begin() + static_cast<std::ptrdiff_t>(out.Size()));
}

// extracts the WOFF2 extended metadata block (WOFF-spec XML: license/credits/description),
// which ConvertWOFF2ToTTF has no way to expose since it only outputs sfnt table data
static std::string extract_extended_metadata(const std::vector<uint8_t>& woff2_data) {
    if (woff2_data.size() < 48) return "";

    const uint32_t meta_offset = read_be32(woff2_data.data() + 28);
    const uint32_t meta_length = read_be32(woff2_data.data() + 32);
    const uint32_t meta_length_orig = read_be32(woff2_data.data() + 36);

    if (meta_offset == 0 || meta_length == 0 ||
        static_cast<uint64_t>(meta_offset) + meta_length > woff2_data.size()) {
        return "";
    }

    std::string result(meta_length_orig, '\0');
    size_t decoded_size = meta_length_orig;
    const auto status = BrotliDecoderDecompress(
        meta_length, woff2_data.data() + meta_offset,
        &decoded_size, reinterpret_cast<uint8_t*>(result.data()));

    if (status != BROTLI_DECODER_RESULT_SUCCESS || decoded_size != meta_length_orig) {
        return "";
    }
    return result;
}

void Woff2Processor::recompress(const std::filesystem::path& input,
                                const std::filesystem::path& output,
                                const ProcessingOptions& options) {
    Logger::log(LogLevel::Debug, "Starting WOFF2 recompression for " + input.string(), get_name());

    const auto input_data = chisel::read_file(input);
    std::vector<uint8_t> ttf_data;
    try {
        ttf_data = decode_to_ttf(input_data);
    } catch (const DamagedWoff2& e) {
        Logger::log(LogLevel::Warning, "Damaged WOFF2 (" + std::string(e.what()) + "), left as is: " + input.string(), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    }

    // force highest brotli dictionary quality
    woff2::WOFF2Params params;
    params.brotli_quality = 11;
    if (options.preserve_metadata) {
        params.extended_metadata = extract_extended_metadata(input_data);
    }

    size_t max_woff2_size = woff2::MaxWOFF2CompressedSize(
        ttf_data.data(), ttf_data.size(), params.extended_metadata);
    std::vector<uint8_t> output_data(max_woff2_size);

    if (!woff2::ConvertTTFToWOFF2(ttf_data.data(), ttf_data.size(),
                                  output_data.data(), &max_woff2_size, params)) {
        throw std::runtime_error("Encoding TTF to WOFF2 failed");
    }
    output_data.resize(max_woff2_size);

    if (!write_file(output, output_data.data(), output_data.size())) {
        throw std::runtime_error("Cannot write output file: " + output.string());
    }

    Logger::log(LogLevel::Debug, "Finished WOFF2 recompression for " + output.string(), get_name());
}

std::string Woff2Processor::get_raw_checksum(const std::filesystem::path& /*file_path*/) const {
    return "";
}

bool Woff2Processor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    try {
        const auto data_a = chisel::read_file(a);
        const auto data_b = chisel::read_file(b);

        const auto ttf_a = decode_to_ttf(data_a);
        const auto ttf_b = decode_to_ttf(data_b);

        return ttf_a == ttf_b;
    } catch (...) {
        Logger::log(LogLevel::Error, "raw_equal comparison failed due to decoding error", get_name());
        return false;
    }
}

} // namespace chisel