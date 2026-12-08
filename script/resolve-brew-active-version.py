#!/usr/bin/env python3
"""Resolve the active linked Homebrew Cellar version for one or more formulas.

Unlike ``brew list --versions <formula>``, which prints every installed Cellar
version on one line (for example ``cpp-httplib 0.63.0 0.69.0 0.70.0``) on a
long-lived self-hosted Mac, this helper resolves strictly through Homebrew's
active ``opt/<formula>`` symlink so multi-version Cellars never break
provenance or header-input version records.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import sys


def _brew_path(flag: str) -> Path:
    return Path(subprocess.check_output(["brew", flag], text=True).strip())


def resolve_active_version(
    formula: str,
    *,
    opt_dir: Path,
    cellar_dir: Path,
) -> tuple[str, Path]:
    """Return (active_version, keg_path) for a formula's linked opt symlink."""
    if not formula or "/" in formula or "\\" in formula or formula in (".", ".."):
        raise ValueError(f"invalid formula name: {formula!r}")
    cellar = cellar_dir.resolve(strict=True)
    opt_link = opt_dir / formula
    if not opt_link.exists():
        raise ValueError(f"Homebrew opt entry does not exist for formula: {formula}")
    keg = opt_link.resolve(strict=True)
    expected_parent = (cellar / formula).resolve(strict=True)
    if keg.parent != expected_parent:
        raise ValueError(
            f"Homebrew opt/{formula} resolved to {keg}, outside {expected_parent}"
        )
    version = keg.name
    if not version or any(ch.isspace() for ch in version):
        raise ValueError(f"invalid resolved Cellar version for {formula}: {version!r}")
    return version, keg


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("formulas", nargs="+", help="One or more Homebrew formula names")
    parser.add_argument("--opt-dir", type=Path, default=None, help="Override Homebrew opt directory")
    parser.add_argument("--cellar-dir", type=Path, default=None, help="Override Homebrew Cellar directory")
    parser.add_argument(
        "--format",
        choices=("versions", "tsv", "version-only", "recipe"),
        default="versions",
        help="Output format",
    )
    parser.add_argument("--usage", default="compile-header", help="Usage column for --format tsv")
    args = parser.parse_args(argv)
    try:
        opt_dir = args.opt_dir if args.opt_dir is not None else (_brew_path("--prefix") / "opt")
        cellar_dir = args.cellar_dir if args.cellar_dir is not None else _brew_path("--cellar")
        for formula in args.formulas:
            version, keg = resolve_active_version(formula, opt_dir=opt_dir, cellar_dir=cellar_dir)
            if args.format == "versions":
                print(f"{formula} {version}")
            elif args.format == "tsv":
                print(f"{formula}\t{version}\t{args.usage}")
            elif args.format == "version-only":
                print(version)
            elif args.format == "recipe":
                recipe = keg / ".brew" / f"{formula}.rb"
                if not recipe.is_file():
                    raise ValueError(f"missing installed recipe: {recipe}")
                print(recipe)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"resolve-brew-active-version: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
