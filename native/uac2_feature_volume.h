#pragma once

#include <cstddef>
#include <cstdint>

struct libusb_device_handle;

/**
 * HID consumer volume buttons mapped onto a UAC2 Feature Unit.
 *
 * Some DACs (SMSL DS20) apply their own knob inside the device and never
 * ask the host to change a feature-unit control. Others (FiiO KA13) send
 * Consumer Volume Increment / Decrement on a HID interrupt endpoint and
 * expect the host to SET_CUR the feature unit. The level is digital
 * (1/256 dB) and is left at the device's current value until a button
 * edge arrives.
 */
struct Uac2HidVolumeReport {
    int up_bit = -1;
    int down_bit = -1;
    int relative_bit = -1;
    int relative_bits = 0;
    int report_id = 0;
};

bool uac2_hid_parse_consumer_volume(const uint8_t *desc,
                                    std::size_t length,
                                    Uac2HidVolumeReport *out) noexcept;

/**
 * True when the DAC asks the host to set volume: a writable Feature Unit
 * and HID consumer volume keys. A knob DAC leaves this false, and the
 * sample path then stays at unity.
 */
bool uac2_host_owns_volume(libusb_device_handle *handle) noexcept;

/**
 * Background reader for HID volume buttons. It claims only the HID
 * interface. While libampdac is playing, that claim moves onto the
 * playback handle so the button read and the isochronous stream share
 * one USB file. A second usbfs client with its own interrupt pipe stops
 * explicit-feedback IN on dwc_otg, and the DAC then stays silent. The
 * level is written through the kernel mixer while snd-usb-audio owns the
 * card, and through the playback handle while libampdac is open.
 */
void uac2_volume_service_start();
void uac2_volume_service_stop() noexcept;

/** Drop our Audio Control claim so a playback session can take it. */
void uac2_volume_service_yield_ac();

/** Playback session now owns the Audio Control interface on this handle. */
void uac2_volume_service_attach(libusb_device_handle *handle, int ac_interface);

/**
 * Queue the HID read on the playback handle. Call only after that handle's
 * event thread is running and feedback IN has been submitted.
 */
void uac2_volume_service_arm_session_hid(libusb_device_handle *handle);

/** Session handle must not be used any more. The AC claim is still the session's. */
void uac2_volume_service_detach() noexcept;

/** Session has released Audio Control. The service may claim it again. */
void uac2_volume_service_ac_free() noexcept;

/**
 * Read the feature-unit level before a streaming alt change. Many DACs
 * mute or drop to minimum when the alt setting changes; the saved level
 * is written back by uac2_volume_service_restore.
 */
void uac2_volume_service_remember(struct libusb_device_handle *handle,
                                  int ac_interface);

/** Write the level captured by uac2_volume_service_remember. */
void uac2_volume_service_restore(struct libusb_device_handle *handle);

/** Remembered feature-unit level in 1/256 dB, or 0 when nothing was read. */
int uac2_volume_service_level(void);

/** Read the feature unit again and keep the new value. Same units as level(). */
int uac2_volume_service_reread(struct libusb_device_handle *handle);

/**
 * A streaming alt on some FiiO units comes up at 0 dB. If the level saved
 * before that change is full scale, replace it with the last chosen level
 * (or -30 dB) so the first samples are not at maximum.
 */
void uac2_volume_service_cap_full_scale(void);

/**
 * Host-owned volume. The first start writes a level no louder than -30 dB.
 * A later start, including resume after pause, writes the level the buttons
 * already chose. A first start quieter than -30 dB is kept.
 */
void uac2_volume_service_lock_full(struct libusb_device_handle *handle);

/**
 * Host-owned volume from the system slider, 0..1. The first call stays no
 * louder than -30 dB. A later call follows the slider, including above
 * -30 dB. A knob DAC ignores this. Sample gain stays at unity.
 */
void uac2_volume_service_set_position(struct libusb_device_handle *handle,
                                      float position);

/** Slider position of -30 dB on this Feature Unit, or -1 if unread. */
float uac2_volume_service_safe_position(struct libusb_device_handle *handle);

/** 1 while the first Android start still has to lower a loud STREAM_MUSIC. */
int uac2_volume_service_needs_align(void);

/** Current host-owned slider position, 0..1, or -1 if unread. */
float uac2_volume_service_position(struct libusb_device_handle *handle);
