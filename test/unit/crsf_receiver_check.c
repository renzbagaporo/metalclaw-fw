// SPDX-License-Identifier: Apache-2.0 OR MIT
// Runs the crsf_receiver model on the host behind a stand-in for the UART
// engine, with a simulated clock ticking time_advanced once a millisecond.
//
//   crsf_receiver_check frame <c1,...,c16>   the 0x16 frame for these channels, as hex
//   crsf_receiver_check link <r1,r2,lq,snr,ant,mode,power,dr,dlq,dsnr>
//                                            the 0x14 frame for these values, as hex
//   crsf_receiver_check behaviours           the checks below; prints "ok"
//
// The stand-in queues what the model sends with the time it was queued and
// puts it on the line at 10 bits a byte, counting bytes_tx as each leaves;
// a stalled line leaves nothing.

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "metalclaw/hal/uart.h"
#include "metalclaw/model.h"
#include "metalclaw/runtime.h"
#include "metalclaw/value.h"

#include "crsf_receiver.h"

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            printf("failed: %s (line %d)\n", #cond, __LINE__); \
            exit(1); \
        } \
    } while (0)

#define SENT_MAX 16384u

struct mclw_uart {
    mclw_uart_rx_t rx;
    void *ctx;
    uint32_t baud;
    bool stalled;
    uint8_t sent[SENT_MAX];
    uint64_t sent_us[SENT_MAX];
    size_t count;
    size_t on_line;
    uint64_t line_free_us;
};

static struct mclw_uart uart;
static struct mclw_instance instance;
static uint64_t now_us;
static uint8_t arena[4096] __attribute__((aligned(8)));
static uint32_t traces_bad;

void mclw_hal_uart_set_rx(struct mclw_uart *u, mclw_uart_rx_t fn, void *ctx) {
    u->rx = fn;
    u->ctx = ctx;
}

int mclw_hal_uart_set_baud(struct mclw_uart *u, uint32_t baud) {
    u->baud = baud;
    return 0;
}

size_t mclw_hal_uart_send(struct mclw_uart *u, const uint8_t *bytes, size_t len) {
    for (size_t i = 0; i < len; i++) {
        CHECK(u->count < SENT_MAX);
        u->sent_us[u->count] = now_us;
        u->sent[u->count++] = bytes[i];
    }
    return len;
}

// The bytes on the line by `now_us`, each 10 bit times after the one before.
static void line_run(struct mclw_uart *u) {
    while (!u->stalled && u->on_line < u->count) {
        uint64_t start = u->sent_us[u->on_line] > u->line_free_us ? u->sent_us[u->on_line] : u->line_free_us;
        uint64_t end = start + 10000000u / u->baud;

        if (end > now_us) {
            break;
        }
        u->line_free_us = end;
        u->on_line++;
    }
}

void mclw_hal_uart_stats(const struct mclw_uart *u, struct mclw_uart_stats *out) {
    line_run(&uart);
    memset(out, 0, sizeof(*out));
    out->bytes_tx = (uint32_t)u->on_line;
}

struct mclw_instance *mclw_instance_from_state(const void *state) {
    return state == instance.state ? &instance : NULL;
}

void mclw_trace(struct mclw_instance *inst, enum mclw_trace_kind kind, uint32_t addr, uint16_t len,
    int16_t result) {
    CHECK(inst == &instance && kind == MCLW_TRACE_UART);
    (void)addr;
    (void)len;
    traces_bad += result != 0;
}

static const struct mclw_model *model = &mclw_model_crsf_receiver;

static size_t prop(const char *name) {
    for (size_t i = 0; i < model->property_count; i++) {
        if (strcmp(model->properties[i].name, name) == 0) {
            return i;
        }
    }
    printf("failed: no property %s\n", name);
    exit(1);
}

static int64_t get(const char *name, size_t index) {
    struct mclw_value v = { 0 };

    CHECK(model->ops->get(&instance, prop(name), &v) == 0);
    return v.v[index];
}

static void set(const char *name, const int64_t *values) {
    size_t p = prop(name);
    struct mclw_value v = { .count = model->properties[p].count };

    for (size_t i = 0; i < v.count; i++) {
        CHECK(values[i] >= model->properties[p].min && values[i] <= model->properties[p].max);
        v.v[i] = values[i];
    }
    CHECK(model->ops->set(&instance, p, &v) == 0);
}

static void set1(const char *name, int64_t value) {
    set(name, &value);
}

