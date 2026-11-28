// SPDX-License-Identifier: Apache-2.0 OR MIT
// A CRSF (Crossfire) RC receiver on its UART to the flight controller: it
// sends RC_CHANNELS_PACKED (0x16) and LINK_STATISTICS (0x14) frames on the
// simulation clock, stops the channels when the link is lost as a receiver
// whose failsafe is "cut" does, and takes the telemetry frames the flight
// controller sends back. TBS' CRSF specification (tbs-crsf-spec crsf.md)
// and the crsf-wg wiki; section names are the spec's.

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "metalclaw/hal/uart.h"
#include "metalclaw/model.h"
#include "metalclaw/runtime.h"
#include "metalclaw/value.h"
#include "metalclaw/version.h"

#include "crsf_receiver.h"

// The last telemetry frames kept, newest first, one CRSF_FRAME_MAX slot
// each.
#define TELEMETRY_SLOTS 8u
// Bytes the engine may still hold when a frame is due. At 420000 baud a
// 26-byte channels frame leaves in 0.62 ms, so a backlog this deep means
// the line is not draining; a frame is dropped whole rather than cut.
#define TX_BACKLOG_MAX 128u

#define RC_PERIOD_US 20000u
#define LINK_STATISTICS_PERIOD_US 100000u

enum {
    PROP_CHANNELS_1_8,
    PROP_CHANNELS_9_16,
    PROP_LINK,
    PROP_RC_PERIOD,
    PROP_LINK_STATS_PERIOD,
    PROP_UPLINK_RSSI,
    PROP_UPLINK_LQ,
    PROP_UPLINK_SNR,
    PROP_ACTIVE_ANTENNA,
    PROP_RF_MODE,
    PROP_TX_POWER,
    PROP_DOWNLINK_RSSI,
    PROP_DOWNLINK_LQ,
    PROP_DOWNLINK_SNR,
    PROP_BAUD,
    PROP_RC_FRAMES,
    PROP_LINK_FRAMES,
    PROP_DROPPED,
    PROP_TELEMETRY_GOOD,
    PROP_TELEMETRY_BAD,
    PROP_TELEMETRY_TYPE,
};

enum {
    REGION_TELEMETRY,
};

enum {
    BINDING_UART,
};

struct link_statistics {
    int32_t uplink_rssi[2];
    uint32_t uplink_lq;
    int32_t uplink_snr;
    uint32_t active_antenna;
    uint32_t rf_mode;
    uint32_t tx_power;
    int32_t downlink_rssi;
    uint32_t downlink_lq;
    int32_t downlink_snr;
};

struct crsf_receiver_state {
    struct mclw_uart *uart;
    // What the handset sends and the link the receiver reports: the
    // scenario, kept across a power cycle.
    uint32_t channels[CRSF_CHANNELS];
    bool link;
    uint32_t rc_period_us;
    uint32_t link_stats_period_us;
    struct link_statistics stats;
    uint32_t baud;
    // 0: due at the next tick.
    uint64_t next_rc_us;
    uint64_t next_link_us;
    uint32_t rc_frames;
    uint32_t link_frames;
    uint32_t dropped;
    // Bytes handed to the engine since attach, against its bytes_tx, for
    // the backlog.
    uint32_t tx_queued;
    uint32_t tx_base;
    // The frame being received, from its sync byte.
    uint8_t rx[CRSF_FRAME_MAX];
    size_t rx_len;
    uint32_t telemetry_good;
    uint32_t telemetry_bad;
    uint32_t telemetry_type;
    uint8_t telemetry[TELEMETRY_SLOTS][CRSF_FRAME_MAX];
};

