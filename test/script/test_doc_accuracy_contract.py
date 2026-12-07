#!/usr/bin/env python3
"""Documentation accuracy contract gate (stdlib-only, <0.1s).

Prevents stale architectural claims from re-entering active living documentation:
- FP64 / shaderFloat64 requirements on the unified GPU-resident backend
- Retired "10-year" GPU phrasing instead of "wide GPU support"
- Active Raspberry Pi support claims or missing archive banners on Pi guides
- Missing Historical snapshot banners on dated docs/*_2026*.md files
- Offline-only claims for live ATSC 1.0 pilot_aided / atsc_remodulation
- Stale v0.1.38/v0.1.39 release/Zenodo prose
- Missing positive documentation of current wide-GPU, ABI21 presentation map,
  and Map Fusion / All defaults
"""
from __future__ import annotations

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]

DATED_SNAPSHOT_RE = re.compile(r"_202\d{5}\.md$")
ARCHIVED_PI_DOCS = {
    "docs/PI4_GUIDE.md",
    "docs/PI_IMAGE_PACKAGING.md",
}


def _rel(path: Path) -> str:
    return path.relative_to(ROOT).as_posix()


def active_living_docs() -> list[Path]:
    """Return all active living Markdown docs (excluding dated snapshots and archived Pi guides)."""
    candidates: list[Path] = []
    for fixed in ("README.md", "AGENTS.md", "packaging/README.md"):
        p = ROOT / fixed
        if p.is_file():
            candidates.append(p)
    for p in sorted((ROOT / "src/capture").glob("*/README.md")):
        if p.is_file():
            candidates.append(p)
    for p in sorted((ROOT / "docs").glob("*.md")):
        rel = _rel(p)
        if DATED_SNAPSHOT_RE.search(p.name):
            continue
        if rel in ARCHIVED_PI_DOCS:
            continue
        candidates.append(p)
    return candidates


def dated_snapshot_docs() -> list[Path]:
    return sorted(
        p for p in (ROOT / "docs").glob("*.md")
        if DATED_SNAPSHOT_RE.search(p.name)
    )


def _normalize(text: str) -> str:
    return " ".join(text.split())


