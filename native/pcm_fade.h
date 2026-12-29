#pragma once

#include <cstddef>
#include <cstdint>

// Scale in units of the significant bits, then restore MSB alignment. The
// source may alias the destination. Used only at explicit discontinuities.
inline void scale_pcm_frame(uint8_t *dst, const uint8_t *src, unsigned channels,
                            unsigned slot, unsigned bits, int step, int total) noexcept {
    if (slot < 2 || slot > 4 || !bits || bits > slot * 8 || total <= 0) return;
    const unsigned pad = slot * 8 - bits;
    for (unsigned c = 0; c < channels; ++c, dst += slot, src += slot) {
        uint32_t raw = 0;
        for (unsigned b = 0; b < slot; ++b) raw |= uint32_t(src[b]) << (8 * b);
        int64_t sample = raw >> pad;
        if (sample & (int64_t{1} << (bits - 1))) sample -= int64_t{1} << bits;
        raw = static_cast<uint32_t>(sample * step / total) << pad;
        for (unsigned b = 0; b < slot; ++b) dst[b] = static_cast<uint8_t>(raw >> (8 * b));
    }
}
