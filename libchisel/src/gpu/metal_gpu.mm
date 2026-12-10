//
// Created by Giuseppe Francione on 01/12/26.
//

#import <Metal/Metal.h>

#include "../../include/logger.hpp"
#include "gpu_backend.hpp"
#include "gpu_kernels.hpp"

#include <cstring>
#include <string>

namespace chisel::gpu::detail {

namespace {

// matches PriceParams in flac_lpc.metal
struct PriceParams {
    uint32_t bsize;
    uint32_t count;
};

// matches ZopfliParams in zopfli_match.metal
struct ZopfliParams {
    uint32_t instart;
    uint32_t inend;
    uint32_t first;
    uint32_t count;
};

id<MTLComputePipelineState> pipeline(id<MTLDevice> device, id<MTLLibrary> library, NSString* name) {
    id<MTLFunction> function = [library newFunctionWithName:name];
    if (function == nil) return nil;
    NSError* error = nil;
    return [device newComputePipelineStateWithFunction:function error:&error];
}

bool ensure(id<MTLDevice> device, id<MTLBuffer> __strong& buffer, const std::size_t length,
            const MTLResourceOptions options) {
    if (buffer != nil && buffer.length >= length) return true;
    buffer = [device newBufferWithLength:length options:options];
    return buffer != nil;
}

class MetalBackend final : public Backend {
public:
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLComputePipelineState> counts = nil;
    id<MTLComputePipelineState> fold = nil;
    id<MTLComputePipelineState> walk = nil;
    std::string device_name;

    std::string name() const override { return device_name; }

