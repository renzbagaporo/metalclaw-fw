# SPDX-License-Identifier: Apache-2.0 OR MIT
# The crsf_receiver model built for the host with the firmware's warnings
# and run behind a stand-in for the UART engine (crsf_receiver_check.c):
# the frames it sends against an encoder written here from the CRSF
# specification and the crsf-wg wiki's example, and its schedules, failsafe
# and telemetry decoding.

import re
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).parent
DEVICE = ROOT / "devices" / "crsf_receiver"
SANITIZE = ["-fsanitize=undefined", "-fno-sanitize-recover=all"]


def strict_options():
    return re.findall(r"^\s+(-W\S+)$", (ROOT / "core" / "cmake" / "strict.cmake").read_text(), re.M)


@pytest.fixture(scope="module")
def check(tmp_path_factory):
    exe = tmp_path_factory.mktemp("crsf_receiver") / "crsf_receiver_check"
    build = subprocess.run(["cc", "-O1", *strict_options(), *SANITIZE, "-I", ROOT / "core" / "include",
                            "-I", DEVICE, HERE / "crsf_receiver_check.c", DEVICE / "crsf_receiver.c", "-o", exe],
                           capture_output=True, text=True)
    assert build.returncode == 0, build.stderr
    return exe


def run(check, *args):
    got = subprocess.run([check, *args], capture_output=True, text=True, timeout=60)
    assert got.returncode == 0, got.stdout + got.stderr
    return got.stdout.strip()


# CRC: CRC-8 with polynomial 0xD5 over type and payload, MSB first, from 0.
def crc8(data: bytes) -> int:
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc << 1) ^ 0xD5) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc


def frame(frame_type: int, payload: bytes) -> bytes:
    body = bytes([frame_type]) + payload
    return bytes([0xC8, len(body) + 1]) + body + bytes([crc8(body)])


# 0x16: channel n's bit b is bit 11 n + b of the payload, LSB first.
def pack(channels) -> bytes:
    bits = 0
    for n, value in enumerate(channels):
        bits |= value << (11 * n)
    return bits.to_bytes(22, "little")


def test_the_wikis_example_frame_is_every_channel_centred():
    wiki = bytes.fromhex("c81816e0031ff8c0073ef0810f7ce0031ff8c0073ef0810f7cad")
    assert frame(0x16, pack([992] * 16)) == wiki


# A hand-worked case: channel 1 at 172 (0x0AC) and channel 2 at 1811
# (0x713) give the first bytes AC, 98 (0x13 << 3 | 0x0AC >> 8) and 38
# (0x713 >> 5); channel 3 at 0 takes bits 22 to 32, so with channel 4 at
# 2047 from bit 33 the next are 00, FE, 0F and 00.
def test_the_first_channels_pack_as_worked_by_hand():
    packed = pack([172, 1811, 0, 2047] + [0] * 12)
    assert packed[:7] == bytes([0xAC, 0x98, 0x38, 0x00, 0xFE, 0x0F, 0x00])


@pytest.mark.parametrize("channels", [
    [992] * 16,
    [172, 1811, 0, 2047] + [0] * 12,
    [172, 992, 1811, 992, 0, 2047, 1, 1024, 1000, 1500, 500, 1984, 191, 1792, 172, 1811],
    [2047] * 16,
])
def test_the_model_packs_the_channels_the_spec_way(check, channels):
    sent = bytes.fromhex(run(check, "frame", ",".join(map(str, channels))))
    assert sent == frame(0x16, pack(channels))
    assert len(sent) == 26 and sent[1] == 0x18


@pytest.mark.parametrize("values", [
    (-50, -55, 100, 10, 0, 1, 3, -60, 100, 8),
    (-120, 0, 0, -20, 1, 2, 8, -255, 37, -128),
])
def test_the_model_sends_link_statistics_as_the_spec_lays_them_out(check, values):
    r1, r2, lq, snr, ant, mode, power, dr, dlq, dsnr = values
    payload = bytes([-r1, -r2, lq, snr & 0xFF, ant, mode, power, -dr, dlq, dsnr & 0xFF])
    sent = bytes.fromhex(run(check, "link", ",".join(map(str, values))))
    assert sent == frame(0x14, payload)


def test_schedules_failsafe_telemetry_and_resets(check):
    assert run(check, "behaviours") == "ok"
