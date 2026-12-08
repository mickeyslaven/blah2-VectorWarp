#!/usr/bin/env python3
"""Materialize a Homebrew formula-inputs plan on a fast cloud runner (1+ Gbps).

Consumes the tiny metadata-only plan emitted by ``export-homebrew-formula-inputs.rb
--plan-only`` on a self-hosted Mac, fetches and SHA-256-verifies every pinned
archive/patch/VCS revision in parallel inside GitHub's datacenter, and writes
the exact schema-2 ``formula-inputs.json`` + ``source-cache/`` layout expected
by ``script/export-macos-source-closure.py``.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request

SAFE_RE = re.compile(r"^[A-Za-z0-9@+_.-]+$")
SHA64_RE = re.compile(r"^[0-9a-f]{64}$")
SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
ARCHIVE_EXT_RE = re.compile(r"\.(?:tar\.(?:gz|bz2|xz|zst)|tgz|tbz2|txz|zip)$", re.IGNORECASE)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def safe_segment(value: str) -> str:
    if not SAFE_RE.fullmatch(value):
        raise ValueError(f"unsafe formula input segment: {value!r}")
    return value


def _download_url(url: str, dest: Path, timeout: int = 120) -> None:
    req = urllib.request.Request(url, headers={"User-Agent": "VectorWarp-source-closure/1.0"})
    for attempt in range(4):
        tmp = dest.with_suffix(dest.suffix + f".part-{os.getpid()}")
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp, tmp.open("wb") as out:
                shutil.copyfileobj(resp, out, 1024 * 1024)
            tmp.replace(dest)
            return
        except (urllib.error.URLError, TimeoutError, OSError):
            tmp.unlink(missing_ok=True)
            if attempt == 3:
                raise
            time.sleep(2 ** attempt)


def _archive_filename(urls: list[str], explicit: str | None = None) -> str:
    if explicit:
        return Path(explicit).name
    for url in urls:
        name = Path(urllib.parse.urlparse(url).path).name
        if name and name not in (".", ".."):
            return name
    return "source"


def _spack_mirror_url(urls: list[str], checksum: str) -> str:
    ext = ""
    for url in urls:
        match = ARCHIVE_EXT_RE.search(urllib.parse.urlparse(url).path)
        if match:
            ext = match.group(0)
            break
    return f"https://mirror.spack.io/_source-cache/archive/{checksum[:2]}/{checksum}{ext}"


def materialize_item(
    formula: str,
    version: str,
    item: dict,
    output_root: Path,
    cache_dir: Path | None,
) -> dict:
    kind = item.get("kind")
    if kind == "embedded-patch":
        if not SHA64_RE.fullmatch(item.get("embedded_sha256", "")):
            raise ValueError(f"invalid embedded patch in {formula}")
        return dict(item)

    input_id = item["id"]
    segment = safe_segment(input_id.replace(":", "-"))
    directory = output_root / "source-cache" / safe_segment(formula) / safe_segment(version) / segment
    directory.mkdir(parents=True, exist_ok=True)
    urls = list(item.get("urls") or [])
    checksum_obj = item.get("checksum")
    checksum = checksum_obj.get("value") if isinstance(checksum_obj, dict) else None
    revision = item.get("revision")

    if kind == "vcs":
        if not revision or not SHA40_RE.fullmatch(revision):
            raise ValueError(f"mutable VCS input: {formula} {input_id}")
        target = directory / "source.tar"
        cached = (cache_dir / f"vcs-{revision}.tar") if cache_dir else None
        if cached and cached.is_file() and not cached.is_symlink():
            shutil.copy2(cached, target)
        else:
            with tempfile.TemporaryDirectory(prefix="vw-vcs-") as tmp:
                repo = Path(tmp) / "repo"
                subprocess.run(["git", "clone", "--no-checkout", urls[0], str(repo)], check=True)
                subprocess.run(["git", "-C", str(repo), "checkout", "--detach", revision], check=True)
                actual = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()
                if actual != revision:
                    raise ValueError(f"VCS revision mismatch for {formula} {input_id}")
                submod = subprocess.run(
                    ["git", "-C", str(repo), "cat-file", "-e", f"{revision}:.gitmodules"],
                    capture_output=True,
                )
                if submod.returncode == 0:
                    raise ValueError(f"VCS submodules unsupported: {formula} {input_id}")
                subprocess.run(
                    ["git", "-C", str(repo), "archive", "--format=tar", "--output", str(target), revision],
                    check=True,
                )
            if cached and cache_dir:
                cache_dir.mkdir(parents=True, exist_ok=True)
                staged = cache_dir / f".vcs-{revision}-{os.getpid()}.tmp"
                try:
                    shutil.copy2(target, staged)
                    staged.replace(cached)
                finally:
                    staged.unlink(missing_ok=True)
        digest = sha256_file(target)
        return {
            "id": input_id,
            "kind": "vcs",
            "urls": urls,
            "checksum": checksum_obj,
            "revision": revision,
            "payload": {
                "path": target.relative_to(output_root).as_posix(),
                "sha256": digest,
                "size": target.stat().st_size,
            },
        }

    if not checksum or not SHA64_RE.fullmatch(checksum):
        raise ValueError(f"unchecked source archive without sha256: {formula} {input_id}")

    filename = _archive_filename(urls, explicit=item.get("filename"))
    target = directory / filename
    cached = (cache_dir / f"sha256-{checksum}-{filename}") if cache_dir else None
    used_urls = list(urls)
    if cached and cached.is_file() and not cached.is_symlink() and sha256_file(cached) == checksum:
        shutil.copy2(cached, target)
    else:
        candidates = list(urls)
        if kind != "local-patch":
            mirror = _spack_mirror_url(urls, checksum)
            if mirror not in candidates:
                candidates.append(mirror)
        last_error: Exception | None = None
        for candidate_url in candidates:
            try:
                _download_url(candidate_url, target)
                actual = sha256_file(target)
                if actual != checksum:
                    target.unlink(missing_ok=True)
                    raise ValueError(f"checksum mismatch from {candidate_url}: got {actual}, expected {checksum}")
                if candidate_url not in used_urls:
                    used_urls.append(candidate_url)
                last_error = None
                break
            except Exception as err:
                last_error = err
        if last_error is not None:
            raise ValueError(f"failed to fetch verified source for {formula} {input_id}: {last_error}") from last_error
        if cached and cache_dir:
            cache_dir.mkdir(parents=True, exist_ok=True)
            staged = cache_dir / f".sha256-{checksum}-{os.getpid()}.tmp"
            try:
                shutil.copy2(target, staged)
                staged.replace(cached)
            finally:
                staged.unlink(missing_ok=True)

    actual_digest = sha256_file(target)
    if actual_digest != checksum:
        raise ValueError(f"verified payload digest mismatch for {formula} {input_id}")
    return {
        "id": input_id,
        "kind": kind,
        "urls": used_urls,
        "checksum": {"algorithm": "sha256", "value": checksum},
        "revision": revision,
        "payload": {
            "path": target.relative_to(output_root).as_posix(),
            "sha256": actual_digest,
            "size": target.stat().st_size,
        },
    }


def materialize_plan(
    plan_path: Path,
    output_root: Path,
    manifest_out: Path,
    *,
    cache_dir: Path | None = None,
    jobs: int = 8,
) -> dict:
    plan = json.loads(plan_path.read_text(encoding="utf-8"))
    if plan.get("schema") != 2 or not isinstance(plan.get("formulas"), list):
        raise ValueError("invalid formula-inputs plan schema")
    output_root = output_root.resolve()
    output_root.mkdir(parents=True, exist_ok=True)
    if cache_dir is not None:
        cache_dir = cache_dir.resolve()
        cache_dir.mkdir(parents=True, exist_ok=True)

    tasks: list[tuple[int, int, str, str, dict]] = []
    out_formulas: list[dict] = []
    for f_idx, formula_entry in enumerate(plan["formulas"]):
        copied = dict(formula_entry)
        copied["inputs"] = [None] * len(formula_entry.get("inputs", []))
        out_formulas.append(copied)
        for i_idx, item in enumerate(formula_entry.get("inputs", [])):
            tasks.append((f_idx, i_idx, formula_entry["formula"], formula_entry["version"], item))

    with ThreadPoolExecutor(max_workers=max(1, min(jobs, len(tasks) or 1))) as pool:
        future_map = {
            pool.submit(materialize_item, formula, version, item, output_root, cache_dir): (f_idx, i_idx)
            for f_idx, i_idx, formula, version, item in tasks
        }
        for future in as_completed(future_map):
            f_idx, i_idx = future_map[future]
            out_formulas[f_idx]["inputs"][i_idx] = future.result()

    manifest = {
        "schema": 2,
        "arch": plan["arch"],
        "source_id": plan["source_id"],
        "run_id": plan["run_id"],
        "brew_version": plan["brew_version"],
        "formulas": out_formulas,
    }
    manifest_out.parent.mkdir(parents=True, exist_ok=True)
    manifest_out.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return manifest


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--plan", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--cache-dir", type=Path, default=None)
    parser.add_argument("--jobs", type=int, default=8)
    args = parser.parse_args(argv)
    try:
        manifest = materialize_plan(
            args.plan, args.output, args.manifest, cache_dir=args.cache_dir, jobs=args.jobs
        )
        print(json.dumps({"formulas": len(manifest["formulas"]), "manifest": str(args.manifest)}, sort_keys=True))
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(f"materialize-homebrew-source-closure: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
