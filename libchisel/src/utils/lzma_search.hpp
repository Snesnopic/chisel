//
// Created by Giuseppe Francione on 01/01/27.
//

/**
 * @file lzma_search.hpp
 * @brief Filters, models and trial runs shared by what writes LZMA and LZMA2 streams (xz, lzma, 7z).
 */
#ifndef CHISEL_LZMA_SEARCH_HPP
#define CHISEL_LZMA_SEARCH_HPP

#include <lzma.h>
#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace chisel {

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

void set_model(lzma_options_lzma& options, const Model& model);

/// @brief Runs an initialized encoder over all of raw, then frees it.
std::vector<uint8_t> drain(lzma_stream& strm, std::span<const uint8_t> raw);

/// @brief One .xz stream: the filters in front, then LZMA2 at the preset with a dictionary no larger than the data.
std::vector<uint8_t> encode_xz(std::span<const uint8_t> raw, std::span<const lzma_filter> front, const Model& model,
                               uint32_t preset, lzma_check check);

/// @brief The filters to choose from: none, the BCJ ones and delta at the usual distances.
class FilterSet {
public:
    FilterSet();
    FilterSet(const FilterSet&) = delete;
    FilterSet& operator=(const FilterSet&) = delete;
    [[nodiscard]] std::span<const std::vector<lzma_filter>> all() const { return filters_; }

private:
    std::array<lzma_options_delta, kDeltaDistances.size()> deltas_{};
    std::vector<std::vector<lzma_filter>> filters_;
};

/**
 * @brief Fast runs at preset 0 on pieces taken all along the data.
 *
 * Measured on 21 kinds of data, they find the filter and nearly always the model that win at 9e.
 */
class Trials {
public:
    explicit Trials(std::span<const uint8_t> raw);
    /// @param read Fills its second argument with the data from an offset on.
    Trials(uint64_t size, const std::function<void(uint64_t, std::span<uint8_t>)>& read);

    /// @brief The one of the filters that does best with the usual model, 0 for none.
    [[nodiscard]] std::size_t best_filter(std::span<const std::vector<lzma_filter>> filters) const;

    /// @brief The best model, one value at a time until none gets better: about 15 runs, and as good as all 75.
    [[nodiscard]] Model best_model(std::span<const lzma_filter> front) const;

    [[nodiscard]] std::span<const uint8_t> sample() const { return data_; }

private:
    [[nodiscard]] std::size_t size(std::span<const lzma_filter> front, const Model& model) const {
        return encode_xz(data_, front, model, 0, LZMA_CHECK_NONE).size();
    }

    std::vector<uint8_t> sample_;
    std::span<const uint8_t> data_;
};

} // namespace chisel

#endif // CHISEL_LZMA_SEARCH_HPP
