#pragma once

#include <stddef.h>

/* DSD_U32_LE: L3 L2 L1 L0 R3 R2 R1 R0, oldest byte in the high
 * position. Both native and DoP formatters take L0 R0 L1 R1 ... */
static inline void dsd_u32_to_byte_interleaved(const unsigned char *src,
                                                unsigned char *dst, size_t frames) {
    for (size_t i = 0; i < frames; ++i, src += 8, dst += 8) {
        for (size_t j = 0; j < 4; ++j) {
            dst[2 * j] = src[3 - j];
            dst[2 * j + 1] = src[7 - j];
        }
    }
}
