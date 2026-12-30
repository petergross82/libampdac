#include "ampdac.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <unistd.h>
#include <vector>

#include <android/log.h>

#include "libusb/libusb.h"

#include "audio_gain.h"
#include "dop_formatter.h"
#include "dsd_playback_manager.h"
#include "dsd_wire_mode.h"
#include "native_dsd_formatter.h"
#include "pcm_wire_formatter.h"
#include "pcm_fade.h"
#include "pcm_selection.h"
#include "uac2_clock_control.h"
#include "uac2_feature_volume.h"
#include "uac2_descriptor_parser.h"
#include "uac2_dsd_detector.h"
#include "usb_device_controller.h"
#include "usb_driver_context.h"
#include "usb_iso_transfer_pool.h"
#include "usb_session_transport.h"
#include "usb_teardown.h"
#include "ampdac_session.h"

namespace {

thread_local std::string g_last_error;

using TransportLogFn = void (*)(const char *);
std::atomic<TransportLogFn> g_log{nullptr};

void trace_line(const char *line) noexcept {
    if (line == nullptr || line[0] == '\0') return;
    const TransportLogFn fn = g_log.load(std::memory_order_acquire);
    if (fn != nullptr) fn(line);
}

void set_error(const std::string &message) {
    g_last_error = message;
    trace_line(message.c_str());
}

void remember_device(ampdac_session *session, libusb_device_handle *handle) noexcept {
    libusb_device_descriptor d{};
    if (libusb_get_device_descriptor(libusb_get_device(handle), &d) != LIBUSB_SUCCESS) {
        trace_line("open: no device descriptor");
        return;
    }
    session->device = {d.idVendor, d.idProduct, d.bcdDevice};
    unsigned char vendor[96] = {0};
    unsigned char product[96] = {0};
    if (d.iManufacturer != 0) {
        (void)libusb_get_string_descriptor_ascii(handle, d.iManufacturer, vendor, sizeof vendor);
    }
    if (d.iProduct != 0) {
        (void)libusb_get_string_descriptor_ascii(handle, d.iProduct, product, sizeof product);
    }
    for (unsigned char *p = vendor; *p != 0; ++p) {
        if (*p < 32 || *p == '"') *p = ' ';
    }
    for (unsigned char *p = product; *p != 0; ++p) {
        if (*p < 32 || *p == '"') *p = ' ';
    }
    char line[320];
    std::snprintf(
            line, sizeof line,
            "open vid=%04x pid=%04x bcdDevice=%04x bcdUSB=%04x vendor=\"%s\" product=\"%s\"",
            d.idVendor, d.idProduct, d.bcdDevice, d.bcdUSB, vendor, product);
    trace_line(line);
}

void trace_alts(const std::vector<Uac2StreamingEndpointInfo> &candidates) noexcept {
    const std::size_t n = std::min(candidates.size(), static_cast<std::size_t>(24));
    for (std::size_t i = 0; i < n; ++i) {
        const Uac2StreamingEndpointInfo &c = candidates[i];
        char line[256];
        std::snprintf(
                line, sizeof line,
                "alt iface=%u alt=%u ep=0x%02x ch=%u subslot=%u bits=%u type=%u fmt=0x%08x interval=%u sync=%u usage=%u packet=%u feedback=0x%02x",
                c.interface_number,
                c.alt_setting,
                c.endpoint_address,
                c.as_general.nr_channels,
                c.as_general.subslot_size,
                c.as_general.bit_resolution,
                c.as_general.format_type,
                c.as_general.bm_formats,
                c.endpoint_interval,
                c.sync_type,
                c.usage_type,
                c.effective_bytes_per_uframe,
                c.feedback_endpoint);
        trace_line(line);
    }
}

constexpr uint32_t kIsoPoolSize = 16;
constexpr uint32_t kIsoPacketsPerTransfer = 8;
constexpr std::size_t kWriteChunkBytes = 16U * 1024U;
/* alsa/pcm_ampdac.c rejects a buffer under 64 KB. The hw pointer stays
 * put until USB consumes, so a larger prefill never arrives and the
 * stream never starts. */
constexpr std::size_t kClientBufferFloorBytes = 64U * 1024U;
/* 16 URBs of 8 high-speed microframes cover 16 ms. Aim for 50 ms
 * including this queue, subject to the client buffer limit above. */
constexpr uint32_t kPrefillMs = 50;
constexpr int kWriteTimeoutMs = 2000;
constexpr useconds_t kWritePollUs = 500U;
constexpr useconds_t kDsdPllSettleUs = 50000U;
constexpr uint32_t kDsd64Hz = 2822400U;
constexpr uint32_t kDsd128Hz = 5644800U;
constexpr uint32_t kDsd256Hz = 11289600U;
constexpr uint32_t kNativeDsdBitsPerUsbFrame = 32U;
constexpr uint32_t kDopDsdBitsPerPcmFrame = 16U;
constexpr std::size_t kDsdStereoWireBytes = 8U;
constexpr std::size_t kNativeDsdInputBytesPerFrame = 8U;
constexpr std::size_t kDopInputBytesPerFrame = 4U;

bool is_uac2_device(libusb_device *dev) {
    libusb_config_descriptor *cfg = nullptr;
    int rc = libusb_get_active_config_descriptor(dev, &cfg);
    if (rc != LIBUSB_SUCCESS) {
        rc = libusb_get_config_descriptor(dev, 0, &cfg);
    }
    if (rc != LIBUSB_SUCCESS || cfg == nullptr) {
        return false;
    }

    bool found = false;
    for (int i = 0; i < cfg->bNumInterfaces && !found; ++i) {
        const libusb_interface &iface = cfg->interface[i];
        for (int a = 0; a < iface.num_altsetting; ++a) {
            const libusb_interface_descriptor &id = iface.altsetting[a];
            if (id.bInterfaceClass == UAC_CLASS_AUDIO &&
                id.bInterfaceSubClass == UAC_SUBCLASS_AUDIOSTREAMING &&
                id.bInterfaceProtocol == UAC_PROTOCOL_VERSION_2) {
                found = true;
                break;
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    return found;
}

void fill_strings(libusb_device_handle *handle,
                  const libusb_device_descriptor &desc,
                  ampdac_device_info *info) {
    if (desc.iManufacturer != 0) {
        libusb_get_string_descriptor_ascii(
                handle, desc.iManufacturer,
                reinterpret_cast<unsigned char *>(info->manufacturer),
                static_cast<int>(sizeof(info->manufacturer) - 1));
    }
    if (desc.iProduct != 0) {
        libusb_get_string_descriptor_ascii(
                handle, desc.iProduct,
                reinterpret_cast<unsigned char *>(info->product),
                static_cast<int>(sizeof(info->product) - 1));
    }
    if (desc.iSerialNumber != 0) {
        libusb_get_string_descriptor_ascii(
                handle, desc.iSerialNumber,
                reinterpret_cast<unsigned char *>(info->serial),
                static_cast<int>(sizeof(info->serial) - 1));
    }
}

bool wire_is_zero(const uint8_t *p, std::size_t n) noexcept {
    if (p == nullptr) return true;
    for (std::size_t i = 0; i < n; ++i) {
        if (p[i] != 0) return false;
    }
    return true;
}

void apply_pcm_fade_in(uint8_t *wire, std::size_t bytes, int channels,
                       int slot, int bits, int &left, int total) noexcept {
    if (wire == nullptr || left <= 0 || total <= 0 || channels <= 0) return;
    const std::size_t bpf = static_cast<std::size_t>(channels) * slot;
    if (bytes < bpf) return;
    const std::size_t frames = bytes / bpf;
    for (std::size_t frame = 0; frame < frames && left > 0; ++frame) {
        auto *p = wire + frame * bpf;
        scale_pcm_frame(p, p, channels, slot, bits, total - left, total);
        --left;
    }
}

PcmSourceEncoding source_encoding(ampdac_pcm_format format) {
    switch (format) {
        case AMPDAC_PCM_S16LE: return PcmSourceEncoding::S16Le;
        case AMPDAC_PCM_S24_3LE: return PcmSourceEncoding::S24_3Le;
        case AMPDAC_PCM_S32LE:
        case AMPDAC_PCM_F32LE:
        default:
            return PcmSourceEncoding::S32Le;
    }
}

/**
 * File samples are Left then Right. The cluster names the wire slots.
 * Only a right-then-left pair is reordered; a zero mask stays file order.
 */
void bind_stereo_channel_order(UsbPcmWireFormat &fmt,
                               const Uac2AsGeneralInfo &as) noexcept {
    fmt.swap_channels = false;
    if (fmt.channel_count != 2U) return;
    const Uac2StereoOrder order =
            uac2_stereo_order(as.nr_channels, as.bm_channel_config);
    const char *what = "unspecified, file order Left then Right";
    int priority = ANDROID_LOG_INFO;
    if (order == Uac2StereoOrder::LeftThenRight) {
        what = "Left then Right";
    } else if (order == Uac2StereoOrder::RightThenLeft) {
        fmt.swap_channels = true;
        what = "Right then Left — swapping onto the wire";
    } else if (order == Uac2StereoOrder::NotAPair) {
        what = "cluster is not exactly one Left/Right pair — file order kept";
        priority = ANDROID_LOG_WARN;
    }
    __android_log_print(
            priority, "UsbAudioBridge",
            "bmChannelConfig=0x%08X nr=%u: %s",
            as.bm_channel_config,
            static_cast<unsigned>(as.nr_channels),
            what);
}

const Uac2StreamingEndpointInfo *match_endpoint(
        const std::vector<Uac2StreamingEndpointInfo> &candidates,
        uint8_t iface,
        uint8_t alt,
        uint8_t endpoint_address) {
    for (const auto &ep : candidates) {
        if (ep.interface_number == iface &&
            ep.alt_setting == alt &&
            ep.endpoint_address == endpoint_address) {
            return &ep;
        }
    }
    return nullptr;
}

/**
 * Canonical 1-bit DSD rate, or 0 if unknown.
 *
 * FFmpeg's dsd_* codecs advertise an 8-bit packed sample_rate (DSD64 → 352800,
 * DSD256 → 1411200). DSF/DSDIFF headers and Android use the 1-bit rate
 * (2822400 / 5644800 / 11289600). Accept both so a host can pass ffprobe
 * output unchanged.
 */
uint32_t canonicalize_dsd_rate_hz(uint32_t rate_hz) {
    if (rate_hz == kDsd64Hz || rate_hz == kDsd128Hz || rate_hz == kDsd256Hz) {
        return rate_hz;
    }
    const uint32_t unpacked = rate_hz * 8U;
    if (unpacked == kDsd64Hz || unpacked == kDsd128Hz || unpacked == kDsd256Hz) {
        return unpacked;
    }
    return 0;
}

struct VolumeAcLease {
    bool yielded = false;
    VolumeAcLease() {
        uac2_volume_service_start();
        uac2_volume_service_yield_ac();
        yielded = true;
    }
    void attached(libusb_device_handle *handle, int ac_interface) {
        uac2_volume_service_attach(handle, ac_interface);
        yielded = false;
    }
    ~VolumeAcLease() {
        if (yielded) {
            uac2_volume_service_ac_free();
        }
    }
};

/* Survives close. The next open uses it to tell a PCM↔DSD alt change
 * from a reopen in the same mode. */
bool g_last_stream_was_dsd = false;
/* First KA17 claim can report 0 dB before the knob is published. After
 * that publish, 0 dB is a real level and the two-second park must not
 * run on every later open. */
bool g_ka17_knob_published = false;

ampdac_status program_usb_stream(
        ampdac_session *session,
        uint32_t usb_clock_hz,
        uint32_t bytes_per_frame,
        bool settle_pll) {
    UsbDriverContext *ctx = session->ctx;
    VolumeAcLease volume_ac;

    std::string retry_error;
    (void)ampdac_kernel_takeover(ctx->device_handle, &session->kernel, &retry_error);

    const UsbInterfaceClaimResult claim =
            uac2_claim_interface_only(ctx->device_handle, session->endpoint);
    if (!claim.success) {
        if (claim.status == UsbControlStatus::ClaimBusyKernelDriverOwner) {
            set_error(retry_error.empty()
                    ? "kernel still owns the streaming interface (snd-usb-audio / PipeWire)"
                    : retry_error);
            return AMPDAC_ERR_BUSY;
        }
        if (claim.status == UsbControlStatus::ClaimAccessDenied) {
            set_error("libusb_claim_interface ACCESS — check udev rules");
            return AMPDAC_ERR_ACCESS;
        }
        set_error("failed to claim AudioStreaming interface");
        return AMPDAC_ERR_IO;
    }
    ctx->claimed_interface_number = claim.claimed_interface_number;

    int early_ac = -1;
    (void)uac2_find_clock_source_id(ctx->device_handle, &early_ac);
    if (early_ac >= 0) {
        if (libusb_claim_interface(ctx->device_handle, early_ac) == LIBUSB_SUCCESS) {
            ctx->ctrl_interface_number = early_ac;
            /* Read the knob before any alt change. The streaming alt on
             * KA17 comes back at 0 dB, and the first samples would otherwise
             * play at full scale. */
            uac2_volume_service_remember(ctx->device_handle, early_ac);
        }
    }
    /* KA17's first claim reports 0 dB. The knob appears in the feature
     * unit only after a stream has been parked, which is why the next
     * app launch is already quiet. Do that park before any audio. */
    const bool ka17 = dac_quirks(session->device).publish_volume_knob;
    if (ka17) {
        const int first = uac2_volume_service_level();
        char line[96];
        std::snprintf(line, sizeof line, "volume: KA17 read %+.2f dB",
                      static_cast<double>(first) / 256.0);
        trace_line(line);
        if (!g_ka17_knob_published && first >= 0 &&
            ctx->claimed_interface_number >= 0) {
            trace_line("volume: KA17 full scale, publishing the knob before audio");
            (void)uac2_apply_alt_setting(
                    ctx->device_handle,
                    ctx->claimed_interface_number,
                    session->endpoint.alt_setting,
                    session->endpoint.endpoint_address,
                    true);
            usleep(40000);
            (void)uac2_apply_alt_setting(
                    ctx->device_handle,
                    ctx->claimed_interface_number,
                    0,
                    0,
                    false);
            for (int i = 0; i < 6 && uac2_volume_service_level() >= 0; ++i) {
                usleep(50000);
                (void)uac2_volume_service_reread(ctx->device_handle);
            }
            if (uac2_volume_service_level() >= 0) {
                uac2_release_interface(ctx->device_handle, ctx->claimed_interface_number);
                if (ctx->ctrl_interface_number >= 0) {
                    (void)libusb_release_interface(
                            ctx->device_handle, ctx->ctrl_interface_number);
                    ctx->ctrl_interface_number = -1;
                }
                usleep(200000);
                (void)ampdac_kernel_takeover(
                        ctx->device_handle, &session->kernel, &retry_error);
                const UsbInterfaceClaimResult again =
                        uac2_claim_interface_only(ctx->device_handle, session->endpoint);
                if (!again.success) {
                    set_error("KA17 reclaim after knob publish failed");
                    return AMPDAC_ERR_IO;
                }
                ctx->claimed_interface_number = again.claimed_interface_number;
                int ac = -1;
                (void)uac2_find_clock_source_id(ctx->device_handle, &ac);
                if (ac >= 0 &&
                    libusb_claim_interface(ctx->device_handle, ac) == LIBUSB_SUCCESS) {
                    ctx->ctrl_interface_number = ac;
                    uac2_volume_service_remember(ctx->device_handle, ac);
                }
            }
            const int knob = uac2_volume_service_level();
            std::snprintf(line, sizeof line, "volume: KA17 knob %+.2f dB",
                          static_cast<double>(knob) / 256.0);
            trace_line(line);
            g_ka17_knob_published = true;
        } else if (first < 0) {
            g_ka17_knob_published = true;
        }
    }
    /* KA13 volume is a host feature-unit write. It is applied once the
     * streaming alt is up and before any isochronous transfer is queued.
     * A control transfer after that wedges dwc_otg's periodic schedule. */

    int clock_iface = 0;
    int clock_id = 1;

    const auto idle_then_clock = [&](bool extra_settle) -> int {
        (void)uac2_apply_alt_setting(
                ctx->device_handle,
                ctx->claimed_interface_number,
                0,
                0);
        // After Native DSD the XMOS PLL is still unwinding; SET_CUR too soon
        // lands as LIBUSB_ERROR_IO and the next session looks like FSR ERROR.
        usleep(extra_settle ? 100000U : 20000U);

        int detected_ac_iface = -1;
        const int detected_clock_id =
                uac2_find_clock_source_id(ctx->device_handle, &detected_ac_iface);
        clock_iface = detected_ac_iface >= 0 ? detected_ac_iface : 0;
        clock_id = detected_clock_id > 0 ? detected_clock_id : 1;
        const int ctrl_iface = clock_iface;
        const int csid = clock_id;

        const int ctrl_claim = libusb_claim_interface(ctx->device_handle, ctrl_iface);
        if (ctrl_claim == LIBUSB_SUCCESS) {
            ctx->ctrl_interface_number = ctrl_iface;
        }

        int winning_clock_id = 0;
        const int clock_rc = uac2_force_clock_sample_rate(
                ctx->device_handle,
                static_cast<uint8_t>(ctrl_iface),
                csid,
                usb_clock_hz,
                &winning_clock_id);
        if (clock_rc == 4) {
            ctx->resolved_clock_source_id = static_cast<uint8_t>(winning_clock_id);
            ctx->ctrl_interface_number = ctrl_iface;
        }
        return clock_rc;
    };

    /* PCM alt 1/2 and the RAW/DSD alt 3 share one interface. The PLL step
     * between them is the one SMSL stalls on if SET_CUR is followed by
     * another alt 0. Wait out that step before touching the clock. */
    const bool mode_switch = g_last_stream_was_dsd != session->dsd;
    int clock_rc = idle_then_clock(mode_switch);
    if (clock_rc != 4) {
        // EP0 often stays stalled after a DSD session whose soft-reset timed
        // out and then poked a second clock ID. A port reset clears it; the
        // handle stays valid on Linux and we re-claim.
        const int rst = libusb_reset_device(ctx->device_handle);
        if (rst != LIBUSB_SUCCESS) {
            set_error("UAC2 SET_CUR clock sample rate failed (device reset "
                      "also failed after DSD)");
            return AMPDAC_ERR_CLOCK;
        }
        usleep(250000U);
        (void)ampdac_kernel_takeover(
                ctx->device_handle, &session->kernel, &retry_error);
        const UsbInterfaceClaimResult reclaim =
                uac2_claim_interface_only(ctx->device_handle, session->endpoint);
        if (!reclaim.success) {
            set_error("UAC2 SET_CUR clock failed; re-claim after reset failed");
            return AMPDAC_ERR_IO;
        }
        ctx->claimed_interface_number = reclaim.claimed_interface_number;
        clock_rc = idle_then_clock(true);
    }
    if (clock_rc != 4) {
        set_error("UAC2 SET_CUR clock sample rate failed");
        return AMPDAC_ERR_CLOCK;
    }

    /* idle_then_clock already parked alt 0 and programmed the rate.
     * Do not idle again: that second SET_INTERFACE 0 is what makes the
     * following PCM↔DSD jump stall, after which the DAC re-enumerates. */
    UsbControlStatus alt = uac2_apply_alt_setting(
            ctx->device_handle,
            session->endpoint.interface_number,
            session->endpoint.alt_setting,
            session->endpoint.endpoint_address,
            false);
    if (alt != UsbControlStatus::Success) {
        (void)uac2_apply_alt_setting(
                ctx->device_handle,
                ctx->claimed_interface_number,
                0,
                0);
        usleep(100000U);
        int winning_clock_id = 0;
        const int again = uac2_force_clock_sample_rate(
                ctx->device_handle,
                static_cast<uint8_t>(clock_iface),
                clock_id,
                usb_clock_hz,
                &winning_clock_id);
        if (again == 4) {
            ctx->resolved_clock_source_id = static_cast<uint8_t>(winning_clock_id);
            ctx->ctrl_interface_number = clock_iface;
        }
        alt = uac2_apply_alt_setting(
                ctx->device_handle,
                session->endpoint.interface_number,
                session->endpoint.alt_setting,
                session->endpoint.endpoint_address,
                false);
    }
    if (alt != UsbControlStatus::Success) {
        set_error("SET_INTERFACE alt-setting failed");
        return AMPDAC_ERR_IO;
    }
    ctx->active_alt_setting = session->endpoint.alt_setting;
    ctx->was_dsd_session = session->dsd;
    g_last_stream_was_dsd = session->dsd;

    /* XMOS/FiiO drops a clock programmed at alt 0 when the streaming alt
     * comes up. The PLL then stays at the power-on rate while we send
     * 352.8 kHz, and the mismatch is a continuous crackle. Write the rate
     * again now that the alt which will actually stream is active. */
    if (ctx->resolved_clock_source_id != 0U && ctx->ctrl_interface_number >= 0) {
        int winning_clock_id = 0;
        const int locked = uac2_force_clock_sample_rate(
                ctx->device_handle,
                static_cast<uint8_t>(ctx->ctrl_interface_number),
                ctx->resolved_clock_source_id,
                usb_clock_hz,
                &winning_clock_id);
        if (locked != 4) {
            set_error("UAC2 SET_CUR clock sample rate failed after alt-setting");
            return AMPDAC_ERR_CLOCK;
        }
        ctx->resolved_clock_source_id = static_cast<uint8_t>(winning_clock_id);
    }
    {
        char line[160];
        std::snprintf(
                line, sizeof line,
                "clock rate=%u id=%u iface=%u alt=%u",
                usb_clock_hz,
                ctx->resolved_clock_source_id,
                session->endpoint.interface_number,
                session->endpoint.alt_setting);
        trace_line(line);
    }
    /* A host-owned DAC comes back at 0 dB after the streaming alt. Write a
     * safe level before any isochronous transfer. A knob DAC keeps its knob,
     * and KA17 still gets its own knob written back. */
    session->host_volume = uac2_host_owns_volume(ctx->device_handle);
    {
        char line[64];
        std::snprintf(line, sizeof line, "volume: %s",
                      session->host_volume ? "host" : "device");
        trace_line(line);
    }
    {
        if (session->host_volume) {
            uac2_volume_service_lock_full(ctx->device_handle);
        } else if (ka17) {
            uac2_volume_service_cap_full_scale();
            const int level = uac2_volume_service_level();
            char line[96];
            std::snprintf(line, sizeof line, "volume: KA17 write %+.2f dB",
                          static_cast<double>(level) / 256.0);
            trace_line(line);
            uac2_volume_service_restore(ctx->device_handle);
        }
    }
    if (settle_pll) {
        usleep(kDsdPllSettleUs);
    }

    // A successful SET_CUR alone does not prove that switching the alternate
    // left the clock at the requested rate. Verify before submitting any audio.
    if (session->strict_pcm) {
        uint32_t actual = 0;
        if (!uac2_verify_clock_sample_rate(ctx->device_handle, ctx->ctrl_interface_number,
                                           ctx->resolved_clock_source_id, usb_clock_hz, actual)) {
            set_error("strict PCM: clock " + std::to_string(ctx->resolved_clock_source_id) +
                      " requested " + std::to_string(usb_clock_hz) + " Hz, " +
                      (actual ? "read " + std::to_string(actual) + " Hz" : "GET_CUR unavailable"));
            return AMPDAC_ERR_CLOCK;
        }
        trace_line("strict PCM: clock rate verified by GET_CUR");
    }

    IsoTransferPoolConfig pool_cfg;
    pool_cfg.sample_rate_hz = usb_clock_hz;
    pool_cfg.bytes_per_audio_frame = bytes_per_frame;
    pool_cfg.endpoint_address = session->endpoint.endpoint_address;
    pool_cfg.pool_size = kIsoPoolSize;
    pool_cfg.packets_per_transfer = kIsoPacketsPerTransfer;
    pool_cfg.sync_type = session->endpoint.sync_type;
    pool_cfg.feedback_endpoint_address = session->endpoint.feedback_endpoint;
    pool_cfg.feedback_interval = session->endpoint.feedback_interval != 0U
            ? session->endpoint.feedback_interval
            : static_cast<uint8_t>(4);
    pool_cfg.max_packet_bytes = session->endpoint.effective_bytes_per_uframe;
    if (!session->dsd) {
        pool_cfg.pcm_slot_bytes = ctx->pcm_wire_format.subslot_bytes;
        pool_cfg.pcm_valid_bits = ctx->pcm_wire_format.valid_bits;
        pool_cfg.strict_pcm = session->strict_pcm;
    }

    std::string pool_error;
    ctx->transfer_pool = IsoTransferPool::create(
            ctx->device_handle, pool_cfg, &pool_error);
    if (!ctx->transfer_pool) {
        set_error(std::string("IsoTransferPool: ") + pool_error);
        return AMPDAC_ERR_IO;
    }
    ctx->iso_endpoint_address = pool_cfg.endpoint_address;
    if (ctx->ctrl_interface_number >= 0) {
        volume_ac.attached(ctx->device_handle, ctx->ctrl_interface_number);
    }
    return AMPDAC_OK;
}

std::size_t playback_prefill_bytes(const UsbPcmWireFormat &wire) {
    const uint64_t bpf = wire.bytes_per_frame();
    uint64_t bytes = 0;
    if (wire.sample_rate_hz > 0U && bpf > 0U) {
        bytes = static_cast<uint64_t>(wire.sample_rate_hz) * bpf *
                kPrefillMs / 1000U;
    }
    // The pool calculates exact initial packet lengths and prepends idle
    // slots if the client cannot supply an entire USB queue in one prefill.
    if (bytes > kClientBufferFloorBytes) bytes = kClientBufferFloorBytes;
    return bpf ? static_cast<std::size_t>(bytes - bytes % bpf) : 0;
}

ampdac_status start_output(ampdac_session *session) {
    auto &ctx = *session->ctx;
    if (ctx.transfer_pool->failed() || ctx.transfer_pool->submit_all_transfers() < 1) {
        set_error("ISO transfer submission failed");
        return AMPDAC_ERR_IO;
    }
    session->transfers_started = true;
    const auto live = !session->dsd ? UsbPlaybackState::StreamingPcm :
            session->native_dsd ? UsbPlaybackState::StreamingNativeDsd : UsbPlaybackState::StreamingDop;
    (void)ctx.playback_state.transition_to(live);
    return AMPDAC_OK;
}

ampdac_status push_wire_with_prefill(
        ampdac_session *session,
        const uint8_t *wire,
        std::size_t wire_bytes) {
    const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(kWriteTimeoutMs);
    std::size_t prefill_goal =
            playback_prefill_bytes(session->ctx->pcm_wire_format);
    std::size_t chunk_offset = 0;
    auto &pool = *session->ctx->transfer_pool;
    const auto bpf = pool.config().bytes_per_audio_frame;
    while (chunk_offset < wire_bytes) {
        if (pool.failed()) {
            set_error("USB OUT transfer failed");
            return AMPDAC_ERR_IO;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            set_error("ring buffer back-pressure timeout");
            return AMPDAC_ERR_TIMEOUT;
        }
        const std::size_t free_bytes = session->ctx->ring_buffer->free_space();
        if (free_bytes < bpf) {
            usleep(kWritePollUs);
            continue;
        }

        const std::size_t push_bytes = std::min(free_bytes - free_bytes % bpf,
                                                wire_bytes - chunk_offset);
        if (!pool.push_audio(wire + chunk_offset, push_bytes)) {
            usleep(kWritePollUs);
            continue;
        }
        chunk_offset += push_bytes;

        if (!session->transfers_started && session->ctx->ring_buffer->size() >= prefill_goal) {
            const auto st = start_output(session);
            if (st != AMPDAC_OK) return st;
        }
    }
    return AMPDAC_OK;
}

// Legacy pre-framed DoP only: decide once on the first eight non-padding
// frames, even if they span writes. Never search inside established PCM.
ampdac_status flush_probe(ampdac_session *s, bool dop) {
    s->probe_dop = false;
    auto &prefix = s->probe_frames;
    const auto rate = s->ctx->pcm_wire_format.sample_rate_hz;
    if (dop) {
        s->ctx->transfer_pool->mark_stream_dop();
        const auto frames = std::min<std::size_t>(rate / 20U, 8192U);
        std::vector<uint8_t> idle(frames * 8U);
        uint8_t marker = kDopMarkerA;
        for (std::size_t i = 0; i < frames; i += 64)
            marker = fill_dop_idle_stereo(idle.data() + i * 8,
                                          std::min<std::size_t>(64, frames - i), marker);
        const auto rc = push_wire_with_prefill(s, idle.data(), idle.size());
        if (rc != AMPDAC_OK) return rc;
    }
    const std::size_t off = dop ? s->leading_zeros : 0;
    auto rc = AMPDAC_OK;
    if (prefix.size() > off)
        rc = push_wire_with_prefill(s, prefix.data() + off, prefix.size() - off);
    prefix.clear();
    s->leading_zeros = 0;
    return rc;
}

int probe_carrier(ampdac_session *s, const uint8_t *&data, std::size_t &bytes) {
    auto &prefix = s->probe_frames;
    const auto limit = playback_prefill_bytes(s->ctx->pcm_wire_format);
    while (bytes >= 8U) {
        const uint8_t *frame = data;
        data += 8;
        bytes -= 8;
        prefix.insert(prefix.end(), frame, frame + 8);
        if (prefix.size() == s->leading_zeros + 8 && wire_is_zero(frame, 8)) {
            s->leading_zeros += 8;
        } else {
            const uint8_t marker = frame[3];
            const auto frames = (prefix.size() - s->leading_zeros) / 8;
            const auto expected = prefix[s->leading_zeros + 3] ^
                                  (frames % 2 ? 0 : kDopToggleMask);
            if ((marker != kDopMarkerA && marker != kDopMarkerB) ||
                marker != frame[7] || marker != expected)
                return flush_probe(s, false);
            if (prefix.size() == s->leading_zeros + 64)
                return flush_probe(s, true);
        }
        if (prefix.size() >= limit) return flush_probe(s, false);
    }
    return 0;
}

}  // namespace

extern "C" const char *ampdac_status_string(ampdac_status status) {
    switch (status) {
        case AMPDAC_OK: return "ok";
        case AMPDAC_ERR_NO_DEVICE: return "no UAC2 DAC found";
        case AMPDAC_ERR_LIBUSB: return "libusb error";
        case AMPDAC_ERR_ACCESS: return "permission denied (udev / raw USB)";
        case AMPDAC_ERR_BUSY: return "USB interface busy";
        case AMPDAC_ERR_UNSUPPORTED: return "device or format unsupported";
        case AMPDAC_ERR_FORMAT: return "PCM format rejected";
        case AMPDAC_ERR_CLOCK: return "UAC2 clock programming failed";
        case AMPDAC_ERR_IO: return "USB I/O error";
        case AMPDAC_ERR_TIMEOUT: return "transport timeout";
        case AMPDAC_ERR_STATE: return "illegal session state";
        case AMPDAC_ERR_NOMEM: return "out of memory";
        case AMPDAC_ERR_INVALID: return "invalid argument";
        default: return "unknown error";
    }
}

extern "C" const char *ampdac_last_error(void) {
    return g_last_error.empty() ? "" : g_last_error.c_str();
}

extern "C" int ampdac_list_devices(ampdac_device_info *out, int max_devices) {
    if (out == nullptr || max_devices <= 0) {
        set_error("ampdac_list_devices: invalid buffer");
        return AMPDAC_ERR_INVALID;
    }

    libusb_context *usb = nullptr;
    const int init_rc = libusb_init(&usb);
    if (init_rc != LIBUSB_SUCCESS) {
        set_error(std::string("libusb_init: ") + libusb_error_name(init_rc));
        return AMPDAC_ERR_LIBUSB;
    }

    libusb_device **list = nullptr;
    const ssize_t count = libusb_get_device_list(usb, &list);
    if (count < 0) {
        libusb_exit(usb);
        set_error("libusb_get_device_list failed");
        return AMPDAC_ERR_LIBUSB;
    }

    int written = 0;
    for (ssize_t i = 0; i < count && written < max_devices; ++i) {
        libusb_device *dev = list[i];
        if (!is_uac2_device(dev)) continue;

        libusb_device_descriptor desc{};
        if (libusb_get_device_descriptor(dev, &desc) != LIBUSB_SUCCESS) continue;

        ampdac_device_info info{};
        info.vid = desc.idVendor;
        info.pid = desc.idProduct;
        info.bus = libusb_get_bus_number(dev);
        info.address = libusb_get_device_address(dev);

        libusb_device_handle *handle = nullptr;
        if (libusb_open(dev, &handle) == LIBUSB_SUCCESS) {
            fill_strings(handle, desc, &info);
            libusb_close(handle);
        }

        out[written++] = info;
    }

    libusb_free_device_list(list, 1);
    libusb_exit(usb);
    return written;
}

static ampdac_session *open_matching(
        bool (*match)(libusb_device *, void *),
        void *user) {
    auto *session = new (std::nothrow) ampdac_session();
    if (session == nullptr) {
        set_error("out of memory allocating session");
        return nullptr;
    }

    auto *ctx = new (std::nothrow) UsbDriverContext();
    if (ctx == nullptr) {
        delete session;
        set_error("out of memory allocating UsbDriverContext");
        return nullptr;
    }
    try {
        ctx->producer_coordinator = std::make_shared<UsbProducerCoordinator>();
    } catch (...) {
        delete ctx;
        delete session;
        set_error("out of memory allocating producer coordinator");
        return nullptr;
    }

    const int init_rc = libusb_init(&ctx->usb_ctx);
    if (init_rc != LIBUSB_SUCCESS) {
        set_error(std::string("libusb_init: ") + libusb_error_name(init_rc));
        delete ctx;
        delete session;
        return nullptr;
    }

    libusb_device **list = nullptr;
    const ssize_t count = libusb_get_device_list(ctx->usb_ctx, &list);
    if (count < 0) {
        set_error("libusb_get_device_list failed");
        teardown_context(ctx);
        delete ctx;
        delete session;
        return nullptr;
    }

    libusb_device *chosen = nullptr;
    for (ssize_t i = 0; i < count; ++i) {
        if (!is_uac2_device(list[i])) continue;
        if (match(list[i], user)) {
            chosen = list[i];
            break;
        }
    }

    if (chosen == nullptr) {
        libusb_free_device_list(list, 1);
        set_error("no matching UAC2 DAC");
        teardown_context(ctx);
        delete ctx;
        delete session;
        return nullptr;
    }

    const int open_rc = libusb_open(chosen, &ctx->device_handle);
    if (open_rc != LIBUSB_SUCCESS) {
        const uint8_t bus = libusb_get_bus_number(chosen);
        const uint8_t addr = libusb_get_device_address(chosen);
        char node[64];
        std::snprintf(node, sizeof(node), "/dev/bus/usb/%03u/%03u", bus, addr);
        libusb_free_device_list(list, 1);
        std::string msg = std::string("libusb_open: ") + libusb_error_name(open_rc);
        if (open_rc == LIBUSB_ERROR_ACCESS) {
            msg += " — no write access to ";
            msg += node;
            msg += " (now root:root 0644/0664). Install rules and grant the node:";
            msg += "  sudo linux/grant-usb-dac.sh";
        }
        set_error(msg);
        libusb_exit(ctx->usb_ctx);
        ctx->usb_ctx = nullptr;
        delete ctx;
        delete session;
        return nullptr;
    }
    libusb_free_device_list(list, 1);

    session->ctx = ctx;
    remember_device(session, ctx->device_handle);

    std::string kernel_error;
    if (!ampdac_kernel_takeover(ctx->device_handle, &session->kernel, &kernel_error)) {
        // Still return a session: probe/list-like opens can inspect descriptors
        // even when ALSA holds the PCM node. configure/claim will fail BUSY
        // with this message if the kernel never let go.
        if (!kernel_error.empty()) set_error(kernel_error);
    }
    return session;
}

struct VidPid {
    uint16_t vid;
    uint16_t pid;
};

extern "C" ampdac_session *ampdac_open(uint16_t vid, uint16_t pid) {
    VidPid id{vid, pid};
    return open_matching(
            [](libusb_device *dev, void *user) {
                const auto *want = static_cast<const VidPid *>(user);
                if (want->vid == 0 && want->pid == 0) return true;
                libusb_device_descriptor desc{};
                if (libusb_get_device_descriptor(dev, &desc) != LIBUSB_SUCCESS) {
                    return false;
                }
                return desc.idVendor == want->vid && desc.idProduct == want->pid;
            },
            &id);
}

struct BusAddr {
    uint8_t bus;
    uint8_t address;
};

extern "C" ampdac_session *ampdac_open_bus_address(uint8_t bus, uint8_t address) {
    BusAddr loc{bus, address};
    return open_matching(
            [](libusb_device *dev, void *user) {
                const auto *want = static_cast<const BusAddr *>(user);
                return libusb_get_bus_number(dev) == want->bus &&
                       libusb_get_device_address(dev) == want->address;
            },
            &loc);
}

static_assert(sizeof(ampdac_pcm_config) == 16, "ampdac_pcm_config layout");
static_assert(offsetof(ampdac_pcm_config, volume) == 12, "ampdac_pcm_config volume");
static_assert(sizeof(ampdac_stream_stats) == 24, "ampdac_stream_stats layout");

extern "C" ampdac_session *ampdac_open_fd(int fd) {
    if (fd < 0) {
        set_error("ampdac_open_fd: invalid descriptor");
        return nullptr;
    }
    const int owned = ::dup(fd);
    if (owned < 0) {
        set_error(std::string("dup: ") + std::strerror(errno));
        return nullptr;
    }

    /* An app cannot scan usbfs. Discovery has to be off before init. */
    (void)libusb_set_option(nullptr, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);

    libusb_context *usb = nullptr;
    const int init_rc = libusb_init(&usb);
    if (init_rc != LIBUSB_SUCCESS) {
        ::close(owned);
        set_error(std::string("libusb_init: ") + libusb_error_name(init_rc));
        return nullptr;
    }

    libusb_device_handle *handle = nullptr;
    const int wrap_rc = libusb_wrap_sys_device(usb, static_cast<intptr_t>(owned), &handle);
    if (wrap_rc != LIBUSB_SUCCESS || handle == nullptr) {
        libusb_exit(usb);
        ::close(owned);
        set_error(std::string("libusb_wrap_sys_device: ") + libusb_error_name(wrap_rc));
        return nullptr;
    }

    if (!is_uac2_device(libusb_get_device(handle))) {
        libusb_close(handle);
        libusb_exit(usb);
        set_error("USB device is not UAC2");
        return nullptr;
    }

    auto *session = new (std::nothrow) ampdac_session();
    auto *ctx = new (std::nothrow) UsbDriverContext();
    if (session == nullptr || ctx == nullptr) {
        delete session;
        delete ctx;
        libusb_close(handle);
        libusb_exit(usb);
        set_error("out of memory");
        return nullptr;
    }
    try {
        ctx->producer_coordinator = std::make_shared<UsbProducerCoordinator>();
    } catch (...) {
        delete ctx;
        delete session;
        libusb_close(handle);
        libusb_exit(usb);
        set_error("out of memory allocating producer coordinator");
        return nullptr;
    }
    ctx->usb_ctx = usb;
    ctx->device_handle = handle;
    ctx->device_fd = owned;
    session->ctx = ctx;
    remember_device(session, handle);

    std::string kernel_error;
    if (!ampdac_kernel_takeover(handle, &session->kernel, &kernel_error) && !kernel_error.empty()) {
        set_error(kernel_error);
    }
    return session;
}

extern "C" ampdac_status ampdac_configure_pcm(
        ampdac_session *session,
        const ampdac_pcm_config *config) {
    return ampdac_configure_pcm_ex(session, config, AMPDAC_PCM_COMPAT);
}

extern "C" ampdac_status ampdac_configure_pcm_ex(
        ampdac_session *session, const ampdac_pcm_config *config,
        ampdac_pcm_policy policy) {
    if (session == nullptr || session->ctx == nullptr || config == nullptr) {
        set_error("ampdac_configure_pcm: invalid session or config");
        return AMPDAC_ERR_INVALID;
    }
    if (session->started) {
        set_error("ampdac_configure_pcm: already started");
        return AMPDAC_ERR_STATE;
    }
    if (config->sample_rate_hz == 0 || config->channels == 0) {
        set_error("ampdac_configure_pcm: sample rate and channels must be > 0");
        return AMPDAC_ERR_INVALID;
    }

    if ((policy != AMPDAC_PCM_COMPAT && policy != AMPDAC_PCM_ONLY &&
         policy != AMPDAC_PCM_STRICT) ||
        (config->format != AMPDAC_PCM_S16LE && config->format != AMPDAC_PCM_S24_3LE &&
         config->format != AMPDAC_PCM_S32LE && config->format != AMPDAC_PCM_F32LE)) {
        set_error("unknown PCM policy or format");
        return AMPDAC_ERR_INVALID;
    }
    if (policy == AMPDAC_PCM_STRICT &&
        (config->format == AMPDAC_PCM_F32LE || config->volume != 1.0f)) {
        set_error("strict PCM requires integer samples and unity gain");
        return AMPDAC_ERR_FORMAT;
    }
    UsbDriverContext *ctx = session->ctx;
    // At full speed even bInterval=1 means 1 ms, not a 125 us microframe.
    if (policy == AMPDAC_PCM_STRICT &&
        libusb_get_device_speed(libusb_get_device(ctx->device_handle)) < LIBUSB_SPEED_HIGH) {
        set_error("strict PCM requires USB high speed or faster");
        return AMPDAC_ERR_UNSUPPORTED;
    }
    const auto candidates = uac2_find_streaming_endpoints(ctx->device_handle);
    if (candidates.empty()) {
        set_error("no UAC2 isochronous OUT endpoints");
        return AMPDAC_ERR_UNSUPPORTED;
    }
    trace_alts(candidates);

    // Match the file to the narrowest PCM alt whose declared width can
    // hold it. DoP disguised as PCM at the carrier rates stays on the
    // 32-bit alt: that is the layout the marker already uses.
    const bool dop_carrier = policy == AMPDAC_PCM_COMPAT && config->channels == 2 &&
            (config->format == AMPDAC_PCM_S24_3LE || config->format == AMPDAC_PCM_S32LE) &&
            (config->sample_rate_hz == 176400U ||
            config->sample_rate_hz == 352800U ||
            config->sample_rate_hz == 705600U);
    const auto quirks = dac_quirks(session->device);
    const unsigned source_bits = pcm::integer_bits(config->format);
    if (!source_bits && quirks.prefer_narrow_float)
        trace_line("pcm quirk: F32 prefers the narrowest usable PCM alternate");
    const Uac2StreamingEndpointInfo *selected = nullptr;
    if (dop_carrier) {
        selected = uac2_select_endpoint_for_format(
            candidates,
            32,
            static_cast<int>(config->channels),
            static_cast<int>(config->sample_rate_hz),
            true);
    }
    if (dop_carrier && selected == nullptr) {
        selected = uac2_select_endpoint_for_format(
                candidates,
                32,
                static_cast<int>(config->channels),
                static_cast<int>(config->sample_rate_hz),
                false);
    }
    if (selected == nullptr) {
        selected = pcm::select(candidates, *config, policy, quirks);
    }
    if (!selected && policy == AMPDAC_PCM_STRICT) {
        set_error("strict PCM: no lossless alternate for " + std::to_string(source_bits) +
                  " bits, " + std::to_string(config->sample_rate_hz) + " Hz, " +
                  std::to_string(config->channels) + " channels");
        return AMPDAC_ERR_UNSUPPORTED;
    }
    if (selected == nullptr ||
        (selected->as_general.subslot_size != 4U &&
         selected->as_general.subslot_size != 3U &&
         selected->as_general.subslot_size != 2U)) {
        set_error("no matching UAC2 endpoint for requested PCM format");
        return AMPDAC_ERR_UNSUPPORTED;
    }

    session->endpoint = *selected;
    const uint8_t subslot = selected->as_general.subslot_size;
    uint8_t valid_bits =
            selected->as_general.bit_resolution > 0U
                ? selected->as_general.bit_resolution
                : static_cast<uint8_t>(subslot == 3U ? 24 : 32);
    if (subslot == 3U && valid_bits > 24U) valid_bits = 24;
    if (subslot == 2U && valid_bits > 16U) valid_bits = 16;
    if (policy == AMPDAC_PCM_STRICT &&
        (valid_bits < source_bits || !selected->as_general.bit_resolution)) {
        set_error("strict PCM: endpoint cannot guarantee source resolution");
        return AMPDAC_ERR_FORMAT;
    }
    ctx->pcm_valid_bit_depth = valid_bits;
    ctx->pcm_wire_format = UsbPcmWireFormat{
            config->sample_rate_hz,
            config->channels,
            subslot,
            valid_bits,
    };
    bind_stereo_channel_order(ctx->pcm_wire_format, selected->as_general);
    {
        char line[192];
        std::snprintf(
                line, sizeof line,
                "pcm source_bits=%u rate=%u ch=%u iface=%u alt=%u subslot=%u valid=%u swap=%d",
                source_bits,
                config->sample_rate_hz,
                config->channels,
                selected->interface_number,
                selected->alt_setting,
                subslot,
                valid_bits,
                ctx->pcm_wire_format.swap_channels ? 1 : 0);
        trace_line(line);
    }
    if (!ctx->pcm_wire_format.is_valid()) {
        set_error("negotiated PCM wire format is invalid");
        return AMPDAC_ERR_FORMAT;
    }
    (void)ctx->playback_state.transition_to(UsbPlaybackState::Configured);
    session->dsd = false;
    session->strict_pcm = policy == AMPDAC_PCM_STRICT;
    session->probe_dop = dop_carrier && subslot == 4 && valid_bits >= 24;
    session->probe_frames.clear();
    session->leading_zeros = 0;

    const ampdac_status usb_st = program_usb_stream(
            session,
            config->sample_rate_hz,
            static_cast<uint32_t>(config->channels) * subslot,
            true);
    if (usb_st != AMPDAC_OK) return usb_st;

    session->format = config->format;
    session->volume.store(session->host_volume ? config->volume : 1.0f,
                          std::memory_order_relaxed);
    session->dsd = false;
    session->pcm_fade_in_left = 0;
    session->pcm_fade_in_total = 0;
    session->native_dsd = false;
    ctx->was_dsd_session = false;
    ctx->dsd_wire_mode = DsdWireMode::Native;
    session->configured = true;
    return AMPDAC_OK;
}

extern "C" ampdac_status ampdac_configure_dsd(
        ampdac_session *session,
        const ampdac_dsd_config *config) {
    if (session == nullptr || session->ctx == nullptr || config == nullptr) {
        set_error("ampdac_configure_dsd: invalid session or config");
        return AMPDAC_ERR_INVALID;
    }
    if (session->started) {
        set_error("ampdac_configure_dsd: already started");
        return AMPDAC_ERR_STATE;
    }
    if (config->channels != 2U) {
        set_error("ampdac_configure_dsd: stereo DSD only");
        return AMPDAC_ERR_UNSUPPORTED;
    }
    const uint32_t dsd_rate_hz = canonicalize_dsd_rate_hz(config->dsd_rate_hz);
    if (dsd_rate_hz == 0U) {
        set_error("ampdac_configure_dsd: rate must be DSD64/128/256 "
                  "(1-bit Hz or FFmpeg packed rate / 8)");
        return AMPDAC_ERR_UNSUPPORTED;
    }

    UsbDriverContext *ctx = session->ctx;
    const auto candidates = uac2_find_streaming_endpoints(ctx->device_handle);
    if (candidates.empty()) {
        set_error("no UAC2 isochronous OUT endpoints");
        return AMPDAC_ERR_UNSUPPORTED;
    }

    const Uac2DsdCapabilitySummary dsd = uac2_detect_native_dsd(candidates);
    bool native = dsd.supports_native_dsd;
    if (config->transport == AMPDAC_DSD_DOP) {
        native = false;
    } else if (config->transport == AMPDAC_DSD_NATIVE) {
        if (!dsd.supports_native_dsd) {
            set_error("DAC does not advertise a Native DSD RAW/TYPE_IV alt");
            return AMPDAC_ERR_UNSUPPORTED;
        }
        native = true;
    }

    const uint32_t usb_clock_hz = native
            ? dsd_rate_hz / kNativeDsdBitsPerUsbFrame
            : dsd_rate_hz / kDopDsdBitsPerPcmFrame;

    const Uac2StreamingEndpointInfo *selected = nullptr;
    if (native) {
        selected = match_endpoint(
                candidates,
                dsd.native_dsd_interface,
                dsd.native_dsd_alt_setting,
                dsd.native_dsd_endpoint);
        if (selected == nullptr) {
            set_error("Native DSD alt from descriptors has no matching ISO OUT");
            return AMPDAC_ERR_UNSUPPORTED;
        }
    } else {
        // DoP 1.1 is TYPE_I PCM at DSD/16 with a 4-byte subslot (24-in-32).
        selected = uac2_select_endpoint_for_format(
                candidates,
                32,
                static_cast<int>(config->channels),
                static_cast<int>(usb_clock_hz),
                true);
        if (selected == nullptr) {
            selected = uac2_select_endpoint_for_format(
                    candidates,
                    32,
                    static_cast<int>(config->channels),
                    static_cast<int>(usb_clock_hz),
                    false);
        }
        if (selected == nullptr && dsd.supports_dop) {
            selected = match_endpoint(
                    candidates,
                    dsd.pcm_interface,
                    dsd.pcm_alt_setting,
                    dsd.pcm_endpoint);
        }
        if (selected == nullptr || selected->as_general.subslot_size != 4U) {
            char msg[160];
            std::snprintf(
                    msg, sizeof(msg),
                    "no TYPE_I 4-byte PCM alt for DoP at %u Hz (DSD/16)",
                    usb_clock_hz);
            set_error(msg);
            return AMPDAC_ERR_UNSUPPORTED;
        }
    }

    session->endpoint = *selected;
    ctx->pcm_valid_bit_depth = native ? static_cast<uint8_t>(1) : static_cast<uint8_t>(24);
    ctx->pcm_wire_format = UsbPcmWireFormat{
            usb_clock_hz,
            config->channels,
            4,
            ctx->pcm_valid_bit_depth,
    };
    bind_stereo_channel_order(ctx->pcm_wire_format, selected->as_general);
    (void)ctx->playback_state.transition_to(UsbPlaybackState::Configured);
    session->dsd = true;
    session->strict_pcm = false;
    session->native_dsd = native;

    const ampdac_status usb_st = program_usb_stream(
            session,
            usb_clock_hz,
            static_cast<uint32_t>(kDsdStereoWireBytes),
            true);
    if (usb_st != AMPDAC_OK) return usb_st;

    session->dsd = true;
    session->native_dsd = native;
    session->dop_marker = kDopMarkerA;
    session->pcm_fade_in_left = 0;
    session->pcm_fade_in_total = 0;
    session->probe_dop = false;
    session->probe_frames.clear();
    session->dsd_carry.clear();
    session->volume.store(1.0f, std::memory_order_relaxed);
    ctx->was_dsd_session = true;
    ctx->dsd_wire_mode = native ? DsdWireMode::Native : DsdWireMode::Dop;
    if (native) {
        ctx->transfer_pool->set_silence_byte(kNativeDsdSilenceByte);
    } else {
        uint8_t dop_idle[kDopIdlePatternBytes];
        fill_dop_idle_stereo(dop_idle, kDopIdlePatternFrames, kDopMarkerA);
        ctx->transfer_pool->set_silence_pattern(dop_idle, kDopIdlePatternBytes);
    }
    session->configured = true;
    return AMPDAC_OK;
}

extern "C" ampdac_status ampdac_negotiated_format(
        const ampdac_session *session,
        ampdac_negotiated *out) {
    if (session == nullptr || session->ctx == nullptr || out == nullptr) {
        return AMPDAC_ERR_INVALID;
    }
    if (!session->configured) {
        return AMPDAC_ERR_STATE;
    }
    const auto &wire = session->ctx->pcm_wire_format;
    *out = ampdac_negotiated{
            wire.sample_rate_hz,
            wire.channel_count,
            wire.subslot_bytes,
            wire.valid_bits,
            session->endpoint.interface_number,
            session->endpoint.alt_setting,
            session->endpoint.endpoint_address,
            static_cast<ampdac_sync_mode>(session->endpoint.sync_type),
            session->endpoint.feedback_endpoint != 0U
                    ? AMPDAC_FEEDBACK_EXPLICIT
                    : (session->endpoint.usage_type == UAC_ISO_USAGE_IMPLICIT
                               ? AMPDAC_FEEDBACK_IMPLICIT
                               : AMPDAC_FEEDBACK_NONE),
            session->endpoint.feedback_endpoint,
            session->dsd ? static_cast<uint8_t>(1) : static_cast<uint8_t>(0),
            session->native_dsd ? static_cast<uint8_t>(1) : static_cast<uint8_t>(0),
    };
    return AMPDAC_OK;
}

extern "C" ampdac_status ampdac_start(ampdac_session *session) {
    if (session == nullptr || session->ctx == nullptr) {
        set_error("ampdac_start: invalid session");
        return AMPDAC_ERR_INVALID;
    }
    if (!session->configured) {
        set_error("ampdac_start: configure PCM or DSD first");
        return AMPDAC_ERR_STATE;
    }
    if (session->started) {
        return AMPDAC_OK;
    }

    const int rc = usb_transport_prepare(session->ctx, "ampdac_start");
    if (rc != 0) {
        set_error("usb_transport_prepare failed");
        return AMPDAC_ERR_IO;
    }
    /* Feedback IN is already queued. The button read joins that same
     * handle so dwc_otg keeps one periodic schedule. */
    uac2_volume_service_arm_session_hid(session->ctx->device_handle);
    (void)session->ctx->playback_state.transition_to(UsbPlaybackState::Priming);
    session->started = true;
    trace_line("stream started");
    return AMPDAC_OK;
}

extern "C" void ampdac_output_hold(int hold) {
    iso_output_hold(hold != 0);
}

extern "C" ampdac_status ampdac_drop(ampdac_session *session) {
    if (session == nullptr || session->ctx == nullptr) {
        set_error("ampdac_drop: invalid session");
        return AMPDAC_ERR_INVALID;
    }
    session->dsd_carry.clear();
    session->probe_frames.clear();
    session->leading_zeros = 0;
    session->draining = false;
    if (!session->started || session->ctx->ring_buffer == nullptr ||
        session->ctx->transfer_pool == nullptr) {
        return AMPDAC_OK;
    }
    /* PCM: the next USB buffers ramp the last sample to zero. A hard step
     * to digital silence is the click at every track change.
     * DoP rides inside PCM (DeaDBeeF ffmpeg). Ramping those samples
     * clears the marker and the DAC leaves DSD. */
    const bool dop_pcm = !session->dsd &&
            session->ctx->transfer_pool->stream_is_dop();
    int frames = 0;
    if (!session->dsd && !dop_pcm && !session->strict_pcm && session->transfers_started) {
        const uint32_t rate = session->ctx->pcm_wire_format.sample_rate_hz;
        frames = rate > 0U ? static_cast<int>(rate / 125U) : 352;
        if (frames < 32) frames = 32;
        if (frames > 8000) frames = 8000;
        session->pcm_fade_in_left = frames;
        session->pcm_fade_in_total = frames;
    }
    // The consumer emits format-specific idle until new data arrives.
    session->ctx->transfer_pool->discard_queued(frames);
    return AMPDAC_OK;
}

extern "C" ampdac_status ampdac_drain(ampdac_session *session) {
    if (!session || !session->ctx) return AMPDAC_ERR_INVALID;
    if (!session->started || !session->ctx->transfer_pool || iso_output_hold_active()) {
        set_error("drain requires a started stream with hold released");
        return AMPDAC_ERR_STATE;
    }
    if (!session->dsd_carry.empty()) {
        set_error("incomplete DSD frame at EOF");
        return AMPDAC_ERR_FORMAT;
    }
    auto &pool = *session->ctx->transfer_pool;
    session->draining = true;
    pool.begin_drain();
    if (session->probe_dop) {
        const auto rc = flush_probe(session, false);
        if (rc != AMPDAC_OK) return rc;
    }
    if (!session->transfers_started && pool.pending_bytes()) {
        const auto rc = start_output(session);
        if (rc != AMPDAC_OK) return rc;
    }
    const uint64_t bps = uint64_t(pool.config().sample_rate_hz) * pool.config().bytes_per_audio_frame;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(kWriteTimeoutMs + pool.pending_bytes() * 1000U / bps);
    while (pool.pending_bytes() && !pool.failed()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            set_error("drain: USB OUT completion timeout");
            return AMPDAC_ERR_TIMEOUT;
        }
        usleep(kWritePollUs);
    }
    if (pool.failed() || pool.packet_errors() || pool.transfer_errors() ||
        (session->strict_pcm && pool.underrun_frames())) {
        set_error("drain: USB OUT errors or strict PCM underrun");
        return AMPDAC_ERR_IO;
    }
    return AMPDAC_OK;
}

void log_first_wire_peak(const uint8_t *payload, std::size_t bytes,
                         std::size_t slot) {
    static std::atomic<int> logged{0};
    static std::atomic<int> silent_chunks{0};
    if (logged.load(std::memory_order_relaxed) != 0 ||
        payload == nullptr || slot == 0U || bytes < slot) {
        return;
    }
    int32_t peak = 0;
    const std::size_t samples = bytes / slot;
    const std::size_t limit = samples > 4096U ? 4096U : samples;
    for (std::size_t i = 0; i < limit; ++i) {
        const uint8_t *p = payload + i * slot;
        int32_t sample = 0;
        if (slot == 2U) {
            sample = static_cast<int16_t>(
                    static_cast<uint16_t>(p[0]) |
                    (static_cast<uint16_t>(p[1]) << 8));
        } else if (slot == 3U) {
            sample = static_cast<int32_t>(p[0] |
                    (static_cast<uint32_t>(p[1]) << 8) |
                    (static_cast<uint32_t>(p[2]) << 16));
            if ((sample & 0x800000) != 0) sample |= ~0xFFFFFF;
        } else {
            sample = static_cast<int32_t>(
                    static_cast<uint32_t>(p[0]) |
                    (static_cast<uint32_t>(p[1]) << 8) |
                    (static_cast<uint32_t>(p[2]) << 16) |
                    (static_cast<uint32_t>(p[3]) << 24));
        }
        if (sample < 0) {
            sample = sample == static_cast<int32_t>(0x80000000u)
                    ? 0x7FFFFFFF
                    : -sample;
        }
        if (sample > peak) peak = sample;
    }
    if (peak == 0 && silent_chunks.fetch_add(1, std::memory_order_relaxed) < 8) {
        return;
    }
    if (logged.exchange(1, std::memory_order_relaxed) != 0) return;
    char hex[48];
    int pos = 0;
    const int shown = bytes < 12U ? static_cast<int>(bytes) : 12;
    for (int i = 0; i < shown && pos < static_cast<int>(sizeof(hex)) - 3; ++i) {
        pos += std::snprintf(hex + pos, sizeof(hex) - static_cast<std::size_t>(pos),
                             "%02X", payload[i]);
    }
    __android_log_print(ANDROID_LOG_INFO, "UsbAudioBridge",
                        "wire peak %d slot %zu bytes %zu head %s",
                        static_cast<int>(peak), slot, bytes, hex);
}

extern "C" int ampdac_write(ampdac_session *session, const void *pcm, size_t bytes) {
    if (session == nullptr || session->ctx == nullptr || pcm == nullptr || bytes > INT_MAX) {
        set_error("ampdac_write: invalid arguments");
        return AMPDAC_ERR_INVALID;
    }
    if (!session->started || !session->ctx->ring_buffer ||
        !session->ctx->transfer_pool || !session->ctx->event_thread) {
        set_error("ampdac_write: call ampdac_start first");
        return AMPDAC_ERR_STATE;
    }
    if (bytes == 0) return 0;
    if (session->draining) {
        set_error("write after drain: drop or reopen the stream first");
        return AMPDAC_ERR_STATE;
    }

    const auto *input = static_cast<const uint8_t *>(pcm);
    std::array<uint8_t, kWriteChunkBytes> wire_chunk{};

    if (session->dsd) {
        const std::size_t in_per_frame = session->native_dsd
                ? kNativeDsdInputBytesPerFrame
                : kDopInputBytesPerFrame;
        session->dsd_carry.insert(
                session->dsd_carry.end(), input, input + bytes);
        std::size_t carry_offset = 0;
        while (session->dsd_carry.size() - carry_offset >= in_per_frame) {
            const std::size_t available = session->dsd_carry.size() - carry_offset;
            std::size_t frames = available / in_per_frame;
            const std::size_t max_frames = wire_chunk.size() / kDsdStereoWireBytes;
            if (frames > max_frames) frames = max_frames;
            if (frames == 0) break;

            const uint8_t *chunk = session->dsd_carry.data() + carry_offset;
            if (session->native_dsd) {
                format_native_dsd_from_interleaved_msbf(
                        chunk, wire_chunk.data(), frames);
            } else {
                session->dop_marker = format_dop_from_interleaved_dsd(
                        chunk, wire_chunk.data(), frames, session->dop_marker);
            }
            apply_stereo_channel_order(
                    wire_chunk.data(),
                    frames * kDsdStereoWireBytes,
                    session->ctx->pcm_wire_format);
            const int pushed = push_wire_with_prefill(
                    session,
                    wire_chunk.data(),
                    frames * kDsdStereoWireBytes);
            if (pushed < 0) return pushed;
            carry_offset += frames * in_per_frame;
        }
        if (carry_offset > 0U) {
            session->dsd_carry.erase(
                    session->dsd_carry.begin(),
                    session->dsd_carry.begin() +
                            static_cast<std::ptrdiff_t>(carry_offset));
        }

        return static_cast<int>(bytes);
    }

    const double gain = ui_position_to_gain(
            static_cast<double>(session->volume.load(std::memory_order_relaxed)));
    const PcmWireFormatter formatter(session->ctx->pcm_wire_format);

    std::size_t input_offset = 0;
    while (input_offset < bytes) {
        const std::size_t remaining = bytes - input_offset;
        const auto &fmt = session->ctx->pcm_wire_format;
        const std::size_t input_bpf = fmt.channel_count *
                (session->format == AMPDAC_PCM_S16LE ? 2U :
                 session->format == AMPDAC_PCM_S24_3LE ? 3U : 4U);
        const std::size_t in_chunk = input_bpf * std::min(
                remaining / input_bpf, wire_chunk.size() / fmt.bytes_per_frame());
        if (in_chunk == 0) break;

        PcmFormatResult formatted{};
        if (session->format == AMPDAC_PCM_F32LE) {
            formatted = formatter.format_float32(
                    input + input_offset, in_chunk, gain,
                    wire_chunk.data(), wire_chunk.size());
        } else {
            formatted = formatter.format(
                    input + input_offset, in_chunk,
                    source_encoding(session->format), gain,
                    wire_chunk.data(), wire_chunk.size());
        }
        if (!formatted.success) {
            set_error("PCM wire formatter rejected chunk");
            return AMPDAC_ERR_FORMAT;
        }
        if (session->pcm_fade_in_left > 0 &&
            !session->ctx->transfer_pool->stream_is_dop()) {
            apply_pcm_fade_in(wire_chunk.data(), formatted.bytes_written,
                              session->ctx->pcm_wire_format.channel_count,
                              session->ctx->pcm_wire_format.subslot_bytes,
                              fmt.valid_bits,
                              session->pcm_fade_in_left,
                              session->pcm_fade_in_total);
        }
        apply_stereo_channel_order(
                wire_chunk.data(),
                formatted.bytes_written,
                session->ctx->pcm_wire_format);

        const uint8_t *payload = wire_chunk.data();
        std::size_t payload_bytes = formatted.bytes_written;
        if (session->probe_dop) {
            const int rc = probe_carrier(session, payload, payload_bytes);
            if (rc < 0) return rc;
        }

        if (payload_bytes == 0U) {
            input_offset += in_chunk;
            continue;
        }
        log_first_wire_peak(
                payload,
                payload_bytes,
                session->ctx->pcm_wire_format.subslot_bytes);
        const int pushed = push_wire_with_prefill(session, payload, payload_bytes);
        if (pushed < 0) return pushed;
        input_offset += in_chunk;
    }

    return static_cast<int>(input_offset);
}

extern "C" ampdac_status ampdac_get_integrity(
        const ampdac_session *session, ampdac_integrity_stats *out) {
    if (!session || !session->ctx || !out) return AMPDAC_ERR_INVALID;
    if (!session->ctx->transfer_pool) return AMPDAC_ERR_STATE;
    const auto &pool = *session->ctx->transfer_pool;
    *out = {pool.packet_errors(), pool.transfer_errors(), pool.underrun_frames(),
            pool.held_frames(), pool.pending_bytes(), pool.discarded_bytes()};
    return AMPDAC_OK;
}

extern "C" ampdac_status ampdac_get_stats(
        const ampdac_session *session, ampdac_stream_stats *out) {
    if (session == nullptr || session->ctx == nullptr || out == nullptr) {
        return AMPDAC_ERR_INVALID;
    }
    if (!session->started || session->ctx->transfer_pool == nullptr ||
        session->ctx->ring_buffer == nullptr) {
        return AMPDAC_ERR_STATE;
    }
    *out = ampdac_stream_stats{
            session->ctx->transfer_pool->underrun_count(),
            session->ctx->transfer_pool->current_feedback_q16_16(),
            static_cast<uint32_t>(session->ctx->ring_buffer->size()),
            static_cast<uint32_t>(session->ctx->ring_buffer->capacity()),
    };
    return AMPDAC_OK;
}

static ampdac_status fill_capabilities(ampdac_session *session,
                                        ampdac_capabilities *out,
                                        bool take_kernel) {
    if (session == nullptr || session->ctx == nullptr) {
        return AMPDAC_ERR_NO_DEVICE;
    }
    std::memset(out, 0, sizeof(*out));

    libusb_device_handle *handle = session->ctx->device_handle;
    libusb_device *dev = libusb_get_device(handle);
    libusb_device_descriptor desc{};
    if (libusb_get_device_descriptor(dev, &desc) == LIBUSB_SUCCESS) {
        out->device.vid = desc.idVendor;
        out->device.pid = desc.idProduct;
        out->device.bus = libusb_get_bus_number(dev);
        out->device.address = libusb_get_device_address(dev);
        fill_strings(handle, desc, &out->device);
    }

    const auto endpoints = uac2_find_streaming_endpoints(handle);
    uint8_t sync = 0;
    for (const auto &ep : endpoints) {
        if (ep.as_general.nr_channels > out->channels_max) {
            out->channels_max = ep.as_general.nr_channels;
        }
        if (pcm::is_pcm(ep.as_general) && ep.as_general.bit_resolution > 0U &&
            out->bit_depth_count < AMPDAC_MAX_DEPTHS) {
            bool seen = false;
            for (int i = 0; i < out->bit_depth_count; ++i) {
                if (out->bit_depths[i] == ep.as_general.bit_resolution) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                out->bit_depths[out->bit_depth_count++] =
                        ep.as_general.bit_resolution;
            }
        }
        if (ep.sync_type == UAC_ISO_SYNC_ASYNC) sync = UAC_ISO_SYNC_ASYNC;
        else if (sync == 0U) sync = ep.sync_type;
        if (ep.feedback_endpoint != 0U && out->feedback_endpoint == 0U) {
            out->feedback_endpoint = ep.feedback_endpoint;
            out->feedback = AMPDAC_FEEDBACK_EXPLICIT;
        } else if (ep.usage_type == UAC_ISO_USAGE_IMPLICIT &&
                   out->feedback == AMPDAC_FEEDBACK_NONE) {
            out->feedback = AMPDAC_FEEDBACK_IMPLICIT;
        }
        if (out->alt_count < AMPDAC_MAX_ALTS) {
            ampdac_alt_info &slot = out->alts[out->alt_count];
            slot.interface_number = ep.interface_number;
            slot.alt_setting = ep.alt_setting;
            slot.channels = ep.as_general.nr_channels;
            slot.subslot_bytes = ep.as_general.subslot_size;
            slot.valid_bits = ep.as_general.bit_resolution;
            slot.native_dsd = uac2_classify_endpoint_dsd(ep.as_general).is_native_dsd
                    ? static_cast<uint8_t>(1) : static_cast<uint8_t>(0);
            slot.bytes_per_uframe = ep.effective_bytes_per_uframe;
            out->alt_count++;
        }
    }
    out->sync = static_cast<ampdac_sync_mode>(sync);

    const Uac2DsdCapabilitySummary dsd = uac2_detect_native_dsd(endpoints);
    out->native_dsd = dsd.supports_native_dsd ? 1U : 0U;
    out->dop = dsd.supports_dop ? 1U : 0U;
    out->native_dsd_interface = dsd.native_dsd_interface;
    out->native_dsd_alt = dsd.native_dsd_alt_setting;
    out->dop_pcm_alt = dsd.pcm_alt_setting;

    int ac = -1;
    const int clock_id = uac2_find_clock_source_id(handle, &ac);
    const int ctrl = ac >= 0 ? ac : 0;
    if (take_kernel) {
        std::string kernel_error;
        (void)ampdac_kernel_takeover(handle, &session->kernel, &kernel_error);
    }
    /* A live session already holds this interface. Releasing it would drop
     * the claim the stream is using. Release only a claim this call made. */
    const int ctrl_claim = libusb_claim_interface(handle, ctrl);
    if (clock_id > 0) {
        out->sample_rate_count = uac2_query_clock_sample_rates(
                handle,
                static_cast<uint8_t>(ctrl),
                static_cast<uint8_t>(clock_id),
                out->sample_rates,
                AMPDAC_MAX_RATES);
    }
    if (ctrl_claim == LIBUSB_SUCCESS) {
        libusb_release_interface(handle, ctrl);
    }

    char dsd_note[96] = "";
    if (out->native_dsd != 0U && out->dop != 0U) {
        std::snprintf(dsd_note, sizeof(dsd_note),
                      "; Native DSD iface=%u alt=%u, DoP PCM alt=%u",
                      out->native_dsd_interface, out->native_dsd_alt,
                      out->dop_pcm_alt);
    } else if (out->native_dsd != 0U) {
        std::snprintf(dsd_note, sizeof(dsd_note),
                      "; Native DSD iface=%u alt=%u",
                      out->native_dsd_interface, out->native_dsd_alt);
    } else if (out->dop != 0U) {
        std::snprintf(dsd_note, sizeof(dsd_note),
                      "; DoP on PCM alt=%u", out->dop_pcm_alt);
    } else {
        std::snprintf(dsd_note, sizeof(dsd_note), "; no DSD");
    }

    if (out->sync == AMPDAC_SYNC_ASYNC &&
        out->feedback == AMPDAC_FEEDBACK_EXPLICIT) {
        std::snprintf(out->notes, sizeof(out->notes),
                      "Async UAC2: DAC is clock master, explicit feedback IN 0x%02X%s",
                      out->feedback_endpoint, dsd_note);
    } else if (out->sync == AMPDAC_SYNC_ASYNC) {
        std::snprintf(out->notes, sizeof(out->notes),
                      "Async UAC2 without a usable feedback pipe — "
                      "packet sizes follow USB SOF (Bresenham)%s",
                      dsd_note);
    } else {
        std::snprintf(out->notes, sizeof(out->notes),
                      "Iso sync=%d — host SOF / adaptive packet grid%s",
                      static_cast<int>(out->sync), dsd_note);
    }

    return AMPDAC_OK;
}

static ampdac_status probe_open_session(ampdac_session *session,
                                        ampdac_capabilities *out) {
    const ampdac_status st = fill_capabilities(session, out, true);
    if (session != nullptr) ampdac_close(session);
    return st;
}

extern "C" ampdac_status ampdac_describe(ampdac_session *session,
                                         ampdac_capabilities *out) {
    if (out == nullptr) return AMPDAC_ERR_INVALID;
    return fill_capabilities(session, out, false);
}

extern "C" ampdac_status ampdac_session_device(const ampdac_session *session,
                                               ampdac_device_info *out) {
    if (session == nullptr || session->ctx == nullptr ||
        session->ctx->device_handle == nullptr || out == nullptr) {
        return AMPDAC_ERR_INVALID;
    }
    std::memset(out, 0, sizeof(*out));
    libusb_device_handle *handle = session->ctx->device_handle;
    libusb_device *dev = libusb_get_device(handle);
    libusb_device_descriptor desc{};
    if (libusb_get_device_descriptor(dev, &desc) != LIBUSB_SUCCESS) {
        return AMPDAC_ERR_IO;
    }
    out->vid = desc.idVendor;
    out->pid = desc.idProduct;
    out->bus = libusb_get_bus_number(dev);
    out->address = libusb_get_device_address(dev);
    return AMPDAC_OK;
}

extern "C" ampdac_status ampdac_probe(
        uint16_t vid, uint16_t pid, ampdac_capabilities *out) {
    if (out == nullptr) {
        set_error("ampdac_probe: null capabilities");
        return AMPDAC_ERR_INVALID;
    }
    return probe_open_session(ampdac_open(vid, pid), out);
}

extern "C" ampdac_status ampdac_probe_bus_address(
        uint8_t bus, uint8_t address, ampdac_capabilities *out) {
    if (out == nullptr) {
        set_error("ampdac_probe_bus_address: null capabilities");
        return AMPDAC_ERR_INVALID;
    }
    return probe_open_session(ampdac_open_bus_address(bus, address), out);
}

extern "C" void ampdac_set_volume(ampdac_session *session, float volume) {
    if (session == nullptr) return;
    if (session->strict_pcm && volume != 1.0f) {
        set_error("strict PCM: software gain is fixed at unity");
        return;
    }
    if (volume < 0.0f) volume = 0.0f;
    if (volume > 1.0f) volume = 1.0f;
    if (!session->host_volume) {
        volume = 1.0f;
    }
    session->volume.store(volume, std::memory_order_relaxed);
}

extern "C" void ampdac_set_feature_volume(ampdac_session *session, float position) {
    if (session == nullptr || session->ctx == nullptr || !session->host_volume) {
        return;
    }
    session->volume.store(1.0f, std::memory_order_relaxed);
    uac2_volume_service_set_position(session->ctx->device_handle, position);
}

extern "C" int ampdac_host_owns_volume(const ampdac_session *session) {
    return session != nullptr && session->host_volume ? 1 : 0;
}

extern "C" float ampdac_feature_safe_position(ampdac_session *session) {
    if (session == nullptr || session->ctx == nullptr || !session->host_volume) {
        return -1.0f;
    }
    return uac2_volume_service_safe_position(session->ctx->device_handle);
}

extern "C" int ampdac_feature_needs_align(const ampdac_session *session) {
    if (session == nullptr || !session->host_volume) {
        return 0;
    }
    return uac2_volume_service_needs_align();
}

extern "C" float ampdac_feature_position(ampdac_session *session) {
    if (session == nullptr || session->ctx == nullptr || !session->host_volume) {
        return -1.0f;
    }
    return uac2_volume_service_position(session->ctx->device_handle);
}

extern "C" void ampdac_set_log(void (*fn)(const char *)) {
    g_log.store(fn, std::memory_order_release);
}

extern "C" void ampdac_close(ampdac_session *session) {
    if (session == nullptr) return;
    trace_line("close: interface released");
    AmpdacKernelClaim kernel = session->kernel;
    if (session->ctx != nullptr) {
        session->ctx->dsd_manager.reset();
        teardown_context(session->ctx);
        delete session->ctx;
        session->ctx = nullptr;
    }
    ampdac_kernel_restore(kernel);
    delete session;
}
