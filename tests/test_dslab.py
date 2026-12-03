import json
import random
import subprocess
import zipfile
from pathlib import Path

import pytest

from logic_agent.backends.dslab import DslabBackend, _unpack_cross
from logic_agent.errors import BackendUnavailableError
from logic_agent.models import CaptureRequest


def test_unpack_cross_bit_order_and_frame_layout():
    # 2 channels, 64 samples: frame 0 is [D0 block][D1 block].
    raw = bytearray(16)
    raw[0] = 0b00000101
    raw[8] = 0b00000010
    samples = _unpack_cross(bytes(raw), 64, 2)
    assert len(samples[0]) == 64 and len(samples[1]) == 64
    assert samples[0][0] == 1 and samples[0][1] == 0 and samples[0][2] == 1
    assert samples[1][1] == 1 and samples[1][0] == 0


class _FakeCompleted:
    def __init__(self, payload, returncode=0, stderr=""):
        self.stdout = json.dumps(payload) + "\n"
        self.stderr = stderr
        self.returncode = returncode


def test_backend_parses_cli_and_unpacks_raw(tmp_path, monkeypatch):
    captured = tmp_path / "cap"
    captured.mkdir()
    raw = bytes(16)
    (captured / "capture.raw").write_bytes(raw)
    exe = tmp_path / "dslab.exe"
    exe.write_bytes(b"stub")

    backend = DslabBackend(executable=str(exe))
    calls = []

    def fake_run(command, **kwargs):
        calls.append(command)
        if command[1] == "devices":
            return _FakeCompleted({"ok": True, "devices": [{"index": 0, "name": "DSLogic PLus", "handle": 7}]})
        return _FakeCompleted({
            "ok": True,
            "raw_path": str(captured / "capture.raw"),
            "vcd_path": "",
            "sample_rate": 1_000_000,
            "sample_limit": 64,
            "sample_count": 64,
            "raw_bytes": 16,
            "enabled_channels": 2,
            "triggered": False,
            "overflow": False,
            "timed_out": False,
        })

    monkeypatch.setattr(subprocess, "run", fake_run)
    request = CaptureRequest(
        channels=("D0", "D1"), sample_rate_hz=1_000_000, duration_s=64e-6
    )
    signal = backend.capture(request)
    assert signal.backend == "dslab"
    assert signal.sample_count == 64
    assert signal.samples["D0"][0] == 0
    assert signal.native_files["dslab-raw"].name == "capture.raw"
    assert calls[-1][1:3] == ["capture", "once"]
    assert calls[-1][0] == str(exe)
    assert calls[-1].count(str(exe)) == 1


def test_backend_sorts_channels_to_match_raw_block_order(tmp_path, monkeypatch):
    captured = tmp_path / "cap"
    captured.mkdir()
    raw = bytearray(16)
    raw[8] = 0b00000001  # frame 0, D3 block: sample 0 high
    (captured / "capture.raw").write_bytes(raw)
    exe = tmp_path / "dslab.exe"
    exe.write_bytes(b"stub")

    backend = DslabBackend(executable=str(exe))
    calls = []

    def fake_run(command, **kwargs):
        calls.append(command)
        if command[1] == "devices":
            return _FakeCompleted({"ok": True, "devices": [{"index": 0, "name": "DSLogic PLus", "handle": 7}]})
        return _FakeCompleted({
            "ok": True,
            "raw_path": str(captured / "capture.raw"),
            "vcd_path": "",
            "sample_rate": 1_000_000,
            "sample_limit": 64,
            "sample_count": 64,
            "raw_bytes": 16,
            "enabled_channels": 2,
            "triggered": False,
            "overflow": False,
            "timed_out": False,
        })

    monkeypatch.setattr(subprocess, "run", fake_run)
    request = CaptureRequest(
        channels=("D3", "D0"), sample_rate_hz=1_000_000, duration_s=64e-6
    )
    signal = backend.capture(request)
    assert calls[-1][calls[-1].index("--channels") + 1] == "D0,D3"
    assert signal.channels[0].id == "D0"
    assert signal.channels[1].id == "D3"


def test_backend_rejects_missing_binary():
    backend = DslabBackend(executable="C:/definitely/not/here/dslab.exe")
    with pytest.raises(BackendUnavailableError):
        backend.list_devices()


