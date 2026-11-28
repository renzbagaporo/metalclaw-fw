<!-- SPDX-License-Identifier: Apache-2.0 OR MIT -->

# crsf_receiver

A CRSF (Crossfire) RC receiver on its UART to a flight controller, as the
model `crsf_receiver`: it sends the sixteen channels of `RC_CHANNELS_PACKED`
(0x16) and the radio link's `LINK_STATISTICS` (0x14) on the simulation
clock, stops the channels when the link is lost, and takes the telemetry
frames the flight controller sends back. The host sets the sticks and the
link; the board under test reads them as it would from a receiver.

The model is one file with no bus code: frames out from `time_advanced`,
frames in from the UART engine's receive callback.

## Datasheets

- TBS, *CRSF Protocol* (CRSFv3), `tbs-crsf-spec` `crsf.md` at a73f7dc,
  2026-10-21 (`crsf_tbs_spec_a73f7dc.md`): Hardware (Dual-Wire Full-Duplex
  UART), Frame Construction, CRC, Device Addresses, 0x14 Link Statistics,
  0x16 RC Channels Packed Payload and the telemetry frames (0x02 GPS, 0x08
  Battery Sensor, 0x1E Attitude, 0x21 Flight Mode).
- crsf-wg, *CRSF* wiki at b1bd5f1, 2025-05-08 (`crsf_wg_wiki_b1bd5f1/`):
  Physical Layer (the baud rate flight controllers use), Message Format,
  CRSF_FRAMETYPE_RC_CHANNELS_PACKED (the channel values and the all-centre
  example frame) and CRSF_FRAMETYPE_LINK_STATISTICS.

Section names below are the spec's; "wiki" marks the wiki's pages.

## Bindings

| index | name | kind | required | resolved into |
| --- | --- | --- | --- | --- |
| 0 | `uart` | `uart` | yes | the receiver's TX and RX, `(tx, rx)` from the harness: 420000 8N1 |

The binding advertises 420000 baud 8N1, the rate Betaflight, iNav and
ExpressLRS run a receiver's port at (wiki, Physical Layer); the spec's own
default for the full-duplex link is 416666, which `baud` sets. With the
default Pico harness wiring, the crossed pair is GP0/GP1:

```python
import metalclaw
rx = metalclaw.attach("crsf_receiver", "rx", uart=(0, 1))
rx.channels_1_8 = (992, 992, 172, 992, 1811, 172, 992, 992)   # AETR, AUX1 high
rx.uplink_lq = 70
rx.link = False                        # signal lost: the channels stop
rx.link = True                         # back: a frame at the next tick
rx.telemetry_good, rx.telemetry_type   # frames the flight controller sent
rx.read_region("telemetry", 0, 64)     # the latest of them
rx.reset()
rx.detach()
```

## Properties

| name | type | access | unit | range | meaning |
| --- | --- | --- | --- | --- | --- |
| `channels_1_8` | u32[8] | rw | | 0 .. 2047 | channels 1 to 8 as sent, 11 bits each; 992 is 1500 µs, 172 and 1811 are 988 and 2012 µs |
| `channels_9_16` | u32[8] | rw | | 0 .. 2047 | channels 9 to 16 |
| `link` | bool | rw | | | the radio link is up; false is a lost link, and no `RC_CHANNELS_PACKED` goes out until it is true again |
| `rc_period` | u32 | rw | µs | 1000 .. 1000000 | the `RC_CHANNELS_PACKED` period |
| `link_stats_period` | u32 | rw | µs | 0 .. 10000000 | the `LINK_STATISTICS` period; 0 sends none |
| `uplink_rssi` | i32[2] | rw | dBm | -255 .. 0 | uplink RSSI of antennas 1 and 2 |
| `uplink_lq` | u32 | rw | % | 0 .. 100 | uplink link quality |
| `uplink_snr` | i32 | rw | dB | -128 .. 127 | uplink SNR |
| `active_antenna` | u32 | rw | | 0 .. 1 | the active antenna, 0 for antenna 1 |
| `rf_mode` | u32 | rw | | 0 .. 255 | the RF profile: 0 4 fps, 1 50 fps, 2 150 fps in the spec's enum; other systems number their own |
| `tx_power` | u32 | rw | | 0 .. 255 | uplink TX power: 0 0 mW, 1 10 mW, 2 25 mW, 3 100 mW, 4 500 mW, 5 1000 mW, 6 2000 mW, 7 250 mW, 8 50 mW |
| `downlink_rssi` | i32 | rw | dBm | -255 .. 0 | downlink RSSI |
| `downlink_lq` | u32 | rw | % | 0 .. 100 | downlink link quality |
| `downlink_snr` | i32 | rw | dB | -128 .. 127 | downlink SNR |
| `baud` | u32 | rw | baud | 115200 .. 2000000 | the port's rate |
| `rc_frames` | u32 | ro | | | `RC_CHANNELS_PACKED` frames sent |
| `link_frames` | u32 | ro | | | `LINK_STATISTICS` frames sent |
| `dropped` | u32 | ro | | | frames not sent because the engine would have held more than 128 bytes with them |
| `telemetry_good` | u32 | ro | | | frames received with a good CRC |
| `telemetry_bad` | u32 | ro | | | frames received with a bad CRC |
| `telemetry_type` | u32 | ro | | | the type of the last good frame; 0 before one |

