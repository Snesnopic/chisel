//
// Created by Giuseppe Francione on 11/10/25.
//

/**
 * @file mime_detector.hpp
 * @brief File and buffer MIME type detection backed by qadmimes.
 */

#ifndef CHISEL_MIME_DETECTOR_HPP
#define CHISEL_MIME_DETECTOR_HPP

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>

namespace chisel {

    /**
     * @brief Detects MIME types from filesystem paths or raw byte buffers using qadmimes.
     *
     * This class abstracts the underlying mechanism for detecting MIME types.
     */
    class MimeDetector {
    public:
        /**
         * @brief Detects a file's MIME type via qadmimes (with ZArchive, disk image, ADTS, MPEG-TS and raw video checks of its own); octet-stream on error.
         *
         * @param path The filesystem path to the file.
         * @return MIME type string (e.g., "image/jpeg"), or "application/octet-stream" if detection throws.
         */
        static std::string detect(const std::filesystem::path& path);

        /**
         * @brief Detects the MIME type of an in-memory byte span using qadmimes.
         * @param data Raw bytes to inspect.
         * @return The MIME type, or an empty string if the content isn't recognized.
         */
        static std::string detect(std::span<const uint8_t> data);
    };

} // namespace chisel
#endif //CHISEL_MIME_DETECTOR_HPP