static void attach(void) {
    struct mclw_binding binding = { .kind = MCLW_BINDING_UART, .present = true, .uart = &uart };

    memset(&uart, 0, sizeof(uart));
    uart.baud = model->bindings[0].uart.default_baud;
    memset(arena, 0, sizeof(arena));
    CHECK(model->state_size <= sizeof(arena));
    memset(&instance, 0, sizeof(instance));
    instance.model = model;
    instance.state = arena;
    instance.attached = true;
    traces_bad = 0;
    CHECK(model->ops->init(&instance, &binding) == 0);
}

static void tick_ms(uint32_t ms) {
    for (uint32_t i = 0; i < ms; i++) {
        now_us += 1000u;
        model->ops->time_advanced(&instance, now_us);
    }
}

static void step_us(uint64_t us) {
    now_us += us;
    model->ops->time_advanced(&instance, now_us);
}

static void dut_sends(const uint8_t *bytes, size_t len) {
    uart.rx(&uart, bytes, len, uart.ctx);
}

// The frames sent from byte `from`, split by their length bytes: types,
// start offsets and times.
struct frames {
    size_t count;
    uint8_t type[1024];
    size_t at[1024];
    uint64_t us[1024];
};

static void split(size_t from, struct frames *f) {
    f->count = 0;
    for (size_t i = from; i < uart.count; i += (size_t)uart.sent[i + 1] + 2u) {
        CHECK(uart.sent[i] == CRSF_SYNC && i + 1 < uart.count);
        CHECK(i + (size_t)uart.sent[i + 1] + 2u <= uart.count);
        CHECK(mclw_crsf_crc8(&uart.sent[i + 2], uart.sent[i + 1] - 1u) == uart.sent[i + 1 + uart.sent[i + 1]]);
        CHECK(f->count < 1024);
        f->type[f->count] = uart.sent[i + 2];
        f->at[f->count] = i;
        f->us[f->count] = uart.sent_us[i];
        f->count++;
    }
}

static size_t count_type(const struct frames *f, uint8_t type) {
    size_t n = 0;

    for (size_t i = 0; i < f->count; i++) {
        n += f->type[i] == type;
    }
    return n;
}

static void print_hex(const uint8_t *bytes, size_t len) {
    for (size_t i = 0; i < len; i++) {
        printf("%02x", bytes[i]);
    }
    printf("\n");
}

static void parse_list(const char *text, int64_t *out, size_t n) {
    char *end = NULL;

    for (size_t i = 0; i < n; i++) {
        out[i] = strtoll(text, &end, 0);
        CHECK(end != text && (*end == ',' || (*end == '\0' && i == n - 1)));
        text = end + 1;
    }
}

// The first frame the model sends with only the one schedule on.
static int print_frame(bool channels, const char *values) {
    int64_t v[16];

    attach();
    if (channels) {
        parse_list(values, v, 16);
        set("channels_1_8", v);
        set("channels_9_16", v + 8);
        set1("link_stats_period", 0);
    } else {
        parse_list(values, v, 10);
        set("uplink_rssi", v);
        set1("uplink_lq", v[2]);
        set1("uplink_snr", v[3]);
        set1("active_antenna", v[4]);
        set1("rf_mode", v[5]);
        set1("tx_power", v[6]);
        set1("downlink_rssi", v[7]);
        set1("downlink_lq", v[8]);
        set1("downlink_snr", v[9]);
        set1("link", 0);
    }
    tick_ms(1);
    CHECK(uart.count > 1 && uart.count == (size_t)uart.sent[1] + 2u);
    print_hex(uart.sent, uart.count);
    return 0;
}

// The crsf-wg wiki's RC_CHANNELS_PACKED example: every channel at 992.
static const uint8_t ALL_CENTRE[] = {
    0xc8, 0x18, 0x16, 0xe0, 0x03, 0x1f, 0xf8, 0xc0, 0x07, 0x3e, 0xf0, 0x81, 0x0f, 0x7c,
    0xe0, 0x03, 0x1f, 0xf8, 0xc0, 0x07, 0x3e, 0xf0, 0x81, 0x0f, 0x7c, 0xad,
};

