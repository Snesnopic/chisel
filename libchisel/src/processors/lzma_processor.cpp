//
// Created by Giuseppe Francione on 24/03/26.
//

#include "../../include/lzma_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include "lzma.h"
#include <algorithm>
#include <array>
#include <fstream>
#include <functional>
#include <span>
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

namespace {

// ARM64 needs xz 5.4 to decode, so it comes last and loses ties; RISC-V (5.6) only when the input used it
constexpr std::array<lzma_vli, 7> kBcjFilters = {
    LZMA_FILTER_X86,  LZMA_FILTER_ARM,  LZMA_FILTER_ARMTHUMB, LZMA_FILTER_POWERPC,
    LZMA_FILTER_IA64, LZMA_FILTER_SPARC, LZMA_FILTER_ARM64};

// what the original was made with: .xz or legacy .lzma, its check, the filters of its first block
struct Source {
    bool xz = false;
    lzma_check check = LZMA_CHECK_CRC64;
    std::array<lzma_filter, LZMA_FILTERS_MAX + 1> filters{};
    std::size_t before_lzma2 = 0;
    bool decoded = false;

    Source() { filters.fill({LZMA_VLI_UNKNOWN, nullptr}); }
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;
    ~Source() { if (decoded) lzma_filters_free(filters.data(), nullptr); }
};

void read_source(const std::filesystem::path& path, Source& s) {
    std::array<uint8_t, LZMA_STREAM_HEADER_SIZE + LZMA_BLOCK_HEADER_SIZE_MAX> head{};
    std::ifstream in(path, std::ios::binary);
    in.read(reinterpret_cast<char*>(head.data()), static_cast<std::streamsize>(head.size()));
    const auto got = static_cast<std::size_t>(in.gcount());
    lzma_stream_flags flags;
    if (got < LZMA_STREAM_HEADER_SIZE || lzma_stream_header_decode(&flags, head.data()) != LZMA_OK) return;
    s.xz = true;
    if (lzma_check_is_supported(flags.check)) s.check = flags.check;
    // a zero byte there starts the index: the stream holds no block
    if (got <= LZMA_STREAM_HEADER_SIZE || head[LZMA_STREAM_HEADER_SIZE] == 0) return;
    lzma_block block{};
    block.version = 1;
    block.check = flags.check;
    block.header_size = lzma_block_header_size_decode(head[LZMA_STREAM_HEADER_SIZE]);
    block.filters = s.filters.data();
    if (LZMA_STREAM_HEADER_SIZE + block.header_size > got ||
        lzma_block_header_decode(&block, nullptr, head.data() + LZMA_STREAM_HEADER_SIZE) != LZMA_OK) {
        return;
    }
    s.decoded = true;
    while (s.filters[s.before_lzma2].id != LZMA_VLI_UNKNOWN && s.filters[s.before_lzma2].id != LZMA_FILTER_LZMA2) {
        ++s.before_lzma2;
    }
    if (s.filters[s.before_lzma2].id != LZMA_FILTER_LZMA2) s.before_lzma2 = 0;
}

// runs an initialized encoder over all of raw, then frees it
std::vector<uint8_t> drain(lzma_stream& strm, std::span<const uint8_t> raw) {
    std::vector<uint8_t> out;
    std::vector<uint8_t> buf(65536);
    strm.next_in = raw.data();
    strm.avail_in = raw.size();
    lzma_ret ret;
    do {
        strm.next_out = buf.data();
        strm.avail_out = buf.size();
        ret = lzma_code(&strm, LZMA_FINISH);
        if (ret != LZMA_OK && ret != LZMA_STREAM_END) {
            lzma_end(&strm);
            throw std::runtime_error("lzma compression failed: " + std::to_string(ret));
        }
        out.insert(out.end(), buf.data(), buf.data() + (buf.size() - strm.avail_out));
    } while (ret != LZMA_STREAM_END);
    lzma_end(&strm);
    return out;
}

// one .xz stream: the filters in front, then LZMA2 at the preset with a dictionary no larger than the data
std::vector<uint8_t> encode_xz(std::span<const uint8_t> raw, std::span<const lzma_filter> front,
                               const uint32_t preset, const lzma_check check) {
    lzma_options_lzma lzma2;
    if (lzma_lzma_preset(&lzma2, preset)) throw std::runtime_error("unsupported lzma preset");
    lzma2.dict_size = static_cast<uint32_t>(std::clamp<std::size_t>(raw.size(), LZMA_DICT_SIZE_MIN, lzma2.dict_size));
    std::vector<lzma_filter> chain(front.begin(), front.end());
    chain.push_back({LZMA_FILTER_LZMA2, &lzma2});
    chain.push_back({LZMA_VLI_UNKNOWN, nullptr});

    lzma_stream strm = LZMA_STREAM_INIT;
    if (lzma_stream_encoder(&strm, chain.data(), check) != LZMA_OK) throw std::runtime_error("failed to init xz encoder");
    return drain(strm, raw);
}

std::vector<uint8_t> encode_lzma_alone(std::span<const uint8_t> raw) {
    lzma_options_lzma opt;
    lzma_lzma_preset(&opt, 9 | LZMA_PRESET_EXTREME);
    lzma_stream strm = LZMA_STREAM_INIT;
    if (lzma_alone_encoder(&strm, &opt) != LZMA_OK) throw std::runtime_error("failed to init lzma encoder");
    return drain(strm, raw);
}

void run_parallel(const std::size_t n, const std::function<void(std::size_t)>& body) {
    if (ThreadPool* pool = ThreadPool::current()) {
        pool->parallel_for(n, body);
    } else {
        for (std::size_t i = 0; i < n; ++i) body(i);
    }
}

// the filter that compresses a sample of the data best at preset 0, if one beats no filter; measured on
// executables and tarballs, it picks the winner at 9e for a tenth of one 9e run
std::optional<lzma_vli> predict_bcj(std::span<const uint8_t> raw) {
    constexpr std::size_t kPieces = 32;
    constexpr std::size_t kPiece = 64 * 1024;
    std::vector<uint8_t> sample;
    std::span<const uint8_t> trial = raw;
    if (raw.size() > kPieces * kPiece) {
        // offsets on 16 bytes keep every architecture's instructions aligned
        const std::size_t step = (raw.size() - kPiece) / (kPieces - 1) / 16 * 16;
        sample.reserve(kPieces * kPiece);
        for (std::size_t i = 0; i < kPieces; ++i) {
            sample.insert(sample.end(), raw.begin() + static_cast<std::ptrdiff_t>(i * step),
                          raw.begin() + static_cast<std::ptrdiff_t>(i * step + kPiece));
        }
        trial = sample;
    }
    std::array<std::size_t, kBcjFilters.size() + 1> sizes{};
    run_parallel(sizes.size(), [&](const std::size_t i) {
        const lzma_filter bcj{i == 0 ? LZMA_VLI_UNKNOWN : kBcjFilters[i - 1], nullptr};
        sizes[i] = encode_xz(trial, i == 0 ? std::span<const lzma_filter>{} : std::span(&bcj, 1), 0, LZMA_CHECK_NONE).size();
    });
    const auto best = static_cast<std::size_t>(std::min_element(sizes.begin(), sizes.end()) - sizes.begin());
    if (best == 0) return std::nullopt;
    return kBcjFilters[best - 1];
}

} // namespace

