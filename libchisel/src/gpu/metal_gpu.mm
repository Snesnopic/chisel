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

private:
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
            // both run 256 threads to a threadgroup
            if (counts == nil || fold == nil || counts.maxTotalThreadsPerThreadgroup < kMaxParts ||
                fold.maxTotalThreadsPerThreadgroup < kMaxParts) {
                Logger::log(LogLevel::Error, "GPU pipelines can't be created", "GPU");
                return nullptr;
            }
            auto* m = new MetalBackend;
            m->device = device;
            m->queue = [device newCommandQueue];
            m->counts = counts;
            m->fold = fold;
            m->device_name = device.name.UTF8String;
            return m;
        }
    }();
    return instance;
}

} // namespace chisel::gpu::detail
