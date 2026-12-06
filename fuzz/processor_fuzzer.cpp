// libFuzzer harness: feeds each input to one processor, picked with CHISEL_FUZZ_PROCESSOR (a class name),
// through every entry point the executor uses on a file of that format

#include "processor_registry.hpp"
#include "processor.hpp"
#include "options.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

chisel::IProcessor* target = nullptr;
std::string extension;
fs::path work_dir;

void clear_work_dir() {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(work_dir, ec)) fs::remove_all(entry.path(), ec);
}

} // namespace

extern "C" int LLVMFuzzerInitialize(int*, char***) {
    static chisel::ProcessorRegistry registry;
    const char* name = std::getenv("CHISEL_FUZZ_PROCESSOR");
    for (const auto& processor : registry.all()) {
        if (name && processor->get_name() == name) target = processor.get();
    }
    if (!target) {
        std::fprintf(stderr, "set CHISEL_FUZZ_PROCESSOR to one of:");
        for (const auto& processor : registry.all()) std::fprintf(stderr, " %.*s", static_cast<int>(processor->get_name().size()), processor->get_name().data());
        std::fprintf(stderr, "\n");
        std::abort();
    }
    const char* ext = std::getenv("CHISEL_FUZZ_EXTENSION");
    extension = ext ? ext : std::string(target->get_supported_extensions().front());
    work_dir = fs::temp_directory_path() / ("chisel-fuzz-" + std::to_string(getpid()));
    fs::create_directories(work_dir);
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, const size_t size) {
    const fs::path input = work_dir / ("input" + extension);
    {
        std::ofstream out(input, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    }
    chisel::ProcessingOptions options;
    options.iterations = 1;
    options.iterations_large = 1;
    std::error_code ec;
    // exceptions are how processors reject input; only crashes and sanitizer reports count
    try {
        if (target->can_extract_contents()) {
            if (auto content = target->prepare_extraction(input)) {
                try {
                    const fs::path rebuilt = target->finalize_extraction(*content, options);
                    if (!rebuilt.empty()) fs::remove(rebuilt, ec);
                } catch (...) {
                }
                if (!content->temp_dir.empty()) fs::remove_all(content->temp_dir, ec);
            }
        }
    } catch (...) {
    }
    try {
        if (target->can_recompress()) {
            const fs::path output = work_dir / ("output" + extension);
            target->recompress(input, output, options);
            if (fs::exists(output, ec)) {
                static_cast<void>(target->raw_equal(input, output));
            }
        }
    } catch (...) {
    }
    clear_work_dir();
    return 0;
}