static const struct mclw_property_desc crsf_receiver_properties[] = {
    [PROP_CHANNELS_1_8] = { .name = "channels_1_8", .type = MCLW_TYPE_U32, .count = 8, .access = MCLW_ACCESS_RW,
        .unit = NULL, .min = 0, .max = CRSF_CHANNEL_MAX },
    [PROP_CHANNELS_9_16] = { .name = "channels_9_16", .type = MCLW_TYPE_U32, .count = 8, .access = MCLW_ACCESS_RW,
        .unit = NULL, .min = 0, .max = CRSF_CHANNEL_MAX },
    [PROP_LINK] = { .name = "link", .type = MCLW_TYPE_BOOL, .count = 1, .access = MCLW_ACCESS_RW, .unit = NULL,
        .min = 0, .max = 1 },
    [PROP_RC_PERIOD] = { .name = "rc_period", .type = MCLW_TYPE_U32, .count = 1, .access = MCLW_ACCESS_RW,
        .unit = "us", .min = 1000, .max = 1000000 },
    [PROP_LINK_STATS_PERIOD] = { .name = "link_stats_period", .type = MCLW_TYPE_U32, .count = 1,
        .access = MCLW_ACCESS_RW, .unit = "us", .min = 0, .max = 10000000 },
    [PROP_UPLINK_RSSI] = { .name = "uplink_rssi", .type = MCLW_TYPE_I32, .count = 2, .access = MCLW_ACCESS_RW,
        .unit = "dBm", .min = -255, .max = 0 },
    [PROP_UPLINK_LQ] = { .name = "uplink_lq", .type = MCLW_TYPE_U32, .count = 1, .access = MCLW_ACCESS_RW,
        .unit = "%", .min = 0, .max = 100 },
    [PROP_UPLINK_SNR] = { .name = "uplink_snr", .type = MCLW_TYPE_I32, .count = 1, .access = MCLW_ACCESS_RW,
        .unit = "dB", .min = INT8_MIN, .max = INT8_MAX },
    [PROP_ACTIVE_ANTENNA] = { .name = "active_antenna", .type = MCLW_TYPE_U32, .count = 1,
        .access = MCLW_ACCESS_RW, .unit = NULL, .min = 0, .max = 1 },
    [PROP_RF_MODE] = { .name = "rf_mode", .type = MCLW_TYPE_U32, .count = 1, .access = MCLW_ACCESS_RW, .unit = NULL,
        .min = 0, .max = UINT8_MAX },
    [PROP_TX_POWER] = { .name = "tx_power", .type = MCLW_TYPE_U32, .count = 1, .access = MCLW_ACCESS_RW,
        .unit = NULL, .min = 0, .max = UINT8_MAX },
    [PROP_DOWNLINK_RSSI] = { .name = "downlink_rssi", .type = MCLW_TYPE_I32, .count = 1, .access = MCLW_ACCESS_RW,
        .unit = "dBm", .min = -255, .max = 0 },
    [PROP_DOWNLINK_LQ] = { .name = "downlink_lq", .type = MCLW_TYPE_U32, .count = 1, .access = MCLW_ACCESS_RW,
        .unit = "%", .min = 0, .max = 100 },
    [PROP_DOWNLINK_SNR] = { .name = "downlink_snr", .type = MCLW_TYPE_I32, .count = 1, .access = MCLW_ACCESS_RW,
        .unit = "dB", .min = INT8_MIN, .max = INT8_MAX },
    [PROP_BAUD] = { .name = "baud", .type = MCLW_TYPE_U32, .count = 1, .access = MCLW_ACCESS_RW, .unit = "baud",
        .min = 115200, .max = 2000000 },
    [PROP_RC_FRAMES] = { .name = "rc_frames", .type = MCLW_TYPE_U32, .count = 1, .access = MCLW_ACCESS_RO,
        .unit = NULL, .min = 0, .max = UINT32_MAX },
    [PROP_LINK_FRAMES] = { .name = "link_frames", .type = MCLW_TYPE_U32, .count = 1, .access = MCLW_ACCESS_RO,
        .unit = NULL, .min = 0, .max = UINT32_MAX },
    [PROP_DROPPED] = { .name = "dropped", .type = MCLW_TYPE_U32, .count = 1, .access = MCLW_ACCESS_RO, .unit = NULL,
        .min = 0, .max = UINT32_MAX },
    [PROP_TELEMETRY_GOOD] = { .name = "telemetry_good", .type = MCLW_TYPE_U32, .count = 1,
        .access = MCLW_ACCESS_RO, .unit = NULL, .min = 0, .max = UINT32_MAX },
    [PROP_TELEMETRY_BAD] = { .name = "telemetry_bad", .type = MCLW_TYPE_U32, .count = 1, .access = MCLW_ACCESS_RO,
        .unit = NULL, .min = 0, .max = UINT32_MAX },
    [PROP_TELEMETRY_TYPE] = { .name = "telemetry_type", .type = MCLW_TYPE_U32, .count = 1,
        .access = MCLW_ACCESS_RO, .unit = NULL, .min = 0, .max = UINT8_MAX },
};