## Regions

| name | size | access | meaning |
| --- | --- | --- | --- |
| `telemetry` | 512 | ro | the last eight good frames received, newest first, one 64-byte slot each: the frame from its sync byte to its CRC, zero-padded |

There are no faults.

At attach, and after `reset(True)`, the sticks rest centred at 992 and the
throttle, channel 3 in the AETR order Betaflight and EdgeTX use for CRSF,
sits at the bottom of a handset's travel, 172; the other twelve channels are
at 992. The spec gives no power-up values; a stick at rest is centred, and a
throttle at the bottom is what a handset's throttle check asks for before it
sends. The link is up and reports a good one: uplink RSSI -50 and -55 dBm,
link quality 100 %, SNR 10 dB, antenna 1, RF mode 1 (50 fps, which the
20 ms channel period matches), 100 mW, downlink RSSI -60 dBm, 100 % and
8 dB. The port is at 420000 baud.

`reset()` is a power cycle: the counters, the telemetry kept and the
schedules start again, and what the host set (channels, link, periods,
statistics, baud) stays. `reset(True)` also restores the values above.

## Behaviour

Every frame the receiver sends is `C8`, the length (type, payload and CRC),
the type, the payload and the CRC-8 with polynomial 0xD5 over type and
payload (Frame Construction, CRC). `C8` is the serial sync byte and the
flight controller's address.

