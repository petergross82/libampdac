#include "libusb/libusb.h"
#include "dsd_playback_manager.h"
#include "ampdac_session.h"
#include "dsd_u32.h"
#include "pcm_fade.h"
#include "pcm_selection.h"
#include "uac2_clock_control.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <thread>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); \
} } while (0)

using Bytes = std::vector<uint8_t>;
using namespace std::chrono_literals;

static Uac2StreamingEndpointInfo alt(uint8_t number, uint8_t bits, uint8_t slot) {
    Uac2StreamingEndpointInfo ep{};
    ep.alt_setting = number;
    ep.endpoint_interval = 1;
    ep.effective_bytes_per_uframe = 1024;
    auto &as = ep.as_general;
    as.is_present = true;
    as.format_type = UAC2_FORMAT_TYPE_I;
    as.bm_formats = UAC_FORMAT_TYPE_I_PCM;
    as.subslot_size = slot;
    as.bit_resolution = bits;
    as.nr_channels = 2;
    return ep;
}

static void selection_test() {
    const auto ds20 = dac_quirks({0x152a, 0x85dd, 0x0356});
    const auto other = dac_quirks({0x152a, 0x85de, 0x0356});
    const auto ka17 = dac_quirks({0x2972, 0x0093});
    CHECK(ka17.publish_volume_knob && !ds20.publish_volume_knob);
    CHECK(!dac_quirks({0x2972, 0x0062}).publish_volume_knob);
    CHECK(!dac_quirks({0x1234, 0x85dd}).prefer_narrow_float);
    std::vector<Uac2StreamingEndpointInfo> alts{alt(1, 32, 4), alt(2, 24, 4), alt(3, 32, 4)};
    alts[2].as_general.bm_formats = UAC_FORMAT_TYPE_I_RAW_DATA;
    ampdac_pcm_config cfg{44100, 2, AMPDAC_PCM_F32LE, 1.f};
    CHECK(pcm::select(alts, cfg, AMPDAC_PCM_COMPAT, ds20) == &alts[1]);
    CHECK(pcm::select(alts, cfg, AMPDAC_PCM_ONLY, ds20) == &alts[1]);
    CHECK(pcm::select(alts, cfg, AMPDAC_PCM_STRICT, ds20) == nullptr);
    CHECK(pcm::select(alts, cfg, AMPDAC_PCM_COMPAT, other) == &alts[0]);
    CHECK(pcm::select(alts, cfg, AMPDAC_PCM_COMPAT, {}) == &alts[0]);
    alts[1].effective_bytes_per_uframe = 47; // ceil(44100/8000) * 2 * 4 = 48
    CHECK(pcm::select(alts, cfg, AMPDAC_PCM_COMPAT, ds20) == &alts[0]);
    alts[1].effective_bytes_per_uframe = 48;
    for (auto policy : {AMPDAC_PCM_COMPAT, AMPDAC_PCM_STRICT}) {
        cfg.format = AMPDAC_PCM_S32LE;
        CHECK(pcm::select(alts, cfg, policy, ds20) == &alts[0]);
        cfg.format = AMPDAC_PCM_S24_3LE;
        CHECK(pcm::select(alts, cfg, policy, ds20) == &alts[1]);
        cfg.format = AMPDAC_PCM_S16LE;
        CHECK(pcm::select(alts, cfg, policy, ds20) == &alts[1]);
    }
    alts = {alt(1, 32, 4), alt(2, 16, 2)};
    CHECK(pcm::select(alts, cfg, AMPDAC_PCM_STRICT, ka17) == &alts[1]);
    cfg.format = AMPDAC_PCM_S24_3LE;
    CHECK(pcm::select(alts, cfg, AMPDAC_PCM_STRICT, ka17) == &alts[0]);
    alts = {alt(3, 24, 4), alt(1, 24, 3), alt(2, 24, 4)};
    CHECK(pcm::select(alts, cfg, AMPDAC_PCM_STRICT, {}) == &alts[2]);
    cfg.format = AMPDAC_PCM_S32LE;
    CHECK(!pcm::select(alts, cfg, AMPDAC_PCM_STRICT, {}));
    CHECK(pcm::select(alts, cfg, AMPDAC_PCM_COMPAT, {}) == &alts[2]);
    cfg.format = AMPDAC_PCM_S16LE;
    alts = {alt(1, 0, 2), alt(2, 24, 2), alt(3, 16, 2), alt(4, 16, 2),
            alt(5, 16, 2), alt(6, 16, 2), alt(7, 24, 3)};
    alts[2].as_general.nr_channels = 0;
    alts[3].endpoint_interval = 2;
    alts[4].as_general.bm_formats = UAC_FORMAT_TYPE_I_RAW_DATA_NC;
    alts[5].as_general.bm_formats |= UAC_FORMAT_TYPE_I_RAW_DATA;
    CHECK(pcm::select(alts, cfg, AMPDAC_PCM_STRICT, {}) == &alts[6]);
    alts.pop_back();
    CHECK(!pcm::select(alts, cfg, AMPDAC_PCM_STRICT, {}));
    alts.erase(alts.begin(), alts.begin() + 4);
    CHECK(!pcm::select(alts, cfg, AMPDAC_PCM_COMPAT, {}));
}

