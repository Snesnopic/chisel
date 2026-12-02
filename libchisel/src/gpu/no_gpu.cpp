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

} // namespace chisel::gpu
