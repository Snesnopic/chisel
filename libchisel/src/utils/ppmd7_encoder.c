//
// Created by Giuseppe Francione on 01/01/27.
//

/**
 * @file ppmd7_encoder.c
 * @brief PPMd var.H encoder for 7z, on the model libarchive carries. Built as part of libarchive, whose private headers it needs.
 */

#include "archive_platform.h"
#include "archive_ppmd7_private.h"
#include "ppmd7_encoder.h"

struct ByteSink {
    IByteOut out;
    chisel_ppmd7_write write;
    void* user;
    size_t used;
    int stopped;
    unsigned char buffer[1 << 16];
};

static void flush_sink(struct ByteSink* sink) {
    if (!sink->stopped && sink->used > 0 && !sink->write(sink->user, sink->buffer, sink->used)) sink->stopped = 1;
    sink->used = 0;
}

static void write_byte(void* p, const Byte b) {
    struct ByteSink* sink = (struct ByteSink*)p;
    sink->buffer[sink->used++] = b;
    if (sink->used == sizeof(sink->buffer)) flush_sink(sink);
}

int chisel_ppmd7_encode(const unsigned order, const unsigned memory, const chisel_ppmd7_read read,
                        const chisel_ppmd7_write write, void* user) {
    CPpmd7* model = (CPpmd7*)malloc(sizeof(CPpmd7));
    struct ByteSink* sink = (struct ByteSink*)calloc(1, sizeof(struct ByteSink));
    unsigned char* input = (unsigned char*)malloc(1 << 16);
    CPpmd7z_RangeEnc range;
    int result = CHISEL_PPMD7_NO_MEMORY;
    if (model != NULL) __archive_ppmd7_functions.Ppmd7_Construct(model);
    if (model != NULL && sink != NULL && input != NULL && __archive_ppmd7_functions.Ppmd7_Alloc(model, memory)) {
        long got;
        __archive_ppmd7_functions.Ppmd7_Init(model, order);
        sink->out.Write = write_byte;
        sink->write = write;
        sink->user = user;
        range.Stream = &sink->out;
        __archive_ppmd7_functions.Ppmd7z_RangeEnc_Init(&range);
        while (!sink->stopped && (got = read(user, input, 1 << 16)) > 0) {
            for (long i = 0; i < got; ++i) __archive_ppmd7_functions.Ppmd7_EncodeSymbol(model, &range, input[i]);
        }
        __archive_ppmd7_functions.Ppmd7z_RangeEnc_FlushData(&range);
        flush_sink(sink);
        result = sink->stopped ? CHISEL_PPMD7_STOPPED : CHISEL_PPMD7_OK;
    }
    if (model != NULL) __archive_ppmd7_functions.Ppmd7_Free(model);
    free(model);
    free(sink);
    free(input);
    return result;
}