static int clock_result = 4;
static unsigned clock_calls = 0, stale_reads = 0;
extern "C" int LIBUSB_CALL libusb_control_transfer(libusb_device_handle *, uint8_t type,
        uint8_t request, uint16_t value, uint16_t index, unsigned char *data,
        uint16_t length, unsigned int) {
    CHECK(type == 0xa1 && request == 1 && value == 0x0100 && index == 0x2903 && length == 4);
    const uint32_t rate = clock_calls++ < stale_reads ? 44100 : 192000;
    for (unsigned i = 0; i < 4; ++i) data[i] = uint8_t(rate >> (8 * i));
    return clock_result;
}

static void clock_test() {
    uint32_t actual = 0;
    auto verify = [&] {
        clock_calls = 0;
        return uac2_verify_clock_sample_rate(reinterpret_cast<libusb_device_handle *>(&actual),
                                             3, 41, 192000, actual);
    };
    CHECK(verify() && actual == 192000 && clock_calls == 1);
    stale_reads = 1;
    CHECK(verify() && actual == 192000 && clock_calls == 2);
    stale_reads = 3;
    CHECK(!verify() && actual == 44100 && clock_calls == 3);
    stale_reads = 0;
    for (int rc : {3, int(LIBUSB_ERROR_PIPE)}) {
        clock_result = rc;
        CHECK(!verify() && actual == 0 && clock_calls == 1);
    }
}

// Interpose USB submission. Real formatter, ring, scheduling, transfer
// allocation and completion handlers; no device is opened by this test.
static Bytes wire;
static std::atomic<unsigned> submissions{0};
extern "C" int libusb_submit_transfer(libusb_transfer *t) {
    unsigned total = 0;
    for (int i = 0; i < t->num_iso_packets; ++i) total += t->iso_packet_desc[i].length;
    CHECK(total == unsigned(t->length));
    wire.insert(wire.end(), t->buffer, t->buffer + total);
    ++submissions;
    return LIBUSB_SUCCESS;
}

struct Stream {
    UsbDriverContext ctx{};
    ampdac_session s{};
    unsigned next = 0;