def test_self_test_rejects_stuck_pattern(tmp_path, monkeypatch):
    exe = tmp_path / "dslab.exe"
    exe.write_bytes(b"stub")
    raw_file = tmp_path / "capture.raw"
    raw_file.write_bytes(b"\x00" * 128)
    backend = DslabBackend(executable=str(exe))
    monkeypatch.setattr(
        subprocess,
        "run",
        lambda *args, **kwargs: _FakeCompleted({
            "ok": True,
            "raw_path": str(raw_file),
            "sample_rate": 100_000_000,
            "sample_count": 1024,
            "run_dir": str(tmp_path),
        }),
    )
    with pytest.raises(Exception, match="stuck"):
        backend.self_test()


def test_self_test_accepts_alternating_pattern(tmp_path, monkeypatch):
    exe = tmp_path / "dslab.exe"
    exe.write_bytes(b"stub")
    raw_file = tmp_path / "capture.raw"
    raw_file.write_bytes(b"\xAA" * 128)
    backend = DslabBackend(executable=str(exe))
    monkeypatch.setattr(
        subprocess,
        "run",
        lambda *args, **kwargs: _FakeCompleted({
            "ok": True,
            "raw_path": str(raw_file),
            "sample_rate": 100_000_000,
            "sample_count": 1024,
            "run_dir": str(tmp_path),
        }),
    )
    result = backend.self_test()
    assert result["ok"] is True
    assert result["sample_rate_hz"] == 100_000_000
    assert result["raw_bytes"] == 128


def test_capture_uses_derived_sample_rate(tmp_path, monkeypatch):
    # 16 MHz is not achievable: the divider turns it into 14.2857 MHz. The
    # capture has to be timed with the derived rate and say so in warnings.
    captured = tmp_path / "cap"
    captured.mkdir()
    (captured / "capture.raw").write_bytes(bytes(16))
    exe = tmp_path / "dslab.exe"
    exe.write_bytes(b"stub")

    backend = DslabBackend(executable=str(exe))

    def fake_run(command, **kwargs):
        if command[1] == "devices":
            return _FakeCompleted({"ok": True, "devices": [{"index": 0, "name": "DSLogic PLus", "handle": 7}]})
        return _FakeCompleted({
            "ok": True,
            "raw_path": str(captured / "capture.raw"),
            "vcd_path": "",
            "sample_rate": 16_000_000,
            "sample_rate_actual": 14_285_714,
            "sample_limit": 64,
            "sample_count": 64,
            "raw_bytes": 16,
            "enabled_channels": 2,
            "triggered": False,
            "overflow": False,
            "timed_out": False,
        })

    monkeypatch.setattr(subprocess, "run", fake_run)
    request = CaptureRequest(
        channels=("D0", "D1"), sample_rate_hz=16_000_000, duration_s=64e-6
    )
    signal = backend.capture(request)
    assert signal.sample_rate_hz == 14_285_714
    assert any("14285714" in w for w in signal.warnings)


def test_capture_without_rate_change_has_no_rate_warning(tmp_path, monkeypatch):
    captured = tmp_path / "cap"
    captured.mkdir()
    (captured / "capture.raw").write_bytes(bytes(16))
    exe = tmp_path / "dslab.exe"
    exe.write_bytes(b"stub")

    backend = DslabBackend(executable=str(exe))

    def fake_run(command, **kwargs):
        if command[1] == "devices":
            return _FakeCompleted({"ok": True, "devices": [{"index": 0, "name": "DSLogic PLus", "handle": 7}]})
        return _FakeCompleted({
            "ok": True,
            "raw_path": str(captured / "capture.raw"),
            "vcd_path": "",
            "sample_rate": 100_000_000,
            "sample_rate_actual": 100_000_000,
            "sample_limit": 64,
            "sample_count": 64,
            "raw_bytes": 16,
            "enabled_channels": 2,
            "triggered": False,
            "overflow": False,
            "timed_out": False,
        })

    monkeypatch.setattr(subprocess, "run", fake_run)
    request = CaptureRequest(
        channels=("D0", "D1"), sample_rate_hz=100_000_000, duration_s=640e-9
    )
    signal = backend.capture(request)
    assert signal.sample_rate_hz == 100_000_000
    assert not any("integer divider" in w for w in signal.warnings)


DSLAB_BIN = Path(__file__).resolve().parents[1] / "dslab" / "build" / "dslab.exe"


