#pragma once

#include "ampdac.h"
#include "dac_quirks.h"
#include "uac2_descriptor_parser.h"
#include "uac2_dsd_detector.h"

#include <cstdint>
#include <tuple>
#include <vector>

namespace pcm {

// Float is a decoder representation, not a claim of 32 bits of integer precision.
constexpr unsigned integer_bits(ampdac_pcm_format format) noexcept {
    return format == AMPDAC_PCM_S16LE ? 16 :
           format == AMPDAC_PCM_S24_3LE ? 24 :
           format == AMPDAC_PCM_S32LE ? 32 : 0;
}

inline bool is_pcm(const Uac2AsGeneralInfo &as) noexcept {
    return as.is_present && as.format_type == UAC2_FORMAT_TYPE_I &&
           (as.bm_formats & UAC_FORMAT_TYPE_I_PCM) &&
           !uac2_classify_endpoint_dsd(as).is_native_dsd;
}

// The ISO scheduler sends one packet per 125 us. A maximum packet size
// is a bandwidth limit, not evidence that the clock supports a given rate.
inline bool can_carry(const Uac2StreamingEndpointInfo &ep, const ampdac_pcm_config &cfg,
                      bool strict) noexcept {
    const auto &as = ep.as_general;
    if (!is_pcm(as) || as.subslot_size < 2 || as.subslot_size > 4 ||
        as.bit_resolution > 8 * as.subslot_size) return false;
    if (as.nr_channels != cfg.channels && (strict || as.nr_channels != 0)) return false;
    if (strict && (!as.bit_resolution || ep.endpoint_interval != 1)) return false;
    const uint64_t frames = (uint64_t(cfg.sample_rate_hz) + 7999) / 8000;
    return frames * as.subslot_size * cfg.channels <= ep.effective_bytes_per_uframe;
}

// Compare precision first. For equal precision keep the established slot
// preference (16 in 2 bytes; 24 in 4 rather than 3) and then the alt number.
inline const Uac2StreamingEndpointInfo *select(
        const std::vector<Uac2StreamingEndpointInfo> &candidates,
        const ampdac_pcm_config &cfg, ampdac_pcm_policy policy, DacQuirks quirks) noexcept {
    const bool strict = policy == AMPDAC_PCM_STRICT;
    const unsigned source = integer_bits(cfg.format);
    if (strict && (!source || cfg.volume != 1.0f)) return nullptr;
    const unsigned target = source ? source : (quirks.prefer_narrow_float ? 16 : 32);
    const Uac2StreamingEndpointInfo *best = nullptr;
    std::tuple<bool, int, int, int> best_rank{};
    for (const auto &ep : candidates) {
        if (!can_carry(ep, cfg, strict)) continue;
        const auto &as = ep.as_general;
        const unsigned bits = as.bit_resolution ? as.bit_resolution : 8 * as.subslot_size;
        if (strict && bits < target) continue;
        // Prefer any lossless fit to truncation. Compatibility only: if none
        // fits, take the widest available format below the target.
        const bool truncates = bits < target;
        const int slot_rank = bits <= 16 && as.subslot_size == 2 ? 0 :
                              as.subslot_size == 4 ? 1 : 2;
        const auto rank = std::make_tuple(truncates, truncates ? -int(bits) : int(bits),
                                          slot_rank, int(ep.alt_setting));
        if (!best || rank < best_rank) {
            best = &ep;
            best_rank = rank;
        }
    }
    return best;
}

} // namespace pcm
