//
// Created by Giuseppe Francione on 25/12/26.
//

#ifndef CHISEL_RUN_PROGRESS_HPP
#define CHISEL_RUN_PROGRESS_HPP

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

/**
 * @brief How far a run is, without knowing what the inputs still to open hold.
 *
 * Each input counts for its size. A container's share is split among what is found inside it, by size, and its
 * rebuild, so the fraction never goes back. Not thread-safe.
 */
class RunProgress {
public:
    using Path = std::filesystem::path;
    using Parent = std::optional<std::filesystem::path>;

    explicit RunProgress(const std::vector<Path>& inputs);

    /// @brief A file to recompress was found.
    void found(const Path& path, const Parent& parent, std::uintmax_t size);
    /// @brief A container was extracted; @p own_stream is whether it's recompressed itself before its rebuild.
    void opened(const Path& path, const Parent& parent, std::uintmax_t size, std::uintmax_t contents_size,
                std::size_t num_children, bool own_stream);
    /// @brief A container's own recompression is over, its rebuild still to come.
    void own_stream_done(const Path& path);
    /// @brief Nothing is left to do on a file or container.
    void finished(const Path& path, const Parent& parent);

    [[nodiscard]] double fraction() const { return inputs_done_ == inputs_total_ ? 1.0 : fraction_; }
    [[nodiscard]] std::size_t inputs_done() const { return inputs_done_; }
    [[nodiscard]] std::size_t inputs_total() const { return inputs_total_; }

private:
    struct Share {
        double left = 0;       // what it still has to add to the fraction
        double own_stream = 0; // the part of its own recompression
        double per_byte = 0;   // what each byte found inside it counts for
    };

    Share& add(const Path& path, const Parent& parent, std::uintmax_t size);

    std::unordered_map<std::string, Share> shares_;
    double per_input_byte_ = 0;
    double fraction_ = 0;
    std::size_t inputs_done_ = 0;
    std::size_t inputs_total_ = 0;
};

#endif // CHISEL_RUN_PROGRESS_HPP
