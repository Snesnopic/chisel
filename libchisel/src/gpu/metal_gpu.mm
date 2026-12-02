//
// Created by Giuseppe Francione on 01/12/26.
//

#import <Metal/Metal.h>

#include "../../include/gpu.hpp"
#include "../../include/logger.hpp"
#include "gpu_kernels.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <string>
#include <unordered_map>
#include <vector>

namespace chisel::gpu {

namespace {

constexpr NSUInteger kMaxParts = 256;

// match PriceParams and CandidateInfo in flac_lpc.metal
struct PriceParams {
    uint32_t bsize;
    uint32_t count;
};

struct CandidateInfo {
    int32_t order;
    int32_t shift;
    int32_t narrow;
    int32_t max_p;
};

struct Metal {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLComputePipelineState> counts = nil;
    id<MTLComputePipelineState> fold = nil;
    std::string name;
};

id<MTLComputePipelineState> pipeline(id<MTLDevice> device, id<MTLLibrary> library, NSString* name) {
    id<MTLFunction> function = [library newFunctionWithName:name];
    if (function == nil) return nil;
    NSError* error = nil;
    return [device newComputePipelineStateWithFunction:function error:&error];
}

// set up once, on first use: no device, or kernels that don't build, leave the pipelines nil
const Metal& metal() {
    static const Metal instance = [] {
        Metal m;
        @autoreleasepool {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (device == nil) return m;
            NSError* error = nil;
            id<MTLLibrary> library = [device newLibraryWithSource:@(kFlacLpcMetal) options:nil error:&error];
            if (library == nil) {
                Logger::log(LogLevel::Error, std::string("GPU kernels don't build: ") +
                            error.localizedDescription.UTF8String, "GPU");
                return m;
            }
            id<MTLComputePipelineState> counts = pipeline(device, library, @"lpc_counts");
            id<MTLComputePipelineState> fold = pipeline(device, library, @"lpc_fold");
            // both run 256 threads to a threadgroup
            if (counts == nil || fold == nil || counts.maxTotalThreadsPerThreadgroup < kMaxParts ||
                fold.maxTotalThreadsPerThreadgroup < kMaxParts) {
                Logger::log(LogLevel::Error, "GPU pipelines can't be created", "GPU");
                return m;
            }
            m.device = device;
            m.queue = [device newCommandQueue];
            m.counts = counts;
            m.fold = fold;
            m.name = device.name.UTF8String;
        }
        return m;
    }();
    return instance;
}

// buffers of one calling thread, kept between calls and grown when too small
struct Buffers {
    id<MTLBuffer> samples = nil;
    id<MTLBuffer> qc = nil;
    id<MTLBuffer> info = nil;
    id<MTLBuffer> out = nil;
    id<MTLBuffer> counts = nil;
};

bool ensure(id<MTLDevice> device, id<MTLBuffer> __strong& buffer, const std::size_t length,
            const MTLResourceOptions options) {
    if (buffer != nil && buffer.length >= length) return true;
    buffer = [device newBufferWithLength:length options:options];
    return buffer != nil;
}

} // namespace

bool available() {
    return metal().fold != nil;
}

std::string device_name() {
    return metal().name;
}

bool verify_requested() {
    static const bool verify = std::getenv("CHISEL_GPU_VERIFY") != nullptr;
    return verify;
}

bool price_lpc(const int32_t* shifted, const uint32_t bsize, const int64_t max_sum_abs_qc,
               const LpcCandidate* candidates, const std::size_t count, uint32_t* rice_out) {
    const Metal& m = metal();
    if (m.fold == nil) return false;
    if (count == 0) return true;
    // the GPU works next to the CPU threads: one batch runs and one more waits ready, so it never idles,
    // and a thread finding both taken prices its subframe on the CPU
    constexpr int kGpuSlots = 2;
    static std::atomic<int> claimed{0};
    if (claimed.fetch_add(1) >= kGpuSlots) {
        claimed.fetch_sub(1);
        return false;
    }
    struct Release {
        ~Release() { claimed.fetch_sub(1); }
    } release;

    // windows often quantize to the same predictor, which costs the same: each is priced once
    std::vector<LpcCandidate> unique;
    std::vector<uint32_t> unique_of(count);
    {
        unique.reserve(count);
        std::unordered_map<uint64_t, std::vector<uint32_t>> seen;
        seen.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const LpcCandidate& c = candidates[i];
            uint64_t h = 1469598103934665603ull ^ uint64_t(uint32_t(c.order));
            h = (h ^ uint64_t(uint32_t(c.shift))) * 1099511628211ull;
            for (int j = 0; j < c.order; ++j) h = (h ^ uint64_t(uint32_t(c.qc[j]))) * 1099511628211ull;
            auto& slots = seen[h];
            uint32_t found = UINT32_MAX;
            for (const uint32_t u : slots) {
                const LpcCandidate& o = unique[u];
                if (o.order == c.order && o.shift == c.shift &&
                    std::memcmp(o.qc, c.qc, std::size_t(c.order) * sizeof(int32_t)) == 0) {
                    found = u;
                    break;
                }
            }
            if (found == UINT32_MAX) {
                found = uint32_t(unique.size());
                slots.push_back(found);
                unique.push_back(c);
            }
            unique_of[i] = found;
        }
    }
    std::vector<uint32_t> unique_rice(unique.size());
    const std::size_t todo = unique.size();
    // command buffers stay short, since macOS stops GPU work that holds the display back too long,
    // and the bit counts of a chunk take 16 KB per candidate
    constexpr std::size_t kSamplesPerDispatch = std::size_t{1} << 26;
    constexpr std::size_t kMaxChunk = 2048;
    const std::size_t chunk = std::clamp<std::size_t>(kSamplesPerDispatch / std::max<uint32_t>(bsize, 1), 64,
                                                      kMaxChunk);
    thread_local Buffers buffers;
    @autoreleasepool {
        constexpr MTLResourceOptions shared = MTLResourceStorageModeShared;
        if (!ensure(m.device, buffers.samples, std::size_t{bsize} * sizeof(int32_t), shared) ||
            !ensure(m.device, buffers.qc, chunk * 32 * sizeof(int32_t), shared) ||
            !ensure(m.device, buffers.info, chunk * sizeof(CandidateInfo), shared) ||
            !ensure(m.device, buffers.out, chunk * sizeof(uint32_t), shared) ||
            !ensure(m.device, buffers.counts, chunk * kMaxParts * 32 * sizeof(uint16_t),
                    MTLResourceStorageModePrivate)) {
            return false;
        }
        std::memcpy(buffers.samples.contents, shifted, std::size_t{bsize} * sizeof(int32_t));
        double gpu_seconds = 0;
        double counts_seconds = 0;
        for (std::size_t first = 0; first < todo; first += chunk) {
            const std::size_t n = std::min(chunk, todo - first);
            // coefficients transposed, [tap][candidate], so a SIMD group reads a tap of 32 candidates at once
            auto* qc = static_cast<int32_t*>(buffers.qc.contents);
            auto* info = static_cast<CandidateInfo*>(buffers.info.contents);
            for (std::size_t c = 0; c < n; ++c) {
                const LpcCandidate& cand = unique[first + c];
                int64_t sum_abs = 0;
                for (int j = 0; j < cand.order; ++j) {
                    qc[std::size_t(j) * n + c] = cand.qc[j];
                    sum_abs += std::abs(int64_t{cand.qc[j]});
                }
                // finest partition order: 2^p must divide the block, and no partition may be shorter
                // than the order
                int max_p = 0;
                for (int p = 1; p <= 8; ++p) {
                    if (bsize % (1u << p) != 0 || (bsize >> p) < uint32_t(cand.order)) break;
                    max_p = p;
                }
                info[c] = CandidateInfo{.order = cand.order, .shift = cand.shift,
                                        .narrow = max_sum_abs_qc > 0 && sum_abs <= max_sum_abs_qc,
                                        .max_p = max_p};
            }
            const PriceParams params{.bsize = bsize, .count = static_cast<uint32_t>(n)};
            id<MTLCommandBuffer> commands = [m.queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:m.counts];
            [encoder setBuffer:buffers.samples offset:0 atIndex:0];
            [encoder setBuffer:buffers.qc offset:0 atIndex:1];
            [encoder setBuffer:buffers.info offset:0 atIndex:2];
            [encoder setBuffer:buffers.counts offset:0 atIndex:3];
            [encoder setBytes:&params length:sizeof(params) atIndex:4];
            [encoder dispatchThreads:MTLSizeMake(n, kMaxParts, 1) threadsPerThreadgroup:MTLSizeMake(32, 8, 1)];
            static const bool split = std::getenv("CHISEL_GPU_SPLIT") != nullptr;
            if (split) {
                [encoder endEncoding];
                [commands commit];
                [commands waitUntilCompleted];
                counts_seconds += commands.GPUEndTime - commands.GPUStartTime;
                commands = [m.queue commandBuffer];
                encoder = [commands computeCommandEncoder];
            }
            [encoder setComputePipelineState:m.fold];
            [encoder setBuffer:buffers.counts offset:0 atIndex:0];
            [encoder setBuffer:buffers.info offset:0 atIndex:1];
            [encoder setBuffer:buffers.out offset:0 atIndex:2];
            [encoder setBytes:&params length:sizeof(params) atIndex:3];
            // a SIMD group per candidate, 8 candidates to a threadgroup
            [encoder dispatchThreads:MTLSizeMake(n * 32, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [encoder endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted) {
                Logger::log(LogLevel::Warning, std::string("GPU work failed, priced on the CPU: ") +
                            (commands.error ? commands.error.localizedDescription.UTF8String : "no reason given"),
                            "GPU");
                return false;
            }
            std::memcpy(unique_rice.data() + first, buffers.out.contents, n * sizeof(uint32_t));
            gpu_seconds += commands.GPUEndTime - commands.GPUStartTime;
        }
        if (std::getenv("CHISEL_GPU_TIMING")) {
            Logger::log(LogLevel::Debug, "gpu batch bsize " + std::to_string(bsize) + " count " +
                        std::to_string(todo) + " ms " + std::to_string((gpu_seconds + counts_seconds) * 1000.0) +
                        " counts " + std::to_string(counts_seconds * 1000.0), "GPU");
        }
    }
    for (std::size_t i = 0; i < count; ++i) rice_out[i] = unique_rice[unique_of[i]];
    return true;
}

} // namespace chisel::gpu
