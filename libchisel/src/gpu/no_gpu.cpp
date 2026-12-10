//
// Created by Giuseppe Francione on 01/12/26.
//

#include "../../include/gpu.hpp"

namespace chisel::gpu {

bool available() {
    return false;
}

std::string device_name() {
    return {};
}

bool verify_requested() {
    return false;
}

bool price_lpc(const int32_t*, uint32_t, int64_t, const LpcCandidate*, std::size_t, uint32_t*) {
    return false;
}

void set_zopfli_enabled(bool) {}

bool zopfli_enabled() {
    return false;
}

int zopfli_fill_cache(void*, const unsigned char*, std::size_t, std::size_t, unsigned short*, unsigned short*,
                      unsigned char*) {
    return 0;
}

} // namespace chisel::gpu