static void encoding(void) {
    uint32_t channels[CRSF_CHANNELS];
    uint8_t frame[CRSF_FRAME_MAX];
    uint8_t packed[CRSF_CHANNELS_BYTES];

    for (size_t i = 0; i < CRSF_CHANNELS; i++) {
        channels[i] = CRSF_CHANNEL_CENTRE;
    }
    mclw_crsf_pack_channels(channels, packed);
    CHECK(mclw_crsf_frame(CRSF_TYPE_RC_CHANNELS_PACKED, packed, sizeof(packed), frame) == sizeof(ALL_CENTRE));
    CHECK(memcmp(frame, ALL_CENTRE, sizeof(ALL_CENTRE)) == 0);
    // The spec's table: crc8tab[1] is 0xD5, crc8tab[0x80] 0xEF.
    CHECK(mclw_crsf_crc8((const uint8_t[]){ 0x01 }, 1) == 0xd5);
    CHECK(mclw_crsf_crc8((const uint8_t[]){ 0x80 }, 1) == 0xef);
    // One channel at a time at 2047 sets exactly its own 11 bits.
    for (size_t c = 0; c < CRSF_CHANNELS; c++) {
        memset(channels, 0, sizeof(channels));
        channels[c] = CRSF_CHANNEL_MAX;
        mclw_crsf_pack_channels(channels, packed);
        for (size_t bit = 0; bit < 8u * CRSF_CHANNELS_BYTES; bit++) {
            bool on = (packed[bit / 8] >> (bit % 8)) & 1u;

            CHECK(on == (bit / CRSF_CHANNEL_BITS == c));
        }
    }
}

// At attach the model sends the power-up channels (throttle low, the rest
// centred) and a link statistics frame on the first tick; then 50 channels
// frames a second, 20 ms apart on the clock, and 10 link statistics.
static void schedule(void) {
    static struct frames f;
    uint8_t expected[CRSF_FRAME_MAX];
    uint32_t channels[CRSF_CHANNELS];
    uint8_t packed[CRSF_CHANNELS_BYTES];

    attach();
    now_us = 5000000u;
    CHECK(get("rc_period", 0) == 20000 && get("link_stats_period", 0) == 100000 && get("link", 0) == 1);
    CHECK(get("baud", 0) == 420000 && uart.baud == 420000);
    tick_ms(1000);
    split(0, &f);
    CHECK(count_type(&f, CRSF_TYPE_RC_CHANNELS_PACKED) == 50);
    CHECK(count_type(&f, CRSF_TYPE_LINK_STATISTICS) == 10);
    CHECK(get("rc_frames", 0) == 50 && get("link_frames", 0) == 10 && get("dropped", 0) == 0);
    CHECK(f.type[0] == CRSF_TYPE_RC_CHANNELS_PACKED && f.type[1] == CRSF_TYPE_LINK_STATISTICS);
    CHECK(f.us[0] == 5001000u && f.us[1] == 5001000u);
    for (size_t i = 0; i < CRSF_CHANNELS; i++) {
        channels[i] = i == 2 ? CRSF_CHANNEL_LOW : CRSF_CHANNEL_CENTRE;
    }
    mclw_crsf_pack_channels(channels, packed);
    CHECK(mclw_crsf_frame(CRSF_TYPE_RC_CHANNELS_PACKED, packed, sizeof(packed), expected) == 26);
    CHECK(memcmp(&uart.sent[f.at[0]], expected, 26) == 0);
    {
        const uint8_t link[] = { 50, 55, 100, 10, 0, 1, 3, 60, 100, 8 };

        CHECK(mclw_crsf_frame(CRSF_TYPE_LINK_STATISTICS, link, sizeof(link), expected) == 14);
        CHECK(memcmp(&uart.sent[f.at[1]], expected, 14) == 0);
    }
    {
        uint64_t last_rc = 0, last_link = 0;

        for (size_t i = 0; i < f.count; i++) {
            if (f.type[i] == CRSF_TYPE_RC_CHANNELS_PACKED) {
                CHECK(last_rc == 0 || f.us[i] - last_rc == 20000u);
                last_rc = f.us[i];
            } else {
                CHECK(last_link == 0 || f.us[i] - last_link == 100000u);
                last_link = f.us[i];
            }
        }
    }
    // A new period starts at the next tick and runs on its own grid.
    set1("link_stats_period", 0);
    set1("rc_period", 4000);
    {
        size_t from = uart.count;

        tick_ms(100);
        split(from, &f);
        CHECK(f.count == 25 && count_type(&f, CRSF_TYPE_RC_CHANNELS_PACKED) == 25);
        CHECK(f.us[0] == now_us - 99000u && f.us[24] - f.us[0] == 96000u);
    }
    // A step of several periods sends one frame, and the grid restarts.
    {
        size_t from = uart.count;

        step_us(1000000u);
        split(from, &f);
        CHECK(f.count == 1);
        tick_ms(4);
        split(from, &f);
        CHECK(f.count == 2 && f.us[1] - f.us[0] == 4000u);
    }
}

