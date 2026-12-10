#!/usr/bin/env python3
"""Unit tests for the Layer 2 GPU replay speed-regression gate."""
from __future__ import annotations

import copy
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]


def _load(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


gate = _load("gpu_perf_regression_gate", "test/gpu/gpu_perf_regression_gate.py")

BASE_SPEC = {
    "cpi_seconds": 0.5,
    "sample_rate_hz": 2000000,
    "frames": 9,
    "unpaced": True,
    "canonical_live": False,
    "require_stage_timings": True,
}

BASE_THRESHOLDS = {
    "baseline_cpi_ms": 50.0,
    "baseline_worker_envelope_ms": 40.0,
    "baseline_gpu_ref_cast_ms": 5.0,
    "baseline_pack_gpu_ms": 5.0,
    "baseline_subtract_pack_gpu_ms": 5.0,
}


def _healthy_observed(
    *,
    cpi_ms: float = 50.0,
    cpi_p95_spike: float | None = None,
    worker_ms: float = 35.0,
    ref_cast_ms: float = 2.0,
    pack_ms: float = 2.0,
    subtract_pack_ms: float = 2.0,
    status_device_local: bool = True,
    status_values: list[int | None] | None = None,
    steady_gpu_executed: bool = True,
    canonical_confirmed: bool = True,
) -> dict:
    cpi_series = [cpi_ms] * 6
    if cpi_p95_spike is not None:
        cpi_series[-1] = cpi_p95_spike
    return {
        "ready_count": 2,
        "status_device_local_values": [1, 1] if status_values is None else status_values,
        "status_device_local": status_device_local,
        "steady_gpu_executed": steady_gpu_executed,
        "canonical_pipeline_confirmed": canonical_confirmed,
        "steady_cpi_ms": cpi_series,
        "worker_envelope_ms": [worker_ms] * 6,
        "gpu_ref_cast_ms": [ref_cast_ms] * 6,
        "pack_gpu_ms": [pack_ms] * 6,
        "subtract_pack_gpu_ms": [subtract_pack_ms] * 6,
    }


class GpuPerfRegressionGateTest(unittest.TestCase):
    def test_baselines_json_contract(self):
        doc = json.loads((ROOT / "test/gpu/perf_baselines.json").read_text(encoding="utf-8"))
        self.assertEqual(doc["schema"], gate.BASELINE_SCHEMA)
        self.assertGreaterEqual(doc["max_regression_ratio"], 1.0)
        self.assertLessEqual(doc["max_regression_ratio"], 1.2)
        self.assertLessEqual(doc["hard_max_cpi_ms"], 500.0)
        self.assertGreaterEqual(doc["warmup_cpis"], 2)
        self.assertEqual(set(doc["presets"]), {"lightweight_noncanonical", "canonical_live"})
        self.assertTrue(doc["presets"]["lightweight_noncanonical"]["require_stage_timings"])
        self.assertTrue(doc["presets"]["canonical_live"]["canonical_live"])
        self.assertEqual(set(doc["device_classes"]), {"fp32", "fp64"})
        for cls_name, cls_cfg in doc["device_classes"].items():
            self.assertEqual(set(cls_cfg["presets"]), set(doc["presets"]), cls_name)
            lw = cls_cfg["presets"]["lightweight_noncanonical"]
            for key in (
                "baseline_cpi_ms",
                "baseline_worker_envelope_ms",
                "baseline_gpu_ref_cast_ms",
                "baseline_pack_gpu_ms",
                "baseline_subtract_pack_gpu_ms",
            ):
                self.assertGreater(lw[key], 0.0, (cls_name, key))

    def test_passes_within_15_percent_regression(self):
        # 57.5 ms is exactly +15% over 50.0 ms baseline (< +20% limit 60.0 ms).
        res = gate.evaluate_preset(
            "lightweight_noncanonical",
            _healthy_observed(cpi_ms=57.5, worker_ms=46.0, ref_cast_ms=5.75, pack_ms=5.75, subtract_pack_ms=5.75),
            preset_spec=BASE_SPEC,
            baseline=BASE_THRESHOLDS,
            max_regression_ratio=1.2,
            hard_max_cpi_ms=500.0,
        )
        self.assertTrue(res["passed"], res["violations"])
        self.assertEqual(res["violations"], [])
        self.assertEqual(res["metrics"]["cpi_processing_ms"]["p50"], 57.5)
        self.assertAlmostEqual(res["metrics"]["cpi_processing_ms"]["ratio_to_baseline"], 1.15, places=4)

    def test_fails_above_20_percent_regression(self):
        # 60.5 ms is +21% over 50.0 ms baseline (> +20% limit 60.0 ms).
        res = gate.evaluate_preset(
            "lightweight_noncanonical",
            _healthy_observed(cpi_ms=60.5),
            preset_spec=BASE_SPEC,
            baseline=BASE_THRESHOLDS,
            max_regression_ratio=1.2,
            hard_max_cpi_ms=500.0,
        )
        self.assertFalse(res["passed"])
        self.assertTrue(any("regressed +21.0%" in v for v in res["violations"]), res["violations"])

    def test_fails_status_device_local_zero(self):
        res = gate.evaluate_preset(
            "lightweight_noncanonical",
            _healthy_observed(status_device_local=False, status_values=[1, 0]),
            preset_spec=BASE_SPEC,
            baseline=BASE_THRESHOLDS,
            max_regression_ratio=1.2,
            hard_max_cpi_ms=500.0,
        )
        self.assertFalse(res["passed"])
        self.assertTrue(any("status_device_local!=1" in v for v in res["violations"]), res["violations"])

    def test_fails_missing_resident_ready_line(self):
        obs = _healthy_observed()
        obs["ready_count"] = 0
        obs["status_device_local"] = False
        obs["status_device_local_values"] = []
        res = gate.evaluate_preset(
            "lightweight_noncanonical",
            obs,
            preset_spec=BASE_SPEC,
            baseline=BASE_THRESHOLDS,
            max_regression_ratio=1.2,
            hard_max_cpi_ms=500.0,
        )
        self.assertFalse(res["passed"])
        self.assertTrue(any("missing GPU_RESIDENT_READY" in v for v in res["violations"]), res["violations"])

    def test_fails_hard_500ms_realtime_deadline_even_within_ratio(self):
        # Even if baseline were 450 ms (+20% = 540 ms), 505 ms MUST fail hard 500 ms deadline.
        high_baseline = {**BASE_THRESHOLDS, "baseline_cpi_ms": 450.0, "baseline_worker_envelope_ms": 450.0}
        res_p50 = gate.evaluate_preset(
            "lightweight_noncanonical",
            _healthy_observed(cpi_ms=505.0, worker_ms=420.0),
            preset_spec=BASE_SPEC,
            baseline=high_baseline,
            max_regression_ratio=1.2,
            hard_max_cpi_ms=500.0,
        )
        self.assertFalse(res_p50["passed"])
        self.assertTrue(any("hard real-time budget 500.00 ms" in v for v in res_p50["violations"]), res_p50["violations"])

        # A p95 spike above 500 ms also breaches the hard deadline.
        res_p95 = gate.evaluate_preset(
            "lightweight_noncanonical",
            _healthy_observed(cpi_ms=40.0, cpi_p95_spike=620.0),
            preset_spec=BASE_SPEC,
            baseline=BASE_THRESHOLDS,
            max_regression_ratio=1.2,
            hard_max_cpi_ms=500.0,
        )
        self.assertFalse(res_p95["passed"])
        self.assertTrue(any("p95 CPI" in v and "hard real-time budget" in v for v in res_p95["violations"]), res_p95["violations"])

    def test_fails_individual_stage_regressions_and_missing_stage_data(self):
        for field in ("ref_cast_ms", "pack_ms", "subtract_pack_ms"):
            with self.subTest(stage=field):
                res = gate.evaluate_preset(
                    "lightweight_noncanonical",
                    _healthy_observed(**{field: 6.5}),  # +30% over 5.0 ms baseline
                    preset_spec=BASE_SPEC,
                    baseline=BASE_THRESHOLDS,
                    max_regression_ratio=1.2,
                    hard_max_cpi_ms=500.0,
                )
                self.assertFalse(res["passed"])
                self.assertTrue(any("regressed vs baseline" in v for v in res["violations"]), res["violations"])

        # Missing gpu_ref_cast_ms must fail closed when require_stage_timings=True.
        missing_ref = _healthy_observed()
        missing_ref["gpu_ref_cast_ms"] = []
        res_missing = gate.evaluate_preset(
            "lightweight_noncanonical",
            missing_ref,
            preset_spec=BASE_SPEC,
            baseline=BASE_THRESHOLDS,
            max_regression_ratio=1.2,
            hard_max_cpi_ms=500.0,
        )
        self.assertFalse(res_missing["passed"])
        self.assertTrue(any("missing or invalid gpu_ref_cast_ms" in v for v in res_missing["violations"]))

    def test_fails_cpu_fallback_and_unconfirmed_canonical_pipeline(self):
        res_cpu = gate.evaluate_preset(
            "lightweight_noncanonical",
            _healthy_observed(steady_gpu_executed=False),
            preset_spec=BASE_SPEC,
            baseline=BASE_THRESHOLDS,
            max_regression_ratio=1.2,
            hard_max_cpi_ms=500.0,
        )
        self.assertFalse(res_cpu["passed"])
        self.assertTrue(any("vulkan-resident GPU" in v for v in res_cpu["violations"]))

        canonical_spec = {**BASE_SPEC, "canonical_live": True, "require_stage_timings": False}
        res_canon = gate.evaluate_preset(
            "canonical_live",
            _healthy_observed(canonical_confirmed=False),
            preset_spec=canonical_spec,
            baseline={"baseline_cpi_ms": 50.0, "baseline_worker_envelope_ms": 40.0},
            max_regression_ratio=1.2,
            hard_max_cpi_ms=500.0,
        )
        self.assertFalse(res_canon["passed"])
        self.assertTrue(any("full-GPU canonical pipeline" in v for v in res_canon["violations"]))

    def test_extract_observations_ignores_startup_qualification_and_warmup_cpis(self):
        log_text = "\n".join([
            # Startup private qualification session (huge slow startup numbers should be ignored!)
            "GPU_RESIDENT_READY channels=1 samples=1000000 status_device_local=1 status_mem_flags=0x1 status_heap=0",
            "GPU_RESIDENT_REFERENCE frame=1 gpu_pack_ms=99.0 gpu_ref_cast_ms=88.0 gpu_ref_pack_ms=11.0",
            "GPU_RESIDENT_REFERENCE frame=3 gpu_pack_ms=99.0 gpu_ref_cast_ms=88.0 gpu_ref_pack_ms=11.0",
            # Live replay session
            "GPU_RESIDENT_READY channels=1 samples=1000000 status_device_local=1 status_mem_flags=0x1 status_heap=0",
            "GPU_RESIDENT_REFERENCE frame=1 gpu_pack_ms=25.0 gpu_ref_cast_ms=20.0 gpu_ref_pack_ms=5.0",
            "GPU_RESIDENT_REFERENCE frame=2 gpu_pack_ms=15.0 gpu_ref_cast_ms=12.0 gpu_ref_pack_ms=3.0",
            "GPU_RESIDENT_REFERENCE frame=3 gpu_pack_ms=2.2 gpu_ref_cast_ms=1.1 gpu_ref_pack_ms=1.1",
            "GPU_RESIDENT_REFERENCE frame=4 gpu_pack_ms=2.4 gpu_ref_cast_ms=1.2 gpu_ref_pack_ms=1.2",
            "GPU_RESIDENT_REFERENCE frame=5 gpu_pack_ms=2.1 gpu_ref_cast_ms=1.0 gpu_ref_pack_ms=1.1",
            "GPU_RESIDENT_REFERENCE frame=6 gpu_pack_ms=2.3 gpu_ref_cast_ms=1.3 gpu_ref_pack_ms=1.0",
        ])
        timings = []
        maps = []
        for idx in range(1, 8):
            row = {
                "nCpi": idx,
                "acceleration": {
                    "active": "vulkan-resident",
                    "state": "ready",
                    "gpuExecuted": True,
                    "cpuExecuted": False,
                    "reason": "primary: Qualified resident temporal/CFAR",
                },
            }
            if idx >= 2:
                completed = idx - 1
                row["processingCycle"] = {
                    "lastCompletedNCpi": completed,
                    "processing": {"latestMs": 300.0 if completed <= 2 else 30.0 + completed},
                }
            timings.append(row)
            maps.append({
                "input_processing": {
                    "worker_envelope_ms": 250.0 if idx <= 2 else 25.0,
                    "pack_gpu_ms": 50.0 if idx <= 2 else 1.5,
                    "subtract_pack_gpu_ms": 50.0 if idx <= 2 else 1.2,
                }
            })
        obs = gate.extract_steady_observations(timings, maps, log_text, warmup_cpis=2, canonical_live=False)
        self.assertTrue(obs["status_device_local"])
        self.assertEqual(obs["status_device_local_values"], [1, 1])
        self.assertTrue(obs["steady_gpu_executed"])
        # Completed CPIs 3, 4, 5, 6 (excluding warmup 1 & 2)
        self.assertEqual(obs["steady_cpi_ms"], [33.0, 34.0, 35.0, 36.0])
        self.assertEqual(obs["gpu_ref_cast_ms"], [1.1, 1.2, 1.0, 1.3])
        self.assertEqual(obs["pack_gpu_ms"], [1.5] * 5)
        self.assertEqual(obs["subtract_pack_gpu_ms"], [1.2] * 5)

    def test_python_optimization_flag_is_refused(self):
        proc = subprocess.run(
            [sys.executable, "-O", str(ROOT / "test/gpu/gpu_perf_regression_gate.py"), "--help"],
            capture_output=True,
            text=True,
            timeout=5,
        )
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("assertions disabled", proc.stderr)

    def test_verify_qualification_receipts_validates_perf_receipts_fail_closed(self):
        verify = _load("verify_qualification_receipts", "test/gpu/verify_qualification_receipts.py")
        sha = "a" * 40
        good = [
            {
                "schema": gate.RECEIPT_SCHEMA,
                "passed": True,
                "statusDeviceLocal": True,
                "sourceSha": sha,
                "deviceClass": kind,
                "baselinesSha256": "b" * 64,
                "presets": [
                    {"preset": "lightweight_noncanonical", "passed": True, "statusDeviceLocal": True},
                    {"preset": "canonical_live", "passed": True, "statusDeviceLocal": True},
                ],
            }
            for kind in ("fp32", "fp64")
        ]
        verify.validate_perf_receipts(good, sha)
        for mutate in (
            lambda pair: pair[0].update(passed=False),
            lambda pair: pair[1].update(statusDeviceLocal=False),
            lambda pair: pair[0].update(sourceSha="f" * 40),
            lambda pair: pair[1]["presets"][0].update(statusDeviceLocal=False),
            lambda pair: pair.pop(),
        ):
            broken = copy.deepcopy(good)
            mutate(broken)
            with self.assertRaises(AssertionError):
                verify.validate_perf_receipts(broken, sha)


if __name__ == "__main__":
    unittest.main()
