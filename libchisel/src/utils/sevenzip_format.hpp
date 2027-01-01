//
// Created by Giuseppe Francione on 01/01/27.
//

/**
 * @file sevenzip_format.hpp
 * @brief Reads and writes the header of a 7z file; its files section stays as raw bytes.
 */
#ifndef CHISEL_SEVENZIP_FORMAT_HPP
#define CHISEL_SEVENZIP_FORMAT_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace chisel::sevenzip {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint64_t kStart = 32; ///< size of the signature header, which the stored offsets count from

// method ids as 7-Zip writes them
inline const Bytes kCopy{0x00}, kDelta{0x03}, kArm64{0x0A}, kLzma2{0x21}, kLzma{0x03, 0x01, 0x01}, kPpmd{0x03, 0x04, 0x01},
    kX86{0x03, 0x03, 0x01, 0x03}, kBcj2{0x03, 0x03, 0x01, 0x1B}, kPowerPc{0x03, 0x03, 0x02, 0x05},
    kIa64{0x03, 0x03, 0x04, 0x01}, kArm{0x03, 0x03, 0x05, 0x01}, kArmThumb{0x03, 0x03, 0x07, 0x01}, kSparc{0x03, 0x03, 0x08, 0x05};

struct Coder {
    Bytes method;
    Bytes properties{};
    std::uint64_t inputs = 1;
    std::uint64_t outputs = 1;
};

/**
 * @brief A block: files compressed one after the other through a chain of coders ("folder" in 7-Zip's sources).
 */
struct Block {
    std::vector<Coder> coders;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> bindings; ///< input and output tied together
    std::vector<std::uint64_t> packed;                             ///< inputs read from the file
    std::vector<std::uint64_t> sizes;                              ///< of each output
    std::vector<std::uint64_t> pack_sizes;                         ///< of each input read from the file
    std::uint64_t pack_at = 0;                                     ///< offset of the first of them in the file
    std::size_t files = 0;

    /// @brief Returns the size of the block's content.
    [[nodiscard]] std::uint64_t size() const;
    [[nodiscard]] std::uint64_t pack_size() const;
    /// @brief Returns the largest dictionary of its LZMA and LZMA2 coders.
    [[nodiscard]] std::uint64_t dictionary() const;
};

/**
 * @brief The content of one file.
 */
struct Stream {
    std::uint64_t size = 0;
    std::optional<std::uint32_t> crc;
};

struct FileInfo {
    std::string name; ///< in UTF-8, lone surrogates included
    bool has_stream = true;
    std::uint32_t attributes = 0;
};

struct Header {
    std::array<std::uint8_t, 2> version{};
    Bytes before;  ///< archive properties, raw
    Bytes section; ///< files section, raw, with its id
    std::vector<Block> blocks;
    std::vector<Stream> streams; ///< of all the blocks, in order
    std::vector<FileInfo> files;
};

/**
 * @brief Reads the header of a 7z file.
 * @param why Set to the reason when it can't be rewritten exactly.
 */
std::optional<Header> read_header(const std::filesystem::path& file, std::string& why);

/**
 * @brief Writes the header for the same files with new blocks and streams, compressed when that makes it smaller.
 * @param packed Size of all the packed data, which starts right after the signature header.
 * @return What goes after the packed data, then the signature header.
 */
std::pair<Bytes, Bytes> write_header(const Header& header, std::uint64_t packed);

} // namespace chisel::sevenzip

#endif // CHISEL_SEVENZIP_FORMAT_HPP
