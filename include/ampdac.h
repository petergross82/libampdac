/**
 * ampdac — userspace UAC2 USB DAC output library for Linux.
 *
 * Extracted from Audiophile Music Player's libusb isochronous path.
 * The host player decodes audio; this library claims a class-compliant
 * USB Audio Class 2 DAC, programs its clock, and streams bit-perfect
 * PCM or DSD (native DSD_U32LE, else DoP) over isochronous OUT transfers.
 *
 * Typical plugin integration:
 *
 *   ampdac_session *s = ampdac_open(0, 0);          // first UAC2 DAC
 *   ampdac_pcm_config cfg = {
 *       .sample_rate_hz = 44100,
 *       .channels = 2,
 *       .format = AMPDAC_PCM_S16LE,
 *       .volume = 1.0f,                             // unity = bit-perfect
 *   };
 *   ampdac_configure_pcm_ex(s, &cfg, AMPDAC_PCM_STRICT);
 *   ampdac_start(s);
 *   ampdac_write(s, interleaved_pcm, nbytes);       // blocking, back-pressure
 *   ampdac_drain(s);                               // check status before close
 *   ampdac_close(s);
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AMPDAC_VERSION_STRING "0.1.0"

typedef enum ampdac_status {
    AMPDAC_OK = 0,
    AMPDAC_ERR_NO_DEVICE = -1,
    AMPDAC_ERR_LIBUSB = -2,
    AMPDAC_ERR_ACCESS = -3,
    AMPDAC_ERR_BUSY = -4,
    AMPDAC_ERR_UNSUPPORTED = -5,
    AMPDAC_ERR_FORMAT = -6,
    AMPDAC_ERR_CLOCK = -7,
    AMPDAC_ERR_IO = -8,
    AMPDAC_ERR_TIMEOUT = -9,
    AMPDAC_ERR_STATE = -10,
    AMPDAC_ERR_NOMEM = -11,
    AMPDAC_ERR_INVALID = -12,
} ampdac_status;

typedef enum ampdac_pcm_format {
    AMPDAC_PCM_S16LE = 0,
    AMPDAC_PCM_S32LE = 1,
    AMPDAC_PCM_F32LE = 2,
    /** Packed 24-bit little-endian. Widened to a 4-byte MSB-aligned subslot. */
    AMPDAC_PCM_S24_3LE = 3,
} ampdac_pcm_format;

typedef struct ampdac_device_info {
    uint16_t vid;
    uint16_t pid;
    uint8_t bus;
    uint8_t address;
    char manufacturer[128];
    char product[128];
    char serial[64];
} ampdac_device_info;

typedef struct ampdac_pcm_config {
    uint32_t sample_rate_hz;
    uint8_t channels;
    ampdac_pcm_format format;
    /** UI volume in [0, 1]. 1.0 is exact unity (bit-perfect). */
    float volume;
} ampdac_pcm_config;

/** Policy is passed separately so existing binary clients keep their layout. */
typedef enum ampdac_pcm_policy {
    /** Legacy players may send pre-framed DoP on a PCM carrier. */
    AMPDAC_PCM_COMPAT = 0,
    /** No DoP detection; allow gain, rounding and fades on explicit drop. */
    AMPDAC_PCM_ONLY = 1,
    /** Integer input, unity gain, sufficient resolution and unmodified frames. */
    AMPDAC_PCM_STRICT = 2,
} ampdac_pcm_policy;

/**
 * How to wrap a 1-bit DSD file onto a UAC2 ISO OUT.
 *
 * AUTO: Native DSD_U32LE when the DAC advertises a RAW/TYPE_IV alt, else DoP
 * on a TYPE_I PCM alt (the path that works on generic 24/32-bit DACs).
 * NATIVE / DOP: require that transport; fail rather than guess.
 */
typedef enum ampdac_dsd_transport {
    AMPDAC_DSD_AUTO = 0,
    AMPDAC_DSD_NATIVE = 1,
    AMPDAC_DSD_DOP = 2,   /**< DSD-over-PCM 1.1: USB clock = DSD/16, markers 0x05/0xFA. */
} ampdac_dsd_transport;

/**
 * DSD rate of the source file: 1-bit Hz (2822400 / 5644800 / 11289600)
 * or FFmpeg's packed 8-bit sample_rate (352800 / 705600 / 1411200).
 * Stereo only.
 */
typedef struct ampdac_dsd_config {
    uint32_t dsd_rate_hz;
    uint8_t channels;
    ampdac_dsd_transport transport;
} ampdac_dsd_config;

