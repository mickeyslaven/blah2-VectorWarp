#!/usr/bin/env python3
"""Consolidated, rate-limit-safe GitHub Actions release poller.

Replaces concurrent ``gh run watch`` loops with a single batched REST query per
poll interval (``repos/<repo>/actions/runs?head_sha=<sha>&per_page=100``),
inspecting ``X-RateLimit-Remaining`` / ``X-RateLimit-Reset`` headers and
automatically backing off before hitting GitHub's hourly REST quota.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import time
from typing import Callable

DEFAULT_REPO = "mickeyslaven/blah2-VectorWarp"
DEFAULT_WORKFLOWS = (
    "ci.yml",
    "macos.yml",
    "homebrew.yml",
    "kraken-bundled.yml",
    "gpu-qualification.yml",
    "macos-standalone.yml",
    "release-packages.yml",
)
SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
FAILURE_CONCLUSIONS = frozenset({"failure", "cancelled", "timed_out", "action_required", "startup_failure"})


def parse_gh_api_include(raw: str) -> tuple[dict[str, str], dict]:
    """Parse ``gh api --include`` output into (lowercase_headers, json_body)."""
    sep = "\r\n\r\n" if "\r\n\r\n" in raw else "\n\n"
    if sep not in raw:
        raise ValueError("gh api --include output did not contain header/body separator")
    head, body = raw.split(sep, 1)
    # Handle 100-Continue or proxy headers by taking the last HTTP header block before JSON.
    while not body.lstrip().startswith(("{", "[")) and sep in body:
        head, body = body.split(sep, 1)
    headers: dict[str, str] = {}
    for line in head.splitlines():
        if ":" in line:
            key, value = line.split(":", 1)
            headers[key.strip().lower()] = value.strip()
    return headers, json.loads(body)


def extract_rate_limit(headers: dict[str, str]) -> dict[str, int | None]:
    def _int(name: str) -> int | None:
        raw = headers.get(name)
        if raw is None:
            return None
        try:
            return int(raw)
        except ValueError:
            return None

    return {
        "limit": _int("x-ratelimit-limit"),
        "remaining": _int("x-ratelimit-remaining"),
        "reset": _int("x-ratelimit-reset"),
    }


def compute_poll_delay(
    base_interval: int,
    rate_limit: dict[str, int | None],
    *,
    now: float | None = None,
    low_threshold: int = 200,
    critical_threshold: int = 50,
    max_sleep: int = 900,
) -> tuple[int, str | None]:
    """Return (sleep_seconds, optional_backoff_reason) respecting GitHub quota."""
    interval = max(15, int(base_interval))
    remaining = rate_limit.get("remaining")
    reset = rate_limit.get("reset")
    if remaining is None:
        return interval, None
    current = time.time() if now is None else now
    if remaining <= critical_threshold:
        if reset is not None and reset > current:
            wait = min(max_sleep, max(interval, int(reset - current) + 5))
        else:
            wait = min(max_sleep, max(interval * 4, 300))
        return wait, f"critical GitHub REST quota remaining={remaining}; backing off {wait}s"
    if remaining <= low_threshold:
        wait = min(max_sleep, max(interval * 2, 120))
        return wait, f"low GitHub REST quota remaining={remaining}; backing off {wait}s"
    return interval, None


def summarize_workflows(
    runs: list[dict],
    workflows: tuple[str, ...],
    *,
    branch: str | None = None,
) -> dict[str, dict]:
    """Select the newest matching run for each requested workflow."""
    latest: dict[str, dict] = {}
    wanted = {f".github/workflows/{wf}": wf for wf in workflows}
    for run in runs:
        wf = wanted.get(run.get("path", ""))
        if wf is None:
            continue
        if branch and run.get("head_branch") != branch:
            continue
        existing = latest.get(wf)
        if existing is None or int(run.get("id", 0)) > int(existing.get("id", 0)):
            latest[wf] = run
    summary: dict[str, dict] = {}
    for wf in workflows:
        run = latest.get(wf)
        if run is None:
            summary[wf] = {
                "workflow": wf,
                "status": "missing",
                "conclusion": "-",
                "run_id": None,
                "event": "-",
                "updated_at": "-",
            }
        else:
            summary[wf] = {
                "workflow": wf,
                "status": run.get("status") or "unknown",
                "conclusion": run.get("conclusion") or "-",
                "run_id": run.get("id"),
                "event": run.get("event") or "-",
                "updated_at": run.get("updated_at") or "-",
            }
    return summary


def evaluate_state(summary: dict[str, dict]) -> str:
    """Return 'success', 'failed', or 'pending' for the workflow summary."""
    failed = [
        wf for wf, info in summary.items()
        if info["status"] == "completed" and info["conclusion"] != "success"
    ]
    if failed:
        return "failed"
    if all(info["status"] == "completed" and info["conclusion"] == "success" for info in summary.values()):
        return "success"
    return "pending"


def format_table(summary: dict[str, dict], rate_limit: dict[str, int | None]) -> str:
    header = f"{'WORKFLOW':<28} {'STATUS':<12} {'CONCLUSION':<12} {'RUN_ID':<13} {'EVENT':<18} {'UPDATED'}"
    lines = [header, "-" * len(header)]
    for wf, info in summary.items():
        rid = str(info["run_id"]) if info["run_id"] is not None else "-"
        lines.append(
            f"{wf:<28} {info['status']:<12} {info['conclusion']:<12} {rid:<13} {info['event']:<18} {info['updated_at']}"
        )
    rem = rate_limit.get("remaining")
    lim = rate_limit.get("limit")
    if rem is not None:
        lines.append(f"GitHub REST API rate limit: {rem}/{lim if lim is not None else '?'} remaining")
    return "\n".join(lines)


def fetch_runs(repo: str, sha: str) -> tuple[dict[str, str], dict]:
    raw = subprocess.check_output(
        ["gh", "api", "--include", f"repos/{repo}/actions/runs?head_sha={sha}&per_page=100"],
        text=True,
        timeout=30,
    )
    return parse_gh_api_include(raw)


def watch(
    *,
    repo: str,
    sha: str,
    workflows: tuple[str, ...],
    branch: str | None = None,
    interval: int = 45,
    timeout: int = 7200,
    once: bool = False,
    as_json: bool = False,
    fetcher: Callable[[str, str], tuple[dict[str, str], dict]] = fetch_runs,
    sleeper: Callable[[float], None] = time.sleep,
    clock: Callable[[], float] = time.monotonic,
) -> int:
    if not SHA40_RE.fullmatch(sha):
        raise ValueError(f"commit SHA must be a 40-character lowercase hex string: {sha!r}")
    deadline = clock() + max(1, timeout)
    while True:
        headers, payload = fetcher(repo, sha)
        rate_limit = extract_rate_limit(headers)
        runs = payload.get("workflow_runs", [])
        summary = summarize_workflows(runs, workflows, branch=branch)
        state = evaluate_state(summary)
        if as_json:
            print(json.dumps({"sha": sha, "branch": branch, "state": state, "rateLimit": rate_limit, "workflows": summary}, indent=2, sort_keys=True), flush=True)
        else:
            print(f"\n[{time.strftime('%H:%M:%S')}] {repo} @ {sha[:12]} (state={state})", flush=True)
            print(format_table(summary, rate_limit), flush=True)
        if state == "success":
            return 0
        if state == "failed":
            return 1
        if once:
            return 2
        if clock() >= deadline:
            print(f"watch-release-runs: timed out after {timeout}s waiting for {sha[:12]}", file=sys.stderr)
            return 2
        delay, reason = compute_poll_delay(interval, rate_limit)
        if reason:
            print(f"watch-release-runs: {reason}", file=sys.stderr, flush=True)
        sleeper(min(delay, max(1, int(deadline - clock()))))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", default=DEFAULT_REPO)
    parser.add_argument("--sha", required=True, help="40-char commit SHA to monitor")
    parser.add_argument("--branch", default="main", help="Branch filter (use '' for any branch)")
    parser.add_argument("--workflows", nargs="+", default=list(DEFAULT_WORKFLOWS))
    parser.add_argument("--interval", type=int, default=45, help="Poll interval in seconds (min 15)")
    parser.add_argument("--timeout", type=int, default=7200, help="Overall timeout in seconds")
    parser.add_argument("--once", action="store_true", help="Print one snapshot and exit")
    parser.add_argument("--json", action="store_true", dest="as_json")
    args = parser.parse_args(argv)
    try:
        return watch(
            repo=args.repo,
            sha=args.sha.strip().lower(),
            workflows=tuple(args.workflows),
            branch=args.branch or None,
            interval=args.interval,
            timeout=args.timeout,
            once=args.once,
            as_json=args.as_json,
        )
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"watch-release-runs: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