@pytest.mark.skipif(not DSLAB_BIN.is_file(), reason="dslab binary has not been built")
def test_convert_writes_dsl_readable_as_dsview_project(tmp_path):
    # `dslab convert` turns a raw dump into a DSView .dsl without touching the
    # device, so the zip layout can be checked on any machine with the binary.
    # Layout: header/session/decoders plus one "L-<slot>/<block>" entry per
    # channel per block; each entry is 8 bytes per 64 samples, LSB first.
    channels = 3
    groups = 128
    raw = bytes(random.getrandbits(8) for _ in range(groups * channels * 8))
    raw_file = tmp_path / "capture.raw"
    raw_file.write_bytes(raw)
    dsl_file = tmp_path / "capture.dsl"

    result = subprocess.run(
        [
            str(DSLAB_BIN), "convert",
            "--raw", str(raw_file),
            "--dsl", str(dsl_file),
            "--channels", "D0,D1,D2",
            "--rate", "100M",
            "--json",
        ],
        capture_output=True, text=True,
    )
    assert result.returncode == 0, result.stdout + result.stderr
    payload = json.loads(result.stdout)
    assert payload["ok"] is True
    assert payload["dsl_path"] == str(dsl_file)

    with zipfile.ZipFile(dsl_file) as z:
        names = set(z.namelist())
        assert {"header", "session", "decoders"} <= names
        assert {"L-0/0", "L-1/0", "L-2/0"} <= names

        header = z.read("header").decode()
        assert "version = 3" in header
        assert "driver = virtual-session" in header
        assert f"total samples = {groups * 64}" in header
        assert "total probes = 3" in header
        assert "probe0 = D0" in header and "probe2 = D2" in header

        session = json.loads(z.read("session"))
        assert [c["name"] for c in session["channel"]] == ["D0", "D1", "D2"]

        # Every channel entry of a block must be the same size and 8-byte
        # aligned, otherwise session_driver.c refuses the file.
        blobs = [z.read(f"L-{c}/0") for c in range(channels)]
        assert {len(b) for b in blobs} == {groups * 8}
        assert all(len(b) % 8 == 0 for b in blobs)

    expected = _unpack_cross(raw, groups * 64, channels)
    actual = [bytes(bits) for bits in _unpack_bits(blobs, groups * 64)]
    assert actual == expected


@pytest.mark.skipif(not DSLAB_BIN.is_file(), reason="dslab binary has not been built")
def test_convert_attaches_protocol_decoder(tmp_path):
    # DSView re-adds every entry of the session "decoder" array on load and
    # binds it to the probe slots named under "channel", so a capture can open
    # already decoded instead of the user wiring the decoder by hand.
    channels, groups = 3, 64
    raw = bytes(random.getrandbits(8) for _ in range(groups * channels * 8))
    raw_file = tmp_path / "capture.raw"
    raw_file.write_bytes(raw)
    dsl_file = tmp_path / "capture.dsl"

    result = subprocess.run(
        [
            str(DSLAB_BIN), "convert",
            "--raw", str(raw_file),
            "--dsl", str(dsl_file),
            "--channels", "D0,D1,D2",
            "--rate", "100M",
            "--decoder", "i2s:sck=D0,ws=D2,sd=D1,wordsize=16",
            "--json",
        ],
        capture_output=True, text=True,
    )
    assert result.returncode == 0, result.stdout + result.stderr

    with zipfile.ZipFile(dsl_file) as z:
        session = json.loads(z.read("session"))
    decoders = session["decoder"]
    assert len(decoders) == 1
    assert decoders[0]["id"] == "i2s"
    assert decoders[0]["channel"] == [{"sck": 0}, {"ws": 2}, {"sd": 1}]
    assert decoders[0]["options"] == {"wordsize": 16}
    assert decoders[0]["version"] == 2
    # Decode views are laid out after the waveform views.
    assert decoders[0]["view_index"] == channels


@pytest.mark.skipif(not DSLAB_BIN.is_file(), reason="dslab binary has not been built")
def test_convert_rejects_decoder_bound_to_disabled_channel(tmp_path):
    channels, groups = 3, 64
    raw = bytes(random.getrandbits(8) for _ in range(groups * channels * 8))
    raw_file = tmp_path / "capture.raw"
    raw_file.write_bytes(raw)

    result = subprocess.run(
        [
            str(DSLAB_BIN), "convert",
            "--raw", str(raw_file),
            "--dsl", str(tmp_path / "capture.dsl"),
            "--channels", "D0,D1",
            "--rate", "100M",
            "--decoder", "i2s:sck=D0,ws=D2",
            "--json",
        ],
        capture_output=True, text=True,
    )
    assert result.returncode != 0
    payload = json.loads(result.stdout)
    assert payload["ok"] is False
    assert "D2" in payload["message"] and "not enabled" in payload["message"]


def _unpack_bits(blobs, samples_per_channel):
    """Channel-first bytes -> 0/1 tuples, mirroring the DSView block layout."""
    out = []
    for blob in blobs:
        bits = []
        for byte in blob:
            for bit in range(8):
                if len(bits) == samples_per_channel:
                    break
                bits.append((byte >> bit) & 1)
        out.append(bits)
    return out
