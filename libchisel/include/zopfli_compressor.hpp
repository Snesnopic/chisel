//
// Created by Giuseppe Francione on 24/02/26.
//

/**
 * @file zopfli_compressor.hpp
 * @brief Stateless Zopfli wrapper supporting ZLIB, raw DEFLATE, and GZIP output formats.
 */

#ifndef CHISEL_ZOPFLI_COMPRESSOR_HPP
#define CHISEL_ZOPFLI_COMPRESSOR_HPP

#include <vector>
#include <span>
#include <cstddef>
#include <cstdint>

namespace chisel {

    /**
     * @brief Output container framing for ZopfliCompressor::compress() (ZLIB, raw DEFLATE, or GZIP).
     */
    enum class ZopfliFormat {
        /**
         * @brief RFC 1950 zlib stream produced by ZopfliZlibCompress() (header, DEFLATE, Adler-32).
         */
        ZLIB,

        /**
         * @brief Raw RFC 1951 dynamic-Huffman DEFLATE stream produced by ZopfliDeflate() (btype=2, final=1).
         */
        DEFLATE,

        /**
         * @brief RFC 1952 gzip stream produced by ZopfliGzipCompress() (header, DEFLATE, CRC-32 footer).
         */
        GZIP
    };

    /**
     * @brief Stateless, thread-safe Zopfli compressor integrated with ThreadPool parallelism and stop checks.
     *
     * @details This class encapsulates calls to the Zopfli library, providing
     * a unified interface for compressing raw byte buffers into Zlib, Deflate,
     * or Gzip formats. It is stateless and thread-safe.
     */
    class ZopfliCompressor {
    public:
        /**
         * @brief Compresses @p input with Zopfli (blocksplitting=1, default 15 iters); throws Interrupted on stop.
         *
         * @param input The raw input data to be compressed.
         * @param iterations Number of Zopfli iterations (0 defaults to 15).
         * @param format The desired output container format (ZLIB, DEFLATE, or GZIP).
         * @param history How many of the first bytes the reader already has: matches reach into them (DEFLATE only).
         * @return A vector containing the compressed data.
         */
        static std::vector<unsigned char> compress(
            std::span<const unsigned char> input,
            unsigned iterations,
            ZopfliFormat format = ZopfliFormat::ZLIB,
            std::size_t history = 0
        );
    };

} // namespace chisel

#endif // CHISEL_ZOPFLI_COMPRESSOR_HPP