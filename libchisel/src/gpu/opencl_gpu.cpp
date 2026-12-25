//
// Created by Giuseppe Francione on 03/12/26.
//

#include "../../include/logger.hpp"
#include "gpu_backend.hpp"
#include "opencl_kernels.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define CHISEL_CL_CALL __stdcall
#else
#include <dlfcn.h>
#define CHISEL_CL_CALL
#endif

namespace chisel::gpu::detail {

namespace {

// the OpenCL 1.2 types, constants and entry points used here, from the Khronos headers; the library is
// loaded at run time, so the binary runs where there is none
using cl_int = int32_t;
using cl_uint = uint32_t;
using cl_ulong = uint64_t;
using cl_bool = cl_uint;
using cl_platform_id = struct cl_platform_id_*;
using cl_device_id = struct cl_device_id_*;
using cl_context = struct cl_context_*;
using cl_command_queue = struct cl_command_queue_*;
using cl_mem = struct cl_mem_*;
using cl_program = struct cl_program_*;
using cl_kernel = struct cl_kernel_*;

constexpr cl_int CL_SUCCESS = 0;
constexpr cl_bool CL_FALSE = 0;
constexpr cl_bool CL_TRUE = 1;
constexpr cl_uint CL_PLATFORM_NAME = 0x0902;
constexpr cl_ulong CL_DEVICE_TYPE_CPU = 1 << 1;
constexpr cl_ulong CL_DEVICE_TYPE_GPU = 1 << 2;
constexpr cl_ulong CL_DEVICE_TYPE_ACCELERATOR = 1 << 3;
constexpr cl_ulong CL_DEVICE_TYPE_ALL = 0xFFFFFFFF;
constexpr cl_uint CL_DEVICE_TYPE = 0x1000;
constexpr cl_uint CL_DEVICE_MAX_COMPUTE_UNITS = 0x1002;
constexpr cl_uint CL_DEVICE_MAX_CLOCK_FREQUENCY = 0x100C;
constexpr cl_uint CL_DEVICE_AVAILABLE = 0x1027;
constexpr cl_uint CL_DEVICE_COMPILER_AVAILABLE = 0x1028;
constexpr cl_uint CL_DEVICE_NAME = 0x102B;
constexpr cl_uint CL_DEVICE_HOST_UNIFIED_MEMORY = 0x1035;
constexpr cl_uint CL_PROGRAM_BUILD_LOG = 0x1183;
constexpr cl_uint CL_KERNEL_WORK_GROUP_SIZE = 0x11B0;
constexpr cl_ulong CL_MEM_READ_WRITE = 1 << 0;
constexpr cl_ulong CL_MEM_WRITE_ONLY = 1 << 1;
constexpr cl_ulong CL_MEM_READ_ONLY = 1 << 2;
constexpr cl_ulong CL_MEM_HOST_NO_ACCESS = 1 << 9;

struct Api {
    cl_int(CHISEL_CL_CALL* GetPlatformIDs)(cl_uint, cl_platform_id*, cl_uint*);
    cl_int(CHISEL_CL_CALL* GetPlatformInfo)(cl_platform_id, cl_uint, std::size_t, void*, std::size_t*);
    cl_int(CHISEL_CL_CALL* GetDeviceIDs)(cl_platform_id, cl_ulong, cl_uint, cl_device_id*, cl_uint*);
    cl_int(CHISEL_CL_CALL* GetDeviceInfo)(cl_device_id, cl_uint, std::size_t, void*, std::size_t*);
    cl_context(CHISEL_CL_CALL* CreateContext)(const intptr_t*, cl_uint, const cl_device_id*, void*, void*, cl_int*);
    cl_command_queue(CHISEL_CL_CALL* CreateCommandQueue)(cl_context, cl_device_id, cl_ulong, cl_int*);
    cl_program(CHISEL_CL_CALL* CreateProgramWithSource)(cl_context, cl_uint, const char**, const std::size_t*,
                                                        cl_int*);
    cl_int(CHISEL_CL_CALL* BuildProgram)(cl_program, cl_uint, const cl_device_id*, const char*, void*, void*);
    cl_int(CHISEL_CL_CALL* GetProgramBuildInfo)(cl_program, cl_device_id, cl_uint, std::size_t, void*, std::size_t*);
    cl_kernel(CHISEL_CL_CALL* CreateKernel)(cl_program, const char*, cl_int*);
    cl_int(CHISEL_CL_CALL* GetKernelWorkGroupInfo)(cl_kernel, cl_device_id, cl_uint, std::size_t, void*,
                                                   std::size_t*);
    cl_mem(CHISEL_CL_CALL* CreateBuffer)(cl_context, cl_ulong, std::size_t, void*, cl_int*);
    cl_int(CHISEL_CL_CALL* ReleaseMemObject)(cl_mem);
    cl_int(CHISEL_CL_CALL* SetKernelArg)(cl_kernel, cl_uint, std::size_t, const void*);
    cl_int(CHISEL_CL_CALL* EnqueueWriteBuffer)(cl_command_queue, cl_mem, cl_bool, std::size_t, std::size_t,
                                               const void*, cl_uint, const void*, void*);
    cl_int(CHISEL_CL_CALL* EnqueueReadBuffer)(cl_command_queue, cl_mem, cl_bool, std::size_t, std::size_t, void*,
                                              cl_uint, const void*, void*);
    cl_int(CHISEL_CL_CALL* EnqueueNDRangeKernel)(cl_command_queue, cl_kernel, cl_uint, const std::size_t*,
                                                 const std::size_t*, const std::size_t*, cl_uint, const void*,
                                                 void*);
};

// the system's OpenCL library (the ICD loader the GPU drivers install), never unloaded
bool load(Api& api) {
#ifdef _WIN32
    HMODULE library = LoadLibraryExW(L"OpenCL.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (library == nullptr) return false;
    const auto find = [library](const char* name) { return reinterpret_cast<void*>(GetProcAddress(library, name)); };
#else
#ifdef __APPLE__
    void* library = dlopen("/System/Library/Frameworks/OpenCL.framework/OpenCL", RTLD_NOW | RTLD_LOCAL);
#else
    void* library = dlopen("libOpenCL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) library = dlopen("libOpenCL.so", RTLD_NOW | RTLD_LOCAL);
#endif
    if (library == nullptr) return false;
    const auto find = [library](const char* name) { return dlsym(library, name); };
#endif
    bool all = true;
    const auto bind = [&](auto& fn, const char* name) {
        void* address = find(name);
        all = all && address != nullptr;
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(address);
    };
    bind(api.GetPlatformIDs, "clGetPlatformIDs");
    bind(api.GetPlatformInfo, "clGetPlatformInfo");
    bind(api.GetDeviceIDs, "clGetDeviceIDs");
    bind(api.GetDeviceInfo, "clGetDeviceInfo");
    bind(api.CreateContext, "clCreateContext");
    bind(api.CreateCommandQueue, "clCreateCommandQueue");
    bind(api.CreateProgramWithSource, "clCreateProgramWithSource");
    bind(api.BuildProgram, "clBuildProgram");
    bind(api.GetProgramBuildInfo, "clGetProgramBuildInfo");
    bind(api.CreateKernel, "clCreateKernel");
    bind(api.GetKernelWorkGroupInfo, "clGetKernelWorkGroupInfo");
    bind(api.CreateBuffer, "clCreateBuffer");
    bind(api.ReleaseMemObject, "clReleaseMemObject");
    bind(api.SetKernelArg, "clSetKernelArg");
    bind(api.EnqueueWriteBuffer, "clEnqueueWriteBuffer");
    bind(api.EnqueueReadBuffer, "clEnqueueReadBuffer");
    bind(api.EnqueueNDRangeKernel, "clEnqueueNDRangeKernel");
    return all;
}

std::string text_info(const Api& api, cl_device_id device, const cl_uint what) {
    std::size_t size = 0;
    if (api.GetDeviceInfo(device, what, 0, nullptr, &size) != CL_SUCCESS || size == 0) return {};
    std::string text(size, '\0');
    if (api.GetDeviceInfo(device, what, size, text.data(), nullptr) != CL_SUCCESS) return {};
    text.resize(text.find('\0') == std::string::npos ? text.size() : text.find('\0'));
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
    return text;
}

std::string platform_name(const Api& api, cl_platform_id platform) {
    std::size_t size = 0;
    if (api.GetPlatformInfo(platform, CL_PLATFORM_NAME, 0, nullptr, &size) != CL_SUCCESS || size == 0) return {};
    std::string text(size, '\0');
    if (api.GetPlatformInfo(platform, CL_PLATFORM_NAME, size, text.data(), nullptr) != CL_SUCCESS) return {};
    text.resize(text.find('\0') == std::string::npos ? text.size() : text.find('\0'));
    return text;
}

template <typename T>
T scalar_info(const Api& api, cl_device_id device, const cl_uint what, const T fallback) {
    T value{};
    return api.GetDeviceInfo(device, what, sizeof(T), &value, nullptr) == CL_SUCCESS ? value : fallback;
}

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

struct Candidate {
    cl_platform_id platform = nullptr;
    cl_device_id device = nullptr;
    std::string name;
    uint64_t score = 0;
};

// a GPU (or accelerator), discrete ones first, then by compute units times clock; CHISEL_OPENCL_DEVICE picks
// the first device whose "platform: device" name contains it instead, of any type (development)
bool choose(const Api& api, Candidate& chosen) {
    cl_uint platforms = 0;
    if (api.GetPlatformIDs(0, nullptr, &platforms) != CL_SUCCESS || platforms == 0) return false;
    std::vector<cl_platform_id> ids(platforms);
    if (api.GetPlatformIDs(platforms, ids.data(), nullptr) != CL_SUCCESS) return false;
    const std::string wanted = lower(environment("CHISEL_OPENCL_DEVICE").value_or(""));
    bool found = false;
    for (cl_platform_id platform : ids) {
        cl_uint devices = 0;
        if (api.GetDeviceIDs(platform, CL_DEVICE_TYPE_ALL, 0, nullptr, &devices) != CL_SUCCESS || devices == 0) {
            continue;
        }
        std::vector<cl_device_id> device_ids(devices);
        if (api.GetDeviceIDs(platform, CL_DEVICE_TYPE_ALL, devices, device_ids.data(), nullptr) != CL_SUCCESS) {
            continue;
        }
        const std::string platform_text = platform_name(api, platform);
        for (cl_device_id device : device_ids) {
            if (scalar_info<cl_bool>(api, device, CL_DEVICE_AVAILABLE, CL_FALSE) == CL_FALSE ||
                scalar_info<cl_bool>(api, device, CL_DEVICE_COMPILER_AVAILABLE, CL_FALSE) == CL_FALSE) {
                continue;
            }
            Candidate c{.platform = platform, .device = device, .name = text_info(api, device, CL_DEVICE_NAME)};
            const std::string full = platform_text + ": " + c.name;
            Logger::log(LogLevel::Debug, "OpenCL device: " + full, "GPU");
            if (!wanted.empty()) {
                if (!found && lower(full).find(wanted) != std::string::npos) {
                    chosen = c;
                    found = true;
                }
                continue;
            }
            const auto type = scalar_info<cl_ulong>(api, device, CL_DEVICE_TYPE, CL_DEVICE_TYPE_CPU);
            if ((type & (CL_DEVICE_TYPE_GPU | CL_DEVICE_TYPE_ACCELERATOR)) == 0) continue;
            const bool discrete = scalar_info<cl_bool>(api, device, CL_DEVICE_HOST_UNIFIED_MEMORY, CL_TRUE) == CL_FALSE;
            c.score = (discrete ? uint64_t{1} << 40 : 0) +
                      uint64_t{scalar_info<cl_uint>(api, device, CL_DEVICE_MAX_COMPUTE_UNITS, 1)} *
                          scalar_info<cl_uint>(api, device, CL_DEVICE_MAX_CLOCK_FREQUENCY, 1);
            if (!found || c.score > chosen.score) {
                chosen = c;
                found = true;
            }
        }
    }
    return found;
}

std::size_t round_up(const std::size_t n, const std::size_t to) {
    return (n + to - 1) / to * to;
}

class OpenClBackend final : public Backend {
public:
    Api api{};
    cl_device_id device = nullptr;
    cl_context context = nullptr;
    cl_program program = nullptr;
    // one queue for both slots, as Metal has: the next batch waits in it, so the GPU never idles. Mesa's
    // radeonsi crashed (si_launch_grid, Van Gogh) with a queue per slot: each queue is its own driver context,
    // and two contexts running the same kernel at once raced on its shader object
    cl_command_queue queue = nullptr;
    std::string device_name;
    std::size_t counts_rows = 8; // work-items per candidate column in a counts work-group (32 x rows)

    std::string name() const override { return device_name; }

    // the driver compiles the kernels here: 0.7 s, several more on a first run
    bool prepare(std::string& error) override {
        std::call_once(prepared_, [&] {
            if (build(error_) && init_slots(error_)) return;
            if (error_.empty()) error_ = "OpenCL can't be set up";
        });
        error = error_;
        return error_.empty();
    }

    bool build(std::string& error) {
        const std::string source(reinterpret_cast<const char*>(kFlacLpcCl), sizeof(kFlacLpcCl));
        const char* text = source.c_str();
        const std::size_t length = source.size();
        cl_int err = CL_SUCCESS;
        program = api.CreateProgramWithSource(context, 1, &text, &length, &err);
        if (err == CL_SUCCESS) err = api.BuildProgram(program, 1, &device, "", nullptr, nullptr);
        if (err == CL_SUCCESS) return true;
        std::string log;
        std::size_t size = 0;
        if (program != nullptr &&
            api.GetProgramBuildInfo(program, device, CL_PROGRAM_BUILD_LOG, 0, nullptr, &size) == CL_SUCCESS &&
            size > 1) {
            log.resize(size);
            api.GetProgramBuildInfo(program, device, CL_PROGRAM_BUILD_LOG, size, log.data(), nullptr);
            log.resize(std::min<std::size_t>(log.find('\0'), 4000));
        }
        error = "the kernels don't build (OpenCL error " + std::to_string(err) + "): " + log;
        return false;
    }

    // kernels per slot: a kernel's arguments can't be set from two threads at once
    bool init_slots(std::string& error) {
        cl_int err = CL_SUCCESS;
        queue = api.CreateCommandQueue(context, device, 0, &err);
        if (err != CL_SUCCESS) return fail(error, "creating a queue", err);
        for (Slot& s : slots_) {
            s.counts = api.CreateKernel(program, "lpc_counts", &err);
            if (err != CL_SUCCESS) return fail(error, "creating lpc_counts", err);
            s.fold = api.CreateKernel(program, "lpc_fold", &err);
            if (err != CL_SUCCESS) return fail(error, "creating lpc_fold", err);
            s.walk = api.CreateKernel(program, "zopfli_walk", &err);
            if (err != CL_SUCCESS) return fail(error, "creating zopfli_walk", err);
        }
        std::size_t counts_group = 0;
        std::size_t fold_group = 0;
        api.GetKernelWorkGroupInfo(slots_[0].counts, device, CL_KERNEL_WORK_GROUP_SIZE, sizeof(counts_group),
                                   &counts_group, nullptr);
        api.GetKernelWorkGroupInfo(slots_[0].fold, device, CL_KERNEL_WORK_GROUP_SIZE, sizeof(fold_group),
                                   &fold_group, nullptr);
        if (counts_group < 32 || fold_group < 32) {
            error = "work-groups of 32 not supported";
            return false;
        }
        while (counts_rows > 1 && 32 * counts_rows > counts_group) counts_rows /= 2;
        return true;
    }

    bool price(const int slot, const Chunk& chunk, double& seconds, std::string& error) override {
        Slot& s = slots_[slot];
        const std::size_t n = chunk.count;
        const auto start = std::chrono::steady_clock::now();
        if (!ensure(s.samples, s.samples_size, std::size_t{chunk.bsize} * sizeof(int32_t), CL_MEM_READ_ONLY, error) ||
            !ensure(s.qc, s.qc_size, n * 32 * sizeof(int32_t), CL_MEM_READ_ONLY, error) ||
            !ensure(s.info, s.info_size, n * sizeof(CandidateInfo), CL_MEM_READ_ONLY, error) ||
            !ensure(s.out, s.out_size, n * sizeof(uint32_t), CL_MEM_WRITE_ONLY, error) ||
            !ensure(s.counts_buffer, s.counts_size, n * kMaxParts * 32 * sizeof(uint16_t),
                    CL_MEM_READ_WRITE | CL_MEM_HOST_NO_ACCESS, error)) {
            return false;
        }
        cl_int err = CL_SUCCESS;
        // writes and kernels run in order on the queue; the blocking read at the end waits for all of it
        if (chunk.new_samples) {
            err = api.EnqueueWriteBuffer(queue, s.samples, CL_FALSE, 0, std::size_t{chunk.bsize} * sizeof(int32_t),
                                         chunk.shifted, 0, nullptr, nullptr);
            if (err != CL_SUCCESS) return fail(error, "uploading samples", err);
        }
        err = api.EnqueueWriteBuffer(queue, s.qc, CL_FALSE, 0, n * 32 * sizeof(int32_t), chunk.qc, 0, nullptr,
                                     nullptr);
        if (err != CL_SUCCESS) return fail(error, "uploading coefficients", err);
        err = api.EnqueueWriteBuffer(queue, s.info, CL_FALSE, 0, n * sizeof(CandidateInfo), chunk.info, 0, nullptr,
                                     nullptr);
        if (err != CL_SUCCESS) return fail(error, "uploading candidates", err);
        const cl_uint bsize = chunk.bsize;
        const auto count = static_cast<cl_uint>(n);
        err = api.SetKernelArg(s.counts, 0, sizeof(cl_mem), &s.samples);
        err |= api.SetKernelArg(s.counts, 1, sizeof(cl_mem), &s.qc);
        err |= api.SetKernelArg(s.counts, 2, sizeof(cl_mem), &s.info);
        err |= api.SetKernelArg(s.counts, 3, sizeof(cl_mem), &s.counts_buffer);
        err |= api.SetKernelArg(s.counts, 4, sizeof(cl_uint), &bsize);
        err |= api.SetKernelArg(s.counts, 5, sizeof(cl_uint), &count);
        err |= api.SetKernelArg(s.fold, 0, sizeof(cl_mem), &s.counts_buffer);
        err |= api.SetKernelArg(s.fold, 1, sizeof(cl_mem), &s.info);
        err |= api.SetKernelArg(s.fold, 2, sizeof(cl_mem), &s.out);
        err |= api.SetKernelArg(s.fold, 3, sizeof(cl_uint), &bsize);
        err |= api.SetKernelArg(s.fold, 4, sizeof(cl_uint), &count);
        if (err != CL_SUCCESS) return fail(error, "setting kernel arguments", err);
        const std::size_t counts_global[2] = {round_up(n, 32), kMaxParts};
        const std::size_t counts_local[2] = {32, counts_rows};
        err = api.EnqueueNDRangeKernel(queue, s.counts, 2, nullptr, counts_global, counts_local, 0, nullptr, nullptr);
        if (err != CL_SUCCESS) return fail(error, "running lpc_counts", err);
        const std::size_t fold_global = n * 32;
        const std::size_t fold_local = 32;
        err = api.EnqueueNDRangeKernel(queue, s.fold, 1, nullptr, &fold_global, &fold_local, 0, nullptr, nullptr);
        if (err != CL_SUCCESS) return fail(error, "running lpc_fold", err);
        err = api.EnqueueReadBuffer(queue, s.out, CL_TRUE, 0, n * sizeof(uint32_t), chunk.rice_out, 0, nullptr,
                                    nullptr);
        if (err != CL_SUCCESS) return fail(error, "reading the costs", err);
        seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        return true;
    }

    bool zopfli_walk(const int slot, const ZopfliChunk& chunk, const bool last, uint16_t* length, uint16_t* dist,
                     uint8_t* sublen, double& seconds, std::string& error) override {
        Slot& s = slots_[slot];
        const std::size_t padded = chunk.bytes + 258;
        const std::size_t outs = chunk.out_positions;
        const auto start = std::chrono::steady_clock::now();
        if (!ensure(s.z_in, s.z_in_size, padded, CL_MEM_READ_ONLY, error) ||
            !ensure(s.z_same, s.z_same_size, padded * 2, CL_MEM_READ_ONLY, error) ||
            !ensure(s.z_val2, s.z_val2_size, padded * 2, CL_MEM_READ_ONLY, error) ||
            !ensure(s.z_prev1, s.z_prev1_size, padded * 2, CL_MEM_READ_ONLY, error) ||
            !ensure(s.z_prev2, s.z_prev2_size, padded * 2, CL_MEM_READ_ONLY, error) ||
            !ensure(s.z_length, s.z_length_size, outs * 2, CL_MEM_WRITE_ONLY, error) ||
            !ensure(s.z_dist, s.z_dist_size, outs * 2, CL_MEM_WRITE_ONLY, error) ||
            !ensure(s.z_sublen, s.z_sublen_size, outs * 48, CL_MEM_WRITE_ONLY, error)) {
            return false;
        }
        cl_int err = CL_SUCCESS;
        if (chunk.new_block) {
            err = api.EnqueueWriteBuffer(queue, s.z_in, CL_FALSE, 0, padded, chunk.in, 0, nullptr, nullptr);
            err |= api.EnqueueWriteBuffer(queue, s.z_same, CL_FALSE, 0, padded * 2, chunk.same, 0, nullptr, nullptr);
            err |= api.EnqueueWriteBuffer(queue, s.z_val2, CL_FALSE, 0, padded * 2, chunk.val2, 0, nullptr, nullptr);
            err |= api.EnqueueWriteBuffer(queue, s.z_prev1, CL_FALSE, 0, padded * 2, chunk.prev1, 0, nullptr,
                                          nullptr);
            err |= api.EnqueueWriteBuffer(queue, s.z_prev2, CL_FALSE, 0, padded * 2, chunk.prev2, 0, nullptr,
                                          nullptr);
            if (err != CL_SUCCESS) return fail(error, "uploading the hash", err);
        }
        const cl_mem buffers[] = {s.z_in, s.z_same, s.z_val2, s.z_prev1, s.z_prev2, s.z_length, s.z_dist, s.z_sublen};
        for (cl_uint i = 0; i < 8; ++i) err |= api.SetKernelArg(s.walk, i, sizeof(cl_mem), &buffers[i]);
        const cl_uint values[] = {chunk.instart, chunk.inend, chunk.first, chunk.count};
        for (cl_uint i = 0; i < 4; ++i) err |= api.SetKernelArg(s.walk, 8 + i, sizeof(cl_uint), &values[i]);
        if (err != CL_SUCCESS) return fail(error, "setting kernel arguments", err);
        const std::size_t global = round_up(chunk.count, 64);
        const std::size_t local = 64;
        err = api.EnqueueNDRangeKernel(queue, s.walk, 1, nullptr, &global, &local, 0, nullptr, nullptr);
        if (err != CL_SUCCESS) return fail(error, "running zopfli_walk", err);
        if (last) {
            err = api.EnqueueReadBuffer(queue, s.z_length, CL_FALSE, 0, outs * 2, length, 0, nullptr, nullptr);
            err |= api.EnqueueReadBuffer(queue, s.z_dist, CL_FALSE, 0, outs * 2, dist, 0, nullptr, nullptr);
            err |= api.EnqueueReadBuffer(queue, s.z_sublen, CL_TRUE, 0, outs * 48, sublen, 0, nullptr, nullptr);
            if (err != CL_SUCCESS) return fail(error, "reading the matches", err);
        }
        seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        return true;
    }

    static bool fail(std::string& error, const char* what, const cl_int code) {
        error = std::string("OpenCL error ") + std::to_string(code) + " " + what;
        return false;
    }

private:
    struct Slot {
        cl_kernel counts = nullptr;
        cl_kernel fold = nullptr;
        cl_kernel walk = nullptr;
        cl_mem z_in = nullptr, z_same = nullptr, z_val2 = nullptr, z_prev1 = nullptr, z_prev2 = nullptr;
        cl_mem z_length = nullptr, z_dist = nullptr, z_sublen = nullptr;
        std::size_t z_in_size = 0, z_same_size = 0, z_val2_size = 0, z_prev1_size = 0, z_prev2_size = 0;
        std::size_t z_length_size = 0, z_dist_size = 0, z_sublen_size = 0;
        cl_mem samples = nullptr;
        cl_mem qc = nullptr;
        cl_mem info = nullptr;
        cl_mem out = nullptr;
        cl_mem counts_buffer = nullptr;
        std::size_t samples_size = 0;
        std::size_t qc_size = 0;
        std::size_t info_size = 0;
        std::size_t out_size = 0;
        std::size_t counts_size = 0;
    };
    Slot slots_[kSlots];
    std::once_flag prepared_;
    std::string error_; // why the kernels can't be used, empty when they can

    bool ensure(cl_mem& buffer, std::size_t& size, const std::size_t needed, const cl_ulong flags,
                std::string& error) {
        if (buffer != nullptr && size >= needed) return true;
        if (buffer != nullptr) api.ReleaseMemObject(buffer);
        buffer = nullptr;
        size = 0;
        cl_int err = CL_SUCCESS;
        buffer = api.CreateBuffer(context, flags, needed, nullptr, &err);
        if (err != CL_SUCCESS || buffer == nullptr) {
            buffer = nullptr;
            return fail(error, "allocating a buffer", err);
        }
        size = needed;
        return true;
    }
};

OpenClBackend* create() {
    auto backend = std::make_unique<OpenClBackend>();
    Api& api = backend->api;
    if (!load(api)) {
        Logger::log(LogLevel::Debug, "no OpenCL library", "GPU");
        return nullptr;
    }
    Candidate chosen;
    if (!choose(api, chosen)) {
        Logger::log(LogLevel::Debug, "no OpenCL device", "GPU");
        return nullptr;
    }
    backend->device = chosen.device;
    backend->device_name = chosen.name + " (OpenCL)";
    cl_int err = CL_SUCCESS;
    // CL_CONTEXT_PLATFORM, then the end of the list
    const intptr_t properties[] = {0x1084, reinterpret_cast<intptr_t>(chosen.platform), 0};
    backend->context = api.CreateContext(properties, 1, &chosen.device, nullptr, nullptr, &err);
    if (err != CL_SUCCESS) {
        Logger::log(LogLevel::Error, "OpenCL context for " + chosen.name + " can't be created (error " +
                    std::to_string(err) + ")", "GPU");
        return nullptr;
    }
    return backend.release();
}

} // namespace

Backend* opencl_backend() {
    static OpenClBackend* const instance = create();
    return instance;
}

} // namespace chisel::gpu::detail
