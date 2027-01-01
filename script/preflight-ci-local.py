#!/usr/bin/env python3
"""One-command fast local CI preflight for workflows, scripts, packaging, and docs.

Runs YAML/SHA/bash-n workflow verification, repository budget, citation checks,
and core offline contract suites locally in parallel (~5s) so syntax, pin, or
matrix mistakes are caught before pushing or opening a PR.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import os
from pathlib import Path
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]

CORE_CHECKS: tuple[tuple[str, tuple[str, ...]], ...] = (
    ("repository-budget", (sys.executable, "script/check_repository_budget.py")),
    ("release-citation", (sys.executable, "script/verify-release-citation.py")),
    ("release-citation-tests", (sys.executable, "test/script/test_release_citation.py", "-v")),
    ("gpu-heap-placement", (sys.executable, "test/script/test_gpu_heap_placement_contract.py", "-v")),
    ("gpu-perf-gate-unit", (sys.executable, "test/script/test_gpu_perf_regression_gate.py", "-v")),
    ("ci-workflows", (sys.executable, "test/packaging/test_ci_workflows.py", "-v")),
    ("release-matrix", (sys.executable, "test/packaging/test_release_matrix.py", "-v")),
    ("artifact-plan", (sys.executable, "test/packaging/test_artifact_plan.py", "-v")),
    ("release-ci", (sys.executable, "test/packaging/test_release_ci.py", "-v")),
    ("ci-input-hashes", (sys.executable, "test/script/test_ci_input_hashes.py", "-v")),
    ("release-readiness", (sys.executable, "test/script/test_release_readiness.py", "-v")),
    ("watch-release-runs", (sys.executable, "test/script/test_watch_release_runs.py", "-v")),
    ("doc-accuracy", (sys.executable, "-m", "unittest", "discover", "-s", "test/script", "-p", "test_doc_accuracy_contract.py")),
    ("repository-budget-tests", (sys.executable, "test/script/test_repository_budget.py", "-v")),
    ("receiver-workflow", (sys.executable, "test/packaging/test_receiver_workflow.py", "-v")),
    ("sdrplay-distribution", (sys.executable, "test/packaging/test_sdrplay_distribution.py", "-v")),
    ("standalone-trigger", (sys.executable, "test/macos/standalone_release_trigger_test.py", "-v")),
    ("standalone-isolation", (sys.executable, "test/macos/standalone_isolation_test.py", "-v")),
    ("homebrew-publish", (sys.executable, "test/macos/homebrew_publish_test.py", "-v")),
    ("release-agent", (sys.executable, "test/macos/release_agent_test.py", "-v")),
)


def _shell_syntax_check(root: Path) -> tuple[str, int, float, str]:
    started = time.monotonic()
    scripts = sorted((root / "script").glob("*.sh"))
    errors: list[str] = []
    for path in scripts:
        proc = subprocess.run(["bash", "-n", str(path)], capture_output=True, text=True)
        if proc.returncode != 0:
            errors.append(f"{path.relative_to(root)}: {proc.stderr.strip()}")
    elapsed = time.monotonic() - started
    if errors:
        return "shell-syntax", 1, elapsed, "\n".join(errors)
    return "shell-syntax", 0, elapsed, f"checked {len(scripts)} shell scripts"


def _run_check(name: str, cmd: tuple[str, ...], root: Path, env: dict[str, str]) -> tuple[str, int, float, str]:
    started = time.monotonic()
    proc = subprocess.run(cmd, cwd=root, env=env, capture_output=True, text=True)
    elapsed = time.monotonic() - started
    combined = (proc.stdout + ("\n" if proc.stdout and proc.stderr else "") + proc.stderr).strip()
    return name, proc.returncode, elapsed, combined


def _canonical_darwin_tmpdir(raw: str | None, fallback: Path = Path("/private/tmp")) -> str | None:
    candidate = (raw or "").strip()
    if candidate:
        try:
            resolved = Path(candidate).resolve(strict=True)
            if resolved.is_dir() and os.access(resolved, os.W_OK | os.X_OK):
                return str(resolved)
        except (OSError, RuntimeError):
            pass
    try:
        resolved_fallback = fallback.resolve(strict=True)
        if resolved_fallback.is_dir() and os.access(resolved_fallback, os.W_OK | os.X_OK):
            return str(resolved_fallback)
    except (OSError, RuntimeError):
        pass
    return None


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--jobs", type=int, default=min(6, max(2, os.cpu_count() or 2)))
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    root = args.root.resolve()

    env = dict(os.environ)
    if sys.platform == "darwin":
        canonical_tmp = _canonical_darwin_tmpdir(env.get("TMPDIR"))
        if canonical_tmp:
            env["TMPDIR"] = canonical_tmp

    started = time.monotonic()
    results: list[tuple[str, int, float, str]] = []
    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futures = [pool.submit(_shell_syntax_check, root)]
        for name, cmd in CORE_CHECKS:
            futures.append(pool.submit(_run_check, name, cmd, root, env))
        for fut in as_completed(futures):
            results.append(fut.result())

    results.sort(key=lambda item: item[0])
    failed = [item for item in results if item[1] != 0]
    for name, rc, elapsed, _ in results:
        tag = "PASS" if rc == 0 else "FAIL"
        print(f"  [{tag}] {name:<26} {elapsed:5.2f}s")
    total = time.monotonic() - started
    print(f"\nPreflight finished in {total:.2f}s ({len(results) - len(failed)}/{len(results)} passed).")
    if failed:
        for name, rc, _, output in failed:
            print(f"\n=== FAILURE: {name} (exit {rc}) ===", file=sys.stderr)
            print(output, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