static const struct mclw_region_desc crsf_receiver_regions[] = {
    [REGION_TELEMETRY] = { .name = "telemetry", .size = TELEMETRY_SLOTS * CRSF_FRAME_MAX,
        .access = MCLW_ACCESS_RO },
};

static const struct mclw_binding_desc crsf_receiver_bindings[] = {
    {
        .name = "uart",
        .kind = MCLW_BINDING_UART,
        .required = true,
        .usb = NULL,
        .spi = { 0 },
        .uart = {
            .default_baud = CRSF_BAUD,
            .format = { .data_bits = 8, .stop_bits = 1, .parity = MCLW_UART_PARITY_NONE },
        },
    },
};

uint8_t mclw_crsf_crc8(const uint8_t *bytes, size_t len) {
    uint8_t crc = 0;

    for (size_t i = 0; i < len; i++) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (uint8_t)((crc & 0x80u) != 0 ? (crc << 1) ^ CRSF_CRC_POLY : crc << 1);
        }
    }
    return crc;
}

void mclw_crsf_pack_channels(const uint32_t *channels, uint8_t *out) {
    uint32_t acc = 0;
    unsigned bits = 0;
    size_t k = 0;

    for (size_t i = 0; i < CRSF_CHANNELS; i++) {
        acc |= (channels[i] & CRSF_CHANNEL_MAX) << bits;
        bits += CRSF_CHANNEL_BITS;
        while (bits >= 8) {
            out[k++] = (uint8_t)acc;
            acc >>= 8;
            bits -= 8;
        }
    }
}

size_t mclw_crsf_frame(uint8_t type, const uint8_t *payload, size_t len, uint8_t *out) {
    out[0] = CRSF_SYNC;
    out[1] = (uint8_t)(len + 2u);
    out[2] = type;
    memcpy(&out[3], payload, len);
    out[3 + len] = mclw_crsf_crc8(&out[2], len + 1u);
    return len + 4u;
}

// What the engine has not put on the wire yet. Counting by its bytes_tx
// errs high (an engine may count a run only once it completes), never low.
// The count runs from attach, across resets, since what was queued before
// a reset still leaves after it.
static uint32_t tx_outstanding(const struct crsf_receiver_state *s) {
    struct mclw_uart_stats stats;
    uint32_t left;

    mclw_hal_uart_stats(s->uart, &stats);
    left = stats.bytes_tx - s->tx_base;
    return left < s->tx_queued ? s->tx_queued - left : 0;
}

static bool send_frame(struct crsf_receiver_state *s, uint8_t type, const uint8_t *payload, size_t len) {
    uint8_t frame[CRSF_FRAME_MAX];
    size_t size = mclw_crsf_frame(type, payload, len, frame);

    if (tx_outstanding(s) + size > TX_BACKLOG_MAX) {
        s->dropped++;
        return false;
    }
    s->tx_queued += (uint32_t)mclw_hal_uart_send(s->uart, frame, size);
    return true;
}

static void send_channels(struct crsf_receiver_state *s) {
    uint8_t payload[CRSF_CHANNELS_BYTES];

    mclw_crsf_pack_channels(s->channels, payload);
    if (send_frame(s, CRSF_TYPE_RC_CHANNELS_PACKED, payload, sizeof(payload))) {
        s->rc_frames++;
    }
}

// RSSI travels as dBm * -1 and SNR as a signed byte (0x14 Link Statistics).
static void send_link_statistics(struct crsf_receiver_state *s) {
    const struct link_statistics *l = &s->stats;
    uint8_t payload[CRSF_LINK_STATISTICS_BYTES] = {
        (uint8_t)-l->uplink_rssi[0], (uint8_t)-l->uplink_rssi[1], (uint8_t)l->uplink_lq,
        (uint8_t)(int8_t)l->uplink_snr, (uint8_t)l->active_antenna, (uint8_t)l->rf_mode, (uint8_t)l->tx_power,
        (uint8_t)-l->downlink_rssi, (uint8_t)l->downlink_lq, (uint8_t)(int8_t)l->downlink_snr,
    };

    if (send_frame(s, CRSF_TYPE_LINK_STATISTICS, payload, sizeof(payload))) {
        s->link_frames++;
    }
}

