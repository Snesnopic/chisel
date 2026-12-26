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
#include <map>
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
// bytes per sample frame or pixel, for raw audio, pixels and tables of numbers
constexpr std::array<uint32_t, 8> kDeltaDistances = {1, 2, 3, 4, 6, 8, 12, 16};

// literal context, literal position and position bits: the data decides which suit it
struct Model {
    uint32_t lc = LZMA_LC_DEFAULT;
    uint32_t lp = LZMA_LP_DEFAULT;
    uint32_t pb = LZMA_PB_DEFAULT;
    auto operator<=>(const Model&) const = default;
    [[nodiscard]] bool valid() const { return lc + lp <= LZMA_LCLP_MAX && pb <= LZMA_PB_MAX; }
};

// what the original was made with: .xz or legacy .lzma, its check, the filters and the model of its first block
struct Source {
    bool xz = false;
    lzma_check check = LZMA_CHECK_CRC64;
    Model model;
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
    if (got < LZMA_STREAM_HEADER_SIZE || lzma_stream_header_decode(&flags, head.data()) != LZMA_OK) {
        // .lzma starts with (pb * 5 + lp) * 9 + lc
        const Model model{head[0] % 9u, head[0] / 9u % 5u, head[0] / 45u};
        if (model.valid()) s.model = model;
        return;
    }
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
    // the block's header leaves lc, lp and pb to the LZMA2 data after it: the first chunk's fourth size byte is followed
    // by them
    const std::size_t chunk = LZMA_STREAM_HEADER_SIZE + block.header_size;
    if (chunk + 6 <= got && head[chunk] >= 0xC0) {
        const Model model{head[chunk + 5] % 9u, head[chunk + 5] / 9u % 5u, head[chunk + 5] / 45u};
        if (model.valid()) s.model = model;
    }
}