typedef enum ampdac_sync_mode {
    AMPDAC_SYNC_NONE = 0,
    AMPDAC_SYNC_ASYNC = 1,      /**< Device clock is master; host follows feedback. */
    AMPDAC_SYNC_ADAPTIVE = 2,
    AMPDAC_SYNC_SYNC = 3,       /**< USB SOF is master. */
} ampdac_sync_mode;

typedef enum ampdac_feedback_mode {
    AMPDAC_FEEDBACK_NONE = 0,
    AMPDAC_FEEDBACK_EXPLICIT = 1,  /**< ISO IN feedback endpoint (Q16.16). */
    AMPDAC_FEEDBACK_IMPLICIT = 2,
} ampdac_feedback_mode;

typedef struct ampdac_negotiated {
    uint32_t sample_rate_hz;
    uint8_t channels;
    uint8_t subslot_bytes;
    uint8_t valid_bits;
    uint8_t interface_number;
    uint8_t alt_setting;
    uint8_t endpoint_address;
    ampdac_sync_mode sync;
    ampdac_feedback_mode feedback;
    uint8_t feedback_endpoint;
    /** Non-zero when this session is DSD rather than PCM. */
    uint8_t dsd;
    /** Non-zero when DSD is native DSD_U32LE; zero means DoP. */
    uint8_t dsd_native;
} ampdac_negotiated;

#define AMPDAC_MAX_RATES 64
#define AMPDAC_MAX_DEPTHS 8
#define AMPDAC_MAX_ALTS 16

/** One UAC2 streaming alternate the DAC advertises. Alt 0 is the idle setting and is omitted. */
typedef struct ampdac_alt_info {
    uint8_t interface_number;
    uint8_t alt_setting;
    uint8_t channels;
    uint8_t subslot_bytes;
    uint8_t valid_bits;
    /** Non-zero when this alt is native DSD rather than PCM. */
    uint8_t native_dsd;
    uint16_t bytes_per_uframe;
} ampdac_alt_info;

typedef struct ampdac_capabilities {
    ampdac_device_info device;
    ampdac_sync_mode sync;
    ampdac_feedback_mode feedback;
    uint8_t feedback_endpoint;
    uint8_t channels_max;
    uint8_t bit_depths[AMPDAC_MAX_DEPTHS];
    int bit_depth_count;
    uint32_t sample_rates[AMPDAC_MAX_RATES];
    int sample_rate_count;
    uint8_t native_dsd;
    uint8_t dop;
    uint8_t native_dsd_interface;
    uint8_t native_dsd_alt;
    uint8_t dop_pcm_alt;
    char notes[256];
    ampdac_alt_info alts[AMPDAC_MAX_ALTS];
    int alt_count;
} ampdac_capabilities;

typedef struct ampdac_session ampdac_session;

const char *ampdac_status_string(ampdac_status status);
const char *ampdac_last_error(void);

/**
 * Receive transport lines: open identity, advertised alternates, the chosen
 * format, clock and interface results, and every error. The string is valid
 * only for the duration of the call. It never includes a serial number.
 * Pass null to stop. The callback must not call back into ampdac.
 */
void ampdac_set_log(void (*fn)(const char *line));

/**
 * Enumerate class-compliant UAC2 DACs currently attached.
 * @return number of devices written, or a negative ampdac_status.
 */
int ampdac_list_devices(ampdac_device_info *out, int max_devices);

/**
 * Inspect a UAC2 DAC without starting playback: sync mode, feedback pipe,
 * advertised PCM rates and bit depths.
 */
ampdac_status ampdac_probe(uint16_t vid, uint16_t pid, ampdac_capabilities *out);

/** Same as ampdac_probe, but selects the device by USB bus/address. */
ampdac_status ampdac_probe_bus_address(uint8_t bus, uint8_t address,
                                       ampdac_capabilities *out);

/**
 * Describe an already-open session. Does not close it and does not release
 * an audio-control claim the session already held.
 */
ampdac_status ampdac_describe(ampdac_session *session, ampdac_capabilities *out);

/** USB identity of an open session. No clock request. */
ampdac_status ampdac_session_device(const ampdac_session *session,
                                    ampdac_device_info *out);

/**
 * Open a UAC2 DAC. vid=0 and pid=0 selects the first UAC2 device found.
 * Detaches snd-usb-audio from the streaming interface when the kernel owns it.
 */
ampdac_session *ampdac_open(uint16_t vid, uint16_t pid);