// Whether a frame on the grid of `period` is due at `now`; moves the grid
// on. A step of several periods is one frame, and the grid restarts from it.
static bool due(uint64_t *next, uint32_t period, uint64_t now) {
    if (now < *next) {
        return false;
    }
    *next = (*next == 0 || now - *next >= period) ? now + period : *next + period;
    return true;
}

static void crsf_receiver_time_advanced(struct mclw_instance *inst, uint64_t now_us) {
    struct crsf_receiver_state *s = inst->state;

    // 0x16: in a failsafe whose type is "cut" the frame is no longer sent.
    if (due(&s->next_rc_us, s->rc_period_us, now_us) && s->link) {
        send_channels(s);
    }
    if (s->link_stats_period_us != 0 && due(&s->next_link_us, s->link_stats_period_us, now_us)) {
        send_link_statistics(s);
    }
}

static void keep_telemetry(struct crsf_receiver_state *s, size_t size) {
    struct mclw_instance *inst = mclw_instance_from_state(s);
    bool good = s->rx[size - 1] == mclw_crsf_crc8(&s->rx[2], size - 3);

    if (good) {
        memmove(s->telemetry[1], s->telemetry[0], (TELEMETRY_SLOTS - 1) * CRSF_FRAME_MAX);
        memset(s->telemetry[0], 0, CRSF_FRAME_MAX);
        memcpy(s->telemetry[0], s->rx, size);
        s->telemetry_good++;
        s->telemetry_type = s->rx[2];
    } else {
        s->telemetry_bad++;
    }
    if (inst != NULL) {
        mclw_trace(inst, MCLW_TRACE_UART, s->rx[2], (uint16_t)size, good ? 0 : -EBADMSG);
    }
}

static bool sync_byte(uint8_t b) {
    return b == CRSF_SYNC || b == CRSF_ADDRESS_RECEIVER || b == CRSF_ADDRESS_TRANSMITTER
        || b == CRSF_ADDRESS_BROADCAST;
}

// Frame Details: a length outside 2..62 discards the frame, so the hunt for
// a sync byte goes on from the next byte. A frame with a bad CRC is
// discarded whole.
static void rx_byte(struct crsf_receiver_state *s, uint8_t b) {
    if (s->rx_len == 0) {
        if (sync_byte(b)) {
            s->rx[s->rx_len++] = b;
        }
        return;
    }
    if (s->rx_len == 1 && (b < CRSF_LENGTH_MIN || b > CRSF_LENGTH_MAX)) {
        s->rx_len = 0;
        rx_byte(s, b);
        return;
    }
    s->rx[s->rx_len++] = b;
    if (s->rx_len == (size_t)s->rx[1] + 2u) {
        keep_telemetry(s, s->rx_len);
        s->rx_len = 0;
    }
}

static void on_rx(struct mclw_uart *uart, const uint8_t *bytes, size_t len, void *ctx) {
    struct crsf_receiver_state *s = ctx;

    (void)uart;
    for (size_t i = 0; i < len; i++) {
        rx_byte(s, bytes[i]);
    }
}

// Sticks at rest are centred; the throttle (channel 3 in the AETR order
// Betaflight and EdgeTX use for CRSF) sits at the bottom of its travel, as
// a handset's throttle check wants it. A good link at 50 Hz (rf_mode 1,
// "50fps"), 100 mW (tx_power 3).
static void factory(struct crsf_receiver_state *s) {
    for (size_t i = 0; i < CRSF_CHANNELS; i++) {
        s->channels[i] = CRSF_CHANNEL_CENTRE;
    }
    s->channels[2] = CRSF_CHANNEL_LOW;
    s->link = true;
    s->rc_period_us = RC_PERIOD_US;
    s->link_stats_period_us = LINK_STATISTICS_PERIOD_US;
    s->stats = (struct link_statistics){
        .uplink_rssi = { -50, -55 },
        .uplink_lq = 100,
        .uplink_snr = 10,
        .active_antenna = 0,
        .rf_mode = 1,
        .tx_power = 3,
        .downlink_rssi = -60,
        .downlink_lq = 100,
        .downlink_snr = 8,
    };
    s->baud = CRSF_BAUD;
}

