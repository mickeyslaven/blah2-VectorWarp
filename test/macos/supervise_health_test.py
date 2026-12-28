#!/usr/bin/env python3
"""Deterministic virtual-clock tests for vectorwarp-macos.py supervise liveness & anti-false-restart.

Uses the real /api/system/status contract from api/server.js (no top-level `replay` boolean;
replay state lives under `featureDiagnostics.replay` and `processor.input`).
"""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
_SPEC = importlib.util.spec_from_file_location(
    "vectorwarp_macos", ROOT / "script/vectorwarp-macos.py"
)
MOD = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(MOD)


def make_system_status(
    *,
    radar="receiving",
    last_frame_at=1700000000000,
    setup_required=False,
    gain_check_pending=False,
    restart_state="idle",
    processor_input="live",
    processor_state="live",
    processor_fresh=True,
    replay_active=False,
    replay_paused=False,
    replay_position=None,
    replay_total=None,
    evidence_status="healthy",
):
    """Build a realistic GET /api/system/status payload matching api/server.js."""
    processor = None
    if processor_fresh and processor_input is not None:
        processor = {
            "input": processor_input,
            "receiver": "Usrp",
            "state": processor_state,
            "sampleRate": 2000000,
            "frequency": 204640000,
            "replayControlsAvailable": processor_input == "replay",
            "positionSamples": replay_position or 0,
            "totalSamples": replay_total or 0,
        }
    payload = {
        "serverId": "12345-test",
        "node_role": "radar",
        "configRevision": "a" * 64,
        "loadedRevision": "a" * 64,
        "restartRequired": False,
        "setupRequired": setup_required,
        "uptimeSeconds": 120,
        "restart": {"state": restart_state},
        "gainCheckPending": gain_check_pending,
        "lastFrameAt": last_frame_at,
        "timestampConnections": 1,
        "radar": radar,
        "processor": processor,
        "processorFresh": processor_fresh,
        "featureDiagnostics": {
            "replay": {
                "active": replay_active,
                "paused": replay_paused,
                "seekable": replay_active and replay_total is not None,
                "controlsAvailable": replay_active and processor_state in ("playing", "paused", "draining", "complete"),
                "positionSamples": replay_position if replay_active else None,
                "totalSamples": replay_total if replay_active else None,
                "sampleRateHz": 2000000 if replay_active else None,
                "timelineAvailable": False,
            },
            "evidenceStatistics": {
                "status": evidence_status,
                "channels": [],
            },
            "trackingPerformance": {
                "status": "degraded" if radar == "degraded" else "healthy",
            },
        },
    }
    assert "replay" not in payload, "Real /api/system/status has no top-level replay key"
    return payload


class FakeStopping:
    def __init__(self, clock, max_time):
        self.clock = clock
        self.max_time = max_time
        self._set = False

    def is_set(self):
        return self._set or self.clock[0] >= self.max_time

    def wait(self, timeout):
        self.clock[0] += timeout
        if self.clock[0] >= self.max_time:
            self._set = True
        return self._set

    def set(self):
        self._set = True


class FakeResponse:
    def __init__(self, payload):
        self.payload = payload

    def read(self, _limit=None):
        return json.dumps(self.payload).encode("utf-8")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        return False


