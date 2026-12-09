#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

/**
 * Describes the exact integer PCM representation accepted by a negotiated
 * USB Audio Class streaming endpoint.
 *
 * UAC2 distinguishes the physical subslot width from the number of meaningful
 * sample bits. For example, a DAC may advertise 24 valid bits in a four-byte
 * subslot. A three-byte subslot is the packed 24-bit fallback used only when
 * the DAC has no four-byte PCM alternate of that width. A two-byte slot is
 * the 16-bit alternate. Keeping both values together prevents producers from
 * inventing a wire layout from the source file's bit depth.
 */
struct UsbPcmWireFormat {
    uint32_t sample_rate_hz = 0;
    uint8_t channel_count = 0;
    uint8_t subslot_bytes = 4;
    uint8_t valid_bits = 32;
    /**
     * File order is Left then Right. Set when the endpoint's bmChannelConfig
     * puts a right-side position in slot 1 and a left-side position in slot 2.
     * Producers exchange the two subslots before the bytes enter the ring.
     */
    bool swap_channels = false;

    /**
     * Returns whether the format can be represented by the direct USB PCM
     * formatter.
     */
    [[nodiscard]] constexpr bool is_valid() const noexcept
    {
        const bool slot4 = subslot_bytes == 4 && valid_bits > 0 && valid_bits <= 32;
        const bool slot3 = subslot_bytes == 3 && valid_bits > 0 && valid_bits <= 24;
        const bool slot2 = subslot_bytes == 2 && valid_bits > 0 && valid_bits <= 16;
        return sample_rate_hz > 0 &&
               channel_count > 0 &&
               (slot4 || slot3 || slot2);
    }

    /**
     * Returns the number of bytes occupied by one interleaved PCM frame.
     */
    [[nodiscard]] constexpr std::size_t bytes_per_frame() const noexcept
    {
        return static_cast<std::size_t>(channel_count) * subslot_bytes;
    }
};

/**
 * Exchange the two subslots of every whole stereo frame in [pcm, pcm+bytes).
 *
 * No-op unless the endpoint asked for a swap and the buffer is interleaved
 * stereo. A trailing partial frame is left untouched.
 */
inline void apply_stereo_channel_order(
        uint8_t *pcm,
        std::size_t bytes,
        const UsbPcmWireFormat &fmt) noexcept
{
    if (pcm == nullptr || !fmt.swap_channels || fmt.channel_count != 2U) return;
    const std::size_t slot = fmt.subslot_bytes;
    if (slot == 0U || slot > 8U) return;
    const std::size_t frame = slot * 2U;
    if (bytes < frame) return;
    const std::size_t whole = bytes - (bytes % frame);
    uint8_t tmp[8];
    for (std::size_t off = 0; off < whole; off += frame) {
        std::memcpy(tmp, pcm + off, slot);
        std::memcpy(pcm + off, pcm + off + slot, slot);
        std::memcpy(pcm + off + slot, tmp, slot);
    }
}
