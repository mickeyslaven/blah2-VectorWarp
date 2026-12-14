#!/usr/bin/env python3
"""Unit tests for script/verify-release-citation.py."""
import importlib.util
from pathlib import Path
import re
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("verify_release_citation", ROOT / "script/verify-release-citation.py")
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


def pinned_homebrew_release_version() -> str:
    workflow = (ROOT / ".github/workflows/homebrew.yml").read_text(encoding="utf-8")
    matches = sorted(set(re.findall(r"^\s*HOMEBREW_VERSION:\s*([0-9]+\.[0-9]+\.[0-9]+)\s*$", workflow, re.M)))
    if len(matches) != 1:
        raise AssertionError(f"Expected one consistent HOMEBREW_VERSION pin in homebrew.yml, found: {matches}")
    return matches[0]


def next_patch_tag(version: str) -> str:
    major, minor, patch = (int(part) for part in version.split("."))
    return f"v{major}.{minor}.{patch + 1}"


class ReleaseCitationTests(unittest.TestCase):
    def test_repository_citation_valid_and_matches_v0142(self):
        expected = pinned_homebrew_release_version()
        result = MOD.validate_citation(ROOT / "CITATION.cff", ROOT / "README.md", f"v{expected}")
        self.assertEqual(result["version"], expected)
        self.assertEqual(result["dois"], [])

    def test_rejects_tag_version_mismatch(self):
        mismatch_tag = next_patch_tag(pinned_homebrew_release_version())
        with self.assertRaisesRegex(ValueError, "does not match release tag"):
            MOD.validate_citation(ROOT / "CITATION.cff", ROOT / "README.md", mismatch_tag)

    def test_validates_zenodo_doi_and_readme_sync(self):
        expected = pinned_homebrew_release_version()
        base = (ROOT / "CITATION.cff").read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            cff = t / "CITATION.cff"
            readme = t / "README.md"
            cff.write_text(base + '\ndoi: "10.5281/zenodo.1234567"\n', encoding="utf-8")
            readme.write_text("# VectorWarp\nDOI: 10.5281/zenodo.1234567\n", encoding="utf-8")
            res = MOD.validate_citation(cff, readme, f"v{expected}")
            self.assertEqual(res["dois"], ["10.5281/zenodo.1234567"])
            readme.write_text("# VectorWarp\nNo DOI here\n", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "README.md must reference"):
                MOD.validate_citation(cff, readme)
            cff.write_text(base + '\ndoi: "10.9999/not-zenodo"\n', encoding="utf-8")
            with self.assertRaisesRegex(ValueError, r"10\.5281/zenodo"):
                MOD.validate_citation(cff, readme)

    def test_rejects_missing_required_fields(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            cff = t / "CITATION.cff"
            readme = t / "README.md"
            readme.write_text("# VectorWarp\n", encoding="utf-8")
            cff.write_text('cff-version: 1.2.0\ntitle: VectorWarp\n', encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "missing or empty required field"):
                MOD.validate_citation(cff, readme)


if __name__ == "__main__":
    unittest.main()