class SuperviseHealthTests(unittest.TestCase):
    def run_supervise(self, probe_fn, max_time=240.0, kraken=False, replay_in_config=False, config_data=None):
        clock = [0.0]
        stopping = FakeStopping(clock, max_time)
        stops = []
        starts = []
        stderr_buf = io.StringIO()

        orig_monotonic = MOD.time.monotonic
        MOD.time.monotonic = lambda: clock[0]
        try:
            lc = MOD.Lifecycle.__new__(MOD.Lifecycle)
            lc.lock = lambda: contextlib.nullcontext()
            lc.refuse_foreign_instances = lambda: None
            lc.prepare = lambda: None
            lc.setup_required = lambda *_a: False
            lc.config_data = lambda: (config_data if config_data is not None else
                                      {"capture": {"replay": {"state": replay_in_config}}})
            lc.kraken_settings = lambda: ({"host": "127.0.0.1"} if kraken else None)
            lc.endpoint = lambda: "http://127.0.0.1:3000"
            lc.live = lambda _name: True
            lc.start_web = lambda: starts.append("api")
            lc.start_kraken = lambda: starts.append("kraken")
            lc.start_processor = lambda: starts.append("processor")

            def record_stop(name):
                stops.append((round(clock[0], 2), name))

            lc.stop = record_stop

            class FakeHttp:
                def open(self, _url, timeout=None):
                    val = probe_fn(clock[0])
                    if isinstance(val, Exception):
                        raise val
                    assert isinstance(val, dict) and "replay" not in val
                    return FakeResponse(val)

            lc.http = FakeHttp()
            with contextlib.redirect_stderr(stderr_buf):
                lc.supervise(stopping)
        finally:
            MOD.time.monotonic = orig_monotonic

        # Exclude the 3 guaranteed shutdown stops in `finally:` at t >= max_time
        runtime_stops = [name for (t, name) in stops if t < max_time]
        return runtime_stops, starts, stderr_buf.getvalue()

    def test_transient_api_outage_below_45s_does_not_restart(self):
        def probe(t):
            if 10.0 <= t <= 46.0:
                return OSError("temporary ECONNREFUSED")
            return make_system_status(radar="receiving", last_frame_at=int((t + 1) * 1000))

        stops, _starts, stderr = self.run_supervise(probe, max_time=120.0)
        self.assertEqual(stops, [], f"Transient outage caused unexpected restart: {stops} / {stderr}")

    def test_sustained_api_unreachable_restarts_full_stack(self):
        def probe(t):
            if t < 80.0:
                return OSError("ECONNREFUSED")
            return make_system_status(radar="receiving", last_frame_at=int((t + 1) * 1000))

        stops, _starts, stderr = self.run_supervise(probe, max_time=100.0)
        self.assertEqual(stops[:3], ["processor", "kraken", "api"])
        self.assertIn("api-unreachable; restarting stack", stderr)

    def test_healthy_paused_replay_stays_up_using_real_status_contract(self):
        # Even with replay_in_config=False, the real /api/system/status replay object
        # (featureDiagnostics.replay.active + processor.input == 'replay') must keep replay up.
        stops, _starts, stderr = self.run_supervise(
            lambda _t: make_system_status(
                radar="stale",
                last_frame_at=1700000000000,
                processor_input="replay",
                processor_state="paused",
                processor_fresh=True,
                replay_active=True,
                replay_paused=True,
                replay_position=2000000,
                replay_total=10000000,
            ),
            max_time=300.0,
            replay_in_config=False,
        )
        self.assertEqual(stops, [], f"Healthy paused replay was falsely restarted: {stops} / {stderr}")

    def test_completed_non_looping_replay_stays_up(self):
        stops, _starts, stderr = self.run_supervise(
            lambda _t: make_system_status(
                radar="stale",
                last_frame_at=1700000010000,
                processor_input="replay",
                processor_state="complete",
                processor_fresh=True,
                replay_active=True,
                replay_paused=False,
                replay_position=10000000,
                replay_total=10000000,
            ),
            max_time=300.0,
            replay_in_config=False,
        )
        self.assertEqual(stops, [], f"Completed replay was falsely restarted: {stops} / {stderr}")

    def test_configured_replay_stays_up_during_transient_processor_status_gap(self):
        stops, _starts, stderr = self.run_supervise(
            lambda _t: make_system_status(
                radar="no-data",
                last_frame_at=None,
                processor_input=None,
                processor_fresh=False,
                replay_active=False,
            ),
            max_time=300.0,
            replay_in_config=True,
        )
        self.assertEqual(stops, [], f"Configured replay was falsely restarted during status gap: {stops} / {stderr}")

    def test_setup_gain_check_and_api_restart_exempt_from_stale_restart(self):
        cases = (
            make_system_status(radar="no-data", last_frame_at=None, setup_required=True),
            make_system_status(radar="stale", last_frame_at=1000, gain_check_pending=True),
            make_system_status(radar="stale", last_frame_at=1000, restart_state="running"),
        )
        for payload in cases:
            stops, _starts, stderr = self.run_supervise(lambda _t, p=payload: p, max_time=240.0)
            self.assertEqual(stops, [], f"Exempt state triggered false restart: {stops} / {stderr}")

    def test_advancing_degraded_live_radar_stays_up(self):
        stops, _starts, stderr = self.run_supervise(
            lambda t: make_system_status(
                radar="degraded",
                last_frame_at=int((t + 1) * 1000),
                processor_input="live",
                processor_state="live",
                processor_fresh=True,
                replay_active=False,
                evidence_status="degraded",
            ),
            max_time=300.0,
        )
        self.assertEqual(
            stops,
            [],
            f"Advisory degraded live radar with advancing frames must NEVER restart: {stops} / {stderr}",
        )

    def test_genuinely_stuck_live_processor_is_recovered(self):
        recovered = [False]

        def probe(t):
            if t > 180.0:
                recovered[0] = True
            return make_system_status(
                radar="receiving" if recovered[0] else "stale",
                last_frame_at=int((t + 1) * 1000) if recovered[0] else 1000,
                processor_input="live",
                processor_state="live",
                processor_fresh=True,
                replay_active=False,
            )

        stops, _starts, stderr = self.run_supervise(probe, max_time=210.0, kraken=False)
        self.assertIn("processor", stops)
        self.assertNotIn("api", stops)
        self.assertIn("processor-frames-stale; restarting processor", stderr)

    def test_stuck_live_processor_with_no_frames_ever_is_recovered(self):
        stops, _starts, stderr = self.run_supervise(
            lambda _t: make_system_status(
                radar="no-data",
                last_frame_at=None,
                processor_input="live",
                processor_state="live",
                processor_fresh=True,
                replay_active=False,
            ),
            max_time=180.0,
            kraken=True,
        )
        self.assertIn("processor", stops)
        self.assertIn("kraken", stops)
        self.assertNotIn("api", stops)
        self.assertIn("processor-frames-stale; restarting processor", stderr)

    def test_replay_configured_caches_by_config_mtime(self):
        with tempfile.TemporaryDirectory() as tmp:
            cfg_path = Path(tmp) / "config.yml"
            cfg_path.write_text("capture: {}\n", encoding="utf-8")
            lc = MOD.Lifecycle.__new__(MOD.Lifecycle)
            lc.config = cfg_path
            calls = [0]

            def fake_config_data(_path=None):
                calls[0] += 1
                return {"capture": {"replay": {"state": False}}}

            lc.config_data = fake_config_data
            self.assertFalse(lc.replay_configured())
            self.assertFalse(lc.replay_configured())
            self.assertEqual(calls[0], 1, "Unchanged config must not re-spawn node on every probe")
            cfg_path.write_text("capture:\n  replay:\n    state: true\n", encoding="utf-8")
            lc.config_data = lambda _path=None: {"capture": {"replay": {"state": True}}}
            self.assertTrue(lc.replay_configured())

    def test_receiver_types_preserves_compiled_cr8_and_filters_uncompiled(self):
        lc = MOD.Lifecycle.__new__(MOD.Lifecycle)
        lc.env = {}
        lc.processor = Path("/nonexistent/blah2")
        lc.runtime_env = lambda: {}
        payloads = [
            (
                {
                    "schema": 1,
                    "hardwareProbed": False,
                    "receivers": [
                        {"receiver": "Kraken", "compiled": True},
                        {"receiver": "Usrp", "compiled": True},
                        {"receiver": "HackRF", "compiled": True},
                        {"receiver": "RspDuo", "compiled": False},
                        {"receiver": "Cr8", "compiled": False},
                    ],
                },
                "Kraken,Usrp,HackRF",
            ),
            (
                {
                    "schema": 1,
                    "hardwareProbed": False,
                    "receivers": [
                        {"receiver": "Kraken", "compiled": True},
                        {"receiver": "Usrp", "compiled": True},
                        {"receiver": "HackRF", "compiled": True},
                        {"receiver": "RspDuo", "compiled": False},
                        {"receiver": "Cr8", "compiled": True},
                        {"receiver": "NetworkIQ", "compiled": True},
                        {"receiver": "UnknownSdr", "compiled": True},
                    ],
                },
                "Kraken,Usrp,HackRF,Cr8,NetworkIQ",
            ),
        ]
        for payload, expected in payloads:
            encoded = json.dumps(payload).encode("utf-8")
            with mock.patch.object(MOD.subprocess, "check_output", return_value=encoded):
                self.assertEqual(lc.receiver_types(), expected)

    def test_network_iq_waiting_for_sender_stays_up_while_stalled_receiving_restarts(self):
        net_config = {
            "capture": {
                "fc": 551000000,
                "fs": 2000000,
                "replay": {"state": False},
                "device": {"type": "NetworkIQ", "endpoint": "gnuradio://127.0.0.1:5555"},
            }
        }

        def make_net_status(receiving=False, processor_fresh=True, processor_state="live",
                            sample_rate=2000000, frequency=551000000, fmt="gnuradio",
                            station="", loaded_rev=None):
            payload = make_system_status(
                radar="no-data", last_frame_at=None,
                processor_input="live", processor_state=processor_state,
                processor_fresh=processor_fresh,
            )
            if loaded_rev is not None:
                payload["loadedRevision"] = loaded_rev
            if payload["processor"] is not None:
                payload["processor"]["receiver"] = "NetworkIQ"
                payload["processor"]["sampleRate"] = sample_rate
                payload["processor"]["frequency"] = frequency
                payload["processor"]["receiverHealth"] = {
                    "receiver": "NetworkIQ",
                    "format": fmt,
                    "station": station,
                    "receiving": receiving,
                    "reason": "" if receiving else "Waiting for a single sender",
                }
            return payload

        stops, _starts, stderr = self.run_supervise(
            lambda _t: make_net_status(receiving=False),
            max_time=240.0, config_data=net_config,
        )
        self.assertEqual(stops, [], f"Waiting NetworkIQ must not be restarted: {stops} / {stderr}")

        vwiq_config = {
            "capture": {
                "fc": 551000000,
                "fs": 2000000,
                "replay": {"state": False},
                "device": {"type": "NetworkIQ", "endpoint": "vwiq://127.0.0.1:5555/lab"},
            }
        }
        stops, _starts, stderr = self.run_supervise(
            lambda _t: make_net_status(receiving=False, fmt="vwiq", station="lab"),
            max_time=240.0, config_data=vwiq_config,
        )
        self.assertEqual(stops, [], f"Waiting vwiq NetworkIQ with matching station must stay up: {stops} / {stderr}")

        for label, status_fn, cfg_override in (
            ("receiving-stale", lambda _t: make_net_status(receiving=True), net_config),
            ("stale-telemetry", lambda _t: make_net_status(receiving=False, processor_fresh=False), net_config),
            ("processor-error", lambda _t: make_net_status(receiving=False, processor_state="error"), net_config),
            ("rate-mismatch", lambda _t: make_net_status(receiving=False, sample_rate=2400000), net_config),
            ("freq-mismatch", lambda _t: make_net_status(receiving=False, frequency=527000000), net_config),
            ("format-mismatch", lambda _t: make_net_status(receiving=False, fmt="pairs"), net_config),
            ("revision-mismatch", lambda _t: make_net_status(receiving=False, loaded_rev="b" * 64), net_config),
            ("station-mismatch", lambda _t: make_net_status(receiving=False, fmt="vwiq", station="wrong"), vwiq_config),
        ):
            with self.subTest(case=label):
                stops, _starts, stderr = self.run_supervise(
                    status_fn, max_time=240.0, config_data=cfg_override,
                )
                self.assertIn("processor", stops, f"{label} must trigger processor restart: {stderr}")
                self.assertIn("processor-frames-stale; restarting processor", stderr)


if __name__ == "__main__":
    unittest.main()
