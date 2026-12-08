#!/usr/bin/env python3
"""Tag-Last release readiness guardrail.

Refuses tagging or publishing a vMAJOR.MINOR.PATCH release until every local
pin (CITATION.cff, README DOI, Homebrew version), every required main-branch
workflow (CI, macOS, Homebrew, Kraken, macOS standalone, GPU qualification,
and Linux release-packages candidate), and any supplied live soak receipt are
verified green for the exact pinned commit SHA.
"""
from __future__ import annotations

import argparse
import importlib.util
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
REPOSITORY = "mickeyslaven/blah2-VectorWarp"
VERSION_RE = re.compile(r"^[0-9]+\.[0-9]+\.[0-9]+$")
SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
HOMEBREW_VERSION_RE = re.compile(r"^\s*HOMEBREW_VERSION:\s*([0-9]+\.[0-9]+\.[0-9]+)\s*$", re.MULTILINE)

REQUIRED_MAIN_WORKFLOWS = (
    "ci.yml",
    "macos.yml",
    "homebrew.yml",
    "kraken-bundled.yml",
    "macos-standalone.yml",
    "gpu-qualification.yml",
    "release-packages.yml",
)


def _load_module(name: str, rel_path: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel_path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def normalize_version(raw: str) -> tuple[str, str]:
    value = raw.strip()
    version = value[1:] if value.startswith("v") else value
    if not VERSION_RE.fullmatch(version):
        raise ValueError(f"release version must be MAJOR.MINOR.PATCH (or vMAJOR.MINOR.PATCH), got {raw!r}")
    return version, f"v{version}"


def check_homebrew_version_pins(version: str, root: Path = ROOT) -> list[str]:
    workflow_path = root / ".github/workflows/homebrew.yml"
    if not workflow_path.is_file():
        raise ValueError(f"missing {workflow_path}")
    matches = HOMEBREW_VERSION_RE.findall(workflow_path.read_text(encoding="utf-8"))
    if not matches:
        raise ValueError("homebrew.yml does not declare HOMEBREW_VERSION pins")
    mismatched = [found for found in matches if found != version]
    if mismatched:
        raise ValueError(
            f"homebrew.yml HOMEBREW_VERSION pins {matches} do not match target release {version}"
        )
    return matches


def check_git_state(
    root: Path,
    tag: str,
    source_sha: str | None,
    *,
    allow_dirty: bool = False,
    check_remote: bool = True,
) -> dict:
    if not allow_dirty:
        status = subprocess.check_output(
            ["git", "status", "--porcelain", "--untracked-files=normal"],
            cwd=root,
            text=True,
        ).strip()
        if status:
            raise ValueError("working tree is dirty; commit or clean changes before tagging a release")

    head_sha = subprocess.check_output(
        ["git", "rev-parse", "HEAD^{commit}"],
        cwd=root,
        text=True,
    ).strip().lower()
    target_sha = head_sha if not source_sha else source_sha.strip().lower()
    if not SHA40_RE.fullmatch(target_sha):
        raise ValueError(f"invalid source commit SHA: {target_sha!r}")
    if target_sha != head_sha:
        raise ValueError(f"HEAD ({head_sha}) does not match target source commit ({target_sha})")

    local_tag = subprocess.run(
        ["git", "show-ref", "--verify", "--quiet", f"refs/tags/{tag}"],
        cwd=root,
    )
    if local_tag.returncode == 0:
        raise ValueError(f"immutable tag {tag} already exists locally; refusing to reuse or overwrite a burned tag")

    origin_main = None
    if check_remote:
        remote_main = subprocess.check_output(
            ["git", "ls-remote", "origin", "refs/heads/main"],
            cwd=root,
            text=True,
            timeout=30,
        ).strip()
        if not remote_main:
            raise ValueError("unable to resolve origin/main")
        origin_main = remote_main.split()[0].lower()
        if origin_main != target_sha:
            raise ValueError(
                f"target commit {target_sha} is not current origin/main ({origin_main}); "
                "merge and qualify on main first"
            )
        remote_tag = subprocess.check_output(
            ["git", "ls-remote", "origin", f"refs/tags/{tag}"],
            cwd=root,
            text=True,
            timeout=30,
        ).strip()
        if remote_tag:
            raise ValueError(
                f"immutable tag {tag} already exists on origin ({remote_tag.split()[0]}); "
                "never overwrite or burn an existing version tag"
            )

    return {"sourceCommit": target_sha, "originMain": origin_main, "tag": tag}


def check_workflows(
    source_sha: str,
    *,
    candidate_run_id: str | None = None,
    workflows: tuple[str, ...] = REQUIRED_MAIN_WORKFLOWS,
    root: Path = ROOT,
    collector=None,
) -> dict:
    if collector is None:
        ci_gate = _load_module("verify_release_ci", "script/verify-release-ci.py")
        collector = ci_gate.collect
    receipt = collector(source_sha, workflows=workflows, branch="main")
    by_workflow = {item["workflow"]: item for item in receipt["workflows"]}
    pkg_run = by_workflow.get("release-packages.yml")
    if candidate_run_id:
        if not re.fullmatch(r"[1-9][0-9]*", candidate_run_id):
            raise ValueError(f"invalid candidate_run_id: {candidate_run_id!r}")
        if pkg_run is None or str(pkg_run["runId"]) != candidate_run_id:
            actual = None if pkg_run is None else pkg_run["runId"]
            raise ValueError(
                f"supplied candidate_run_id ({candidate_run_id}) does not match latest green "
                f"main release-packages.yml run ({actual})"
            )
    return receipt


def check_soak_receipt(
    soak_path: Path,
    source_sha: str,
    version: str,
    candidate_run: dict,
    root: Path = ROOT,
) -> dict:
    soak_gate = _load_module("verify_release_soak", "script/verify-release-soak.py")
    envelope = json.loads(soak_path.read_text(encoding="utf-8"))
    run_info = {"id": str(candidate_run["runId"]), "attempt": candidate_run["runAttempt"]}
    binding = soak_gate.receipt(envelope, run_info, source_sha, version)
    return {
        "verified": True,
        "candidateRunId": str(candidate_run["runId"]),
        "candidateRunAttempt": candidate_run["runAttempt"],
        "nodes": sorted(binding["nodes"]),
    }


def evaluate_readiness(
    version_arg: str,
    *,
    root: Path = ROOT,
    source_sha: str | None = None,
    candidate_run_id: str | None = None,
    soak_receipt_path: Path | None = None,
    allow_dirty: bool = False,
    local_only: bool = False,
    check_remote: bool = True,
    collector=None,
) -> dict:
    """Run all Tag-Last readiness checks and return a structured provenance report."""
    version, tag = normalize_version(version_arg)
    git_state = check_git_state(
        root, tag, source_sha, allow_dirty=allow_dirty, check_remote=(check_remote and not local_only)
    )
    commit = git_state["sourceCommit"]

    citation_mod = _load_module("verify_release_citation", "script/verify-release-citation.py")
    citation = citation_mod.validate_citation(root / "CITATION.cff", root / "README.md", expected_tag=tag)
    homebrew_pins = check_homebrew_version_pins(version, root=root)

    hasher = _load_module("compute_ci_input_hashes", "script/compute_ci_input_hashes.py")
    input_hashes = hasher.compute_all_hashes(root=root, ref=commit)

    workflow_receipt = None
    soak_summary = None
    if not local_only:
        workflow_receipt = check_workflows(
            commit,
            candidate_run_id=candidate_run_id,
            root=root,
            collector=collector,
        )
        if soak_receipt_path is not None:
            pkg_run = next(
                item for item in workflow_receipt["workflows"] if item["workflow"] == "release-packages.yml"
            )
            soak_summary = check_soak_receipt(soak_receipt_path, commit, version, pkg_run, root=root)
    elif soak_receipt_path is not None:
        if not candidate_run_id or not re.fullmatch(r"[1-9][0-9]*", candidate_run_id):
            raise ValueError("--soak-receipt with --local-only requires --candidate-run-id")
        soak_summary = check_soak_receipt(
            soak_receipt_path,
            commit,
            version,
            {"runId": int(candidate_run_id), "runAttempt": 1},
            root=root,
        )

    return {
        "schema": 1,
        "mode": "local-only" if local_only else "full-tag-last",
        "readyToTag": True,
        "repository": REPOSITORY,
        "version": version,
        "tag": tag,
        "sourceCommit": commit,
        "citation": citation,
        "homebrewVersionPins": homebrew_pins,
        "inputHashes": {name: info["sha256"] for name, info in input_hashes["surfaces"].items()},
        "workflows": workflow_receipt,
        "soak": soak_summary,
    }


def format_publish_commands(report: dict) -> str:
    tag = report["tag"]
    version = report["version"]
    commit = report["sourceCommit"]
    candidate_id = "<CANDIDATE_RUN_ID>"
    if report.get("workflows"):
        for item in report["workflows"].get("workflows", []):
            if item.get("workflow") == "release-packages.yml":
                candidate_id = str(item["runId"])
    return "\n".join([
        f"# 1. Create and push the immutable tag ONLY now that every main check is green:",
        f"git tag -a {tag} {commit} -m \"VectorWarp {version}\"",
        f"git push origin {tag}",
        f"# 2. Dispatch the ~2-minute signing & draft-release promotion (zero rebuilds):",
        f"gh workflow run release-packages.yml --ref {tag} \\",
        f"  -f publish=true -f candidate_run_id={candidate_id} -f soak_receipt=\"$(cat soak-receipt.json)\"",
    ])


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True, help="Target version (MAJOR.MINOR.PATCH or vMAJOR.MINOR.PATCH)")
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--source-sha", default=None, help="Expected 40-char commit SHA (defaults to HEAD)")
    parser.add_argument("--candidate-run-id", default=None, help="Expected passing main release-packages.yml run ID")
    parser.add_argument("--soak-receipt", type=Path, default=None, help="Path to live soak receipt JSON")
    parser.add_argument("--allow-dirty", action="store_true", help="Allow dirty working tree (diagnostic only)")
    parser.add_argument("--local-only", action="store_true", help="Check local pins/hashes/tag uniqueness without querying GitHub")
    parser.add_argument("--no-remote-check", action="store_true", help="Skip git ls-remote origin checks")
    parser.add_argument("--output", type=Path, default=None, help="Write JSON readiness report to path")
    parser.add_argument("--print-commands", action="store_true", help="Print safe Tag-Last tag & publish commands when ready")
    args = parser.parse_args(argv)
    try:
        report = evaluate_readiness(
            args.version,
            root=args.root,
            source_sha=args.source_sha,
            candidate_run_id=args.candidate_run_id,
            soak_receipt_path=args.soak_receipt,
            allow_dirty=args.allow_dirty,
            local_only=args.local_only,
            check_remote=not args.no_remote_check,
        )
    except (OSError, ValueError, AssertionError, subprocess.CalledProcessError) as exc:
        print(f"Release readiness check FAILED (refusing to tag): {exc}", file=sys.stderr)
        return 1
    rendered = json.dumps(report, indent=2, sort_keys=True) + "\n"
    if args.output is not None:
        args.output.write_text(rendered, encoding="utf-8")
    print(rendered, end="")
    if args.print_commands:
        print("\n" + format_publish_commands(report))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