// runs an initialized encoder over all of raw, then frees it
std::vector<uint8_t> drain(lzma_stream& strm, std::span<const uint8_t> raw) {
    std::vector<uint8_t> out;
    std::vector<uint8_t> buf(65536);
    strm.next_in = raw.data();
    strm.avail_in = raw.size();
    lzma_ret ret;
    do {
        if (stop_requested()) {
            lzma_end(&strm);
            throw Interrupted{};
        }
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

void set_model(lzma_options_lzma& options, const Model& model) {
    options.lc = model.lc;
    options.lp = model.lp;
    options.pb = model.pb;
}

// one .xz stream: the filters in front, then LZMA2 at the preset with a dictionary no larger than the data
std::vector<uint8_t> encode_xz(std::span<const uint8_t> raw, std::span<const lzma_filter> front, const Model& model,
                               const uint32_t preset, const lzma_check check) {
    lzma_options_lzma lzma2;
    if (lzma_lzma_preset(&lzma2, preset)) throw std::runtime_error("unsupported lzma preset");
    set_model(lzma2, model);
    lzma2.dict_size = static_cast<uint32_t>(std::clamp<std::size_t>(raw.size(), LZMA_DICT_SIZE_MIN, lzma2.dict_size));
    std::vector<lzma_filter> chain(front.begin(), front.end());
    chain.push_back({LZMA_FILTER_LZMA2, &lzma2});
    chain.push_back({LZMA_VLI_UNKNOWN, nullptr});

    lzma_stream strm = LZMA_STREAM_INIT;
    if (lzma_stream_encoder(&strm, chain.data(), check) != LZMA_OK) throw std::runtime_error("failed to init xz encoder");
    return drain(strm, raw);
}

std::vector<uint8_t> encode_lzma_alone(std::span<const uint8_t> raw, const Model& model) {
    lzma_options_lzma opt;
    lzma_lzma_preset(&opt, 9 | LZMA_PRESET_EXTREME);
    set_model(opt, model);
    lzma_stream strm = LZMA_STREAM_INIT;
    if (lzma_alone_encoder(&strm, &opt) != LZMA_OK) throw std::runtime_error("failed to init lzma encoder");
    return drain(strm, raw);
}

// Fast runs at preset 0 on pieces taken all along the data. Measured on 21 kinds of data, they find the filter and
// nearly always the model that win at 9e.
class Trials {
public:
    explicit Trials(std::span<const uint8_t> raw) : data_(raw) {
        constexpr std::size_t kPieces = 32;
        constexpr std::size_t kPiece = 64 * 1024;
        if (raw.size() <= kPieces * kPiece) return;
        // offsets on 48 bytes keep instructions and the samples of most audio aligned
        const std::size_t step = (raw.size() - kPiece) / (kPieces - 1) / 48 * 48;
        sample_.reserve(kPieces * kPiece);
        for (std::size_t i = 0; i < kPieces; ++i) {
            sample_.insert(sample_.end(), raw.begin() + static_cast<std::ptrdiff_t>(i * step),
                           raw.begin() + static_cast<std::ptrdiff_t>(i * step + kPiece));
        }
        data_ = sample_;
    }

    // the one of the filters that does best with the usual model, 0 for none
    [[nodiscard]] std::size_t best_filter(std::span<const std::vector<lzma_filter>> filters) const {
        std::vector<std::size_t> sizes(filters.size());
        run_parallel(sizes.size(), [&](const std::size_t i) { sizes[i] = size(filters[i], {}); });
        return static_cast<std::size_t>(std::ranges::min_element(sizes) - sizes.begin());
    }

    // one value at a time, lp, lc and pb in turn, until none gets better: about 15 runs, and as good as all 75
    [[nodiscard]] Model best_model(std::span<const lzma_filter> front) const {
        std::map<Model, std::size_t> sizes;
        Model best;
        for (bool moved = true; moved;) {
            moved = false;
            for (uint32_t Model::* const value : {&Model::lp, &Model::lc, &Model::pb}) {
                std::vector<Model> line;
                for (uint32_t v = 0; v <= LZMA_LCLP_MAX; ++v) {
                    Model m = best;
                    m.*value = v;
                    if (m.valid() && sizes.emplace(m, 0).second) line.push_back(m);
                }
                run_parallel(line.size(), [&](const std::size_t i) { sizes.at(line[i]) = size(front, line[i]); });
                for (const Model& m : line) {
                    if (sizes.at(m) < sizes.at(best)) {
                        best = m;
                        moved = true;
                    }
                }
            }
        }
        return best;
    }

private:
    [[nodiscard]] std::size_t size(std::span<const lzma_filter> front, const Model& model) const {
        return encode_xz(data_, front, model, 0, LZMA_CHECK_NONE).size();
    }

    std::vector<uint8_t> sample_;
    std::span<const uint8_t> data_;
};

// something to run over the whole data
struct Candidate {
    std::vector<lzma_filter> front;
    Model model;
};

bool same_filters(std::span<const lzma_filter> a, std::span<const lzma_filter> b) {
    return std::ranges::equal(a, b, [](const lzma_filter& x, const lzma_filter& y) {
        if (x.id != y.id) return false;
        if (x.id == LZMA_FILTER_DELTA) {
            return static_cast<const lzma_options_delta*>(x.options)->dist ==
                   static_cast<const lzma_options_delta*>(y.options)->dist;
        }
        return x.options == nullptr && y.options == nullptr;
    });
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

    // The usual settings, what the trials pick without a filter and with the best one, and the original's own: each
    // over the whole data, since the trials see a part of it; the smallest wins.
    const Trials trials(raw_data);
    std::array<lzma_options_delta, kDeltaDistances.size()> deltas{};
    std::vector<Candidate> candidates(1);
    const auto add = [&](std::span<const lzma_filter> front, const Model& model) {
        const bool listed = std::ranges::any_of(candidates, [&](const Candidate& c) {
            return c.model == model && same_filters(c.front, front);
        });
        if (!listed) candidates.push_back({{front.begin(), front.end()}, model});
    };

    std::vector<std::vector<lzma_filter>> fronts(1);
    if (source.xz) {
        std::vector<std::vector<lzma_filter>> filters(1);
        for (const lzma_vli id : kBcjFilters) filters.push_back({lzma_filter{id, nullptr}});
        for (std::size_t i = 0; i < deltas.size(); ++i) {
            deltas[i].type = LZMA_DELTA_TYPE_BYTE;
            deltas[i].dist = kDeltaDistances[i];
            filters.push_back({lzma_filter{LZMA_FILTER_DELTA, &deltas[i]}});
        }
        if (const std::size_t best = trials.best_filter(filters)) fronts.push_back(filters[best]);
    }
    std::vector<Model> models(fronts.size());
    run_parallel(fronts.size(), [&](const std::size_t i) { models[i] = trials.best_model(fronts[i]); });
    for (std::size_t i = 0; i < fronts.size(); ++i) add(fronts[i], models[i]);
    add(std::span(source.filters.data(), source.before_lzma2), source.model);

    std::vector<std::vector<uint8_t>> results(candidates.size());
    run_parallel(candidates.size(), [&](const std::size_t i) {
        results[i] = source.xz ? encode_xz(raw_data, candidates[i].front, candidates[i].model, 9 | LZMA_PRESET_EXTREME,
                                           source.check)
                               : encode_lzma_alone(raw_data, candidates[i].model);
    });
    std::string sizes;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto& [front, model] = candidates[i];
        sizes += i ? ", " : "";
        for (const lzma_filter& f : front) sizes += "filter " + std::to_string(f.id) + "+";
        sizes += std::to_string(model.lc) + "/" + std::to_string(model.lp) + "/" + std::to_string(model.pb) + " " +
                 std::to_string(results[i].size());
    }
    Logger::log(LogLevel::Debug, "xz candidates: " + sizes, get_name());
    const std::vector<uint8_t> compressed = std::move(*std::ranges::min_element(results, {}, &std::vector<uint8_t>::size));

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

} // namespace chisel