std::filesystem::path LzmaProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions&) {
    Logger::log(LogLevel::Debug, "starting lzma finalization for " + content.original_path.string(), get_name());

    if (content.extracted_files.empty()) {
        throw std::runtime_error("no files to compress for lzma");
    }

    const auto& inner_path = content.extracted_files.front();
    const auto raw_data = read_file(inner_path);

    // the format comes from the original's bytes, not its extension
    Source source;
    read_source(content.original_path, source);

    std::vector<uint8_t> compressed;
    if (!source.xz) {
        compressed = encode_lzma_alone(raw_data);
    } else {
        // no filter, the BCJ filter a fast trial predicts, the original's own filters; the smallest wins
        std::vector<std::vector<lzma_filter>> chains(1);
        if (const auto bcj = predict_bcj(raw_data)) chains.push_back({lzma_filter{*bcj, nullptr}});
        const std::span<const lzma_filter> own(source.filters.data(), source.before_lzma2);
        const bool listed = std::ranges::any_of(chains, [&](const std::vector<lzma_filter>& c) {
            return c.size() == own.size() && std::ranges::equal(c, own, [](const lzma_filter& a, const lzma_filter& b) {
                return a.id == b.id && a.options == nullptr && b.options == nullptr;
            });
        });
        if (!listed) chains.emplace_back(own.begin(), own.end());

        std::vector<std::vector<uint8_t>> results(chains.size());
        run_parallel(chains.size(), [&](const std::size_t i) {
            results[i] = encode_xz(raw_data, chains[i], 9 | LZMA_PRESET_EXTREME, source.check);
        });
        std::string sizes;
        for (std::size_t i = 0; i < chains.size(); ++i) {
            std::string name;
            for (const lzma_filter& f : chains[i]) name += "filter " + std::to_string(f.id) + "+";
            sizes += (i ? ", " : "") + name + "lzma2 " + std::to_string(results[i].size());
        }
        Logger::log(LogLevel::Debug, "xz candidates: " + sizes, get_name());
        compressed = std::move(*std::ranges::min_element(results, {}, &std::vector<uint8_t>::size));
    }

    std::filesystem::path output_path = std::filesystem::temp_directory_path() /
        temp_name(content.original_path, "_final");

    std::ofstream out_file(output_path, std::ios::binary);
    if (!out_file) throw std::runtime_error("cannot open output file: " + output_path.string());

    out_file.write(reinterpret_cast<const char*>(compressed.data()), static_cast<std::streamsize>(compressed.size()));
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
