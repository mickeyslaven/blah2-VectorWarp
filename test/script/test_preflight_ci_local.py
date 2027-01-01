"""Unit tests for script/preflight-ci-local.py."""
import importlib.util
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("preflight_ci_local", ROOT / "script/preflight-ci-local.py")
PREFLIGHT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PREFLIGHT)


class PreflightDarwinTmpdirTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.fallback = self.root / "fallback"
        self.fallback.mkdir()

    def test_resolves_symlinked_existing_directory(self):
        real_tmp = self.root / "real_tmp"
        real_tmp.mkdir()
        link_tmp = self.root / "link_tmp"
        link_tmp.symlink_to(real_tmp, target_is_directory=True)
        resolved = PREFLIGHT._canonical_darwin_tmpdir(str(link_tmp), fallback=self.fallback)
        self.assertEqual(resolved, str(real_tmp))

    def test_resolves_valid_tmpdir_even_when_fallback_is_absent(self):
        real_tmp = self.root / "real_tmp"
        real_tmp.mkdir()
        link_tmp = self.root / "link_tmp"
        link_tmp.symlink_to(real_tmp, target_is_directory=True)
        missing_fallback = self.root / "no_fallback"
        resolved = PREFLIGHT._canonical_darwin_tmpdir(str(link_tmp), fallback=missing_fallback)
        self.assertEqual(resolved, str(real_tmp))

    def test_invalid_tmpdir_inputs_fall_back_to_canonical_fallback(self):
        regular_file = self.root / "not_a_dir"
        regular_file.write_text("file\n")
        loop_a = self.root / "loop_a"
        loop_b = self.root / "loop_b"
        loop_a.symlink_to(loop_b)
        loop_b.symlink_to(loop_a)
        for bad in (None, "", "   ", str(self.root / "missing_dir"), str(regular_file), str(loop_a)):
            with self.subTest(bad=bad):
                resolved = PREFLIGHT._canonical_darwin_tmpdir(bad, fallback=self.fallback)
                self.assertEqual(resolved, str(self.fallback))

    def test_returns_none_when_both_candidate_and_fallback_are_invalid(self):
        missing_fallback = self.root / "missing_fallback"
        self.assertIsNone(PREFLIGHT._canonical_darwin_tmpdir(str(self.root / "missing_dir"), fallback=missing_fallback))

    def test_unwritable_directory_falls_back_when_non_root(self):
        if hasattr(os, "geteuid") and os.geteuid() == 0:
            self.skipTest("root bypasses directory write permissions")
        readonly_dir = self.root / "readonly"
        readonly_dir.mkdir()
        readonly_dir.chmod(0o555)
        self.addCleanup(readonly_dir.chmod, 0o755)
        resolved = PREFLIGHT._canonical_darwin_tmpdir(str(readonly_dir), fallback=self.fallback)
        self.assertEqual(resolved, str(self.fallback))

    def test_main_canonicalizes_tmpdir_only_on_darwin(self):
        real_tmp = self.root / "real_tmp"
        real_tmp.mkdir()
        link_tmp = self.root / "link_tmp"
        link_tmp.symlink_to(real_tmp, target_is_directory=True)
        seen_envs = []

        def fake_run(name, cmd, root, env):
            seen_envs.append(env.get("TMPDIR"))
            return name, 0, 0.01, "ok"

        with patch.object(PREFLIGHT, "CORE_CHECKS", (("dummy", ("true",)),)), \
             patch.object(PREFLIGHT, "_shell_syntax_check", return_value=("shell-syntax", 0, 0.01, "ok")), \
             patch.object(PREFLIGHT, "_run_check", side_effect=fake_run), \
             patch.dict(os.environ, {"TMPDIR": str(link_tmp)}):
            with patch.object(PREFLIGHT.sys, "platform", "darwin"):
                self.assertEqual(PREFLIGHT.main(["--jobs", "1"]), 0)
            with patch.object(PREFLIGHT.sys, "platform", "linux"):
                self.assertEqual(PREFLIGHT.main(["--jobs", "1"]), 0)
        self.assertEqual(seen_envs, [str(real_tmp), str(link_tmp)])


if __name__ == "__main__":
    unittest.main()
