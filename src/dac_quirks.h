#pragma once

#include <cstdint>

// Exceptions describe one documented behaviour, not the capabilities of a
// vendor or a codec. Unknown devices need no entry. Match bcdDevice as well
// when a workaround is known to depend on the hardware/firmware revision.
struct DacIdentity {
    uint16_t vid = 0;
    uint16_t pid = 0;
    uint16_t revision = 0;
};

struct DacQuirks {
    bool prefer_narrow_float = false;
    bool publish_volume_knob = false;
};

constexpr DacQuirks dac_quirks(DacIdentity id) noexcept {
    DacQuirks quirks{};
    // SMSL DS20: the MP3/AAC path in yamusic-rs sends F32, not S32.
    // Prefer the narrower PCM alt for float only. Never truncate integer PCM.
    if (id.vid == 0x152a && id.pid == 0x85dd) quirks.prefer_narrow_float = true;
    // FiiO KA17 can report full scale before the first streaming alt change.
    if (id.vid == 0x2972 && id.pid == 0x0093) quirks.publish_volume_knob = true;
    return quirks;
}
