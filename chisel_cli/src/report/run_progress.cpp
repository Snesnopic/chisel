//
// Created by Giuseppe Francione on 25/12/26.
//

#include "run_progress.hpp"

#include <algorithm>
#include <system_error>

namespace {
// putting a container back together is light next to recompressing what it holds
constexpr double kRebuildWeight = 1.0 / 16;

// an empty file counts for something too
double weight(const std::uintmax_t size) { return static_cast<double>(size) + 1; }
} // namespace

RunProgress::RunProgress(const std::vector<Path>& inputs) : inputs_total_(inputs.size()) {
    double total = 0;
    for (const auto& input : inputs) {
        std::error_code ec;
        const auto size = std::filesystem::file_size(input, ec);
        total += weight(ec ? 0 : size);
    }
    if (total > 0) per_input_byte_ = 1 / total;
}

RunProgress::Share& RunProgress::add(const Path& path, const Parent& parent, const std::uintmax_t size) {
    double share = 0;
    if (!parent) {
        share = weight(size) * per_input_byte_;
    } else if (const auto it = shares_.find(parent->string()); it != shares_.end()) {
        share = std::min(it->second.left, weight(size) * it->second.per_byte);
        it->second.left -= share;
    }
    return shares_[path.string()] = Share{.left = share};
}

void RunProgress::found(const Path& path, const Parent& parent, const std::uintmax_t size) {
    add(path, parent, size);
}

void RunProgress::opened(const Path& path, const Parent& parent, const std::uintmax_t size,
                         const std::uintmax_t contents_size, const std::size_t num_children, const bool own_stream) {
    Share& share = add(path, parent, size);
    const double own = own_stream ? weight(size) : 0;
    const double contents = static_cast<double>(contents_size) + static_cast<double>(num_children);
    const double per_byte = share.left / (contents + own + weight(size) * kRebuildWeight);
    share.own_stream = own * per_byte;
    share.per_byte = per_byte;
}

void RunProgress::own_stream_done(const Path& path) {
    const auto it = shares_.find(path.string());
    if (it == shares_.end()) return;
    fraction_ += it->second.own_stream;
    it->second.left -= it->second.own_stream;
    it->second.own_stream = 0;
}

void RunProgress::finished(const Path& path, const Parent& parent) {
    if (!parent) ++inputs_done_;
    const auto it = shares_.find(path.string());
    if (it == shares_.end()) return;
    fraction_ += std::max(0.0, it->second.left);
    shares_.erase(it);
}