class DocAccuracyContractTest(unittest.TestCase):
    def test_no_stale_fp64_resident_shader_float64_claims(self):
        forbidden = (
            (r"\bFP64\s+resident\s+module\b", "resident module uses FP32 + 48-bit float-float emulated precision, not FP64-only"),
            (r"\brequires\s+native\s+`?shaderFloat64`?\b", "resident backend has zero shaderFloat64 requirement"),
            (r"\brequires\s+native\s+double-precision\b", "resident backend has zero native double-precision shader requirement"),
            (r"\bFP32-only\b[^.\n]{0,120}\brefuse(?:s|d)?\b[^.\n]{0,80}\bresident\b", "FP32-only GPUs execute and qualify gpu-resident"),
            (r"\bFP64-only\b[^.\n]{0,80}\bresident\b", "resident backend runs on both FP32-only and FP64 GPUs"),
            (r"\bresident\s+FP64\b", "resident backend uses FP32 + 48-bit float-float precision, not FP64-only"),
            (r"\bFP64\s+resident\s+processing\b", "resident processing runs on both FP32-only and FP64 GPUs"),
            (r"\bmacOS\s+FP64\s+residency\b", "resident backend runs on both Linux and macOS/MoltenVK with zero shaderFloat64 requirement"),
            (r"\bblah2-gpu-resident-vulkan\.so`?\s*\(packaged\s+on\s+Linux\)", "blah2-gpu-resident-vulkan.so is packaged on both Linux and macOS"),
            (r"\bblah2-gpu-resident-vulkan\.so`?[^.\n]{0,120}\b(?:Linux-only|currently\s+packaged\s+for\s+Linux|currently\s+enabled\s+on\s+Linux|unsupported\s+on\s+macOS|not\s+packaged\s+on\s+macOS)\b", "blah2-gpu-resident-vulkan.so is built and packaged on both Linux and macOS"),
            (r"\bresident\s+Vulkan\s+module\s*\(`?blah2-gpu-resident-vulkan\.so`?\)\s+is\s+currently\s+(?:packaged\s+for|enabled\s+on)\s+Linux\b", "blah2-gpu-resident-vulkan.so is built and packaged on both Linux and macOS"),
            (r"\bexplicit\s+missing\s+or\s+FP32-only\s+ID\s+fails\s+closed\b", "FP32-only device IDs are valid for resident execution"),
            (r"\bFP64\s+baseline\s+and\s+coefficient\s+solves\s+on\s+the\s+GPU\b", "resident GPU clutter uses FP32 + 48-bit float-float emulated precision"),
        )
        targets = active_living_docs() + [ROOT / "docs/PI4_GUIDE.md"]
        for path in targets:
            norm = _normalize(path.read_text(encoding="utf-8"))
            for pattern, reason in forbidden:
                with self.subTest(doc=_rel(path), pattern=pattern):
                    self.assertNotRegex(
                        norm,
                        re.compile(pattern, re.IGNORECASE),
                        f"{_rel(path)} contains stale FP64-resident claim ({reason})",
                    )

    def test_no_ten_year_gpu_compatibility_phrasing(self):
        pattern = re.compile(r"\b(?:10-year|ten-year)\b", re.IGNORECASE)
        for path in active_living_docs():
            text = path.read_text(encoding="utf-8")
            with self.subTest(doc=_rel(path)):
                self.assertNotRegex(
                    text,
                    pattern,
                    f"{_rel(path)} must use 'wide GPU support' rather than '10-year'/'ten-year'",
                )

    def test_raspberry_pi_archived_and_not_advertised_as_supported(self):
        # Archived Pi guides must carry an explicit top-of-file archived/unsupported banner.
        for rel in sorted(ARCHIVED_PI_DOCS):
            path = ROOT / rel
            self.assertTrue(path.is_file(), f"Missing expected archived Pi guide {rel}")
            head = "\n".join(path.read_text(encoding="utf-8").splitlines()[:12])
            with self.subTest(archived_doc=rel):
                self.assertRegex(
                    head,
                    re.compile(r"archived.*no longer supported|no longer a supported", re.IGNORECASE),
                    f"{rel} must have a prominent top-of-file archived/unsupported banner",
                )

        # INSTALL.md must mark the Raspberry Pi OS table row as unsupported/archived.
        install = (ROOT / "docs/INSTALL.md").read_text(encoding="utf-8")
        pi_rows = [
            line for line in install.splitlines()
            if line.startswith("|") and "Raspberry Pi OS" in line
        ]
        self.assertTrue(pi_rows, "docs/INSTALL.md must keep the Raspberry Pi OS table row")
        for row in pi_rows:
            self.assertRegex(
                row,
                re.compile(r"unsupported|archived", re.IGNORECASE),
                f"docs/INSTALL.md Raspberry Pi OS row must be marked unsupported/archived: {row}",
            )

        # Active docs must not advertise Raspberry Pi as an actively supported platform.
        forbidden = (
            r"\bRaspberry\s+Pi\s+uses\s+this\s+same\b",
            r"\bRaspberry\s+Pi\s+OS\s+uses\s+the\s+matching\b",
            r"\bRaspberry\s+Pi\s+OS\s+Lite\s+64-bit\s+Bookworm\s+selects\b",
            r"\bworks\s+on\s+desktop\s+GPUs\s+as\s+well\s+as\s+Raspberry\s+Pi\b",
            r"\bThe\s+supported\s+Pi\s+profile\b",
        )
        for path in active_living_docs():
            norm = _normalize(path.read_text(encoding="utf-8"))
            for pattern in forbidden:
                with self.subTest(doc=_rel(path), pattern=pattern):
                    self.assertNotRegex(
                        norm,
                        re.compile(pattern, re.IGNORECASE),
                        f"{_rel(path)} advertises Raspberry Pi as an active supported platform",
                    )

    def test_dated_snapshots_carry_historical_banner(self):
        snapshots = dated_snapshot_docs()
        self.assertGreaterEqual(len(snapshots), 5, "Expected dated snapshot docs in docs/")
        for path in snapshots:
            head = "\n".join(path.read_text(encoding="utf-8").splitlines()[:10])
            with self.subTest(snapshot=_rel(path)):
                self.assertRegex(
                    head,
                    re.compile(r"Historical snapshot\s*\(\d{4}-\d{2}-\d{2}\)", re.IGNORECASE),
                    f"{_rel(path)} must have a top-of-file Historical snapshot (YYYY-MM-DD) banner",
                )

    def test_atsc_live_conditioning_not_claimed_offline_only(self):
        forbidden = (
            r"pilot-aided\s+ATSC\s+1\.0\s+path\s+is\s+an\s+offline\s+diagnostic",
            r"not\s+accepted\s+by\s+the\s+live\s+native\s+processor",
            r"`pilot_aided`:\s+experimental\s+offline",
            r"live\s+configuration\s+rejects\s+it\s+until\s+the\s+native\s+path",
            r"No\s+live\s+configuration\s+option\s+enables\s+this\s+path",
            r"\|\s*ATSC\s+1\.0\s+8-VSB\s*\|[^|\n]*\|\s*Experimental\s+offline\s*\|\s*No\s*\|",
        )
        for path in active_living_docs():
            norm = _normalize(path.read_text(encoding="utf-8"))
            for pattern in forbidden:
                with self.subTest(doc=_rel(path), pattern=pattern):
                    self.assertNotRegex(
                        norm,
                        re.compile(pattern, re.IGNORECASE),
                        f"{_rel(path)} falsely claims live ATSC 1.0 pilot_aided/remodulation is offline-only",
                    )

    def test_positive_current_capabilities_documented(self):
        readme = _normalize((ROOT / "README.md").read_text(encoding="utf-8"))
        self.assertRegex(readme, re.compile(r"\bwide GPU support\b", re.IGNORECASE))
        for required in (
            "shaderFloat64",
            "48-bit float-float",
            "ABI21",
            "Fusion / All",
            "pilot_aided",
            "atsc_remodulation",
            "final_products_only",
        ):
            with self.subTest(doc="README.md", required=required):
                self.assertIn(required, readme)

        gpu = _normalize((ROOT / "docs/GPU_ACCELERATION.md").read_text(encoding="utf-8"))
        self.assertRegex(gpu, re.compile(r"\bwide GPU support\b", re.IGNORECASE))
        for required in (
            "zero `shaderFloat64` requirement",
            "48-bit float-float",
            "ABI21",
            "Section::presentationMap",
            "Map::to_json_presentation_km",
            "<= 100,000",
            "<= 400 KB",
            "final_products_only",
            "plot_map.js",
            "blah2-gpu-resident-vulkan.so",
            "blah2-gpu-wideband-vulkan.so",
        ):
            with self.subTest(doc="docs/GPU_ACCELERATION.md", required=required):
                self.assertIn(required, gpu)

        macos = _normalize((ROOT / "docs/MACOS.md").read_text(encoding="utf-8"))
        for required in (
            "blah2-gpu-vulkan.so",
            "blah2-gpu-wideband-vulkan.so",
            "blah2-gpu-resident-vulkan.so",
            "zero `shaderFloat64` requirement",
        ):
            with self.subTest(doc="docs/MACOS.md", required=required):
                self.assertIn(required, macos)

    def test_no_stale_release_or_packaging_contradictions(self):
        for rel in ("README.md", "AGENTS.md", "CITATION.cff", "docs/MAINTAINER_RELEASE.md"):
            text = (ROOT / rel).read_text(encoding="utf-8")
            with self.subTest(doc=rel):
                self.assertNotRegex(text, r"Since v0\.1\.38\b")
                self.assertNotRegex(text, r"\bv0\.1\.39\b")

        hackrf = (ROOT / "src/capture/hackrf/README.md").read_text(encoding="utf-8")
        self.assertNotIn("--backend hackrf", hackrf)
        self.assertIn("--backend all", hackrf)

        packaging = _normalize((ROOT / "packaging/README.md").read_text(encoding="utf-8"))
        self.assertNotIn("automatic public tap updates run after merges to `main`", packaging)


if __name__ == "__main__":
    unittest.main()
