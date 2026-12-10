//
// Created by Giuseppe Francione on 15/08/26.
//

#include "../../include/optigif_processor.hpp"
#include "../../include/c2pa_manifest.hpp"
#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/gif_animation_compare.hpp"
#include "file_utils.hpp"
#include <optigif/optigif.hpp>
#include <optigif/gif_reader.hpp>
#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <utility>
#include <vector>

namespace chisel {

static std::vector<unsigned char> read_file_to_buffer_optigif(const std::filesystem::path& path);

void OptigifProcessor::recompress(const std::filesystem::path& input,
                                  const std::filesystem::path& output, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input.string(), get_name());

    optigif::Options opts;
    opts.restructure = true;
    opts.search_restarts = true;
    opts.strip_metadata = !options.preserve_metadata;
    // optigif's own threads would come on top of the pool's: on a pool worker its frames and searches share the pool
    opts.search.threads = 1;
    if (ThreadPool* pool = ThreadPool::current()) {
        opts.search.threads = static_cast<unsigned>(pool->size());
        opts.search.parallel_for = [pool](const std::size_t n, const std::function<void(std::size_t)>& body) {
            pool->parallel_for(n, body);
        };
    }
    // optigif's corpus, 1 thread, -O -s --strip: 640 -11.49% in 87 s, 320 -11.77% in 163 s, 160 -11.88% in 316 s
    opts.search.alignment = 640;

    const auto result = optigif::recompress_file(input, output, opts);
    if (!result.ok) {
        // optigif reads whatever holds a frame, repairing the rest: a file it finds no frame in is damaged
        const std::vector<unsigned char> data = read_file_to_buffer_optigif(input);
        if (!data.empty()) {
            const optigif::ReadResult read = optigif::read_gif(data);
            if (!read.ok) {
                const auto error = std::ranges::find_if(read.diagnostics, [](const optigif::Diagnostic& d) {
                    return d.severity == optigif::Severity::Error;
                });
                Logger::log(LogLevel::Warning, "Damaged GIF (" + (error != read.diagnostics.end() ? error->message : "no frames") +
                            "), left as is: " + input.string(), get_name());
                std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
                return;
            }
        }
        Logger::log(LogLevel::Error, "optigif recompress_file failed", get_name());
        throw std::runtime_error("optigif: recompress_file failed for " + input.string());
    }

    Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
}

static std::vector<unsigned char> read_file_to_buffer_optigif(const std::filesystem::path& path) {
    FILE* f = chisel::open_file(path, "rb");
    if (!f) return {};
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0) {
        fclose(f);
        return {};
    }
    std::vector<unsigned char> buf(static_cast<std::size_t>(size));
    const std::size_t read_count = fread(buf.data(), 1, buf.size(), f);
    fclose(f);

    if (std::cmp_not_equal(read_count, size)) {
        return {};
    }
    return buf;
}

bool OptigifProcessor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    const auto bufA = read_file_to_buffer_optigif(a);
    const auto bufB = read_file_to_buffer_optigif(b);

    if (bufA.empty() || bufB.empty()) {
        Logger::log(LogLevel::Warning, "Raw_equal: empty or unreadable file(s)", get_name());
        return false;
    }

    const auto result = gif_animations_equal(bufA, bufB);
    if (!result.equal) {
        Logger::log(LogLevel::Debug, "Raw_equal: " + result.reason, get_name());
    }
    return result.equal;
}

std::string OptigifProcessor::get_raw_checksum(const std::filesystem::path&) const {
    return "";
}

bool OptigifProcessor::is_signed(const std::filesystem::path& file_path) const {
    return c2pa::gif_has_manifest(file_path);
}

} // namespace chisel
