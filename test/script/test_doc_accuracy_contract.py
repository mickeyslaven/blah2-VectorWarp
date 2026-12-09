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
BENCHMARK_CAMPAIGN_RE = re.compile(r"^(\d{8})-[A-Za-z0-9._-]+$")
MONTH_NAMES = (
    "",
    "January", "February", "March", "April", "May", "June",
    "July", "August", "September", "October", "November", "December",
)


def benchmark_campaign_reports() -> list[tuple[str, Path]]:
    """Return sorted (YYYYMMDD, campaign_dir) pairs for docs/benchmarks/<YYYYMMDD>-*/REPORT.md."""
    bench_root = ROOT / "docs/benchmarks"
    found: list[tuple[str, Path]] = []
    for entry in sorted(bench_root.iterdir()):
        if not entry.is_dir():
            continue
        match = BENCHMARK_CAMPAIGN_RE.match(entry.name)
        if match and (entry / "REPORT.md").is_file():
            found.append((match.group(1), entry))
    return sorted(found, key=lambda item: (item[0], item[1].name))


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

    def test_latest_benchmark_campaign_is_reflected_on_install_page_and_docs(self):
        reports = benchmark_campaign_reports()
        self.assertTrue(
            reports,
            "Expected at least one dated benchmark campaign docs/benchmarks/<YYYYMMDD>-*/REPORT.md",
        )

        # Every dated campaign report must be indexed in docs/benchmarks/README.md.
        bench_index = (ROOT / "docs/benchmarks/README.md").read_text(encoding="utf-8")
        for _, campaign_dir in reports:
            rel_link = f"{campaign_dir.name}/REPORT.md"
            with self.subTest(doc="docs/benchmarks/README.md", campaign=campaign_dir.name):
                self.assertIn(
                    rel_link,
                    bench_index,
                    f"docs/benchmarks/README.md must index {rel_link}",
                )

        # Every campaign on the latest YYYYMMDD date must be surfaced across all user-facing docs.
        latest_date = reports[-1][0]
        latest_campaigns = [d for date, d in reports if date == latest_date]
        month_num = int(latest_date[4:6])
        self.assertTrue(1 <= month_num <= 12, f"Invalid campaign date prefix: {latest_date}")
        month_year = f"{MONTH_NAMES[month_num]} {latest_date[:4]}"

        readme = (ROOT / "README.md").read_text(encoding="utf-8")
        gpu_doc = (ROOT / "docs/GPU_ACCELERATION.md").read_text(encoding="utf-8")
        measured_match = re.search(
            r"(?ms)^## Measured performance\n(.*?)(?=^## |\Z)",
            gpu_doc,
        )
        self.assertIsNotNone(
            measured_match,
            "docs/GPU_ACCELERATION.md must retain a '## Measured performance' section",
        )
        measured_section = measured_match.group(1)

        repo_script = (ROOT / "script/build-package-repository.py").read_text(encoding="utf-8")
        results_match = re.search(
            r'(?s)<section\b[^>]*aria-labelledby="results"[^>]*>(.*?)</section>',
            repo_script,
        )
        self.assertIsNotNone(
            results_match,
            "script/build-package-repository.py must contain the #results benchmark section",
        )
        results_section = results_match.group(1)
        lead_caption_match = re.search(r"(?s)<table>\s*<caption>(.*?)</caption>", results_section)
        self.assertIsNotNone(
            lead_caption_match,
            "script/build-package-repository.py #results must include a lead benchmark <table><caption>",
        )
        lead_caption = lead_caption_match.group(1)

        # Guard against stale pre-resident CPU-clutter-only prose returning to the install page.
        self.assertNotRegex(
            _normalize(results_section),
            re.compile(r"the small FP64 coefficient solve and other radar stages remain on CPU", re.IGNORECASE),
            "script/build-package-repository.py #results must not re-introduce stale CPU-only FP64 clutter claims",
        )

        for campaign_dir in latest_campaigns:
            name = campaign_dir.name
            with self.subTest(latest_campaign=name):
                self.assertIn(
                    f"docs/benchmarks/{name}/REPORT.md",
                    readme,
                    f"README.md must link the latest benchmark report docs/benchmarks/{name}/REPORT.md",
                )
                self.assertIn(
                    f"benchmarks/{name}/REPORT.md",
                    measured_section,
                    f"docs/GPU_ACCELERATION.md '## Measured performance' must link benchmarks/{name}/REPORT.md",
                )
                expected_url = (
                    "https://github.com/mickeyslaven/blah2-VectorWarp/blob/main/"
                    f"docs/benchmarks/{name}/REPORT.md"
                )
                self.assertIn(
                    expected_url,
                    results_section,
                    f"script/build-package-repository.py #results must link {expected_url}",
                )
                self.assertLess(
                    results_section.index(expected_url),
                    lead_caption_match.start(),
                    "Latest benchmark report link must appear before the lead #results table",
                )
                self.assertIn(
                    month_year,
                    lead_caption,
                    f"Lead #results table caption ({lead_caption!r}) must reflect latest campaign {month_year!r}",
                )


if __name__ == "__main__":
    unittest.main()