// Losing the link stops the channels and nothing else; it coming back
// sends a frame at the next tick.
static void failsafe(void) {
    static struct frames f;
    size_t from;

    attach();
    tick_ms(50);
    set1("link", 0);
    from = uart.count;
    tick_ms(1000);
    split(from, &f);
    CHECK(count_type(&f, CRSF_TYPE_RC_CHANNELS_PACKED) == 0);
    CHECK(count_type(&f, CRSF_TYPE_LINK_STATISTICS) == 10);
    set1("link_stats_period", 0);
    from = uart.count;
    tick_ms(500);
    CHECK(uart.count == from);
    set1("link", 1);
    tick_ms(1);
    split(from, &f);
    CHECK(f.count == 1 && f.type[0] == CRSF_TYPE_RC_CHANNELS_PACKED && f.us[0] == now_us);
    tick_ms(100);
    split(from, &f);
    CHECK(f.count == 6 && f.us[5] - f.us[0] == 100000u);
}

// Battery (0x08), attitude (0x1E), flight mode (0x21) and GPS (0x02) as a
// flight controller sends them, big-endian (Frame Details: Endianness).
static size_t telemetry_frame(uint8_t type, const uint8_t *payload, size_t len, uint8_t *out) {
    return mclw_crsf_frame(type, payload, len, out);
}

static void telemetry(void) {
    const uint8_t battery[] = { 0x00, 0xa8, 0x00, 0x0f, 0x00, 0x01, 0xf4, 0x4b };
    const uint8_t attitude[] = { 0x03, 0xe8, 0xfc, 0x18, 0x7a, 0xb8 };
    const uint8_t mode[] = { 'A', 'C', 'R', 'O', 0 };
    const uint8_t gps[] = { 0x1c, 0x40, 0x8b, 0x4c, 0xb7, 0x1a, 0x5a, 0x3c, 0x00, 0x7b, 0x23, 0x28, 0x04, 0x1a, 0x09 };
    uint8_t frame[CRSF_FRAME_MAX];
    uint8_t region[8 * CRSF_FRAME_MAX];
    size_t n;

    attach();
    CHECK(get("telemetry_good", 0) == 0 && get("telemetry_type", 0) == 0);
    n = telemetry_frame(0x08, battery, sizeof(battery), frame);
    dut_sends(frame, n);
    CHECK(get("telemetry_good", 0) == 1 && get("telemetry_bad", 0) == 0 && get("telemetry_type", 0) == 0x08);
    CHECK(model->ops->read_region(&instance, 0, 0, region, sizeof(region)) == 0);
    CHECK(memcmp(region, frame, n) == 0 && region[n] == 0);
    // A bad CRC is counted and kept nowhere.
    n = telemetry_frame(0x1e, attitude, sizeof(attitude), frame);
    frame[n - 1] ^= 0x01;
    dut_sends(frame, n);
    CHECK(get("telemetry_good", 0) == 1 && get("telemetry_bad", 0) == 1 && get("telemetry_type", 0) == 0x08);
    CHECK(traces_bad == 1);
    // Noise, a length out of range, then a frame split across deliveries.
    {
        const uint8_t noise[] = { 0x55, 0xc8, 0x00, 0xc8, 0x3f, 0x12 };

        dut_sends(noise, sizeof(noise));
    }
    n = telemetry_frame(0x1e, attitude, sizeof(attitude), frame);
    dut_sends(frame, 3);
    dut_sends(&frame[3], n - 3);
    CHECK(get("telemetry_good", 0) == 2 && get("telemetry_bad", 0) == 1 && get("telemetry_type", 0) == 0x1e);
    n = telemetry_frame(0x21, mode, sizeof(mode), frame);
    dut_sends(frame, n);
    n = telemetry_frame(0x02, gps, sizeof(gps), frame);
    dut_sends(frame, n);
    CHECK(get("telemetry_good", 0) == 4 && get("telemetry_type", 0) == 0x02);
    CHECK(model->ops->read_region(&instance, 0, 0, region, sizeof(region)) == 0);
    CHECK(memcmp(region, frame, n) == 0);
    CHECK(region[CRSF_FRAME_MAX + 2] == 0x21 && memcmp(&region[CRSF_FRAME_MAX + 3], "ACRO", 5) == 0);
    CHECK(region[2 * CRSF_FRAME_MAX + 2] == 0x1e && region[3 * CRSF_FRAME_MAX + 2] == 0x08);
    CHECK(region[4 * CRSF_FRAME_MAX] == 0);
    // Frames from the other sync bytes the spec allows, and the longest.
    {
        uint8_t longest[CRSF_FRAME_MAX];
        uint8_t payload[CRSF_PAYLOAD_MAX];

        memset(payload, 0x5a, sizeof(payload));
        n = telemetry_frame(0x7f, payload, sizeof(payload), longest);
        CHECK(n == CRSF_FRAME_MAX);
        longest[0] = CRSF_ADDRESS_RECEIVER;
        dut_sends(longest, n);
        CHECK(get("telemetry_good", 0) == 5 && get("telemetry_type", 0) == 0x7f);
        CHECK(model->ops->read_region(&instance, 0, 0, region, CRSF_FRAME_MAX) == 0);
        CHECK(memcmp(region, longest, CRSF_FRAME_MAX) == 0);
    }
    // Eight slots: the ninth frame pushes the oldest out.
    for (uint8_t i = 0; i < 8; i++) {
        uint8_t heartbeat[] = { 0x00, i };

        n = telemetry_frame(0x0b, heartbeat, sizeof(heartbeat), frame);
        dut_sends(frame, n);
    }
    CHECK(model->ops->read_region(&instance, 0, 0, region, sizeof(region)) == 0);
    for (size_t slot = 0; slot < 8; slot++) {
        CHECK(region[slot * CRSF_FRAME_MAX + 2] == 0x0b && (size_t)region[slot * CRSF_FRAME_MAX + 4] == 7u - slot);
    }
    // A power cycle forgets the counters and the frames.
    CHECK(model->ops->reset(&instance, false) == 0);
    CHECK(get("telemetry_good", 0) == 0 && get("telemetry_bad", 0) == 0 && get("telemetry_type", 0) == 0);
    CHECK(model->ops->read_region(&instance, 0, 0, region, sizeof(region)) == 0);
    for (size_t i = 0; i < sizeof(region); i++) {
        CHECK(region[i] == 0);
    }
}

