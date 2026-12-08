#!/usr/bin/env python3
"""Trigger APT/DNF Pages and Homebrew publication in parallel for a published release.

Preserves every workflow_dispatch + publish=true + protected-environment guard
while eliminating manual copy/paste handoff after publishing a GitHub Release.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
REPO = "mickeyslaven/blah2-VectorWarp"
TAG_RE = re.compile(r"^v([0-9]+)\.([0-9]+)\.([0-9]+)$")
SHA40_RE = re.compile(r"^[0-9a-f]{40}$")


def _run(cmd: list[str], *, cwd: Path | None = None) -> str:
    return subprocess.check_output(cmd, cwd=cwd, text=True).strip()


def resolve_release_state(
    tag: str,
    *,
    repo: str = REPO,
    root: Path = ROOT,
    runner=_run,
) -> dict:
    match = TAG_RE.fullmatch(tag)
    if not match:
        raise ValueError(f"release tag must be stable vMAJOR.MINOR.PATCH: {tag!r}")
    version = tag[1:]
    releases = json.loads(runner([
        "gh", "release", "list", "--repo", repo, "--limit", "100",
        "--json", "tagName,isDraft,isPrerelease",
    ]))
    stable = [
        r["tagName"] for r in releases
        if not r.get("isDraft") and not r.get("isPrerelease") and TAG_RE.fullmatch(r.get("tagName", ""))
    ]
    if tag not in stable:
        raise ValueError(f"release {tag} is not a published non-draft stable release")
    latest = max(stable, key=lambda t: tuple(map(int, t[1:].split("."))))
    if tag != latest:
        raise ValueError(f"refusing to publish older release {tag}; latest stable release is {latest}")

    refs = runner([
        "git", "ls-remote", f"https://github.com/{repo}.git",
        f"refs/tags/{tag}", f"refs/tags/{tag}^{{}}", "refs/heads/main",
    ])
    tag_direct = tag_peeled = main_sha = ""
    for line in refs.splitlines():
        parts = line.split()
        if len(parts) != 2:
            continue
        oid, ref = parts
        if ref == f"refs/tags/{tag}^{{}}":
            tag_peeled = oid
        elif ref == f"refs/tags/{tag}":
            tag_direct = oid
        elif ref == "refs/heads/main":
            main_sha = oid
    release_sha = (tag_peeled or tag_direct).lower()
    main_sha = main_sha.lower()
    if not SHA40_RE.fullmatch(release_sha):
        raise ValueError(f"could not resolve immutable commit SHA for tag {tag}")

    brew_wf = root / ".github/workflows/homebrew.yml"
    brew_pins = re.findall(r"(?m)^\s*HOMEBREW_VERSION:\s*(\S+)\s*$", brew_wf.read_text(encoding="utf-8")) if brew_wf.is_file() else []
    homebrew_ready = (main_sha == release_sha and bool(brew_pins) and all(p == version for p in brew_pins))
    return {
        "tag": tag,
        "version": version,
        "release_sha": release_sha,
        "main_sha": main_sha,
        "homebrew_ready": homebrew_ready,
    }


def build_dispatch_commands(state: dict, *, repo: str = REPO, skip_homebrew: bool = False) -> list[list[str]]:
    commands = [
        [
            "gh", "workflow", "run", "publish-package-repository.yml",
            "--repo", repo, "--ref", "main",
            "-f", f"tag={state['tag']}",
            "-f", f"release_sha={state['release_sha']}",
            "-f", "publish=true",
        ]
    ]
    if not skip_homebrew:
        if not state["homebrew_ready"]:
            raise ValueError(
                f"refusing to dispatch homebrew.yml: origin/main ({state['main_sha'][:12]}) "
                f"must equal tag {state['tag']} ({state['release_sha'][:12]}) with matching HOMEBREW_VERSION"
            )
        commands.append([
            "gh", "workflow", "run", "homebrew.yml",
            "--repo", repo, "--ref", "main",
            "-f", "publish=true",
        ])
    return commands


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", required=True, help="Published stable release tag (e.g. v0.1.47)")
    parser.add_argument("--repo", default=REPO)
    parser.add_argument("--skip-homebrew", action="store_true", help="Dispatch only APT/DNF Pages publication")
    parser.add_argument("--dry-run", action="store_true", help="Print dispatch commands without triggering workflows")
    parser.add_argument("--watch", action="store_true", help="Monitor dispatched runs via script/watch-release-runs.py")
    args = parser.parse_args(argv)
    try:
        state = resolve_release_state(args.tag, repo=args.repo)
        commands = build_dispatch_commands(state, repo=args.repo, skip_homebrew=args.skip_homebrew)
        if args.dry_run:
            for cmd in commands:
                print(" ".join(cmd))
            return 0
        for cmd in commands:
            print("Dispatching:", " ".join(cmd), flush=True)
            subprocess.run(cmd, check=True)
        if args.watch:
            workflows = ["publish-package-repository.yml"] + ([] if args.skip_homebrew else ["homebrew.yml"])
            return subprocess.call([
                sys.executable, str(ROOT / "script/watch-release-runs.py"),
                "--repo", args.repo, "--sha", state["main_sha"], "--branch", "main",
                "--workflows", *workflows,
            ])
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"trigger-post-release: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
