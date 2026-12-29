//
// Created by Giuseppe Francione on 29/12/26.
//

/**
 * @file libarchive_names.c
 * @brief Built in place of libarchive's archive_string.c, which composes the Unicode names it reads (and decomposes
 * them on Apple): here they stay as stored, so that a rebuilt archive has the same ones.
 */

#define archive_string_conversion_from_charset libarchive_conversion_from_charset
#include "archive_string.c"
#undef archive_string_conversion_from_charset

struct archive_string_conv* archive_string_conversion_from_charset(struct archive* a, const char* charset, int best_effort) {
    struct archive_string_conv* sc = libarchive_conversion_from_charset(a, charset, best_effort);
    if (sc != NULL && (sc->flag & (SCONV_NORMALIZATION_C | SCONV_NORMALIZATION_D)) != 0) {
        sc->flag &= ~(SCONV_NORMALIZATION_C | SCONV_NORMALIZATION_D);
        setup_converter(sc);
    }
    return sc;
}
