//
// Created by Giuseppe Francione on 23/03/26.
//

#include "../../include/woff2_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include "../utils/stream_search.hpp"
#include <woff2/decode.h>
#include <woff2/encode.h>
#include <woff2/output.h>
#include <brotli/decode.h>
#include <algorithm>
#include <array>
#include <fstream>
#include <optional>
#include <span>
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

// where the font data's brotli stream begins: after the header, the table directory and, in a collection, the fonts
static std::optional<size_t> font_stream_start(const std::span<const uint8_t> font) {
    size_t at = 48;
    bool good = font.size() >= at;
    auto byte = [&]() -> uint8_t {
        if (at >= font.size()) good = false;
        return good ? font[at++] : 0;
    };
    auto skip_base128 = [&] {
        for (int i = 0; i < 5 && (byte() & 0x80) != 0; ++i) {}
    };
    auto short255 = [&]() -> unsigned {
        const unsigned code = byte();
        if (code == 253) {
            const unsigned high = byte();
            return high << 8 | byte();
        }
        return code == 255 ? 253u + byte() : code == 254 ? 506u + byte() : code;
    };
    if (!good) return std::nullopt;
    for (int left = font[12] << 8 | font[13]; left > 0 && good; --left) {
        const uint8_t flags = byte();
        const unsigned tag = flags & 63, transform = flags >> 6;
        if (tag == 63) at += 4;
        skip_base128();
        // glyf and loca are transformed at 0, the other tables at anything else
        const bool outlines = tag == 10 || tag == 11;
        if (outlines ? transform != 3 : transform != 0) skip_base128();
    }
    if (good && read_be32(font.data() + 4) == 0x74746366) {
        at += 4;
        for (unsigned fonts = short255(); fonts > 0 && good; --fonts) {
            unsigned tables = short255();
            at += 4;
            for (; tables > 0 && good; --tables) short255();
        }
    }
    return good && at <= font.size() ? std::optional(at) : std::nullopt;
}

static std::optional<std::vector<uint8_t>> font_stream(const std::span<const uint8_t> font) {
    const auto start = font_stream_start(font);
    if (!start || read_be32(font.data() + 20) > font.size() - *start) return std::nullopt;
    std::string why;
    return decode_brotli_stream(font.subspan(*start, read_be32(font.data() + 20)), why);
}

// the same tables and the same extra blocks with smaller brotli streams, raw being what font_stream gives
static std::vector<uint8_t> with_smaller_streams(const std::span<const uint8_t> font, const std::vector<uint8_t>& raw, const bool preserve_metadata) {
    const size_t start = *font_stream_start(font), packed = read_be32(font.data() + 20);
    std::vector<uint8_t> out(font.begin(), font.begin() + static_cast<std::ptrdiff_t>(start));
    auto append = [&](const std::span<const uint8_t> old, const std::vector<uint8_t>& content) {
        const auto fresh = smallest_brotli(content);
        const auto small = fresh.size() < old.size() ? std::span<const uint8_t>(fresh) : old;
        out.insert(out.end(), small.begin(), small.end());
        return static_cast<uint32_t>(small.size());
    };
    // on its own line: append moves out's bytes
    const uint32_t font_length = append(font.subspan(start, packed), raw);
    write_be32(&out[20], font_length);
    out.resize((out.size() + 3) / 4 * 4);
    // metadata and private data: offset and length of each, and the metadata's unpacked size
    const std::array<uint32_t, 5> extra = {read_be32(font.data() + 28), read_be32(font.data() + 32), read_be32(font.data() + 36),
                                           read_be32(font.data() + 40), read_be32(font.data() + 44)};
    std::fill_n(&out[28], 20, uint8_t{0});
    auto block = [&](const uint32_t offset, const uint32_t length) {
        const bool there = preserve_metadata && length != 0 && offset <= font.size() && length <= font.size() - offset;
        return there ? font.subspan(offset, length) : std::span<const uint8_t>();
    };
    if (const auto metadata = block(extra[0], extra[1]); !metadata.empty()) {
        std::string why;
        const auto text = decode_brotli_stream(metadata, why);
        write_be32(&out[28], static_cast<uint32_t>(out.size()));
        write_be32(&out[36], extra[2]);
        if (text) {
            const uint32_t length = append(metadata, *text);
            write_be32(&out[32], length);
        } else {
            write_be32(&out[32], extra[1]);
            out.insert(out.end(), metadata.begin(), metadata.end());
        }
    }
    if (const auto own = block(extra[3], extra[4]); !own.empty()) {
        out.resize((out.size() + 3) / 4 * 4);
        write_be32(&out[40], static_cast<uint32_t>(out.size()));
        write_be32(&out[44], extra[4]);
        out.insert(out.end(), own.begin(), own.end());
    }
    write_be32(&out[8], static_cast<uint32_t>(out.size()));
    return out;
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

    const auto raw = font_stream(input_data);
    std::vector<uint8_t> output_data = input_data;
    if (raw) output_data = with_smaller_streams(input_data, *raw, options.preserve_metadata);

    // the library's own tables may pack better, but it drops private data, and some fonts don't come back the same
    if (!options.preserve_metadata || !raw || read_be32(input_data.data() + 44) == 0) {
        woff2::WOFF2Params params;
        params.brotli_quality = 11;
        if (options.preserve_metadata) {
            params.extended_metadata = extract_extended_metadata(input_data);
        }
        size_t size = woff2::MaxWOFF2CompressedSize(ttf_data.data(), ttf_data.size(), params.extended_metadata);
        std::vector<uint8_t> rebuilt(size);
        if (woff2::ConvertTTFToWOFF2(ttf_data.data(), ttf_data.size(), rebuilt.data(), &size, params)) {
            rebuilt.resize(size);
            const auto other = font_stream(rebuilt);
            if (other && other != raw && decode_to_ttf(rebuilt) == ttf_data) {
                rebuilt = with_smaller_streams(rebuilt, *other, options.preserve_metadata);
                if (!raw || rebuilt.size() < output_data.size()) output_data = std::move(rebuilt);
            }
        } else if (!raw) {
            throw std::runtime_error("Encoding TTF to WOFF2 failed");
        }
    }

    if (!write_file(output, output_data.data(), output_data.size())) {
        throw std::runtime_error("Cannot write output file: " + output.string());
    }

    Logger::log(LogLevel::Debug, "Finished WOFF2 recompression for " + output.string(), get_name());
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