static void power_up(struct crsf_receiver_state *s) {
    s->next_rc_us = 0;
    s->next_link_us = 0;
    s->rc_frames = 0;
    s->link_frames = 0;
    s->dropped = 0;
    s->rx_len = 0;
    s->telemetry_good = 0;
    s->telemetry_bad = 0;
    s->telemetry_type = 0;
    memset(s->telemetry, 0, sizeof(s->telemetry));
}

static int crsf_receiver_init(struct mclw_instance *inst, const struct mclw_binding *bindings) {
    struct crsf_receiver_state *s = inst->state;

    struct mclw_uart_stats stats;

    s->uart = bindings[BINDING_UART].uart;
    mclw_hal_uart_stats(s->uart, &stats);
    s->tx_base = stats.bytes_tx;
    s->tx_queued = 0;
    factory(s);
    power_up(s);
    mclw_hal_uart_set_rx(s->uart, on_rx, s);
    return 0;
}

static void crsf_receiver_deinit(struct mclw_instance *inst) {
    struct crsf_receiver_state *s = inst->state;

    mclw_hal_uart_set_rx(s->uart, NULL, NULL);
    s->uart = NULL;
}

// A power cycle clears the counters and the telemetry kept and starts both
// schedules again; the scenario stays unless `factory_reset`.
static int crsf_receiver_reset(struct mclw_instance *inst, bool factory_reset) {
    struct crsf_receiver_state *s = inst->state;

    if (factory_reset) {
        factory(s);
    }
    power_up(s);
    return mclw_hal_uart_set_baud(s->uart, s->baud);
}

static int crsf_receiver_get(struct mclw_instance *inst, size_t property, struct mclw_value *out) {
    const struct crsf_receiver_state *s = inst->state;
    const struct link_statistics *l = &s->stats;

    switch (property) {
        case PROP_CHANNELS_1_8:
        case PROP_CHANNELS_9_16: {
            size_t first = property == PROP_CHANNELS_1_8 ? 0 : 8;

            for (size_t i = 0; i < 8; i++) {
                out->v[i] = s->channels[first + i];
            }
            return 0;
        }
        case PROP_LINK:
            out->v[0] = s->link;
            return 0;
        case PROP_RC_PERIOD:
            out->v[0] = s->rc_period_us;
            return 0;
        case PROP_LINK_STATS_PERIOD:
            out->v[0] = s->link_stats_period_us;
            return 0;
        case PROP_UPLINK_RSSI:
            out->v[0] = l->uplink_rssi[0];
            out->v[1] = l->uplink_rssi[1];
            return 0;
        case PROP_UPLINK_LQ:
            out->v[0] = l->uplink_lq;
            return 0;
        case PROP_UPLINK_SNR:
            out->v[0] = l->uplink_snr;
            return 0;
        case PROP_ACTIVE_ANTENNA:
            out->v[0] = l->active_antenna;
            return 0;
        case PROP_RF_MODE:
            out->v[0] = l->rf_mode;
            return 0;
        case PROP_TX_POWER:
            out->v[0] = l->tx_power;
            return 0;
        case PROP_DOWNLINK_RSSI:
            out->v[0] = l->downlink_rssi;
            return 0;
        case PROP_DOWNLINK_LQ:
            out->v[0] = l->downlink_lq;
            return 0;
        case PROP_DOWNLINK_SNR:
            out->v[0] = l->downlink_snr;
            return 0;
        case PROP_BAUD:
            out->v[0] = s->baud;
            return 0;
        case PROP_RC_FRAMES:
            out->v[0] = s->rc_frames;
            return 0;
        case PROP_LINK_FRAMES:
            out->v[0] = s->link_frames;
            return 0;
        case PROP_DROPPED:
            out->v[0] = s->dropped;
            return 0;
        case PROP_TELEMETRY_GOOD:
            out->v[0] = s->telemetry_good;
            return 0;
        case PROP_TELEMETRY_BAD:
            out->v[0] = s->telemetry_bad;
            return 0;
        case PROP_TELEMETRY_TYPE:
            out->v[0] = s->telemetry_type;
            return 0;
        default:
            return -EINVAL;
    }
}