    bool price(const int slot, const Chunk& chunk, double& seconds, std::string& error) override {
        Buffers& b = buffers_[slot];
        const std::size_t n = chunk.count;
        @autoreleasepool {
            constexpr MTLResourceOptions shared = MTLResourceStorageModeShared;
            if (!ensure(device, b.samples, std::size_t{chunk.bsize} * sizeof(int32_t), shared) ||
                !ensure(device, b.qc, n * 32 * sizeof(int32_t), shared) ||
                !ensure(device, b.info, n * sizeof(CandidateInfo), shared) ||
                !ensure(device, b.out, n * sizeof(uint32_t), shared) ||
                !ensure(device, b.counts, n * kMaxParts * 32 * sizeof(uint16_t), MTLResourceStorageModePrivate)) {
                error = "out of GPU memory";
                return false;
            }
            if (chunk.new_samples) {
                std::memcpy(b.samples.contents, chunk.shifted, std::size_t{chunk.bsize} * sizeof(int32_t));
            }
            std::memcpy(b.qc.contents, chunk.qc, n * 32 * sizeof(int32_t));
            std::memcpy(b.info.contents, chunk.info, n * sizeof(CandidateInfo));
            const PriceParams params{.bsize = chunk.bsize, .count = static_cast<uint32_t>(n)};
            double counts_seconds = 0;
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:counts];
            [encoder setBuffer:b.samples offset:0 atIndex:0];
            [encoder setBuffer:b.qc offset:0 atIndex:1];
            [encoder setBuffer:b.info offset:0 atIndex:2];
            [encoder setBuffer:b.counts offset:0 atIndex:3];
            [encoder setBytes:&params length:sizeof(params) atIndex:4];
            [encoder dispatchThreads:MTLSizeMake(n, kMaxParts, 1) threadsPerThreadgroup:MTLSizeMake(32, 8, 1)];
            // development: time the two kernels apart
            static const bool split = environment("CHISEL_GPU_SPLIT").has_value();
            if (split) {
                [encoder endEncoding];
                [commands commit];
                [commands waitUntilCompleted];
                counts_seconds = commands.GPUEndTime - commands.GPUStartTime;
                Logger::log(LogLevel::Debug, "gpu counts bsize " + std::to_string(chunk.bsize) + " count " +
                            std::to_string(n) + " ms " + std::to_string(counts_seconds * 1000.0), "GPU");
                commands = [queue commandBuffer];
                encoder = [commands computeCommandEncoder];
            }
            [encoder setComputePipelineState:fold];
            [encoder setBuffer:b.counts offset:0 atIndex:0];
            [encoder setBuffer:b.info offset:0 atIndex:1];
            [encoder setBuffer:b.out offset:0 atIndex:2];
            [encoder setBytes:&params length:sizeof(params) atIndex:3];
            // a SIMD group per candidate, 8 candidates to a threadgroup
            [encoder dispatchThreads:MTLSizeMake(n * 32, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [encoder endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted) {
                error = commands.error ? commands.error.localizedDescription.UTF8String : "no reason given";
                return false;
            }
            std::memcpy(chunk.rice_out, b.out.contents, n * sizeof(uint32_t));
            seconds += counts_seconds + (commands.GPUEndTime - commands.GPUStartTime);
        }
        return true;
    }

    bool zopfli_walk(const int slot, const ZopfliChunk& chunk, const bool last, uint16_t* length, uint16_t* dist,
                     uint8_t* sublen, double& seconds, std::string& error) override {
        ZopfliBuffers& b = zopfli_[slot];
        const std::size_t padded = chunk.bytes + 258;
        const std::size_t outs = chunk.out_positions;
        @autoreleasepool {
            constexpr MTLResourceOptions shared = MTLResourceStorageModeShared;
            if (!ensure(device, b.in, padded, shared) || !ensure(device, b.same, padded * 2, shared) ||
                !ensure(device, b.val2, padded * 2, shared) || !ensure(device, b.prev1, padded * 2, shared) ||
                !ensure(device, b.prev2, padded * 2, shared) || !ensure(device, b.length, outs * 2, shared) ||
                !ensure(device, b.dist, outs * 2, shared) || !ensure(device, b.sublen, outs * 48, shared)) {
                error = "out of GPU memory";
                return false;
            }
            if (chunk.new_block) {
                std::memcpy(b.in.contents, chunk.in, padded);
                std::memcpy(b.same.contents, chunk.same, padded * 2);
                std::memcpy(b.val2.contents, chunk.val2, padded * 2);
                std::memcpy(b.prev1.contents, chunk.prev1, padded * 2);
                std::memcpy(b.prev2.contents, chunk.prev2, padded * 2);
            }
            const ZopfliParams params{.instart = chunk.instart, .inend = chunk.inend, .first = chunk.first,
                                      .count = chunk.count};
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:walk];
            id<MTLBuffer> buffers[] = {b.in, b.same, b.val2, b.prev1, b.prev2, b.length, b.dist, b.sublen};
            for (NSUInteger i = 0; i < 8; ++i) [encoder setBuffer:buffers[i] offset:0 atIndex:i];
            [encoder setBytes:&params length:sizeof(params) atIndex:8];
            [encoder dispatchThreads:MTLSizeMake(chunk.count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [encoder endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted) {
                error = commands.error ? commands.error.localizedDescription.UTF8String : "no reason given";
                return false;
            }
            seconds += commands.GPUEndTime - commands.GPUStartTime;
            if (last) {
                std::memcpy(length, b.length.contents, outs * 2);
                std::memcpy(dist, b.dist.contents, outs * 2);
                std::memcpy(sublen, b.sublen.contents, outs * 48);
            }
        }
        return true;
    }

private:
    struct ZopfliBuffers {
        id<MTLBuffer> in = nil;
        id<MTLBuffer> same = nil;
        id<MTLBuffer> val2 = nil;
        id<MTLBuffer> prev1 = nil;
        id<MTLBuffer> prev2 = nil;
        id<MTLBuffer> length = nil;
        id<MTLBuffer> dist = nil;
        id<MTLBuffer> sublen = nil;
    };
    ZopfliBuffers zopfli_[kSlots];
    struct Buffers {
        id<MTLBuffer> samples = nil;
        id<MTLBuffer> qc = nil;
        id<MTLBuffer> info = nil;
        id<MTLBuffer> out = nil;
        id<MTLBuffer> counts = nil;
    };
    Buffers buffers_[kSlots];
};

} // namespace

Backend* metal_backend() {
    // set up once: no device, or kernels that don't build, leave none
    static MetalBackend* const instance = []() -> MetalBackend* {
        @autoreleasepool {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (device == nil) return nullptr;
            NSError* error = nil;
            id<MTLLibrary> library = [device newLibraryWithSource:@(kFlacLpcMetal) options:nil error:&error];
            if (library == nil) {
                Logger::log(LogLevel::Error, std::string("GPU kernels don't build: ") +
                            error.localizedDescription.UTF8String, "GPU");
                return nullptr;
            }
            id<MTLComputePipelineState> counts = pipeline(device, library, @"lpc_counts");
            id<MTLComputePipelineState> fold = pipeline(device, library, @"lpc_fold");
            id<MTLComputePipelineState> walk = pipeline(device, library, @"zopfli_walk");
            // both run 256 threads to a threadgroup
            if (counts == nil || fold == nil || walk == nil || counts.maxTotalThreadsPerThreadgroup < kMaxParts ||
                fold.maxTotalThreadsPerThreadgroup < kMaxParts) {
                Logger::log(LogLevel::Error, "GPU pipelines can't be created", "GPU");
                return nullptr;
            }
            auto* m = new MetalBackend;
            m->device = device;
            m->queue = [device newCommandQueue];
            m->counts = counts;
            m->fold = fold;
            m->walk = walk;
            m->device_name = device.name.UTF8String;
            return m;
        }
    }();
    return instance;
}

} // namespace chisel::gpu::detail
