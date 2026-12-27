//
// Created by Giuseppe Francione on 24/09/26.
//

/**
 * @file data_uri.hpp
 * @brief Extraction and reinsertion of the base64 files embedded in text files.
 */

#ifndef CHISEL_DATA_URI_HPP
#define CHISEL_DATA_URI_HPP

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace chisel {

/**
 * @brief One deduplicated base64 payload extracted to disk with its hash and sizes.
 */
struct DataUriAsset {
    std::size_t payload_hash = 0;    ///< hash of the base64 text, whitespace removed
    std::size_t payload_length = 0;  ///< length of the base64 text, whitespace removed
    std::size_t decoded_size = 0;    ///< size of the payload as extracted
    std::filesystem::path file;
};

/**
 * @brief Extracts deduplicated image and font base64 data URIs to `asset_<n>.<ext>` files via make_dir.
 *
 * A data URI is only taken when it is quoted (whitespace is then allowed in the payload) or
 * the whole argument of a CSS url(), and its payload is canonical base64. The text of the XML
 * elements that hold a file (binary in FictionBook, office:binary-data, w:binData,
 * pkg:binaryData) is taken the same way, whatever the file is.
 * @param make_dir Called once, before the first file is written, to get the folder for the files.
 */
std::vector<DataUriAsset> extract_data_uris(std::string_view text,
                                            const std::function<std::filesystem::path()>& make_dir);

/**
 * @brief Re-encodes and substitutes data URI payloads whose extracted file shrank (< decoded_size).
 * @return The rebuilt text, or std::nullopt if no payload changed.
 */
std::optional<std::string> reinsert_data_uris(std::string_view text, const std::vector<DataUriAsset>& assets);

} // namespace chisel

#endif // CHISEL_DATA_URI_HPP
