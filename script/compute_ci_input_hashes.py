#!/usr/bin/env python3
"""Deterministic git-tree input hashing for CI artifact & qualification reuse.

Hashes independent build/verification input surfaces from canonical git tree
entries (mode, path, sha256(blob)) so non-overlapping edits (for example macOS
workflow edits, CSS/HTML tweaks, or documentation updates) can safely reuse
previously verified GPU qualifications, native compiler caches, or builder
images without weakening fail-closed verification.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
ARTIFACT_PLAN_PATH = ROOT / "packaging/artifact-plan.json"
HASH_SCHEMA = 1

# Native C++/Vulkan/Kraken/receiver compilation inputs shared across Linux
# native builds and GPU qualification. Explicitly excludes UI/HTML/API, docs,
# macOS packaging/workflows, and release metadata.
LINUX_NATIVE_PREFIXES = (
    "cmake/",
    "config/",
    "core/",
    "lib/",
    "oprs/",
    "src/",
)
LINUX_NATIVE_FILES = (
    "CMakeLists.txt",
    "CMakePresets.json",
    "packaging/artifact-plan.json",
    "packaging/node-runtime.env",
    "script/artifact-plan.py",
    "script/build-kraken.py",
    "script/build-native.sh",
    "script/check-node-version.js",
    "script/stage-kraken-kit.py",
    "script/stage-rspduo-kit.py",
    "script/vectorwarp-heimdall.py",
    "script/vectorwarp-kraken-macos.py",
)

# Physical Linux GPU qualification surface: native build inputs + replay/GPU
# qualification harnesses + the GPU qualification workflows themselves.
# Explicitly excludes macOS workflows/packaging/scripts/tests, HTML/CSS/API UI
# assets, docs, README, CITATION.cff, AGENTS.md, and Formula/.
GPU_QUAL_PREFIXES = (
    *LINUX_NATIVE_PREFIXES,
    "test/gpu/",
    "test/recording/",
)
GPU_QUAL_FILES = (
    *LINUX_NATIVE_FILES,
    ".github/workflows/gpu-qualification.yml",
    ".github/workflows/gpu-receipt-gate.yml",
    "script/compute_ci_input_hashes.py",
    "script/gpu_artifact_binding.py",
    "script/replay_session.py",
    "tools/vectorwarp_soak_identity.py",
)

# Web API, frontend HTML/CSS/JS, relay service, schemas, and UI/browser tests.
UI_API_PREFIXES = (
    "api/",
    "html/",
    "schemas/",
    "services/",
    "test/browser/",
    "test/ui/",
)
UI_API_FILES = (
    "packaging/node-runtime.env",
    "script/check-node-version.js",
)

# Full Linux DEB/RPM package build + install/upgrade verification surface.
# Includes docs/ and README.md because packaging/artifact-plan.json stages them
# into Linux packages, while excluding macOS workflows/packaging/scripts/tests,
# Homebrew Formula/, CITATION.cff, AGENTS.md, ci.yml, and gpu-qualification.yml.
LINUX_PACKAGE_PREFIXES = (
    *LINUX_NATIVE_PREFIXES,
    *UI_API_PREFIXES,
    "contrib/systemd/",
    "docs/",
    "packaging/deb/",
    "packaging/keys/",
    "packaging/linux-builders/",
    "packaging/rpm/",
    "test/packaging/",
)
LINUX_PACKAGE_FILES = (
    *LINUX_NATIVE_FILES,
    ".github/workflows/release-packages.yml",
    "LICENSE",
    "README.md",
    "THIRD_PARTY_NOTICES.md",
    "packaging/activate-upgrade",
    "script/build-linux-builder-images.py",
    "script/compute_ci_input_hashes.py",
    "script/download-previous-package.sh",
    "script/evaluate-bearing-calibration.js",
    "script/install-release.sh",
    "script/package-native.sh",
    "script/smoke-native-package.sh",
    "script/test-installed-package.sh",
    "script/test-package-upgrade.sh",
    "script/vectorwarp",
    "script/vectorwarp-activate-web",
    "script/vectorwarp-build-kraken.py",
    "script/vectorwarp-build-sdrplay.py",
    "script/vectorwarp-config-guard.js",
    "script/vectorwarp-gpu-setup",
    "script/vectorwarp-health-watchdog.js",
    "script/vectorwarp-prepare-sdrplay.js",
    "script/vectorwarp-receiver-apt.py",
    "script/vectorwarp-receiver-dnf.py",
    "script/vectorwarp-receiver-helper.py",
    "script/vectorwarp-restart",
    "script/vectorwarp-sdrplay-service.py",
    "script/vectorwarp-sudoers-migrate.py",
    "script/vectorwarp-wait-api.js",
    "tools/vectorwarp_soak_identity.py",
)

# macOS standalone runtime surface: native C++ + UI/API + macOS packaging,
# Homebrew build formula, provenance/source-closure tooling, and macOS tests.
MACOS_STANDALONE_PREFIXES = (
    *LINUX_NATIVE_PREFIXES,
    *UI_API_PREFIXES,
    "packaging/homebrew/",
    "packaging/macos/",
    "test/macos/",
    "test/recording/",
)
MACOS_STANDALONE_FILES = (
    "CMakeLists.txt",
    "CMakePresets.json",
    ".github/workflows/macos-standalone.yml",
    "LICENSE",
    "THIRD_PARTY_NOTICES.md",
    "packaging/artifact-plan.json",
    "packaging/node-runtime.env",
    "script/artifact-plan.py",
    "script/build-kraken-macos.py",
    "script/build-macos.sh",
    "script/check-node-version.js",
    "script/collect-macos-standalone-provenance.py",
    "script/compute_ci_input_hashes.py",
    "script/export-homebrew-formula-inputs.rb",
    "script/export-macos-source-closure.py",
    "script/macos-license-inventory.py",
    "script/package-macos-standalone.py",
    "script/replay_session.py",
    "script/transfer-macos-runtime.py",
    "script/vectorwarp-build-sdrplay-macos.js",
    "script/vectorwarp-build-sdrplay-macos.sh",
    "script/vectorwarp-kraken-macos.py",
    "script/vectorwarp-macos",
    "script/vectorwarp-macos.py",
)

# macOS CI surface (macos.yml including homebrew-intel): native C++, UI/API,
# macOS scripts/tests, Homebrew formulas/scripts, and macos.yml. Excludes
# Linux-only packaging/workflows, docs, README, CITATION.cff, AGENTS.md, and
# standalone-only notarization/closure workflows.
MACOS_CI_PREFIXES = (
    *LINUX_NATIVE_PREFIXES,
    "api/",
    "html/",
    "schemas/",
    "services/",
    "test/ui/",
    "Formula/",
    "packaging/homebrew/",
    "packaging/macos/",
    "test/macos/",
    "test/recording/",
)
MACOS_CI_FILES = (
    "CMakeLists.txt",
    "CMakePresets.json",
    ".github/workflows/macos.yml",
    "LICENSE",
    "THIRD_PARTY_NOTICES.md",
    "packaging/artifact-plan.json",
    "packaging/node-runtime.env",
    "script/artifact-plan.py",
    "script/build-kraken-macos.py",
    "script/build-macos.sh",
    "script/check-node-version.js",
    "script/compute_ci_input_hashes.py",
    "script/package-homebrew-local.sh",
    "script/package-homebrew-release.py",
    "script/repair-macos-homebrew-python-links.sh",
    "script/replay_session.py",
    "script/vectorwarp-build-sdrplay-macos.js",
    "script/vectorwarp-build-sdrplay-macos.sh",
    "script/vectorwarp-kraken-macos.py",
    "script/vectorwarp-macos",
    "script/vectorwarp-macos.py",
    "script/vectorwarp-macos.test.sh",
)

# Homebrew tap formula build & upgrade verification surface (homebrew.yml).
# Excludes Linux packaging/workflows, docs, browser/UI/GPU-only tests, and
# macOS standalone workflows.
HOMEBREW_PREFIXES = (
    *LINUX_NATIVE_PREFIXES,
    "api/",
    "html/",
    "schemas/",
    "services/",
    "Formula/",
    "packaging/homebrew/",
    "test/macos/",
    "test/recording/",
)
HOMEBREW_FILES = (
    "CMakeLists.txt",
    "CMakePresets.json",
    ".github/workflows/homebrew.yml",
    "LICENSE",
    "THIRD_PARTY_NOTICES.md",
    "packaging/artifact-plan.json",
    "packaging/node-runtime.env",
    "script/artifact-plan.py",
    "script/build-kraken-macos.py",
    "script/build-macos.sh",
    "script/check-node-version.js",
    "script/compute_ci_input_hashes.py",
    "script/package-homebrew-release.py",
    "script/publish-homebrew-tap.py",
    "script/replay_session.py",
    "script/vectorwarp-kraken-macos.py",
    "script/vectorwarp-macos",
    "script/vectorwarp-macos.py",
)

# Linux CI native build, CTest (including frontendPlanParity over api/), and
# offline replay surface (ci.yml build-native / native-ctest / native-replay).
# Excludes docs, HTML/CSS/browser/UI-only assets, macOS workflows/packaging,
# Formula/, and Linux deb/rpm packaging-only edits (fast-checks & browser-layout
# always run fresh on every commit).
CI_NATIVE_PREFIXES = (
    *LINUX_NATIVE_PREFIXES,
    "api/",
    "test/bearing/",
    "test/benchmark/",
    "test/capture/",
    "test/data/",
    "test/detection/",
    "test/fixtures/",
    "test/gpu/",
    "test/helpers/",
    "test/json/",
    "test/oprs/",
    "test/recording/",
    "test/unit/",
)
CI_NATIVE_FILES = (
    *LINUX_NATIVE_FILES,
    ".github/workflows/ci.yml",
    "script/compute_ci_input_hashes.py",
    "script/prebuild_acceptance.py",
    "script/replay_session.py",
    "test/causal_cohort_fixture.py",
)

# Bundled Kraken companion & software-simulation surface (ci.yml
# kraken-linux-simulation and kraken-bundled.yml). Excludes radar C++/GPU code,
# UI/HTML/browser assets, docs, Formula/, and macOS-only workflows.
KRAKEN_PREFIXES = (
    "packaging/deb/",
    "packaging/rpm/",
    "script/patches/",
    "test/kraken/",
    "test/macos/kraken/",
    "test/macos/kraken_driver/",
)
KRAKEN_FILES = (
    ".github/workflows/ci.yml",
    ".github/workflows/kraken-bundled.yml",
    "config/kraken-macos-sources.json",
    "contrib/systemd/vectorwarp-heimdall.service.in",
    "contrib/systemd/vectorwarp-kraken-build.service.in",
    "packaging/artifact-plan.json",
    "script/artifact-plan.py",
    "script/build-kraken-macos.py",
    "script/build-kraken.py",
    "script/compute_ci_input_hashes.py",
    "script/package-native.sh",
    "script/stage-kraken-kit.py",
    "script/vectorwarp-build-kraken.py",
    "script/vectorwarp-config-guard.js",
    "script/vectorwarp-health-watchdog.js",
    "script/vectorwarp-heimdall.py",
    "script/vectorwarp-kraken-macos.py",
    "test/packaging/fedora_apparmor_ci.py",
    "test/packaging/kraken_sourcekit_ci.py",
    "test/packaging/test_bundled_kraken.py",
)

SURFACES: dict[str, tuple[tuple[str, ...], tuple[str, ...]]] = {
    "gpu_qual": (GPU_QUAL_PREFIXES, GPU_QUAL_FILES),
    "linux_native": (LINUX_NATIVE_PREFIXES, LINUX_NATIVE_FILES),
    "ui_api": (UI_API_PREFIXES, UI_API_FILES),
    "linux_package": (LINUX_PACKAGE_PREFIXES, LINUX_PACKAGE_FILES),
    "macos_standalone": (MACOS_STANDALONE_PREFIXES, MACOS_STANDALONE_FILES),
    "macos_ci": (MACOS_CI_PREFIXES, MACOS_CI_FILES),
    "homebrew": (HOMEBREW_PREFIXES, HOMEBREW_FILES),
    "ci_native": (CI_NATIVE_PREFIXES, CI_NATIVE_FILES),
    "kraken": (KRAKEN_PREFIXES, KRAKEN_FILES),
}

SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
HASH64_RE = re.compile(r"^[0-9a-f]{64}$")


def _matches_surface(path: str, prefixes: tuple[str, ...], exact: set[str]) -> bool:
    if path in exact:
        return True
    return any(path.startswith(prefix) for prefix in prefixes)


def _git_ls_tree(root: Path, ref: str) -> list[tuple[str, str, str]]:
    """Return sorted (mode, blob_oid, path) tuples for all files in a git tree."""
    result = subprocess.run(
        ["git", "ls-tree", "-r", "-z", ref],
        cwd=root,
        check=True,
        capture_output=True,
    )
    entries: list[tuple[str, str, str]] = []
    for raw in result.stdout.split(b"\0"):
        if not raw:
            continue
        meta, path_bytes = raw.split(b"\t", 1)
        mode, kind, oid = meta.decode("ascii").split(" ", 2)
        if kind != "blob":
            continue
        entries.append((mode, oid, path_bytes.decode("utf-8")))
    entries.sort(key=lambda item: item[2])
    return entries


def _git_cat_blob(root: Path, ref: str, path: str) -> bytes:
    return subprocess.run(
        ["git", "show", f"{ref}:{path}"],
        cwd=root,
        check=True,
        capture_output=True,
    ).stdout


def _working_tree_entries(root: Path) -> list[tuple[str, str, str]]:
    """Return sorted (mode, content_sha256, path) tuples for tracked + untracked files."""
    result = subprocess.run(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z"],
        cwd=root,
        check=True,
        capture_output=True,
    )
    paths = sorted({
        raw.decode("utf-8")
        for raw in result.stdout.split(b"\0")
        if raw
    })
    entries: list[tuple[str, str, str]] = []
    for rel in paths:
        target = root / rel
        if target.is_symlink():
            mode = "120000"
            payload = target.readlink().as_posix().encode("utf-8")
        elif target.is_file():
            mode = "100755" if target.stat().st_mode & 0o111 else "100644"
            payload = target.read_bytes()
        else:
            continue
        entries.append((mode, hashlib.sha256(payload).hexdigest(), rel))
    return entries


def _batch_blob_sha256(root: Path, oids: list[str], cache: dict[str, str]) -> None:
    """Populate cache[oid] = sha256(blob_bytes) using a single git cat-file --batch call."""
    missing = [oid for oid in dict.fromkeys(oids) if oid not in cache]
    if not missing:
        return
    proc = subprocess.Popen(
        ["git", "cat-file", "--batch"],
        cwd=root,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
    )
    assert proc.stdin is not None and proc.stdout is not None
    # Feed all object IDs via a background-safe communicate? No, stream stdout
    # in lockstep or send all stdin if small; 5000 oids * 41 bytes ~= 200 KB.
    # Use a helper thread or write in chunks to avoid pipe deadlock on large repos.
    import threading

    stdin_payload = ("\n".join(missing) + "\n").encode("ascii")
    write_errors: list[BaseException] = []

    def _writer() -> None:
        try:
            proc.stdin.write(stdin_payload)
            proc.stdin.close()
        except BaseException as exc:
            write_errors.append(exc)

    thread = threading.Thread(target=_writer, daemon=True)
    thread.start()
    try:
        for oid in missing:
            header = proc.stdout.readline()
            if not header:
                raise RuntimeError(f"unexpected EOF from git cat-file --batch at {oid}")
            parts = header.decode("ascii").strip().split(" ")
            if len(parts) != 3 or parts[1] != "blob":
                raise ValueError(f"git cat-file --batch failed for {oid}: {header!r}")
            size = int(parts[2])
            hasher = hashlib.sha256()
            remaining = size
            while remaining > 0:
                chunk = proc.stdout.read(min(remaining, 65536))
                if not chunk:
                    raise RuntimeError(f"truncated blob {oid}")
                hasher.update(chunk)
                remaining -= len(chunk)
            trailing = proc.stdout.read(1)
            if trailing != b"\n":
                raise RuntimeError(f"unexpected trailing byte after blob {oid}")
            cache[oid] = hasher.hexdigest()
    finally:
        proc.stdout.close()
        thread.join()
        rc = proc.wait()
    if write_errors:
        raise write_errors[0]
    if rc != 0:
        raise subprocess.CalledProcessError(rc, ["git", "cat-file", "--batch"])


def _load_artifact_plan(root: Path, ref: str | None) -> dict:
    if ref is None:
        return json.loads((root / "packaging/artifact-plan.json").read_text(encoding="utf-8"))
    return json.loads(_git_cat_blob(root, ref, "packaging/artifact-plan.json").decode("utf-8"))


def resolve_commit(root: Path, ref: str) -> str:
    return subprocess.check_output(
        ["git", "rev-parse", f"{ref}^{{commit}}"],
        cwd=root,
        text=True,
    ).strip().lower()


def compute_surface_hash(
    surface: str,
    root: Path = ROOT,
    ref: str | None = "HEAD",
    *,
    entries: list[tuple[str, str, str]] | None = None,
    blob_cache: dict[str, str] | None = None,
) -> dict:
    """Compute a deterministic SHA-256 hash for a named CI input surface."""
    if surface.startswith("linux_builder:"):
        distro = surface.split(":", 1)[1]
        return compute_linux_builder_hash(distro, root=root, ref=ref)
    if surface.startswith("linux_service:"):
        distro = surface.split(":", 1)[1]
        return compute_linux_service_hash(distro, root=root, ref=ref)
    if surface not in SURFACES:
        raise ValueError(f"unknown CI input surface: {surface}")
    prefixes, exact_tuple = SURFACES[surface]
    exact = set(exact_tuple)
    use_git = ref is not None
    tree_entries = entries if entries is not None else (
        _git_ls_tree(root, ref) if use_git else _working_tree_entries(root)
    )
    cache = blob_cache if blob_cache is not None else {}

    matched_entries = [
        (mode, ident, path)
        for mode, ident, path in tree_entries
        if _matches_surface(path, prefixes, exact)
    ]
    if not matched_entries:
        raise ValueError(f"surface {surface} matched zero repository files")
    if use_git:
        _batch_blob_sha256(root, [ident for _, ident, _ in matched_entries], cache)

    hasher = hashlib.sha256()
    hasher.update(f"vectorwarp-ci-input-hash-v{HASH_SCHEMA}\n{surface}\n".encode("utf-8"))
    for mode, ident, path in matched_entries:
        # Normalize path separators and hash canonical mode + path + content digest.
        posix = PurePosixPath(path).as_posix()
        digest = cache[ident] if use_git else ident
        hasher.update(f"{mode} {digest} {posix}\n".encode("utf-8"))
    return {"surface": surface, "sha256": hasher.hexdigest(), "fileCount": len(matched_entries)}


def compute_linux_builder_hash(
    distro: str,
    root: Path = ROOT,
    ref: str | None = "HEAD",
) -> dict:
    """Compute the deterministic dependency/image hash for a Linux builder container."""
    plan = _load_artifact_plan(root, ref)
    distros = plan.get("linux_distros", {})
    if distro not in distros:
        raise ValueError(f"unknown Linux distro for builder hash: {distro}")
    spec = distros[distro]
    fmt = spec["format"]
    if fmt not in ("deb", "rpm"):
        raise ValueError(f"unsupported package format for {distro}: {fmt}")
    base_image = spec.get("image") or f"docker.io/library/{spec['id']}:{spec['version']}"

    def read_file(rel: str) -> bytes:
        if ref is None:
            return (root / rel).read_bytes()
        return _git_cat_blob(root, ref, rel)

    relevant_files = [
        f"packaging/linux-builders/Containerfile.{fmt}",
        f"packaging/linux-builders/deps-{fmt}.txt",
    ]
    if fmt == "deb":
        relevant_files.append("test/packaging/apt-install-with-retry.sh")

    hasher = hashlib.sha256()
    hasher.update(f"vectorwarp-linux-builder-v{HASH_SCHEMA}\n".encode("utf-8"))
    hasher.update(f"distro={distro}\nformat={fmt}\nbase_image={base_image}\n".encode("utf-8"))
    for rel in relevant_files:
        payload = read_file(rel)
        hasher.update(f"file {rel} {hashlib.sha256(payload).hexdigest()}\n".encode("utf-8"))
    digest = hasher.hexdigest()
    return {
        "surface": f"linux_builder:{distro}",
        "distro": distro,
        "format": fmt,
        "baseImage": base_image,
        "sha256": digest,
        "shortTag": digest[:16],
        "fileCount": len(relevant_files),
    }


def compute_linux_service_hash(
    distro: str,
    root: Path = ROOT,
    ref: str | None = "HEAD",
) -> dict:
    """Compute the deterministic image hash for a disposable systemd test base image."""
    plan = _load_artifact_plan(root, ref)
    distros = plan.get("linux_distros", {})
    if distro not in distros:
        raise ValueError(f"unknown Linux distro for service image hash: {distro}")
    spec = distros[distro]
    fmt = spec["format"]
    if fmt not in ("deb", "rpm"):
        raise ValueError(f"unsupported package format for {distro}: {fmt}")
    base_image = spec.get("image") or f"docker.io/library/{spec['id']}:{spec['version']}"

    def read_file(rel: str) -> bytes:
        if ref is None:
            return (root / rel).read_bytes()
        return _git_cat_blob(root, ref, rel)

    relevant_files = [f"test/packaging/Containerfile.service-{fmt}"]
    if fmt == "deb":
        relevant_files.append("test/packaging/apt-install-with-retry.sh")

    hasher = hashlib.sha256()
    hasher.update(f"vectorwarp-linux-service-v{HASH_SCHEMA}\n".encode("utf-8"))
    hasher.update(f"distro={distro}\nformat={fmt}\nbase_image={base_image}\n".encode("utf-8"))
    for rel in relevant_files:
        payload = read_file(rel)
        hasher.update(f"file {rel} {hashlib.sha256(payload).hexdigest()}\n".encode("utf-8"))
    digest = hasher.hexdigest()
    return {
        "surface": f"linux_service:{distro}",
        "distro": distro,
        "format": fmt,
        "baseImage": base_image,
        "sha256": digest,
        "shortTag": digest[:16],
        "fileCount": len(relevant_files),
    }


def compute_all_hashes(root: Path = ROOT, ref: str | None = "HEAD") -> dict:
    """Compute all core CI surface hashes for a commit ref or working tree."""
    entries = _git_ls_tree(root, ref) if ref is not None else _working_tree_entries(root)
    blob_cache: dict[str, str] = {}
    commit = resolve_commit(root, ref) if ref is not None else "working-tree"
    surfaces = {}
    for name in SURFACES:
        surfaces[name] = compute_surface_hash(
            name, root=root, ref=ref, entries=entries, blob_cache=blob_cache
        )
    return {"schema": HASH_SCHEMA, "commit": commit, "surfaces": surfaces}


def verify_same_surface(
    surface: str,
    origin_ref: str,
    target_ref: str,
    *,
    expected_hash: str | None = None,
    root: Path = ROOT,
) -> dict:
    """Verify two commits have identical canonical input hashes for a surface."""
    origin_commit = resolve_commit(root, origin_ref)
    target_commit = resolve_commit(root, target_ref)
    origin_info = compute_surface_hash(surface, root=root, ref=origin_commit)
    target_info = compute_surface_hash(surface, root=root, ref=target_commit)
    if origin_info["sha256"] != target_info["sha256"]:
        raise ValueError(
            f"{surface} input hash changed between {origin_commit[:12]} "
            f"({origin_info['sha256'][:12]}) and {target_commit[:12]} "
            f"({target_info['sha256'][:12]})"
        )
    if expected_hash is not None:
        if not HASH64_RE.fullmatch(expected_hash):
            raise ValueError("expected input hash must be a 64-character lowercase SHA-256")
        if target_info["sha256"] != expected_hash:
            raise ValueError(
                f"{surface} input hash {target_info['sha256']} does not match expected {expected_hash}"
            )
    return {
        "schema": HASH_SCHEMA,
        "surface": surface,
        "matched": True,
        "inputHash": target_info["sha256"],
        "originSourceSha": origin_commit,
        "targetSourceSha": target_commit,
        "fileCount": target_info["fileCount"],
    }


def verify_origin_workflow_run(
    run_report: dict,
    workflow: str,
    origin_sha: str,
    origin_run_id: int,
    *,
    repository: str = "mickeyslaven/blah2-VectorWarp",
    branch: str = "main",
    allowed_events: tuple[str, ...] = ("push", "workflow_dispatch"),
) -> None:
    """Authenticate that a cached pass stamp came from a passing canonical main workflow run."""
    if run_report.get("id") != origin_run_id:
        raise ValueError(f"origin {workflow} run ID mismatch")
    if run_report.get("status") != "completed" or run_report.get("conclusion") != "success":
        raise ValueError(f"origin {workflow} run did not succeed")
    if run_report.get("event") not in allowed_events:
        raise ValueError(f"origin {workflow} run event {run_report.get('event')!r} not in {allowed_events}")
    if run_report.get("head_branch") != branch:
        raise ValueError(f"origin {workflow} run branch must be {branch}")
    if run_report.get("head_sha") != origin_sha:
        raise ValueError(f"origin {workflow} run head_sha mismatch")
    if run_report.get("path") != f".github/workflows/{workflow}":
        raise ValueError(f"origin {workflow} workflow path mismatch")
    if (run_report.get("repository", {}).get("full_name") != repository or
            run_report.get("head_repository", {}).get("full_name") != repository):
        raise ValueError(f"origin {workflow} repository mismatch")


def _fetch_workflow_run(repository: str, run_id: int) -> dict:
    """Fetch a GitHub Actions workflow run via gh CLI or stdlib HTTPS fallback."""
    if shutil.which("gh"):
        raw = subprocess.check_output(
            ["gh", "api", f"repos/{repository}/actions/runs/{run_id}"],
            text=True,
            timeout=30,
        )
        return json.loads(raw)
    headers = {
        "Accept": "application/vnd.github+json",
        "User-Agent": "VectorWarp-ci-input-hashes",
    }
    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN")
    if token:
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(
        f"https://api.github.com/repos/{repository}/actions/runs/{run_id}",
        headers=headers,
    )
    with urllib.request.urlopen(req, timeout=30) as response:
        return json.loads(response.read().decode("utf-8"))


def verify_workflow_reuse(
    surface: str,
    workflow: str,
    stamp_path: Path,
    target_sha: str,
    expected_hash: str,
    *,
    repository: str = "mickeyslaven/blah2-VectorWarp",
    branch: str = "main",
    root: Path = ROOT,
    run_report: dict | None = None,
) -> dict:
    """Fail-closed verification of a cached workflow pass stamp for an unchanged input surface."""
    if not SHA40_RE.fullmatch(target_sha):
        raise ValueError("target_sha must be a 40-character lowercase hex SHA")
    if not HASH64_RE.fullmatch(expected_hash):
        raise ValueError("expected_hash must be a 64-character lowercase SHA-256")
    if not stamp_path.is_file():
        raise ValueError(f"missing reuse stamp: {stamp_path}")
    stamp = json.loads(stamp_path.read_text(encoding="utf-8"))
    if stamp.get("schema") != 1 or stamp.get("surface") != surface or stamp.get("workflow") != workflow:
        raise ValueError("invalid workflow reuse stamp schema, surface, or workflow")
    if stamp.get("inputHash") != expected_hash:
        raise ValueError("cached reuse stamp inputHash does not match current surface hash")
    origin_sha = stamp.get("originSourceSha", "")
    origin_run_id = stamp.get("originRunId")
    origin_attempt = stamp.get("originRunAttempt")
    if not SHA40_RE.fullmatch(origin_sha):
        raise ValueError("invalid originSourceSha in reuse stamp")
    if type(origin_run_id) is not int or origin_run_id <= 0:
        raise ValueError("invalid originRunId in reuse stamp")
    if type(origin_attempt) is not int or origin_attempt <= 0:
        raise ValueError("invalid originRunAttempt in reuse stamp")

    if run_report is None:
        run_report = _fetch_workflow_run(repository, origin_run_id)
    verify_origin_workflow_run(
        run_report,
        workflow,
        origin_sha,
        origin_run_id,
        repository=repository,
        branch=branch,
    )
    verify_same_surface(
        surface, origin_sha, target_sha, expected_hash=expected_hash, root=root
    )
    return {
        "schema": 1,
        "surface": surface,
        "workflow": workflow,
        "inputHash": expected_hash,
        "originSourceSha": origin_sha,
        "originRunId": origin_run_id,
        "originRunAttempt": origin_attempt,
        "targetSourceSha": target_sha,
        "reused": True,
    }


def verify_origin_gpu_run(
    run_report: dict,
    origin_sha: str,
    origin_run_id: int,
    *,
    repository: str = "mickeyslaven/blah2-VectorWarp",
    branch: str = "main",
) -> None:
    """Authenticate that a cached GPU qualification came from a passing trusted dispatch."""
    if run_report.get("id") != origin_run_id:
        raise ValueError("origin GPU qualification run ID mismatch")
    if run_report.get("status") != "completed" or run_report.get("conclusion") != "success":
        raise ValueError("origin GPU qualification run did not succeed")
    if run_report.get("event") != "workflow_dispatch":
        raise ValueError("origin GPU qualification run must be workflow_dispatch")
    if run_report.get("head_branch") != branch:
        raise ValueError(f"origin GPU qualification run branch must be {branch}")
    if run_report.get("head_sha") != origin_sha:
        raise ValueError("origin GPU qualification run head_sha mismatch")
    if run_report.get("path") != ".github/workflows/gpu-qualification.yml":
        raise ValueError("origin GPU qualification workflow path mismatch")
    if (run_report.get("repository", {}).get("full_name") != repository or
            run_report.get("head_repository", {}).get("full_name") != repository):
        raise ValueError("origin GPU qualification repository mismatch")


def prepare_gpu_reuse(
    cache_dir: Path,
    output_dir: Path,
    target_sha: str,
    expected_hash: str,
    *,
    repository: str = "mickeyslaven/blah2-VectorWarp",
    branch: str = "main",
    root: Path = ROOT,
    run_report: dict | None = None,
) -> dict:
    """Validate cached GPU qualification receipts and stage attested reuse outputs."""
    if not SHA40_RE.fullmatch(target_sha):
        raise ValueError("target_sha must be a 40-character lowercase hex SHA")
    if not HASH64_RE.fullmatch(expected_hash):
        raise ValueError("expected_hash must be a 64-character lowercase SHA-256")
    provenance_path = cache_dir / "reuse-provenance.json"
    if not provenance_path.is_file():
        raise ValueError(f"missing reuse provenance in cache: {provenance_path}")
    provenance = json.loads(provenance_path.read_text(encoding="utf-8"))
    if provenance.get("schema") != 1 or provenance.get("surface") != "gpu_qual":
        raise ValueError("invalid reuse-provenance.json schema or surface")
    if provenance.get("inputHash") != expected_hash:
        raise ValueError("cached reuse provenance inputHash does not match current gpu_qual hash")
    origin_sha = provenance.get("originSourceSha", "")
    origin_run_id = provenance.get("originRunId")
    origin_attempt = provenance.get("originRunAttempt")
    if not SHA40_RE.fullmatch(origin_sha):
        raise ValueError("invalid originSourceSha in reuse provenance")
    if type(origin_run_id) is not int or origin_run_id <= 0:
        raise ValueError("invalid originRunId in reuse provenance")
    if type(origin_attempt) is not int or origin_attempt <= 0:
        raise ValueError("invalid originRunAttempt in reuse provenance")

    if run_report is None:
        run_report = _fetch_workflow_run(repository, origin_run_id)
    verify_origin_gpu_run(
        run_report, origin_sha, origin_run_id, repository=repository, branch=branch
    )
    verify_same_surface(
        "gpu_qual", origin_sha, target_sha, expected_hash=expected_hash, root=root
    )

    attestation = {
        "schema": "vectorwarp-gpu-reuse-attestation-v1",
        "surface": "gpu_qual",
        "inputHash": expected_hash,
        "originSourceSha": origin_sha,
        "originRunId": origin_run_id,
        "originRunAttempt": origin_attempt,
        "targetSourceSha": target_sha,
    }
    if output_dir.exists():
        shutil.rmtree(output_dir)
    output_dir.mkdir(parents=True, exist_ok=True)
    for device_class in ("fp32", "fp64"):
        src = cache_dir / device_class
        if not src.is_dir():
            raise ValueError(f"cached GPU receipts missing device class directory: {device_class}")
        dst = output_dir / device_class
        shutil.copytree(src, dst)
        (dst / "gpu-reuse-attestation.json").write_text(
            json.dumps(attestation, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
    subprocess.run(
        [
            sys.executable,
            str(root / "test/gpu/verify_qualification_receipts.py"),
            "--receipts",
            str(output_dir),
            "--source-sha",
            target_sha,
        ],
        cwd=root,
        check=True,
    )
    return attestation


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    sub = parser.add_subparsers(dest="command", required=True)

    p_all = sub.add_parser("all", help="Compute all CI input surface hashes")
    p_all.add_argument("--ref", default="HEAD")
    p_all.add_argument("--working-tree", action="store_true")
    p_all.add_argument("--github-output", type=Path, default=None)

    p_one = sub.add_parser("surface", help="Compute a single CI input surface hash")
    p_one.add_argument("name", help="Surface name (gpu_qual, linux_native, ui_api, linux_package, macos_standalone, or linux_builder:<distro>)")
    p_one.add_argument("--ref", default="HEAD")
    p_one.add_argument("--working-tree", action="store_true")
    p_one.add_argument("--raw", action="store_true", help="Print only the 64-char SHA-256")
    p_one.add_argument("--short", action="store_true", help="Print only the 16-char short hash")

    p_cmp = sub.add_parser("verify-reuse", help="Fail closed unless two commits share an identical surface hash")
    p_cmp.add_argument("--surface", required=True)
    p_cmp.add_argument("--origin", required=True)
    p_cmp.add_argument("--target", default="HEAD")
    p_cmp.add_argument("--expected-hash", default=None)

    p_gpu = sub.add_parser("prepare-gpu-reuse", help="Validate cached GPU receipts and emit reuse attestations")
    p_gpu.add_argument("--cache-dir", type=Path, required=True)
    p_gpu.add_argument("--output-dir", type=Path, required=True)
    p_gpu.add_argument("--target-sha", required=True)
    p_gpu.add_argument("--expected-hash", required=True)
    p_gpu.add_argument("--repository", default="mickeyslaven/blah2-VectorWarp")
    p_gpu.add_argument("--branch", default="main")
    p_gpu.add_argument("--run-json", type=Path, default=None)

    p_wf = sub.add_parser("verify-workflow-reuse", help="Fail closed unless a cached workflow pass stamp is authentic and exact-tree-hash equal")
    p_wf.add_argument("--surface", required=True)
    p_wf.add_argument("--workflow", required=True)
    p_wf.add_argument("--stamp", type=Path, required=True)
    p_wf.add_argument("--target-sha", required=True)
    p_wf.add_argument("--expected-hash", required=True)
    p_wf.add_argument("--repository", default="mickeyslaven/blah2-VectorWarp")
    p_wf.add_argument("--branch", default="main")
    p_wf.add_argument("--run-json", type=Path, default=None)

    args = parser.parse_args(argv)
    try:
        if args.command == "all":
            ref = None if args.working_tree else args.ref
            report = compute_all_hashes(root=args.root, ref=ref)
            if args.github_output is not None:
                with args.github_output.open("a", encoding="utf-8") as stream:
                    for name, info in report["surfaces"].items():
                        stream.write(f"{name}={info['sha256']}\n")
            print(json.dumps(report, indent=2, sort_keys=True))
        elif args.command == "surface":
            ref = None if args.working_tree else args.ref
            info = compute_surface_hash(args.name, root=args.root, ref=ref)
            if args.raw:
                print(info["sha256"])
            elif args.short:
                print(info["sha256"][:16])
            else:
                print(json.dumps(info, indent=2, sort_keys=True))
        elif args.command == "verify-reuse":
            result = verify_same_surface(
                args.surface,
                args.origin,
                args.target,
                expected_hash=args.expected_hash,
                root=args.root,
            )
            print(json.dumps(result, indent=2, sort_keys=True))
        elif args.command == "prepare-gpu-reuse":
            report = json.loads(args.run_json.read_text(encoding="utf-8")) if args.run_json else None
            attestation = prepare_gpu_reuse(
                args.cache_dir,
                args.output_dir,
                args.target_sha,
                args.expected_hash,
                repository=args.repository,
                branch=args.branch,
                root=args.root,
                run_report=report,
            )
            print(json.dumps(attestation, indent=2, sort_keys=True))
        elif args.command == "verify-workflow-reuse":
            report = json.loads(args.run_json.read_text(encoding="utf-8")) if args.run_json else None
            verified = verify_workflow_reuse(
                args.surface,
                args.workflow,
                args.stamp,
                args.target_sha,
                args.expected_hash,
                repository=args.repository,
                branch=args.branch,
                root=args.root,
                run_report=report,
            )
            print(json.dumps(verified, indent=2, sort_keys=True))
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        print(f"compute_ci_input_hashes: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