    Stream(uint32_t rate, uint8_t slot, bool strict = true) {
        wire.clear();
        submissions = 0;
        CHECK(libusb_init(&ctx.usb_ctx) == 0);
        ctx.event_thread = LibusbEventThread::create(ctx.usb_ctx);
        CHECK(ctx.event_thread);
        s.ctx = &ctx;
        s.started = s.configured = true;
        s.strict_pcm = strict;
        s.format = slot == 2 ? AMPDAC_PCM_S16LE :
                   slot == 3 ? AMPDAC_PCM_S24_3LE : AMPDAC_PCM_S32LE;
        ctx.pcm_wire_format = {rate, 2, slot, uint8_t(slot * 8)};
        IsoTransferPoolConfig cfg{};
        cfg.sample_rate_hz = rate;
        cfg.pool_size = 16;
        cfg.packets_per_transfer = 8;
        cfg.bytes_per_audio_frame = slot * 2;
        cfg.endpoint_address = 1;
        cfg.feedback_endpoint_address = 0x81;
        cfg.pcm_slot_bytes = slot;
        cfg.pcm_valid_bits = slot * 8;
        cfg.strict_pcm = strict;
        ctx.transfer_pool = IsoTransferPool::create(
                reinterpret_cast<libusb_device_handle *>(this), cfg, nullptr);
        ctx.ring_buffer = SpscRingBuffer::create(524288);
        CHECK(ctx.transfer_pool && ctx.ring_buffer);
        pool().attach_ring_buffer(ctx.ring_buffer.get());
    }
    ~Stream() {
        for (auto &slot : pool().slots()) slot.in_flight = false;
        ctx.event_thread.reset();
        ctx.transfer_pool.reset();
        libusb_exit(ctx.usb_ctx);
    }
    IsoTransferPool &pool() { return *ctx.transfer_pool; }
    void write(const Bytes &b) {
        CHECK(ampdac_write(&s, b.data(), b.size()) == int(b.size()));
    }
    void complete(bool short_packet = false) {
        auto *t = pool().transfers()[next++ % 16];
        t->status = LIBUSB_TRANSFER_COMPLETED;
        for (int p = 0; p < t->num_iso_packets; ++p) {
            auto &d = t->iso_packet_desc[p];
            d.status = LIBUSB_TRANSFER_COMPLETED;
            d.actual_length = d.length;
        }
        if (short_packet) --t->iso_packet_desc[0].actual_length;
        t->callback(t);
    }
    void drain(bool short_packet = false) {
        // For an already playing stream freeze underrun accounting before
        // driving callbacks faster than real time.
        if (submissions) pool().begin_drain();
        auto done = std::async(std::launch::async, [this] { return ampdac_drain(&s); });
        const auto until = std::chrono::steady_clock::now() + 1s;
        while (submissions < 16 && std::chrono::steady_clock::now() < until)
            std::this_thread::yield();
        CHECK(submissions >= 16);
        CHECK(done.wait_for(2ms) == std::future_status::timeout);
        CHECK(pool().pending_bytes());
        while (pool().pending_bytes()) {
            CHECK(next < 5000);
            complete(short_packet && next == 0);
        }
        CHECK(done.get() == (short_packet ? AMPDAC_ERR_IO : AMPDAC_OK));
        CHECK(!pool().underrun_count());
        CHECK(pool().packet_errors() == unsigned(short_packet));
    }
    void exact(const Bytes &expected, size_t offset = 0) {
        CHECK(wire.size() >= offset + expected.size());
        CHECK(std::equal(expected.begin(), expected.end(), wire.begin() + offset));
        std::fill(wire.begin() + offset, wire.begin() + offset + expected.size(), 0);
        CHECK(std::all_of(wire.begin(), wire.end(), [](uint8_t v){ return v == 0; }));
    }
};