ampdac_session *ampdac_open_bus_address(uint8_t bus, uint8_t address);

/**
 * Open a UAC2 DAC from a file descriptor the caller already holds.
 * Android passes the fd from UsbDeviceConnection.getFileDescriptor().
 * The descriptor is duplicated; the caller keeps and later closes its own.
 * vid/pid enumeration is not used: discovery is turned off so libusb does
 * not walk /dev/bus/usb, which an app cannot read.
 */
ampdac_session *ampdac_open_fd(int fd);

ampdac_status ampdac_configure_pcm(ampdac_session *session,
                                   const ampdac_pcm_config *config);

ampdac_status ampdac_configure_pcm_ex(ampdac_session *session,
                                      const ampdac_pcm_config *config,
                                      ampdac_pcm_policy policy);

ampdac_status ampdac_configure_dsd(ampdac_session *session,
                                   const ampdac_dsd_config *config);

ampdac_status ampdac_negotiated_format(const ampdac_session *session,
                                       ampdac_negotiated *out);

ampdac_status ampdac_start(ampdac_session *session);

/** While held, the USB stream emits silence and does not consume the ring. */
void ampdac_output_hold(int hold);

/**
 * Discard audio queued for the DAC and keep the USB stream running.
 * The next samples are played from silence; the interface is not released.
 */
ampdac_status ampdac_drop(ampdac_session *session);

/**
 * Finish a finite stream, including one shorter than the startup prefill.
 * Waits for USB OUT completions, not analogue playback. Call once at EOF,
 * not between gapless tracks. Serialise with write/drop/close. Release hold
 * first. On success close or drop before writing a new stream.
 */
ampdac_status ampdac_drain(ampdac_session *session);

typedef struct ampdac_stream_stats {
    uint64_t underrun_count;
    /** 0 while using nominal packet sizing, before feedback is acquired. */
    uint32_t feedback_q16_16;
    uint32_t ring_bytes;
    uint32_t ring_capacity;
} ampdac_stream_stats;

ampdac_status ampdac_get_stats(const ampdac_session *session,
                               ampdac_stream_stats *out);

/** Cumulative host-side counters. A failed URB may also report failed packets. */
typedef struct ampdac_integrity_stats {
    uint64_t packet_errors;
    uint64_t transfer_errors;
    uint64_t underrun_frames;
    uint64_t held_frames;
    uint64_t pending_wire_bytes;  /**< Ring + uncompleted OUT payload; excludes idle. */
    uint64_t discarded_wire_bytes; /**< Explicit drop, not a USB failure. */
} ampdac_integrity_stats;

ampdac_status ampdac_get_integrity(const ampdac_session *session,
                                   ampdac_integrity_stats *out);

/**
 * Push interleaved samples for the configured session.
 * PCM: host decoder bytes in the format given to ampdac_configure_pcm.
 * DSD: interleaved MSBF DSD bytes (FFmpeg dsd_msbf / u8), no volume.
 * Blocks while the ring is full (500 µs poll). The whole call gives up
 * after ~2 s and returns AMPDAC_ERR_TIMEOUT; it does not return a short
 * count for back-pressure. ISO transfers start after prefill or explicit drain.
 * PCM consumes whole interleaved frames only; resubmit the trailing bytes.
 * DSD carries incomplete groups until the next write. A negative return is
 * terminal for the stream; do not replay a potentially partially queued buffer.
 * @return bytes consumed from input, or a negative ampdac_status.
 */
int ampdac_write(ampdac_session *session, const void *pcm, size_t bytes);

/** Software gain on host-owned DACs. Strict PCM rejects non-unity changes. */
void ampdac_set_volume(ampdac_session *session, float volume);

/**
 * System volume for a host-owned DAC. Writes the Feature Unit and leaves
 * sample gain at unity. A knob DAC ignores this.
 */
void ampdac_set_feature_volume(ampdac_session *session, float position);

/** 1 when this session's DAC asks the host to set volume. */
int ampdac_host_owns_volume(const ampdac_session *session);

/** STREAM_MUSIC position that matches -30 dB, or a negative value. */
float ampdac_feature_safe_position(ampdac_session *session);

/** 1 while the first start still has to lower a loud system slider. */
int ampdac_feature_needs_align(const ampdac_session *session);

/** Current Feature Unit position, 0..1, or a negative value. */
float ampdac_feature_position(ampdac_session *session);

void ampdac_close(ampdac_session *session);

#ifdef __cplusplus
}
#endif
