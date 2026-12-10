#!/usr/bin/env python3
"""Deterministic GHCR Linux builder image resolver and matrix generator.

Computes per-distro dependency hashes from packaging/artifact-plan.json and
packaging/linux-builders/ so release-packages.yml can pull pre-baked GHCR
builder images by content hash and cleanly fall back to local dependency
installation if an image has not been published yet.
"""
from __future__ import annotations

import argparse
import importlib.util
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
ARTIFACT_PLAN_PATH = ROOT / "packaging/artifact-plan.json"
DEFAULT_OWNER = "mickeyslaven"
DEFAULT_REGISTRY = "ghcr.io"
OWNER_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{0,63}$")


def _hasher_module():
    spec = importlib.util.spec_from_file_location(
        "compute_ci_input_hashes", ROOT / "script/compute_ci_input_hashes.py"
    )
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def load_plan(root: Path = ROOT) -> dict:
    return json.loads((root / "packaging/artifact-plan.json").read_text(encoding="utf-8"))


def normalize_owner(owner: str) -> str:
    value = owner.strip().lower()
    if not OWNER_RE.fullmatch(value):
        raise ValueError(f"invalid container registry owner: {owner!r}")
    return value


def builder_image_info(
    distro: str,
    node_arch: str,
    *,
    owner: str = DEFAULT_OWNER,
    registry: str = DEFAULT_REGISTRY,
    root: Path = ROOT,
    ref: str | None = None,
) -> dict:
    """Return canonical GHCR image ref, base image, Containerfile, and deps hash."""
    plan = load_plan(root)
    distros = plan["linux_distros"]
    arches = plan["linux_arches"]
    if distro not in distros:
        raise ValueError(f"unknown Linux distro: {distro}")
    spec = distros[distro]
    if node_arch not in spec["arches"]:
        raise ValueError(f"architecture {node_arch} is not configured for {distro}")
    hasher = _hasher_module()
    digest_info = hasher.compute_linux_builder_hash(distro, root=root, ref=ref)
    service_info = hasher.compute_linux_service_hash(distro, root=root, ref=ref)
    clean_owner = normalize_owner(owner)
    fmt = spec["format"]
    repo = f"{registry}/{clean_owner}/vectorwarp-linux-builder-{distro}"
    deps_hash = digest_info["shortTag"]
    tag = f"{node_arch}-{deps_hash}"
    latest_tag = f"{node_arch}-latest"
    service_repo = f"{registry}/{clean_owner}/vectorwarp-linux-service-{distro}"
    service_hash = service_info["shortTag"]
    service_tag = f"{node_arch}-{service_hash}"
    return {
        "distro": distro,
        "format": fmt,
        "arch": arches[node_arch][fmt],
        "node_arch": node_arch,
        "runner": arches[node_arch]["runner"],
        "base_image": digest_info["baseImage"],
        "containerfile": f"packaging/linux-builders/Containerfile.{fmt}",
        "deps_file": f"packaging/linux-builders/deps-{fmt}.txt",
        "deps_hash": deps_hash,
        "deps_sha256": digest_info["sha256"],
        "image_repo": repo,
        "image_ref": f"{repo}:{tag}",
        "latest_ref": f"{repo}:{latest_tag}",
        "service_containerfile": f"test/packaging/Containerfile.service-{fmt}",
        "service_context": "test/packaging",
        "service_hash": service_hash,
        "service_sha256": service_info["sha256"],
        "service_image_repo": service_repo,
        "service_image_ref": f"{service_repo}:{service_tag}",
        "service_latest_ref": f"{service_repo}:{latest_tag}",
    }


def _is_active_distro(spec: dict) -> bool:
    if "retired" not in spec:
        return True
    if "reintroduced" not in spec:
        return False
    return tuple(map(int, spec["reintroduced"].split("."))) > tuple(map(int, spec["retired"].split(".")))


def builder_matrix(
    *,
    owner: str = DEFAULT_OWNER,
    registry: str = DEFAULT_REGISTRY,
    root: Path = ROOT,
    ref: str | None = None,
) -> dict:
    """Emit the complete active 12-target native Linux builder matrix (x64 + arm64)."""
    plan = load_plan(root)
    include = [
        builder_image_info(distro, node_arch, owner=owner, registry=registry, root=root, ref=ref)
        for distro, spec in plan["linux_distros"].items()
        if _is_active_distro(spec)
        for node_arch in spec["arches"]
    ]
    return {"include": include}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--owner", default=DEFAULT_OWNER)
    parser.add_argument("--registry", default=DEFAULT_REGISTRY)
    parser.add_argument("--ref", default=None, help="Git ref to hash (defaults to working tree)")
    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("matrix", help="Emit JSON GitHub Actions matrix for all Linux builder images")

    p_ref = sub.add_parser("image-ref", help="Print the content-addressed GHCR builder image reference")
    p_ref.add_argument("--distro", required=True)
    p_ref.add_argument("--node-arch", required=True, choices=("x64", "arm64"))
    p_ref.add_argument("--json", action="store_true", dest="as_json")

    p_svc = sub.add_parser("service-image-ref", help="Print the content-addressed GHCR systemd test image reference")
    p_svc.add_argument("--distro", required=True)
    p_svc.add_argument("--node-arch", required=True, choices=("x64", "arm64"))
    p_svc.add_argument("--json", action="store_true", dest="as_json")

    p_deps = sub.add_parser("deps", help="Print space-separated packages for a format")
    p_deps.add_argument("--format", required=True, choices=("deb", "rpm"))

    args = parser.parse_args(argv)
    try:
        if args.command == "matrix":
            print(json.dumps(
                builder_matrix(owner=args.owner, registry=args.registry, root=args.root, ref=args.ref),
                separators=(",", ":"),
            ))
        elif args.command in ("image-ref", "service-image-ref"):
            info = builder_image_info(
                args.distro,
                args.node_arch,
                owner=args.owner,
                registry=args.registry,
                root=args.root,
                ref=args.ref,
            )
            if args.as_json:
                print(json.dumps(info, indent=2, sort_keys=True))
            else:
                print(info["image_ref"] if args.command == "image-ref" else info["service_image_ref"])
        elif args.command == "deps":
            deps_path = args.root / f"packaging/linux-builders/deps-{args.format}.txt"
            pkgs = [
                line.strip()
                for line in deps_path.read_text(encoding="utf-8").splitlines()
                if line.strip() and not line.strip().startswith("#")
            ]
            print(" ".join(pkgs))
    except (OSError, ValueError, KeyError) as exc:
        print(f"build-linux-builder-images: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