static void startup_feedback_test() {
    // Feed the same Q16.16 words observed on DS20 to the real scheduler.
    // One transfer covers eight high-speed microframes (1 ms).
    for (unsigned scale : {1U, 2U}) {
        Stream t(44100 * scale, 4);
        auto &pool = t.pool();
        auto report = [&](uint32_t word, int bytes = 4) {
            const uint8_t b[]{uint8_t(word), uint8_t(word >> 8), uint8_t(word >> 16),
                              uint8_t(word >> 24)};
            pool.accept_feedback_bytes(b, bytes);
        };
        auto schedule = [&] {
            uint32_t sizes[8]{};
            const auto total = pool.compute_next_transfer_lengths(sizes);
            for (auto bytes : sizes) {
                const unsigned low = 44100 * scale / 8000;
                CHECK(bytes == low * 8 || bytes == (low + 1) * 8);
            }
            return total / 8;
        };
        const uint32_t near = 0x58330 * scale;
        const uint32_t stale = 0x60000 * scale;
        unsigned frames = 0;
        for (int ms = 0; ms < 100; ++ms) {
            report(ms < 84 ? stale : 0x5a4d0 * scale);
            CHECK(pool.current_feedback_q16_16() == 0);
            frames += schedule();
            if (ms == 15) CHECK(frames == 44100 * scale * 16 / 1000 ||
                                frames == 44100 * scale * 16 / 1000 + 1);
        }
        CHECK(frames == 4410 * scale);
        // 0x59078 is the 44.5 kHz ramp value seen after the stale 48 kHz
        // reports: inside the old 1% window, outside the 0.2% acquire window.
        for (uint32_t interruption : {stale, 0U, 0x70000U * scale, 0x59078U * scale}) {
            report(near);
            report(near);
            CHECK(!pool.current_feedback_q16_16());
            report(interruption);
            CHECK(!pool.current_feedback_q16_16());
        }
        report(near);
        report(near);
        report(near, 2);
        report(near, 3);
        report(near);
        CHECK(!pool.current_feedback_q16_16());
        report(near + 8);
        CHECK(pool.current_feedback_q16_16() == near + 8);
        schedule();
        // Once acquired, preserve ordinary drift tracking and the slew limit.
        report(near);
        CHECK(pool.current_feedback_q16_16() == near);
        report(stale);
        const uint32_t nominal = uint32_t((uint64_t(44100 * scale) << 16) / 8000);
        CHECK(pool.current_feedback_q16_16() == near + nominal / 32);
    }
    {
        Stream t(44100, 4);
        auto &pool = t.pool();
        uint32_t lengths[8]{};
        // Allocation accounts for 16 ms. At 19 ms the remainder is 0.9
        // frames. The first feedback-driven ms must carry the extra frame.
        for (int i=0; i<3; ++i) pool.compute_next_transfer_lengths(lengths);
        const uint8_t good[]{0x38,0x83,0x05,0x00};
        for (int i=0; i<3; ++i) pool.accept_feedback_bytes(good,4);
        CHECK(pool.compute_next_transfer_lengths(lengths) == 45 * 8);
        CHECK(pool.compute_next_transfer_lengths(lengths) == 44 * 8);
    }
    {
        Stream t(48000, 4);
        const uint8_t stale[]{0x30,0x83,0x05,0x00};
        const uint8_t good[]{0,0,6,0};
        for (int i=0; i<10; ++i) t.pool().accept_feedback_bytes(stale,4);
        CHECK(!t.pool().current_feedback_q16_16());
        for (int i=0; i<3; ++i) t.pool().accept_feedback_bytes(good,4);
        CHECK(t.pool().current_feedback_q16_16() == 0x60000);
    }
}

