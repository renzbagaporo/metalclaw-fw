# SPDX-License-Identifier: Apache-2.0 OR MIT
# The receiver on the DUT's UART0, the fixture's crossed pair, or on its
# UART1, which the harness serves with its PIO UART, at 420000 baud.
# Zephyr has no CRSF driver, so the DUT reads and writes the raw bytes
# through the image's raw UART command (`UART modem-uart`,
# test/rig/dut/README.md) and the cases judge them: a read reports its
# length, a CRC-32 and the first 16 bytes, which together say the DUT
# received exactly the frames expected.
#
# The receiver is kept silent (link lost, no link statistics) while nothing
# reads. A read starts on the DUT with the clock running, and only then does
# a set start the output, so the first frame the DUT reads is the first the
# receiver sends; the clock is paused again after. The clock is never
# stepped here: on the sim platform what a model sends from advance_us()
# reaches the DUT late or not at all (the bridge takes actions no earlier
# than the request they answer), and the unit and host tests cover the
# step rule.

import zlib

import pytest

NAME = "rx"
IMAGES = {"crsf_receiver": "uart", "crsf_receiver/uart1": "uart1"}
UART = "UART modem-uart"
POWER_UP = (992, 992, 172) + (992,) * 13
LINK_STATISTICS = bytes([50, 55, 100, 10, 0, 1, 3, 60, 100, 8])
RC_PERIOD_MS = 20
# DUT milliseconds a read waits. On the sim platform the DUT's time runs on
# while the host makes its next REPL call, faster than the host's when the
# DUT idles, so a read waits long enough for the set that starts its frames.
READ_MS = 30000


def crc8(data):
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc << 1) ^ 0xD5) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc


def frame(frame_type, payload):
    body = bytes([frame_type]) + payload
    return bytes([0xC8, len(body) + 1]) + body + bytes([crc8(body)])


def pack(channels):
    bits = 0
    for n, value in enumerate(channels):
        bits |= value << (11 * n)
    return bits.to_bytes(22, "little")


def unpack(payload):
    bits = int.from_bytes(payload[:22], "little")
    return tuple((bits >> (11 * n)) & 0x7FF for n in range(16))


def attach(fixture, uart_name):
    uart = fixture[uart_name]
    pins = (uart["tx"], uart["rx"])
    return f"""import metalclaw
for instance in metalclaw.instances():
    if instance.name == {NAME!r}:
        instance.detach()
metalclaw.attach('crsf_receiver', {NAME!r}, uart={pins})
"""


SELECT = f"""import metalclaw
rx = [i for i in metalclaw.instances() if i.name == {NAME!r}][0]
"""


class Receiver:
    def __init__(self, harness):
        self.harness = harness

    def set(self, **values):
        args = ", ".join(f"{k}={v!r}" for k, v in values.items())
        self.harness.run(SELECT + f"rx.set({args})\n")

    def get(self, name):
        return eval(self.harness.run(SELECT + f"print(rx.{name})\n").strip())

    def telemetry(self, length):
        return eval(self.harness.run(SELECT + f"print(rx.read_region('telemetry', 0, {length}))\n").strip())

    def stats(self):
        return eval(self.harness.run(SELECT + "print(rx.stats('uart'))\n").strip())

    def reset(self, factory=False):
        self.harness.run(SELECT + f"rx.reset({factory})\n")

    # Sets and returns the clock at the set.
    def set_at(self, **values):
        args = ", ".join(f"{k}={v!r}" for k, v in values.items())
        return int(self.harness.run(SELECT + f"rx.set({args})\nprint(metalclaw.now_us())\n").strip())

    def now_us(self):
        return int(self.harness.run("import metalclaw\nprint(metalclaw.now_us())").strip())

    def pause(self):
        self.harness.run("import metalclaw\nmetalclaw.pause()\n")

    def resume(self):
        self.harness.run("import metalclaw\nmetalclaw.resume()\n")


def uart(dut, operation, timeout=10.0):
    result = dut.command(f"{UART} {operation}", timeout)
    assert result["test"] == "test_uart" and result["status"] == "ok", result
    return result


# A read of `n` bytes on the DUT with the clock running, `start` (property
# values) set once it has begun. The result carries `started_us` and
# `paused_us`, the clock at the set and at the pause after.
def read_running(rx, dut, n, ms=READ_MS, **start):
    rx.resume()
    try:
        sequence = dut.start(f"{UART} RECV {n} {ms}")
        started = rx.set_at(**start) if start else None
        result = dut.finish(sequence, ms / 1000 + 30.0)
    finally:
        rx.pause()
    assert result["test"] == "test_uart" and result["status"] == "ok", result
    return {**result, "started_us": started, "paused_us": rx.now_us()}


# Lets what left before the pause arrive, then drops it.
def settle(rx, dut):
    rx.harness.sleep(0.05)
    uart(dut, "FLUSH")