`RC_CHANNELS_PACKED` (0x16) carries the sixteen channels packed 11 bits each,
LSB first: channel 1 is bits 0 to 10 of the 22-byte payload, channel 2 bits
11 to 21, and so on, a 26-byte frame. With every channel at 992 it is the
wiki's example, `c8 18 16 e0 03 1f f8 c0 07 3e f0 81 0f 7c e0 03 1f f8 c0
07 3e f0 81 0f 7c ad`. The model sends one every `rc_period`, 20 ms (50 Hz)
by default, the rate of the spec's 50 fps profile; receivers run from 4 to
1000 frames a second, which the property covers down to 1 ms.

`LINK_STATISTICS` (0x14) carries ten bytes in the spec's order: uplink RSSI
of antenna 1 and 2 as dBm × -1, uplink link quality, uplink SNR as a signed
byte, the active antenna, the RF mode, the TX power enum, downlink RSSI as
dBm × -1, downlink link quality and downlink SNR. The spec leaves the rate
open; the model sends one every `link_stats_period`, 100 ms by default.

Both schedules run on the simulation clock from `time_advanced`: a frame is
due on a grid of its period from the first tick after attach, and a tick
that reaches a due frame sends it. In a tick that has both, the channels go
first. A step of several periods in one `advance_us()` sends one frame, not
several, and that schedule's grid restarts from it. A set of either period
restarts its schedule, so the next frame goes out at the next tick.

A lost link is a receiver whose failsafe is "cut" (0x16: in a failsafe the
frame is no longer sent): with `link` false, `RC_CHANNELS_PACKED` stops while
its grid runs on, and `LINK_STATISTICS` carries on at its period with the
values set; a scenario that wants the receiver silent sets
`link_stats_period` to 0 too, and one that wants a link reported lost sets
`uplink_lq` to 0. When `link` becomes true again the next tick sends the
channels and the grid restarts there. The spec recommends a flight
controller wait 1 s without channels before its own failsafe.

What the flight controller sends is taken frame by frame. A frame starts at
`C8`, at the receiver's address `EC`, at the broadcast address `00`
(Frame Details: the sync byte may be the serial sync, broadcast or a device
address) or at `EE`, which EdgeTX uses (wiki, Message Format); any other byte
outside a frame is skipped. A length outside 2 to 62 is no frame, and the
search for a sync byte goes on from the byte after it. A frame whose CRC
checks is counted in `telemetry_good`, its type kept in `telemetry_type` and
the frame in the first slot of `telemetry`, the others moving down; one whose
CRC fails is counted in `telemetry_bad` and kept nowhere. Every type is
taken alike, extended frames included: battery (0x08), attitude (0x1E),
flight mode (0x21) and GPS (0x02) are what a flight controller usually
sends. Each frame received is traced as a `uart` entry with its type, its
size and -EBADMSG for a bad CRC.

At 420000 baud a channels frame takes 0.62 ms. The model keeps at most 128
bytes waiting in the engine; a frame due while more are waiting is dropped
whole, never cut, and counted in `dropped`.

## The DUT images

Zephyr has no CRSF driver. `test/dut/rp2.overlay` puts `uart0` on GP0/GP1 at
`current-speed` 420000 with its RX pulled up, names it `modem-uart`, the
alias of the image's raw UART command (`test/rig/dut/README.md`), and
removes the console from it; `test/dut/rp2.conf` turns on the
interrupt-driven UART, the ring buffer and CRC-32 that command needs.
`test/dut/uart1/` is the same on `uart1`, GP8 (DUT TX) and GP9 (DUT RX), the
straight-through pins, which the harness serves with its PIO UART:

```python
rx = metalclaw.attach("crsf_receiver", "rx", uart=(9, 8))
```

```sh
just build-dut crsf_receiver          # or crsf_receiver/uart1
METALCLAW_HARNESS_SERIAL=<serial> METALCLAW_ARM_TOOLCHAIN_DIR=<dir> \
METALCLAW_DUT_DEVICE=crsf_receiver just test hardware
```

## Tests

`test/cases.py` attaches the model on the fixture's UART for the image
flashed, `(0, 1)` or `(9, 8)`. The DUT reads with `UART modem-uart RECV`,
which reports the bytes' count, CRC-32 and first 16, and the cases compare
them with the frames an encoder in the cases builds from the spec. The
receiver is kept silent between reads (`link` false, no link statistics); a
read starts on the DUT with the clock running and a set then starts the
output, so the first frame read is the first sent: the power-up channels;
two sets of channels; link statistics before and after setting every
field; fifty frames at 20 ms and at 4 ms, read in no less than 49 periods
of the DUT's time, as many sent as periods passed on the clock from the set
to the pause, none dropped; a lost link sending nothing for 300 ms and its
return sending; and battery, attitude, flight mode and GPS frames the DUT
sends kept newest first, with an attitude frame whose CRC is wrong counted
bad. The cases never step the clock: on the sim platform what a model sends
from `advance_us()` reaches the DUT late or not at all, so the step rule is
the unit and host tests' to check.

`test/unit/test_crsf_receiver.py` builds the model for the host behind a
stand-in UART engine and checks the frames against an encoder written from
the spec, a hand-worked packing and the wiki's example, and the schedules,
the step rule, the failsafe, telemetry decoding (noise, bad lengths, a bad
CRC, a frame split across deliveries, the longest frame, the slots), resets
and the backlog, a reset with bytes still to leave included.
`test/host/test_crsf_receiver.py` runs it in the host harness behind the
bridge and checks the bytes reach the DUT at 420000 baud on a 20 ms grid of
the DUT's time, that a set reaches the next frame, the failsafe, and the
telemetry the DUT sends.

## Not modelled

The CRSFv3 baud negotiation (0x32 0x0A 0x70), device ping and information
(0x28, 0x29) and the parameter frames, which a receiver answers; MSP over
CRSF; `SUBSET_RC_CHANNELS_PACKED` (0x17) and the other link statistics
frames (0x15, 0x1C, 0x1D); the ExpressLRS arm status byte; routing frames
on; the half-duplex single-wire link and inverted polarity; the time a
frame takes to arrive on the air, and any jitter in the RF rate; an
inter-byte timeout on received frames. Telemetry is recorded, not decoded.