int main() {
    selection_test();
    clock_test();
    startup_feedback_test();
    {
        // DS20 F32 via the 24-in-32 alternate: the low byte is padding.
        Stream t(44100, 4, false);
        t.s.format = AMPDAC_PCM_F32LE;
        t.ctx.pcm_wire_format.valid_bits = 24;
        // One float step past +/-0.25: S32 would leave nonzero low bytes.
        t.write(Bytes{1,0,0x80,0x3e, 1,0,0x80,0xbe});
        t.drain();
        t.exact(Bytes{0,0,0,0x20, 0,0,0,0xe0});
    }
    {
        Stream t(44100, 4);
        const Bytes data{1,2,3,4, 0xff,0xfe,0xfd,0xfc};
        t.write(data);
        t.drain();
        t.exact(data);
    }
    {
        Stream t(44100, 2);
        t.s.started = false;
        ampdac_pcm_config cfg{44100, 2, AMPDAC_PCM_F32LE, 1.f};
        CHECK(ampdac_configure_pcm_ex(&t.s, &cfg, AMPDAC_PCM_STRICT) == AMPDAC_ERR_FORMAT);
        cfg.format = AMPDAC_PCM_S16LE;
        cfg.volume = 0.99f;
        CHECK(ampdac_configure_pcm_ex(&t.s, &cfg, AMPDAC_PCM_STRICT) == AMPDAC_ERR_FORMAT);
    }
    {
        Stream t(44100, 2, false);
        Bytes data(4096, 0x11);
        std::fill(data.begin() + 1024, data.begin() + 3072, 0);
        CHECK(ampdac_write(&t.s, data.data(), 2) == 0);
        CHECK(ampdac_write(&t.s, data.data(), 1026) == 1024);
        t.write(Bytes(2048, 0));
        t.write(Bytes(1024, 0x11));
        CHECK(!submissions && t.pool().pending_bytes() == 4096);
        t.drain();
        t.exact(data);
    }
    {
        Stream t(44100, 2);
        Bytes data(441 * 4, 0x12);
        t.write(data);
        t.drain(true);
        t.exact(data);
    }
    {
        Stream t(48000, 4);
        t.s.format = AMPDAC_PCM_S24_3LE;
        t.write(Bytes{0xff,0xff,0x7f, 0,0,0x80, 1,0,0, 0xff,0xff,0xff});
        t.drain();
        t.exact(Bytes{0,0xff,0xff,0x7f, 0,0,0,0x80, 0,1,0,0, 0,0xff,0xff,0xff});
    }
    {
        Stream t(48000, 2);
        t.write(Bytes(9600, 0x12));
        for (int i = 0; i < 50; ++i) t.complete();
        CHECK(t.pool().underrun_frames() == 16 * 48);
        CHECK(ampdac_drain(&t.s) == AMPDAC_ERR_IO);
        t.exact(Bytes(9600, 0x12));
    }
    {
        Stream t(48000, 2);
        t.write(Bytes(9600, 0x12));
        auto *urb = t.pool().transfers().front();
        urb->status = LIBUSB_TRANSFER_NO_DEVICE;
        urb->callback(urb);
        CHECK(ampdac_drain(&t.s) == AMPDAC_ERR_IO);
        CHECK(t.pool().transfer_errors() == 1);
    }
    {
        Stream t(48000, 3);
        t.ctx.pcm_wire_format.swap_channels = true;
        Bytes data(30001 * 6);
        for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i * 73);
        t.write(data);
        t.drain();
        for (size_t i = 0; i < data.size(); i += 6)
            std::swap_ranges(data.begin() + i, data.begin() + i + 3, data.begin() + i + 3);
        t.exact(data);
    }
    {
        Stream t(768000, 4);
        Bytes data(65536, 0x23);
        t.write(data);
        CHECK(wire.size() == 98304 && !t.pool().underrun_count());
        const auto first = std::find(wire.begin(), wire.end(), 0x23) - wire.begin();
        CHECK(first > 0 && size_t(first) < wire.size());
        t.write(data);
        t.drain();
        t.exact(Bytes(131072, 0x23), first);
    }
    {
        Stream t(44100, 2);
        ampdac_output_hold(1);
        Bytes data(12000, 0x11);
        t.write(data);
        CHECK(t.ctx.ring_buffer->size() == data.size());
        CHECK(t.pool().held_frames() == wire.size() / 4);
        CHECK(ampdac_drain(&t.s) == AMPDAC_ERR_STATE);
        ampdac_output_hold(0);
        const auto skip = wire.size();
        t.drain();
        t.exact(data, skip);
    }
    for (const auto rate : {44100U, 176400U}) {
        Stream t(rate, 4, rate == 176400U);
        Bytes data(72000, 0x11);
        for (int i = 0; i < 8; ++i)
            data[8*i+3] = data[8*i+7] = i % 2 ? 0xfa : 0x05;
        t.write(data);
        t.drain();
        CHECK(!t.pool().idle_is_dop());
        t.exact(data);
    }
    {
        Stream t(176400, 4, false);
        t.s.probe_dop = true;
        t.write(Bytes(1024, 0));
        for (int i = 0; i < 8; ++i) {
            Bytes frame(8, 0x11);
            frame[3] = frame[7] = i % 2 ? 0xfa : 0x05;
            t.write(frame);
        }
        CHECK(t.pool().idle_is_dop());
        t.drain();
        for (size_t i = 0; i < wire.size(); i += 8) {
            CHECK(wire[i+3] == ((i / 8) % 2 ? 0xfa : 0x05));
            CHECK(wire[i+7] == wire[i+3]);
            CHECK(wire[i+1] == (i >= 65536 && i < 65600 ? 0x11 : 0x69));
        }
    }
    {
        Stream t(176400, 4, false);
        t.s.probe_dop = true;
        t.write(Bytes(800, 0));
        t.drain();
        t.exact(Bytes(800, 0));
    }
    {
        Stream t(48000, 2);
        t.write(Bytes(12000, 0x22));
        const auto queued = t.ctx.ring_buffer->size();
        const auto keep = wire.size();
        CHECK(ampdac_drop(&t.s) == AMPDAC_OK);
        CHECK(t.pool().discarded_bytes() == queued);
        CHECK(t.pool().pending_bytes() == keep);
        t.s.host_volume = true;
        ampdac_set_volume(&t.s, 0.1f);
        t.write(Bytes(400, 0x22));
        t.drain();
        t.exact(Bytes(keep + 400, 0x22));
    }
    for (uint8_t slot : {2, 3, 4}) {
        Stream t(48000, slot, false);
        t.write(Bytes(2400 * 2 * slot, 0x44));
        for (int i = 0; i < 36; ++i) t.complete();
        CHECK(t.pool().underrun_frames() == 96);
        CHECK(wire.back() == 0);
        CHECK(!wire[wire.size() - 96 * slot]);
        CHECK(wire[wire.size() - 96 * slot - 1] == 0x44);
        uint8_t f[] = {0, 0, 0, 0};
        f[slot - 1] = 0x80;
        scale_pcm_frame(f, f, 1, slot, slot == 4 ? 24 : slot * 8, 1, 3);
        CHECK(f[slot - 1] == 0xd5);
        if (slot == 4) CHECK(f[0] == 0);
    }
    for (bool native : {true, false}) {
        Stream t(native ? 88200 : 176400, 4, false);
        t.s.dsd = true;
        t.s.native_dsd = native;
        if (native) {
            t.pool().set_silence_byte(0x69);
        } else {
            uint8_t idle[16];
            fill_dop_idle_stereo(idle, 2, kDopMarkerA);
            t.pool().set_silence_pattern(idle, sizeof idle);
        }
        t.write(Bytes{1,5,2});
        CHECK(ampdac_drain(&t.s) == AMPDAC_ERR_FORMAT);
        t.write(Bytes{6,3,7,4,8});
        t.drain();
        const Bytes expected = native ? Bytes{1,2,3,4,5,6,7,8}
                : Bytes{0,2,1,5,0,6,5,5,0,4,3,250,0,8,7,250};
        CHECK(std::equal(expected.begin(), expected.end(), wire.begin()));
        for (size_t i = expected.size(); i < wire.size(); ++i) {
            const int idle = native ? 0x69 : i % 4 == 0 ? 0 :
                    i % 4 == 3 ? (i / 8 % 2 ? 250 : 5) : 0x69;
            CHECK(wire[i] == idle);
        }
    }
    {
        const uint8_t alsa[] = {4,3,2,1,8,7,6,5};
        uint8_t src[8], native[8], dop[16];
        dsd_u32_to_byte_interleaved(alsa, src, 1);
        format_native_dsd_from_interleaved_msbf(src, native, 1);
        format_dop_from_interleaved_dsd(src, dop, 2, kDopMarkerA);
        CHECK(Bytes(native, native+8) == Bytes({1,2,3,4,5,6,7,8}));
        CHECK(Bytes(dop, dop+16) == Bytes({0,2,1,5,0,6,5,5,0,4,3,250,0,8,7,250}));
    }
    std::puts("PCM framing, USB completion, hold, drop, underruns and DSD: OK");
}