# The DUT reads exactly `expected` once `start` is set; then the receiver
# is silent again.
def received(rx, dut, expected, **start):
    before = rx.stats()["bytes_tx"]
    result = read_running(rx, dut, len(expected), **start)
    got = (result["found"], result["crc32"], result["head"])
    sent = rx.stats()["bytes_tx"] - before
    rx.set(link=False, link_stats_period=0)
    settle(rx, dut)
    assert got == (True, zlib.crc32(expected), expected[:16].hex()), f"{result}, {sent} bytes sent, for {expected.hex()}"
    return result


@pytest.fixture(scope="module")
def receiver(harness, dut, fixture):
    image = dut.image_name()
    if image not in IMAGES:
        pytest.skip(f"the DUT image is not built for crsf_receiver ({image})")
    harness.run(attach(fixture, IMAGES[image]))
    r = Receiver(harness)
    r.pause()
    yield r
    r.resume()


# Each case starts from the power-up scenario, silent, with the clock
# paused and nothing waiting on the DUT's side.
@pytest.fixture
def rx(receiver, dut):
    receiver.reset(True)
    receiver.set(link=False, link_stats_period=0)
    settle(receiver, dut)
    return receiver


def test_the_dut_receives_the_power_up_channels(rx, dut):
    received(rx, dut, frame(0x16, pack(POWER_UP)), link=True)
    assert rx.get("rc_frames") >= 1


# What the DUT reads decodes to the channels set: the bytes it received are
# these, and these unpack to them.
@pytest.mark.parametrize("channels", [
    (172, 1811, 0, 2047, 992, 1000, 1500, 500, 1, 2, 3, 4, 1024, 1984, 191, 1792),
    (1811,) * 16,
])
def test_the_dut_receives_the_channels_set(rx, dut, channels):
    rx.set(channels_1_8=channels[:8], channels_9_16=channels[8:])
    expected = frame(0x16, pack(channels))
    assert unpack(expected[3:-1]) == channels
    received(rx, dut, expected, link=True)


def test_link_statistics_reach_the_dut_with_the_values_set(rx, dut):
    received(rx, dut, frame(0x14, LINK_STATISTICS), link_stats_period=100000)
    rx.set(uplink_rssi=(-97, -103), uplink_lq=42, uplink_snr=-7, active_antenna=1, rf_mode=2,
           tx_power=4, downlink_rssi=-88, downlink_lq=71, downlink_snr=-3)
    received(rx, dut, frame(0x14, bytes([97, 103, 42, -7 & 0xFF, 1, 2, 4, 88, 71, -3 & 0xFF])),
             link_stats_period=100000)


# The frames go out a period apart on the clock: as many as periods passed
# from the set that started them to the pause, and the DUT reads `count`
# back to back, in at least count - 1 periods of its own time.
@pytest.mark.parametrize("period_ms,count", [(RC_PERIOD_MS, 50), (4, 50)])
def test_frames_a_period_apart_while_the_clock_runs(rx, dut, period_ms, count):
    rx.set(rc_period=period_ms * 1000)
    before = rx.get("rc_frames")
    result = received(rx, dut, frame(0x16, pack(POWER_UP)) * count, link=True)
    frames, us = rx.get("rc_frames") - before, result["paused_us"] - result["started_us"]
    assert result["ms"] >= (count - 1) * period_ms, result
    assert frames >= count and abs(frames - us / (period_ms * 1000)) <= 1, (frames, us)
    assert rx.get("dropped") == 0


def test_a_lost_link_silences_the_channels_until_it_returns(rx, dut):
    received(rx, dut, frame(0x16, pack(POWER_UP)), link=True)
    rx.set(link_stats_period=0)
    sent = rx.get("rc_frames")
    assert read_running(rx, dut, 1, 300)["received"] == 0
    assert rx.get("rc_frames") == sent
    received(rx, dut, frame(0x16, pack(POWER_UP)), link=True)
    assert rx.get("rc_frames") >= sent + 1


# Battery (0x08), attitude (0x1E), flight mode (0x21) and GPS (0x02) as a
# flight controller sends them, and an attitude frame with a bad CRC.
def test_telemetry_the_dut_sends_is_kept(rx, dut):
    battery = frame(0x08, bytes.fromhex("00a8000f0001f44b"))
    attitude = frame(0x1E, bytes.fromhex("03e8fc187ab8"))
    flight_mode = frame(0x21, b"ACRO\0")
    gps = frame(0x02, bytes.fromhex("1c408b4cb71a5a3c007b2328041a09"))
    bad = bytearray(frame(0x1E, bytes(6)))
    bad[-1] ^= 0x5A
    sent = (battery, attitude, bytes(bad), flight_mode, gps)
    before = rx.stats()["bytes_rx"]
    for data in sent:
        assert uart(dut, f"SEND {data.hex()}")["sent"] == len(data)
    rx.harness.sleep(0.1)
    assert (rx.get("telemetry_good"), rx.get("telemetry_bad"), rx.get("telemetry_type")) == (4, 1, 0x02)
    kept = rx.telemetry(4 * 64)
    for slot, frame_sent in enumerate((gps, flight_mode, attitude, battery)):
        assert kept[64 * slot:64 * slot + len(frame_sent)] == frame_sent
    stats = rx.stats()
    assert stats["bytes_rx"] - before == sum(map(len, sent)) and stats["frame_errors"] == 0