// The scenario stays across a power cycle; a factory reset restores it.
static void resets(void) {
    const int64_t low[8] = { 172, 172, 172, 172, 172, 172, 172, 172 };

    attach();
    set("channels_9_16", low);
    set1("link", 0);
    set1("baud", 115200);
    CHECK(uart.baud == 115200);
    tick_ms(10);
    CHECK(model->ops->reset(&instance, false) == 0);
    CHECK(get("channels_9_16", 7) == 172 && get("link", 0) == 0 && get("baud", 0) == 115200);
    CHECK(get("rc_frames", 0) == 0 && get("link_frames", 0) == 0);
    CHECK(model->ops->reset(&instance, true) == 0);
    CHECK(get("channels_9_16", 7) == 992 && get("channels_1_8", 2) == 172 && get("link", 0) == 1);
    CHECK(get("baud", 0) == 420000 && uart.baud == 420000);
}

// A line that does not drain: frames are dropped whole once the engine
// holds TX_BACKLOG_MAX bytes, never cut.
static void backlog(void) {
    static struct frames f;

    attach();
    uart.stalled = true;
    tick_ms(1000);
    split(0, &f);
    CHECK(uart.count <= 128 && uart.count > 128 - 26);
    CHECK(get("dropped", 0) > 0);
    CHECK(get("rc_frames", 0) + get("link_frames", 0) + get("dropped", 0) == 60);
    uart.stalled = false;
    tick_ms(1);
    CHECK(get("dropped", 0) == 60 - (int64_t)f.count);
    // A reset while bytes are still to leave: they leave after it, and the
    // frames after them go out.
    uart.stalled = true;
    tick_ms(100);
    CHECK(model->ops->reset(&instance, false) == 0);
    CHECK(get("dropped", 0) == 0);
    uart.stalled = false;
    tick_ms(1000);
    CHECK(get("rc_frames", 0) == 50 && get("link_frames", 0) == 10 && get("dropped", 0) == 0);
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "frame") == 0) {
        return print_frame(true, argv[2]);
    }
    if (argc == 3 && strcmp(argv[1], "link") == 0) {
        return print_frame(false, argv[2]);
    }
    if (argc == 2 && strcmp(argv[1], "behaviours") == 0) {
        encoding();
        schedule();
        failsafe();
        telemetry();
        resets();
        backlog();
        printf("ok\n");
        return 0;
    }
    printf("usage: crsf_receiver_check frame <c1,...,c16> | link <values> | behaviours\n");
    return 2;
}
