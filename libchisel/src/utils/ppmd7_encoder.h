//
// Created by Giuseppe Francione on 01/01/27.
//

/**
 * @file ppmd7_encoder.h
 * @brief C interface of the PPMd var.H encoder.
 */
#ifndef CHISEL_PPMD7_ENCODER_H
#define CHISEL_PPMD7_ENCODER_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { CHISEL_PPMD7_OK = 0, CHISEL_PPMD7_NO_MEMORY = 1, CHISEL_PPMD7_STOPPED = 2 };

/// @brief Fills a buffer with the next bytes to encode and returns how many there are, 0 or less at the end.
typedef long (*chisel_ppmd7_read)(void* user, unsigned char* data, size_t size);
/// @brief Takes encoded bytes; returns 0 to stop the encoder.
typedef int (*chisel_ppmd7_write)(void* user, const unsigned char* data, size_t size);

/// @brief Encodes what @p read gives with a model of the given order and memory, as 7z stores it.
int chisel_ppmd7_encode(unsigned order, unsigned memory, chisel_ppmd7_read read, chisel_ppmd7_write write, void* user);

#ifdef __cplusplus
}
#endif

#endif // CHISEL_PPMD7_ENCODER_H
