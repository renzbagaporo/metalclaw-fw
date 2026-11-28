# SPDX-License-Identifier: Apache-2.0 OR MIT
# The crsf_receiver model in the host harness, with this test as the
# emulator holding a flight controller on the DUT's UART0 (GP0 TX, GP1 RX):
# the frames reach the DUT's RX with the spec's bytes, at 420000 baud, on
# the grid of the DUT's virtual time, and what the DUT sends back is kept.
# Needs `just build-host`; skipped without it.

import pytest

from test.host.host import Bridge, HostHarness, default_build
from test.unit.test_crsf_receiver import frame, pack

PROGRAM = default_build()
pytestmark = pytest.mark.skipif(not PROGRAM.exists(), reason=f"no host harness at {PROGRAM} (just build-host)")

PORT = 0
MS = 1_000_000
BYTE_NS = 10 * 1_000_000_000 // 420_000
POWER_UP = [992, 992, 172] + [992] * 13
LINK_STATISTICS = bytes([50, 55, 100, 10, 0, 1, 3, 60, 100, 8])


@pytest.fixture
def receiver(tmp_path):
    path = tmp_path / "native.sock"
    harness = HostHarness(PROGRAM, path)
    bridge = Bridge(path)
    bridge.hello(uart=[{"port": PORT, "tx": 0, "rx": 1}])
    harness.run("import metalclaw\nrx = metalclaw.attach('crsf_receiver', 'rx', uart=(1, 0))")
    yield harness, bridge
    bridge.close()
    harness.close()


def advance_ms(bridge, ms):
    for _ in range(ms):
        bridge.advance(MS)


# The frames the DUT received in `actions`: (start t_ns, bytes), split by
# their length bytes, each byte at least a character time after the last;
# a frame still leaving is left out.
def frames(actions):
    sent = [a for a in actions if a["op"] == "uart"]
    assert all(a["port"] == PORT for a in sent)
    assert all(b["t_ns"] - a["t_ns"] >= BYTE_NS - 1 for a, b in zip(sent, sent[1:]))
    data = bytes(a["data"] for a in sent)
    out, i = [], 0
    while i < len(data):
        assert data[i] == 0xC8, data[i:i + 8].hex()
        size = data[i + 1] + 2 if i + 1 < len(data) else len(data)
        if i + size > len(data):
            break
        out.append((sent[i]["t_ns"], data[i:i + size]))
        i += size
    return out


def test_the_dut_receives_the_channels_and_link_statistics_on_the_clock(receiver):
    _, bridge = receiver
    advance_ms(bridge, 1000)
    got = frames(bridge.actions)
    rc = [(t, f) for t, f in got if f[2] == 0x16]
    link = [(t, f) for t, f in got if f[2] == 0x14]
    assert got[0][1] == frame(0x16, pack(POWER_UP))
    assert got[1][1] == frame(0x14, LINK_STATISTICS)
    assert all(f == frame(0x16, pack(POWER_UP)) for _, f in rc)
    assert len(rc) in (49, 50, 51) and len(link) in (9, 10, 11)
    for (a, _), (b, _) in zip(rc, rc[1:]):
        assert abs(b - a - 20 * MS) <= BYTE_NS, (a, b)
    for (a, _), (b, _) in zip(link, link[1:]):
        assert abs(b - a - 100 * MS) <= 30 * BYTE_NS, (a, b)


def test_set_channels_reach_the_dut_in_the_next_frame(receiver):
    harness, bridge = receiver
    channels = [172, 1811, 0, 2047, 992, 1000, 1500, 500, 1, 2, 3, 4, 1024, 1984, 191, 1792]
    harness.run(f"rx.link_stats_period = 0\nrx.channels_1_8 = {tuple(channels[:8])}\n"
                f"rx.channels_9_16 = {tuple(channels[8:])}\nrx.rc_period = 4000")
    advance_ms(bridge, 2)
    bridge.actions.clear()
    advance_ms(bridge, 40)
    got = frames(bridge.actions)
    assert [f for _, f in got] == [frame(0x16, pack(channels))] * len(got)
    assert len(got) == 10
    assert all(abs(b - a - 4 * MS) <= BYTE_NS for (a, _), (b, _) in zip(got, got[1:]))


def test_a_lost_link_stops_the_channels_and_its_return_restarts_them(receiver):
    harness, bridge = receiver
    advance_ms(bridge, 50)
    harness.run("rx.link = False")
    bridge.actions.clear()
    advance_ms(bridge, 300)
    got = frames(bridge.actions)
    assert [f[2] for _, f in got] == [0x14, 0x14, 0x14]
    assert int(harness.run("print(rx.rc_frames)")) in (3, 4)
    harness.run("rx.link = True")
    bridge.actions.clear()
    start = bridge.t_ns
    advance_ms(bridge, 100)
    rc = [(t, f) for t, f in frames(bridge.actions) if f[2] == 0x16]
    assert len(rc) == 5
    assert rc[0][0] - start <= 2 * MS


def test_telemetry_from_the_dut_is_checked_and_kept(receiver):
    harness, bridge = receiver
    battery = frame(0x08, bytes.fromhex("00a8000f0001f44b"))
    attitude = frame(0x1E, bytes.fromhex("03e8fc187ab8"))
    flight_mode = frame(0x21, b"ACRO\0")
    bad = bytearray(frame(0x02, bytes(15)))
    bad[-1] ^= 0xFF
    for data in (battery, attitude, bytes(bad), flight_mode):
        bridge.request(op="uart", port=PORT, data=list(data))
        advance_ms(bridge, 2)
    assert harness.run("print(rx.telemetry_good, rx.telemetry_bad, rx.telemetry_type)") == "3 1 33"
    kept = eval(harness.run("print(rx.read_region('telemetry', 0, 192))"))
    assert kept[:len(flight_mode)] == flight_mode
    assert kept[64:64 + len(attitude)] == attitude
    assert kept[128:128 + len(battery)] == battery