static int crsf_receiver_set(struct mclw_instance *inst, size_t property, const struct mclw_value *in) {
    struct crsf_receiver_state *s = inst->state;
    struct link_statistics *l = &s->stats;

    switch (property) {
        case PROP_CHANNELS_1_8:
        case PROP_CHANNELS_9_16: {
            size_t first = property == PROP_CHANNELS_1_8 ? 0 : 8;

            for (size_t i = 0; i < 8; i++) {
                s->channels[first + i] = (uint32_t)in->v[i];
            }
            return 0;
        }
        case PROP_LINK:
            // A link that comes back sends its first frame at the next tick.
            if (in->v[0] != 0 && !s->link) {
                s->next_rc_us = 0;
            }
            s->link = in->v[0] != 0;
            return 0;
        case PROP_RC_PERIOD:
            s->rc_period_us = (uint32_t)in->v[0];
            s->next_rc_us = 0;
            return 0;
        case PROP_LINK_STATS_PERIOD:
            s->link_stats_period_us = (uint32_t)in->v[0];
            s->next_link_us = 0;
            return 0;
        case PROP_UPLINK_RSSI:
            l->uplink_rssi[0] = (int32_t)in->v[0];
            l->uplink_rssi[1] = (int32_t)in->v[1];
            return 0;
        case PROP_UPLINK_LQ:
            l->uplink_lq = (uint32_t)in->v[0];
            return 0;
        case PROP_UPLINK_SNR:
            l->uplink_snr = (int32_t)in->v[0];
            return 0;
        case PROP_ACTIVE_ANTENNA:
            l->active_antenna = (uint32_t)in->v[0];
            return 0;
        case PROP_RF_MODE:
            l->rf_mode = (uint32_t)in->v[0];
            return 0;
        case PROP_TX_POWER:
            l->tx_power = (uint32_t)in->v[0];
            return 0;
        case PROP_DOWNLINK_RSSI:
            l->downlink_rssi = (int32_t)in->v[0];
            return 0;
        case PROP_DOWNLINK_LQ:
            l->downlink_lq = (uint32_t)in->v[0];
            return 0;
        case PROP_DOWNLINK_SNR:
            l->downlink_snr = (int32_t)in->v[0];
            return 0;
        case PROP_BAUD: {
            int err = mclw_hal_uart_set_baud(s->uart, (uint32_t)in->v[0]);

            if (err == 0) {
                s->baud = (uint32_t)in->v[0];
            }
            return err;
        }
        default:
            return -EINVAL;
    }
}

static int crsf_receiver_read_region(struct mclw_instance *inst, size_t region, uint32_t offset, void *buf,
    size_t len) {
    const struct crsf_receiver_state *s = inst->state;

    if (region != REGION_TELEMETRY) {
        return -EINVAL;
    }
    memcpy(buf, &s->telemetry[0][0] + offset, len);
    return 0;
}

static const struct mclw_model_ops crsf_receiver_ops = {
    .init = crsf_receiver_init,
    .deinit = crsf_receiver_deinit,
    .reset = crsf_receiver_reset,
    .get = crsf_receiver_get,
    .set = crsf_receiver_set,
    .inject_fault = NULL,
    .clear_faults = NULL,
    .read_region = crsf_receiver_read_region,
    .write_region = NULL,
    .time_advanced = crsf_receiver_time_advanced,
    .poll = NULL,
    .usb_rx = NULL,
    .usb_control = NULL,
};

const struct mclw_model mclw_model_crsf_receiver = {
    .abi_version = MCLW_ABI_VERSION,
    .id = "crsf_receiver",
    .family = "crsf_receiver",
    .config = NULL,
    .properties = crsf_receiver_properties,
    .property_count = sizeof(crsf_receiver_properties) / sizeof(crsf_receiver_properties[0]),
    .regions = crsf_receiver_regions,
    .region_count = sizeof(crsf_receiver_regions) / sizeof(crsf_receiver_regions[0]),
    .faults = NULL,
    .fault_count = 0,
    .bindings = crsf_receiver_bindings,
    .binding_count = sizeof(crsf_receiver_bindings) / sizeof(crsf_receiver_bindings[0]),
    .state_size = sizeof(struct crsf_receiver_state),
    .ops = &crsf_receiver_ops,
};
