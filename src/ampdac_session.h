#pragma once

#include "ampdac.h"
#include "ampdac_kernel.h"
#include "dac_quirks.h"
#include "dop_formatter.h"
#include "uac2_descriptor_parser.h"
#include "usb_driver_context.h"

#include <atomic>
#include <vector>

// Private session state. The public C handle remains opaque.
struct ampdac_session {
    UsbDriverContext *ctx = nullptr;
    Uac2StreamingEndpointInfo endpoint{};
    ampdac_pcm_format format = AMPDAC_PCM_S32LE;
    std::atomic<float> volume{1.0f};
    bool configured = false;
    bool started = false;
    bool transfers_started = false;
    bool dsd = false;
    bool native_dsd = false;
    uint8_t dop_marker = kDopMarkerA;
    int pcm_fade_in_left = 0;
    int pcm_fade_in_total = 0;
    bool strict_pcm = false;
    bool draining = false;
    bool probe_dop = false;
    std::size_t leading_zeros = 0;
    std::vector<uint8_t> probe_frames;
    std::vector<uint8_t> dsd_carry;
    AmpdacKernelClaim kernel{};
    DacIdentity device{};
    bool host_volume = false;  // Host buttons and a writable Feature Unit.
};
