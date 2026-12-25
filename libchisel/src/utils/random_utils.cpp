//
// Created by Giuseppe Francione on 07/10/25.
//

#include "../../include/random_utils.hpp"


namespace chisel {

unsigned long long RandomUtils::next_u64() {
    thread_local std::mt19937_64 rng{std::random_device{}()};
    thread_local std::uniform_int_distribution<unsigned long long> dist;
    return dist(rng);
}

std::string RandomUtils::random_suffix() {
    return std::to_string(next_u64());
}

} // namespace chisel