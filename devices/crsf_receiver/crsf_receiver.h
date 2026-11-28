// SPDX-License-Identifier: Apache-2.0 OR MIT
// A CRSF (Crossfire) RC receiver's UART to the flight controller, from TBS'
// CRSF protocol specification (tbs-crsf-spec crsf.md, "CRSFv3") and the
// crsf-wg wiki (Physical Layer, Message Format, the frame type pages).

#ifndef MCLW_DEVICE_CRSF_RECEIVER_H
#define MCLW_DEVICE_CRSF_RECEIVER_H

#include <stddef.h>
#include <stdint.h>

#include "metalclaw/model.h"

// Frame Construction: sync, length (type, payload and CRC), type, payload,
// CRC; 64 bytes at most, so a length of 2 to 62. The serial sync byte is
// the flight controller's address, 0xC8 (Device Addresses).
#define CRSF_SYNC 0xc8
#define CRSF_FRAME_MAX 64u
#define CRSF_LENGTH_MIN 2u
#define CRSF_LENGTH_MAX 62u
#define CRSF_PAYLOAD_MAX (CRSF_FRAME_MAX - 4u)

// Device Addresses. A frame may also start with the broadcast address or
// the address it is for (Frame Details), and EdgeTX starts its own with
// the transmitter module's (wiki, Message Format: SYNC).
#define CRSF_ADDRESS_BROADCAST 0x00
#define CRSF_ADDRESS_RECEIVER 0xec
#define CRSF_ADDRESS_TRANSMITTER 0xee

// CRC: CRC-8, x^7 + x^6 + x^4 + x^2 + 1, over type and payload.
#define CRSF_CRC_POLY 0xd5

#define CRSF_TYPE_LINK_STATISTICS 0x14
#define CRSF_TYPE_RC_CHANNELS_PACKED 0x16

// 0x16: sixteen 11-bit channels, LSB first, in 22 bytes. 992 is the centre
// (1500 us); 172 and 1811 are 988 and 2012 us, a handset's full travel.
#define CRSF_CHANNELS 16u
#define CRSF_CHANNEL_BITS 11u
#define CRSF_CHANNEL_MAX 2047u
#define CRSF_CHANNELS_BYTES 22u
#define CRSF_CHANNEL_CENTRE 992u
#define CRSF_CHANNEL_LOW 172u

// 0x14: ten bytes, uplink RSSI antenna 1 and 2 (dBm * -1), uplink link
// quality (%), uplink SNR (dB), active antenna, RF profile, uplink TX
// power (enum), downlink RSSI (dBm * -1), link quality (%) and SNR (dB).
#define CRSF_LINK_STATISTICS_BYTES 10u

// The 420000 baud Betaflight, iNav and ExpressLRS run a receiver's port at
// (wiki, Physical Layer: UART Baud Rate); the spec's own default for the
// full-duplex link is 416666 (Hardware: Dual-Wire Full-Duplex UART).
#define CRSF_BAUD 420000u

uint8_t mclw_crsf_crc8(const uint8_t *bytes, size_t len);
// Packs CRSF_CHANNELS values, each masked to 11 bits, into
// CRSF_CHANNELS_BYTES bytes.
void mclw_crsf_pack_channels(const uint32_t *channels, uint8_t *out);
// A whole frame for the flight controller into `out` (at least len + 4
// bytes); returns its size.
size_t mclw_crsf_frame(uint8_t type, const uint8_t *payload, size_t len, uint8_t *out);

extern const struct mclw_model mclw_model_crsf_receiver;

#endif
