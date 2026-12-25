//
// Created by Giuseppe Francione on 24/02/26.
//

#include "../../include/zopfli_compressor.hpp"
#include "../../include/gpu.hpp"
#include "../../include/thread_pool.hpp"
#include "deflate_tune.hpp"
#include "zopfli.h"
#include <algorithm>
#include <climits>
#include <cstdlib>
// zlib has a deflate.h of its own on the include path
#include "zopfli/deflate.h"
#include "gzip_container.h"
#include "zlib_container.h"


namespace chisel {


    std::vector<unsigned char> ZopfliCompressor::compress(const std::span<const unsigned char> input,
                                                          const unsigned iterations,
                                                          const ZopfliFormat format,
                                                          const std::size_t history) {
        ZopfliOptions opts;
        ZopfliInitOptions(&opts);

        // Set iterations (default 15 if == 0 passed)
        opts.numiterations = iterations != 0 ? static_cast<int>(std::min(iterations, static_cast<unsigned>(INT_MAX))) : 15;

        // Default blocksplitting behavior
        opts.blocksplitting = 1;

        // on a pool worker, inputs over zopfli's 1 MB master block share the pool; the output stays the same
        ThreadPool* pool = ThreadPool::current();
        if (pool && pool->size() > 1) {
            opts.parallel_for = ThreadPool::parallel_for_c;
            opts.parallel_ctx = pool;
            opts.parallel_width = pool->size();
        }
        if (pool) {
            opts.stop_requested = ThreadPool::stop_requested_c;
            opts.stop_ctx = pool;
        }
        // --gpu: the longest match searches of big blocks run on the GPU; the output stays the same
        if (gpu::zopfli_enabled()) opts.fill_cache = gpu::zopfli_fill_cache;

        unsigned char* out_data = nullptr;
        size_t out_size = 0;
        unsigned char bp = 0;

        switch (format) {
            case ZopfliFormat::ZLIB:
                ZopfliZlibCompress(&opts, input.data(), input.size(), &out_data, &out_size);
                break;
            case ZopfliFormat::DEFLATE:
                if (history > 0) {
                    ZopfliDeflatePart(&opts, 2, 1, input.data(), history, input.size(), &bp, &out_data, &out_size);
                } else {
                    ZopfliDeflate(&opts,2,1, input.data(), input.size(), &bp, &out_data, &out_size);
                }
                break;
            case ZopfliFormat::GZIP:
                ZopfliGzipCompress(&opts, input.data(), input.size(), &out_data, &out_size);
                break;
        }

        // zopfli stopped early: what it wrote is incomplete
        if (pool && pool->stop_requested()) {
            free(out_data);
            throw Interrupted{};
        }

        std::vector<unsigned char> result;
        if (out_data != nullptr) {
            try {
                result.assign(out_data, out_data + out_size);
            } catch (...) {
                free(out_data);
                throw;
            }
            free(out_data);
        }

        // the header and the checksums around the stream stay as they are
        const std::size_t head = format == ZopfliFormat::ZLIB ? 2 : format == ZopfliFormat::GZIP ? 10 : 0;
        const std::size_t foot = format == ZopfliFormat::ZLIB ? 4 : format == ZopfliFormat::GZIP ? 8 : 0;
        if (result.size() > head + foot) {
            const auto stream = std::span<const unsigned char>(result).subspan(head, result.size() - head - foot);
            if (const auto tuned = tune_deflate(stream, input.first(format == ZopfliFormat::DEFLATE ? history : 0)); !tuned.empty()) {
                const auto at = result.begin() + static_cast<std::ptrdiff_t>(head);
                const auto end = result.end() - static_cast<std::ptrdiff_t>(foot);
                result.erase(std::ranges::copy(tuned, at).out, end);
            }
        }

        return result;
    }

} // namespace chisel