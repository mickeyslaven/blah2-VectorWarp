#!/usr/bin/env python3
"""Fast (~10-15s) fail-closed physical GPU replay speed-regression gate.

Exercises both:
  1. Lightweight non-canonical gpu-resident single-lane replay (tracking OFF,
     TBD OFF, clutter ON, raw reference) — catches discrete-GPU PCIe heap and
     resident shader regressions.
  2. Canonical live-like gpu-resident replay (clutter ON, TBD max_cpis=8,
     tracking ON) — catches full-GPU canonical pipeline regressions.

Fails closed on:
  - Missing or zero status_device_local in GPU_RESIDENT_READY
  - Silent CPU fallback or unready steady-state GPU execution
  - Steady-state median CPI processing time > +20% over runner-class baseline
  - Any >500 ms real-time budget breach
  - Individual resident stage regressions (gpu_ref_cast_ms, pack_gpu_ms,
    subtract_pack_gpu_ms)
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import math
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import sys
import tempfile
import time

if not __debug__:
    raise RuntimeError("GPU performance gate cannot run with Python assertions disabled")

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_BASELINES = Path(__file__).with_name("perf_baselines.json")
RECEIPT_SCHEMA = "vectorwarp-gpu-perf-regression-v1"
BASELINE_SCHEMA = "vectorwarp-gpu-perf-baselines-v1"
MIN_STEADY_SAMPLES = 4

_RE_READY = re.compile(r"^GPU_RESIDENT_READY\b(.*)$", re.MULTILINE)
_RE_REFERENCE = re.compile(r"^GPU_RESIDENT_REFERENCE\b(.*)$", re.MULTILINE)
_RE_BATCH = re.compile(r"^GPU_RESIDENT_BATCH\b(.*)$", re.MULTILINE)
_RE_KV = re.compile(r"([A-Za-z0-9_]+)=([^\s]+)")


def _load_module(name: str, rel_path: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel_path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _parse_kv_fields(tail: str) -> dict[str, str]:
    return {m.group(1): m.group(2) for m in _RE_KV.finditer(tail)}


def _to_int(value: str | None) -> int | None:
    if value is None:
        return None
    try:
        return int(value, 0)
    except ValueError:
        return None


def _to_float(value: str | None) -> float | None:
    if value is None:
        return None
    try:
        parsed = float(value)
    except ValueError:
        return None
    return parsed if math.isfinite(parsed) else None


def parse_resident_ready_lines(log_text: str) -> list[dict]:
    """Extract all GPU_RESIDENT_READY diagnostic lines from processor logs."""
    records: list[dict] = []
    for match in _RE_READY.finditer(log_text):
        kv = _parse_kv_fields(match.group(1))
        records.append({
            "channels": _to_int(kv.get("channels")),
            "samples": _to_int(kv.get("samples")),
            "status_device_local": _to_int(kv.get("status_device_local")),
            "status_mem_flags": kv.get("status_mem_flags"),
            "status_heap": _to_int(kv.get("status_heap")),
            "raw": match.group(0),
        })
    return records


def _replay_session_log_tail(log_text: str) -> str:
    """Return log text starting at the final GPU_RESIDENT_READY (live replay session)."""
    matches = list(_RE_READY.finditer(log_text))
    if not matches:
        return log_text
    return log_text[matches[-1].start():]


def parse_resident_reference_timings(log_text: str) -> list[dict]:
    """Parse GPU_RESIDENT_REFERENCE stage timings from the active replay session."""
    tail = _replay_session_log_tail(log_text)
    rows: list[dict] = []
    for match in _RE_REFERENCE.finditer(tail):
        kv = _parse_kv_fields(match.group(1))
        rows.append({
            "frame": _to_int(kv.get("frame")),
            "gpu_pack_ms": _to_float(kv.get("gpu_pack_ms")),
            "gpu_ref_cast_ms": _to_float(kv.get("gpu_ref_cast_ms")),
            "gpu_ref_pack_ms": _to_float(kv.get("gpu_ref_pack_ms")),
        })
    return rows


def parse_resident_batch_timings(log_text: str) -> list[dict]:
    """Parse GPU_RESIDENT_BATCH stage timings from the active replay session."""
    tail = _replay_session_log_tail(log_text)
    rows: list[dict] = []
    for match in _RE_BATCH.finditer(tail):
        kv = _parse_kv_fields(match.group(1))
        rows.append({
            "frame": _to_int(kv.get("frame")),
            "gpu_pack_ms": _to_float(kv.get("gpu_pack_ms")),
            "gpu_subtract_pack_ms": _to_float(kv.get("gpu_subtract_pack_ms")),
        })
    return rows


def percentile(values: list[float], pct: float) -> float:
    """Compute nearest-rank percentile (0..100) for a non-empty list."""
    if not values:
        raise ValueError("percentile requires at least one finite value")
    ordered = sorted(values)
    if pct <= 0.0:
        return ordered[0]
    if pct >= 100.0:
        return ordered[-1]
    index = min(len(ordered) - 1, max(0, math.ceil((pct / 100.0) * len(ordered)) - 1))
    return ordered[index]


def _finite_nonneg(values: list[float]) -> bool:
    return all(
        isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v) and v >= 0.0
        for v in values
    )


def extract_steady_observations(
    timings: list[dict],
    maps: list[dict],
    log_text: str,
    *,
    warmup_cpis: int,
    canonical_live: bool,
) -> dict:
    """Extract steady-state CPI and GPU stage metrics excluding warmup CPIs."""
    ready_lines = parse_resident_ready_lines(log_text)
    ref_rows = parse_resident_reference_timings(log_text)
    batch_rows = parse_resident_batch_timings(log_text)

    # Deduplicate completed CPI cycle timings by lastCompletedNCpi (strictly > warmup_cpis).
    cpi_by_n: dict[int, float] = {}
    steady_gpu_flags: list[bool] = []
    accel_reasons: list[str] = []
    for row in timings:
        n_cpi = row.get("nCpi")
        accel = row.get("acceleration", {})
        if isinstance(accel.get("reason"), str):
            accel_reasons.append(accel["reason"])
        if isinstance(n_cpi, int) and n_cpi > warmup_cpis:
            steady_gpu_flags.append(
                accel.get("active") == "vulkan-resident"
                and accel.get("state") == "ready"
                and accel.get("gpuExecuted") is True
                and accel.get("cpuExecuted") is False
            )
        cycle = row.get("processingCycle", {})
        completed = cycle.get("lastCompletedNCpi")
        latest = cycle.get("processing", {}).get("latestMs")
        if (
            isinstance(completed, int)
            and completed > warmup_cpis
            and isinstance(latest, (int, float))
            and not isinstance(latest, bool)
            and math.isfinite(latest)
        ):
            cpi_by_n[completed] = float(latest)

    steady_cpi_ms = [cpi_by_n[k] for k in sorted(cpi_by_n)]

    # Map telemetry aligns 1:1 with published frames (1-based index = idx + 1).
    worker_envelope_ms: list[float] = []
    pack_gpu_ms: list[float] = []
    subtract_pack_gpu_ms: list[float] = []
    for idx, frame in enumerate(maps):
        if idx + 1 <= warmup_cpis:
            continue
        ip = frame.get("input_processing", {})
        if not isinstance(ip, dict):
            continue
        env_v = ip.get("worker_envelope_ms")
        if isinstance(env_v, (int, float)) and not isinstance(env_v, bool) and math.isfinite(env_v):
            worker_envelope_ms.append(float(env_v))
        pack_v = ip.get("pack_gpu_ms")
        if isinstance(pack_v, (int, float)) and not isinstance(pack_v, bool) and math.isfinite(pack_v):
            pack_gpu_ms.append(float(pack_v))
        sub_v = ip.get("subtract_pack_gpu_ms")
        if isinstance(sub_v, (int, float)) and not isinstance(sub_v, bool) and math.isfinite(sub_v):
            subtract_pack_gpu_ms.append(float(sub_v))

    # Resident reference cast timing comes from GPU_RESIDENT_REFERENCE diagnostics.
    gpu_ref_cast_ms = [
        float(row["gpu_ref_cast_ms"])
        for row in ref_rows
        if isinstance(row.get("frame"), int)
        and row["frame"] > warmup_cpis
        and row.get("gpu_ref_cast_ms") is not None
    ]
    # Fallback to GPU_RESIDENT_BATCH if map JSON didn't carry non-zero stage values.
    if not pack_gpu_ms:
        pack_gpu_ms = [
            float(row["gpu_pack_ms"])
            for row in batch_rows
            if isinstance(row.get("frame"), int)
            and row["frame"] > warmup_cpis
            and row.get("gpu_pack_ms") is not None
        ]
    if not subtract_pack_gpu_ms:
        subtract_pack_gpu_ms = [
            float(row["gpu_subtract_pack_ms"])
            for row in batch_rows
            if isinstance(row.get("frame"), int)
            and row["frame"] > warmup_cpis
            and row.get("gpu_subtract_pack_ms") is not None
        ]

    status_flags = [item["status_device_local"] for item in ready_lines]
    canonical_confirmed = (
        any("Qualified full-GPU canonical pipeline" in reason for reason in accel_reasons)
        if canonical_live
        else True
    )

    return {
        "ready_count": len(ready_lines),
        "status_device_local_values": status_flags,
        "status_device_local": bool(status_flags) and all(v == 1 for v in status_flags),
        "steady_gpu_executed": bool(steady_gpu_flags) and all(steady_gpu_flags),
        "canonical_pipeline_confirmed": canonical_confirmed,
        "steady_cpi_ms": steady_cpi_ms,
        "worker_envelope_ms": worker_envelope_ms,
        "gpu_ref_cast_ms": gpu_ref_cast_ms,
        "pack_gpu_ms": pack_gpu_ms,
        "subtract_pack_gpu_ms": subtract_pack_gpu_ms,
    }


def evaluate_preset(
    preset_name: str,
    observed: dict,
    *,
    preset_spec: dict,
    baseline: dict,
    max_regression_ratio: float,
    hard_max_cpi_ms: float,
) -> dict:
    """Fail-closed comparison of steady-state observations against baselines."""
    violations: list[str] = []
    if max_regression_ratio < 1.0 or not math.isfinite(max_regression_ratio):
        raise ValueError(f"invalid max_regression_ratio: {max_regression_ratio}")
    if hard_max_cpi_ms <= 0.0 or not math.isfinite(hard_max_cpi_ms):
        raise ValueError(f"invalid hard_max_cpi_ms: {hard_max_cpi_ms}")

    if observed.get("ready_count", 0) < 1:
        violations.append(f"{preset_name}: missing GPU_RESIDENT_READY diagnostic line")
    elif not observed.get("status_device_local"):
        violations.append(
            f"{preset_name}: status_device_local!=1 in GPU_RESIDENT_READY "
            f"(observed={observed.get('status_device_local_values')})"
        )

    if not observed.get("steady_gpu_executed"):
        violations.append(f"{preset_name}: steady-state frames did not execute strictly on vulkan-resident GPU")

    if preset_spec.get("canonical_live") and not observed.get("canonical_pipeline_confirmed"):
        violations.append(f"{preset_name}: canonical_live preset did not qualify full-GPU canonical pipeline")

    cpi_samples: list[float] = list(observed.get("steady_cpi_ms") or [])
    if len(cpi_samples) < MIN_STEADY_SAMPLES or not _finite_nonneg(cpi_samples):
        violations.append(
            f"{preset_name}: insufficient or invalid steady-state CPI samples "
            f"(count={len(cpi_samples)}, required>={MIN_STEADY_SAMPLES})"
        )
        cpi_p50 = math.nan
        cpi_p95 = math.nan
    else:
        cpi_p50 = float(statistics.median(cpi_samples))
        cpi_p95 = float(percentile(cpi_samples, 95.0))
        baseline_cpi_ms = float(baseline["baseline_cpi_ms"])
        allowed_cpi_ms = min(baseline_cpi_ms * max_regression_ratio, hard_max_cpi_ms)
        if cpi_p50 > hard_max_cpi_ms:
            violations.append(
                f"{preset_name}: steady-state p50 CPI {cpi_p50:.2f} ms breached hard real-time budget "
                f"{hard_max_cpi_ms:.2f} ms"
            )
        elif cpi_p50 > baseline_cpi_ms * max_regression_ratio:
            pct = ((cpi_p50 / baseline_cpi_ms) - 1.0) * 100.0
            violations.append(
                f"{preset_name}: steady-state p50 CPI {cpi_p50:.2f} ms regressed {pct:+.1f}% vs "
                f"baseline {baseline_cpi_ms:.2f} ms (limit {allowed_cpi_ms:.2f} ms, max +{(max_regression_ratio - 1.0) * 100.0:.0f}%)"
            )
        if cpi_p95 > hard_max_cpi_ms:
            violations.append(
                f"{preset_name}: steady-state p95 CPI {cpi_p95:.2f} ms breached hard real-time budget "
                f"{hard_max_cpi_ms:.2f} ms"
            )

    summary_metrics: dict[str, dict] = {
        "cpi_processing_ms": {
            "samples": [round(v, 3) for v in cpi_samples],
            "p50": round(cpi_p50, 3) if math.isfinite(cpi_p50) else None,
            "p95": round(cpi_p95, 3) if math.isfinite(cpi_p95) else None,
            "baseline_ms": baseline.get("baseline_cpi_ms"),
            "limit_ms": round(min(float(baseline["baseline_cpi_ms"]) * max_regression_ratio, hard_max_cpi_ms), 3),
            "ratio_to_baseline": round(cpi_p50 / float(baseline["baseline_cpi_ms"]), 4) if math.isfinite(cpi_p50) else None,
        }
    }

    # Check worker_envelope_ms if configured in baseline.
    env_samples: list[float] = list(observed.get("worker_envelope_ms") or [])
    if "baseline_worker_envelope_ms" in baseline:
        base_env = float(baseline["baseline_worker_envelope_ms"])
        limit_env = min(base_env * max_regression_ratio, hard_max_cpi_ms)
        if len(env_samples) < MIN_STEADY_SAMPLES or not _finite_nonneg(env_samples):
            violations.append(
                f"{preset_name}: insufficient or invalid worker_envelope_ms samples (count={len(env_samples)})"
            )
            env_p50 = env_p95 = math.nan
        else:
            env_p50 = float(statistics.median(env_samples))
            env_p95 = float(percentile(env_samples, 95.0))
            if env_p50 > hard_max_cpi_ms:
                violations.append(
                    f"{preset_name}: worker_envelope_ms p50 {env_p50:.2f} ms exceeded hard limit {hard_max_cpi_ms:.2f} ms"
                )
            elif env_p50 > base_env * max_regression_ratio:
                violations.append(
                    f"{preset_name}: worker_envelope_ms p50 {env_p50:.2f} ms exceeded regression limit "
                    f"{limit_env:.2f} ms (baseline {base_env:.2f} ms)"
                )
        summary_metrics["worker_envelope_ms"] = {
            "samples": [round(v, 3) for v in env_samples],
            "p50": round(env_p50, 3) if math.isfinite(env_p50) else None,
            "p95": round(env_p95, 3) if math.isfinite(env_p95) else None,
            "baseline_ms": base_env,
            "limit_ms": round(limit_env, 3),
        }

    # Individual GPU stage checks (non-canonical preset exercises gpu_ref_cast_ms,
    # pack_gpu_ms, and subtract_pack_gpu_ms directly).
    if preset_spec.get("require_stage_timings"):
        for stage_key, baseline_key in (
            ("gpu_ref_cast_ms", "baseline_gpu_ref_cast_ms"),
            ("pack_gpu_ms", "baseline_pack_gpu_ms"),
            ("subtract_pack_gpu_ms", "baseline_subtract_pack_gpu_ms"),
        ):
            stage_samples: list[float] = list(observed.get(stage_key) or [])
            base_stage = float(baseline[baseline_key])
            limit_stage = min(base_stage * max_regression_ratio, hard_max_cpi_ms)
            if len(stage_samples) < MIN_STEADY_SAMPLES or not _finite_nonneg(stage_samples):
                violations.append(
                    f"{preset_name}: missing or invalid {stage_key} stage samples "
                    f"(count={len(stage_samples)}, required>={MIN_STEADY_SAMPLES})"
                )
                stage_p50 = stage_p95 = math.nan
            else:
                stage_p50 = float(statistics.median(stage_samples))
                stage_p95 = float(percentile(stage_samples, 95.0))
                if stage_p50 > hard_max_cpi_ms:
                    violations.append(
                        f"{preset_name}: {stage_key} p50 {stage_p50:.3f} ms exceeded hard limit {hard_max_cpi_ms:.2f} ms"
                    )
                elif stage_p50 > base_stage * max_regression_ratio:
                    violations.append(
                        f"{preset_name}: {stage_key} p50 {stage_p50:.3f} ms regressed vs "
                        f"baseline {base_stage:.3f} ms (limit {limit_stage:.3f} ms)"
                    )
            summary_metrics[stage_key] = {
                "samples": [round(v, 4) for v in stage_samples],
                "p50": round(stage_p50, 4) if math.isfinite(stage_p50) else None,
                "p95": round(stage_p95, 4) if math.isfinite(stage_p95) else None,
                "baseline_ms": base_stage,
                "limit_ms": round(limit_stage, 4),
            }

    return {
        "preset": preset_name,
        "passed": len(violations) == 0,
        "statusDeviceLocal": bool(observed.get("status_device_local")),
        "statusDeviceLocalValues": observed.get("status_device_local_values", []),
        "steadyGpuExecuted": bool(observed.get("steady_gpu_executed")),
        "canonicalPipelineConfirmed": bool(observed.get("canonical_pipeline_confirmed")),
        "metrics": summary_metrics,
        "violations": violations,
    }


def build_preset_config(
    replay_mod,
    preset_spec: dict,
    recording: Path,
    status_port: int,
    sink_ports: dict[str, int],
) -> dict:
    """Build exact blah2 replay configuration for a performance gate preset."""
    sample_rate = int(preset_spec["sample_rate_hz"])
    cpi_s = float(preset_spec["cpi_seconds"])
    canonical_live = bool(preset_spec["canonical_live"])
    unpaced = bool(preset_spec["unpaced"])

    cfg = replay_mod.config("Usrp", 2, recording, status_port, sink_ports, loop=True, temporal_lane=False)
    cfg["capture"]["fs"] = sample_rate
    cfg["capture"]["replay"]["format"] = "blah2"
    if unpaced:
        cfg["capture"]["replay"]["qualification"] = {
            "enabled": True,
            "confirmation": "offline-physical-gpu-qualification-v1",
        }
    cfg["process"]["data"]["cpi"] = cpi_s
    cfg["process"]["performance"]["acceleration"] = "gpu-resident"
    if canonical_live:
        cfg["process"]["clutter"].update(enable=True, delayMin=-4, delayMax=127)
        cfg["process"]["ambiguity"].update(delayMin=-4, delayMax=127, dopplerMin=-200, dopplerMax=200)
        cfg["process"]["detection"].update(
            enable=True,
            pfa=1e-5,
            nGuard=2,
            nTrain=6,
            minDelay=5,
            minDoppler=15,
            nCentroid=6,
            integration_cpis=1,
            integration_motion_bins=0,
            track_before_detect={"enable": True, "max_cpis": 8, "motion_bins": 1},
        )
        cfg["process"]["tracker"].update(
            enable=True,
            gpu_capacity=4096,
            delete=8,
            initiate={
                "M": 2,
                "N": 9,
                "maxAcc": 10,
                "min_snr_db": 5,
                "acceleration_model": "hypothesis_bank",
                "stationary_clutter": {"enable": False},
            },
        )
    else:
        cfg["process"]["clutter"].update(enable=True, delayMin=-4, delayMax=63)
        cfg["process"]["ambiguity"].update(delayMin=-4, delayMax=127, dopplerMin=-200, dopplerMax=200)
        cfg["process"]["detection"].update(
            enable=True,
            pfa=1e-5,
            nGuard=2,
            nTrain=6,
            minDelay=1,
            minDoppler=1,
            nCentroid=1,
            integration_cpis=1,
            integration_motion_bins=0,
        )
        cfg["process"]["tracker"].update(enable=False)
    return cfg


def _select_device(report: dict, device_class: str, selector: str | None = None) -> dict:
    assert report.get("version") == 1 and report.get("available") is True, report
    devices = report.get("devices")
    assert isinstance(devices, list) and devices, "no physical GPU discovered"
    candidates = [
        d for d in devices
        if type(d.get("shaderFloat64")) is bool
        and d["shaderFloat64"] == (device_class == "fp64")
        and isinstance(d.get("id"), str) and d["id"]
        and isinstance(d.get("name"), str) and d["name"]
        and (not selector or d["id"] == selector)
    ]
    assert candidates, f"required {device_class} physical device unavailable (selector={selector!r})"
    return sorted(candidates, key=lambda d: d["id"])[0]


def run_preset(
    binary: Path,
    device: dict,
    preset_name: str,
    preset_spec: dict,
    baseline: dict,
    *,
    warmup_cpis: int,
    max_regression_ratio: float,
    hard_max_cpi_ms: float,
    cache_env: dict[str, str],
) -> dict:
    """Execute one bounded synthetic GPU replay preset and evaluate its timings."""
    replay_mod = _load_module("perf_gate_replay", "test/recording/processor_replay_test.py")
    artifacts_mod = _load_module("perf_gate_artifacts", "script/gpu_artifact_binding.py")

    frames = int(preset_spec["frames"])
    # Write two extra CPIs so measured frames never cross the loop-reset boundary.
    recording_frames = frames + 2
    sample_rate = int(preset_spec["sample_rate_hz"])
    cpi_s = float(preset_spec["cpi_seconds"])
    frame_samples = int(round(sample_rate * cpi_s))

    started = time.monotonic()
    with tempfile.TemporaryDirectory(prefix=f"vectorwarp-gpu-perf-{preset_name}-") as temporary:
        root = Path(temporary)
        recording = root / f"{preset_name}.blah2iq"
        replay_mod.write_blah2iq(
            recording, 2, sample_rate, 204640000, frames=recording_frames, frame_samples=frame_samples
        )
        replay_mod.write_portable_lineage(
            recording, 2, sample_rate, 204640000, recording_frames * frame_samples
        )

        status, sinks = replay_mod.StatusServer(), replay_mod.SinkGroup()
        process = artifact_channel = None
        log_path = root / "processor.log"
        log = log_path.open("w+", encoding="utf-8")
        try:
            status.start()
            sinks.start()
            config = build_preset_config(replay_mod, preset_spec, recording, status.port, sinks.ports())
            cfg_path = root / "config.json"
            base_env = {
                **os.environ,
                **cache_env,
                "BLAH2_GPU_DEVICE": device["id"],
                "BLAH2_GPU_CLUTTER_PROFILE_FRAMES": str(frames + 6),
                "VECTORWARP_FFTW_PLAN": "estimate",
                "OPENBLAS_NUM_THREADS": "1",
                "OMP_NUM_THREADS": "1",
            }
            use_receipt_channel = platform.system() == "Linux"
            binding = artifacts_mod.prepare(binary, True)
            if use_receipt_channel:
                artifact_channel = artifacts_mod.ReceiptChannel(binding, config, base_env)
                launch_env = artifact_channel.environment
                pass_fds = artifact_channel.pass_fds
            else:
                launch_env = base_env
                pass_fds = ()
            cfg_path.write_text(json.dumps(config), encoding="utf-8")
            artifacts_mod.verify_files(binding)

            process = subprocess.Popen(
                [str(binary), "-c", str(cfg_path)],
                cwd=root,
                env=launch_env,
                pass_fds=pass_fds,
                stdout=log,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )
            if artifact_channel is not None:
                artifact_channel.launched()

            def completed() -> bool:
                if process.poll() is not None:
                    return True
                try:
                    rows = [
                        r for r in replay_mod.json_values(sinks.payloads["timing"], "timing")
                        if r.get("cycleEvidenceOnly") is not True
                    ]
                    return len(rows) >= frames
                except (ValueError, AssertionError):
                    return False

            finished_in_time = replay_mod.wait_for(completed, time.monotonic() + 90.0)
            exited_early = process.poll() is not None
            forced = replay_mod.stop_process(process)
            drained = sinks.wait_drained(timeout=2)
            log.seek(0)
            output = log.read()
            artifact_error = None
            if artifact_channel is not None:
                try:
                    artifact_receipt = artifacts_mod.validate(
                        binding, artifact_channel.finish(), process.pid, require_worker=True
                    )
                except Exception as exc:
                    artifact_receipt = {"passed": False}
                    artifact_error = str(exc)
            else:
                try:
                    artifacts_mod.verify_files(binding)
                    artifact_receipt = {"passed": True}
                except Exception as exc:
                    artifact_receipt = {"passed": False}
                    artifact_error = str(exc)
            timings = [
                r for r in replay_mod.json_values(sinks.payloads["timing"], "timing")
                if r.get("cycleEvidenceOnly") is not True
            ] if sinks.payloads["timing"] else []
            maps = (
                replay_mod.json_values(sinks.payloads["map"], "map")
                if sinks.payloads["map"]
                else []
            )

            observed = extract_steady_observations(
                timings,
                maps,
                output,
                warmup_cpis=warmup_cpis,
                canonical_live=bool(preset_spec["canonical_live"]),
            )
            result = evaluate_preset(
                preset_name,
                observed,
                preset_spec=preset_spec,
                baseline=baseline,
                max_regression_ratio=max_regression_ratio,
                hard_max_cpi_ms=hard_max_cpi_ms,
            )
            if not finished_in_time:
                result["violations"].append(f"{preset_name}: bounded GPU replay timed out")
                result["passed"] = False
            if exited_early or forced or process.returncode != 0:
                result["violations"].append(
                    f"{preset_name}: processor exited abnormally (early={exited_early}, forced={forced}, rc={process.returncode})"
                )
                result["passed"] = False
            if not drained:
                result["violations"].append(f"{preset_name}: sinks did not drain cleanly")
                result["passed"] = False
            if "Setting up device" in output:
                result["violations"].append(f"{preset_name}: offline replay attempted live SDR setup")
                result["passed"] = False
            if not artifact_receipt.get("passed"):
                detail = f": {artifact_error}" if artifact_error else ""
                result["violations"].append(f"{preset_name}: GPU artifact receipt validation failed{detail}")
                result["passed"] = False

            result["wallSeconds"] = round(time.monotonic() - started, 3)
            result["observedFrames"] = len(timings)
            if not result["passed"]:
                result["logTail"] = output[-2500:]
            return result
        finally:
            if process is not None:
                replay_mod.stop_process(process)
            if artifact_channel is not None:
                artifact_channel.close()
            sinks.close()
            status.close()
            log.close()


def _digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--device-class", choices=("fp32", "fp64"), required=True)
    parser.add_argument("--device", default=os.environ.get("VECTORWARP_QUALIFICATION_GPU_DEVICE"))
    parser.add_argument("--source-sha", required=True)
    parser.add_argument("--baselines", type=Path, default=DEFAULT_BASELINES)
    parser.add_argument("--receipt", type=Path, required=True)
    args = parser.parse_args(argv)

    assert re.fullmatch(r"[0-9a-f]{40}", args.source_sha), "exact 40-char lowercase source SHA required"
    head_sha = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    assert head_sha == args.source_sha, f"HEAD {head_sha} != --source-sha {args.source_sha}"

    baselines_doc = json.loads(args.baselines.read_text(encoding="utf-8"))
    assert baselines_doc.get("schema") == BASELINE_SCHEMA, baselines_doc.get("schema")
    max_regression_ratio = float(baselines_doc["max_regression_ratio"])
    hard_max_cpi_ms = float(baselines_doc["hard_max_cpi_ms"])
    warmup_cpis = int(baselines_doc["warmup_cpis"])
    device_baselines = baselines_doc["device_classes"][args.device_class]["presets"]
    preset_specs = baselines_doc["presets"]

    binary = args.binary.resolve(strict=True)
    worker = binary.with_name("blah2-gpu-worker")
    report = json.loads(subprocess.check_output([str(worker), "--driver-status"], timeout=30))
    device = _select_device(report, args.device_class, args.device)

    total_started = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="vectorwarp-gpu-perf-cache-") as tmp_cache:
        vk_cache = (
            Path(os.environ["VECTORWARP_VULKAN_CACHE_DIR"])
            if os.environ.get("VECTORWARP_VULKAN_CACHE_DIR")
            else (Path(tmp_cache) / "vulkan")
        )
        mesa_cache = (
            Path(os.environ["MESA_SHADER_CACHE_DIR"])
            if os.environ.get("MESA_SHADER_CACHE_DIR")
            else (Path(tmp_cache) / "mesa")
        )
        vk_cache.mkdir(parents=True, exist_ok=True, mode=0o700)
        mesa_cache.mkdir(parents=True, exist_ok=True, mode=0o700)
        cache_env = {
            "VECTORWARP_VULKAN_CACHE_DIR": str(vk_cache),
            "MESA_SHADER_CACHE_DIR": str(mesa_cache),
        }

        preset_results = []
        for preset_name, preset_spec in preset_specs.items():
            preset_results.append(
                run_preset(
                    binary,
                    device,
                    preset_name,
                    preset_spec,
                    device_baselines[preset_name],
                    warmup_cpis=warmup_cpis,
                    max_regression_ratio=max_regression_ratio,
                    hard_max_cpi_ms=hard_max_cpi_ms,
                    cache_env=cache_env,
                )
            )

    all_passed = all(item["passed"] for item in preset_results)
    all_device_local = all(item["statusDeviceLocal"] for item in preset_results)
    receipt = {
        "schema": RECEIPT_SCHEMA,
        "passed": all_passed,
        "statusDeviceLocal": all_device_local,
        "sourceSha": args.source_sha,
        "system": platform.system(),
        "deviceClass": args.device_class,
        "device": device,
        "baselinesSha256": _digest(args.baselines),
        "policy": {
            "maxRegressionRatio": max_regression_ratio,
            "hardMaxCpiMs": hard_max_cpi_ms,
            "warmupCpis": warmup_cpis,
        },
        "wallSeconds": round(time.monotonic() - total_started, 3),
        "presets": preset_results,
    }
    args.receipt.parent.mkdir(parents=True, exist_ok=True)
    args.receipt.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    for item in preset_results:
        cpi = item["metrics"]["cpi_processing_ms"]
        tag = "PASS" if item["passed"] else "FAIL"
        stage_bits = []
        for key in ("gpu_ref_cast_ms", "pack_gpu_ms", "subtract_pack_gpu_ms"):
            if key in item["metrics"] and item["metrics"][key]["p50"] is not None:
                stage_bits.append(f"{key}={item['metrics'][key]['p50']:.3f}ms")
        extra = (" " + " ".join(stage_bits)) if stage_bits else ""
        print(
            f"[{tag}] {item['preset']}: p50={cpi['p50']}ms p95={cpi['p95']}ms "
            f"(limit={cpi['limit_ms']}ms) status_device_local={int(item['statusDeviceLocal'])} "
            f"wall={item['wallSeconds']}s{extra}"
        )
    if not all_passed:
        for item in preset_results:
            for violation in item["violations"]:
                print(f"GPU PERF GATE VIOLATION: {violation}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
