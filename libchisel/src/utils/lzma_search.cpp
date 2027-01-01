//
// Created by Giuseppe Francione on 01/01/27.
//

#include "lzma_search.hpp"
#include "../../include/thread_pool.hpp"
#include <algorithm>
#include <map>
#include <stdexcept>
#include <string>

namespace chisel {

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

FilterSet::FilterSet() : filters_(1) {
    for (const lzma_vli id : kBcjFilters) filters_.push_back({lzma_filter{id, nullptr}});
    for (std::size_t i = 0; i < deltas_.size(); ++i) {
        deltas_[i].type = LZMA_DELTA_TYPE_BYTE;
        deltas_[i].dist = kDeltaDistances[i];
        filters_.push_back({lzma_filter{LZMA_FILTER_DELTA, &deltas_[i]}});
    }
}

static constexpr std::size_t kTrialPieces = 32;
static constexpr std::size_t kTrialPiece = 64 * 1024;

Trials::Trials(const std::span<const uint8_t> raw)
    : Trials(raw.size() <= kTrialPieces * kTrialPiece ? 0 : raw.size(), [&raw](const uint64_t at, const std::span<uint8_t> out) {
          std::ranges::copy(raw.subspan(static_cast<std::size_t>(at), out.size()), out.begin());
      }) {
    if (sample_.empty()) data_ = raw;
}

Trials::Trials(const uint64_t size, const std::function<void(uint64_t, std::span<uint8_t>)>& read) {
    if (size <= kTrialPieces * kTrialPiece) {
        sample_.resize(static_cast<std::size_t>(size));
        if (size > 0) read(0, sample_);
    } else {
        // offsets on 48 bytes keep instructions and the samples of most audio aligned
        const uint64_t step = (size - kTrialPiece) / (kTrialPieces - 1) / 48 * 48;
        sample_.resize(kTrialPieces * kTrialPiece);
        for (std::size_t i = 0; i < kTrialPieces; ++i) read(i * step, std::span(sample_).subspan(i * kTrialPiece, kTrialPiece));
    }
    data_ = sample_;
}

std::size_t Trials::best_filter(std::span<const std::vector<lzma_filter>> filters) const {
    std::vector<std::size_t> sizes(filters.size());
    run_parallel(sizes.size(), [&](const std::size_t i) { sizes[i] = size(filters[i], {}); });
    return static_cast<std::size_t>(std::ranges::min_element(sizes) - sizes.begin());
}

Model Trials::best_model(std::span<const lzma_filter> front) const {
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

} // namespace chisel
