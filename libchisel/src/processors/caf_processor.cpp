//
// Created by Giuseppe Francione on 24/12/26.
//

#include "../../include/caf_processor.hpp"
#include "../utils/alac_config.hpp"
#include <stdexcept>

/**
 * @file caf_processor.cpp
 * @brief Hands CAF files to alacout.
 */

namespace chisel {

namespace fs = std::filesystem;

void CafProcessor::recompress(const fs::path& input_path, const fs::path& output_path, const ProcessingOptions&) {
    alacout::Config cfg = alac_config(get_name());
    cfg.strip_padding = true;
    if (!alacout::pack_file(input_path, output_path, cfg)) {
        // damaged, or laid out in a way alacout doesn't know
        fs::copy_file(input_path, output_path, fs::copy_options::overwrite_existing);
    }
}

bool CafProcessor::raw_equal(const fs::path& a, const fs::path& b) const {
    return alacout::verify_equal(a, b, alac_config(get_name()));
}

} // namespace chisel
