#!/usr/bin/env python3
"""Unit tests for watch-release-runs, resolve-brew-active-version, with-mac-ci-lock, and Kraken cache."""
from __future__ import annotations

import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]


def _load(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


watcher = _load("watch_release_runs", "script/watch-release-runs.py")
brew_ver = _load("resolve_brew_active_version", "script/resolve-brew-active-version.py")
kraken_build = _load("build_kraken_macos", "script/build-kraken-macos.py")


class WatchReleaseRunsTests(unittest.TestCase):
    def test_parse_headers_and_rate_limit_backoff(self):
        raw = (
            "HTTP/2.0 200 OK\r\n"
            "X-RateLimit-Limit: 5000\r\n"
            "X-RateLimit-Remaining: 120\r\n"
            "X-RateLimit-Reset: 1700000300\r\n"
            "\r\n"
            '{"workflow_runs": []}'
        )
        headers, body = watcher.parse_gh_api_include(raw)
        self.assertEqual(body, {"workflow_runs": []})
        rl = watcher.extract_rate_limit(headers)
        self.assertEqual(rl, {"limit": 5000, "remaining": 120, "reset": 1700000300})

        delay, reason = watcher.compute_poll_delay(45, rl, now=1700000000)
        self.assertGreaterEqual(delay, 120)
        self.assertIn("low GitHub REST quota", reason)

        crit_delay, crit_reason = watcher.compute_poll_delay(
            45, {"limit": 5000, "remaining": 10, "reset": 1700000250}, now=1700000000
        )
        self.assertEqual(crit_delay, 255)
        self.assertIn("critical GitHub REST quota", crit_reason)

        ok_delay, ok_reason = watcher.compute_poll_delay(
            45, {"limit": 5000, "remaining": 4800, "reset": 1700000250}, now=1700000000
        )
        self.assertEqual(ok_delay, 45)
        self.assertIsNone(ok_reason)

    def test_watch_exits_zero_on_all_success_and_nonzero_on_failure(self):
        sha = "a" * 40
        workflows = ("ci.yml", "macos.yml")
        polls = [
            (
                {"x-ratelimit-limit": "5000", "x-ratelimit-remaining": "4900"},
                {"workflow_runs": [
                    {"id": 10, "path": ".github/workflows/ci.yml", "head_branch": "main",
                     "status": "in_progress", "conclusion": None, "event": "push", "updated_at": "t1"},
                    {"id": 11, "path": ".github/workflows/macos.yml", "head_branch": "main",
                     "status": "completed", "conclusion": "success", "event": "push", "updated_at": "t1"},
                ]},
            ),
            (
                {"x-ratelimit-limit": "5000", "x-ratelimit-remaining": "4899"},
                {"workflow_runs": [
                    {"id": 10, "path": ".github/workflows/ci.yml", "head_branch": "main",
                     "status": "completed", "conclusion": "success", "event": "push", "updated_at": "t2"},
                    {"id": 11, "path": ".github/workflows/macos.yml", "head_branch": "main",
                     "status": "completed", "conclusion": "success", "event": "push", "updated_at": "t1"},
                ]},
            ),
        ]
        slept = []
        rc = watcher.watch(
            repo="mickeyslaven/blah2-VectorWarp",
            sha=sha,
            workflows=workflows,
            branch="main",
            interval=30,
            fetcher=lambda _r, _s: polls.pop(0),
            sleeper=slept.append,
        )
        self.assertEqual(rc, 0)
        self.assertEqual(slept, [30])

        fail_poll = (
            {"x-ratelimit-limit": "5000", "x-ratelimit-remaining": "4898"},
            {"workflow_runs": [
                {"id": 20, "path": ".github/workflows/ci.yml", "head_branch": "main",
                 "status": "completed", "conclusion": "failure", "event": "push", "updated_at": "t3"},
                {"id": 21, "path": ".github/workflows/macos.yml", "head_branch": "main",
                 "status": "in_progress", "conclusion": None, "event": "push", "updated_at": "t3"},
            ]},
        )
        rc_fail = watcher.watch(
            repo="mickeyslaven/blah2-VectorWarp",
            sha=sha,
            workflows=workflows,
            branch="main",
            fetcher=lambda _r, _s: fail_poll,
            sleeper=lambda _: self.fail("should fail fast without sleeping"),
        )
        self.assertEqual(rc_fail, 1)


class ResolveBrewActiveVersionTests(unittest.TestCase):
    def test_resolves_only_linked_opt_version_in_multiversion_cellar(self):
        with tempfile.TemporaryDirectory(prefix="vw-brew-cellar-") as temp:
            root = Path(temp)
            cellar = root / "Cellar"
            opt = root / "opt"
            opt.mkdir()
            for ver in ("0.63.0", "0.69.0", "0.70.0"):
                recipe = cellar / "cpp-httplib" / ver / ".brew" / "cpp-httplib.rb"
                recipe.parent.mkdir(parents=True)
                recipe.write_text(f"# version {ver}\n", encoding="utf-8")
            (opt / "cpp-httplib").symlink_to(cellar / "cpp-httplib" / "0.70.0")

            version, keg = brew_ver.resolve_active_version(
                "cpp-httplib", opt_dir=opt, cellar_dir=cellar
            )
            self.assertEqual(version, "0.70.0")
            self.assertEqual(keg, (cellar / "cpp-httplib" / "0.70.0").resolve())

            # Switching opt symlink switches active version cleanly
            (opt / "cpp-httplib").unlink()
            (opt / "cpp-httplib").symlink_to(cellar / "cpp-httplib" / "0.69.0")
            version2, _ = brew_ver.resolve_active_version(
                "cpp-httplib", opt_dir=opt, cellar_dir=cellar
            )
            self.assertEqual(version2, "0.69.0")

            # Reject symlinks escaping Cellar/<formula>
            escape = root / "outside"
            escape.mkdir()
            (opt / "cpp-httplib").unlink()
            (opt / "cpp-httplib").symlink_to(escape)
            with self.assertRaisesRegex(ValueError, "outside"):
                brew_ver.resolve_active_version("cpp-httplib", opt_dir=opt, cellar_dir=cellar)


class MacCiLockAndKrakenCacheTests(unittest.TestCase):
    def test_mac_ci_lock_reclaims_stale_pid_and_releases_on_exit(self):
        with tempfile.TemporaryDirectory(prefix="vw-mac-lock-") as temp:
            lock_dir = Path(temp) / "ci.lock"
            lock_dir.mkdir()
            # PID 999999 is not alive; lock helper must reclaim it cleanly.
            (lock_dir / "owner.txt").write_text("pid=999999\nlabel=stale\n", encoding="utf-8")
            proc = subprocess.run(
                [
                    "bash",
                    str(ROOT / "script/with-mac-ci-lock.sh"),
                    "--lock-dir",
                    str(lock_dir),
                    "--label",
                    "unit-test",
                    "--",
                    "echo",
                    "locked-ok",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.stdout.strip(), "locked-ok")
            self.assertFalse(lock_dir.exists())

    def test_kraken_source_cache_verifies_sha256_and_rejects_corruption(self):
        with tempfile.TemporaryDirectory(prefix="vw-kraken-cache-") as temp:
            root = Path(temp)
            cache_dir = root / "cache"
            build1 = root / "build1"
            build2 = root / "build2"
            build1.mkdir()
            build2.mkdir()

            buf = io.BytesIO()
            with tarfile.open(fileobj=buf, mode="w:gz") as tf:
                payload = b"hello kraken"
                info = tarfile.TarInfo("pkg-1/file.txt")
                info.size = len(payload)
                tf.addfile(info, io.BytesIO(payload))
            archive_bytes = buf.getvalue()
            sha = hashlib.sha256(archive_bytes).hexdigest()
            spec = {"url": "https://example.invalid/pkg.tar.gz", "sha256": sha}

            class _FakeResponse(io.BytesIO):
                def __enter__(self): return self
                def __exit__(self, *_): pass

            with mock.patch.dict(os.environ, {"VECTORWARP_KRAKEN_CACHE_DIR": str(cache_dir)}):
                with mock.patch.object(
                    kraken_build.urllib.request, "urlopen", return_value=_FakeResponse(archive_bytes)
                ) as fetch1:
                    extracted1 = kraken_build.source("demo", spec, build1, None)
                    self.assertEqual((extracted1 / "file.txt").read_bytes(), b"hello kraken")
                    fetch1.assert_called_once()

                cached_file = cache_dir / f"demo-{sha}.tar.gz"
                self.assertTrue(cached_file.is_file())

                # Second build uses verified cache with zero network calls.
                with mock.patch.object(
                    kraken_build.urllib.request, "urlopen", side_effect=AssertionError("should use cache")
                ):
                    extracted2 = kraken_build.source("demo", spec, build2, None)
                    self.assertEqual((extracted2 / "file.txt").read_bytes(), b"hello kraken")

                # Corrupted cached archive is discarded and re-fetched fail-closed.
                cached_file.write_bytes(b"corrupted")
                build3 = root / "build3"
                build3.mkdir()
                with mock.patch.object(
                    kraken_build.urllib.request, "urlopen", return_value=_FakeResponse(archive_bytes)
                ) as fetch3:
                    extracted3 = kraken_build.source("demo", spec, build3, None)
                    self.assertEqual((extracted3 / "file.txt").read_bytes(), b"hello kraken")
                    fetch3.assert_called_once()

    def test_materialize_homebrew_source_closure_verifies_sha256_and_uses_cache(self):
        mat = _load("materialize_homebrew_source_closure", "script/materialize-homebrew-source-closure.py")
        with tempfile.TemporaryDirectory(prefix="vw-mat-") as temp:
            root = Path(temp)
            cache = root / "cache"
            out1 = root / "out1"
            out2 = root / "out2"
            payload = b"verified-upstream-archive"
            sha = hashlib.sha256(payload).hexdigest()
            plan = {
                "schema": 2,
                "plan_only": True,
                "arch": "arm64",
                "source_id": "a" * 40,
                "run_id": "77",
                "brew_version": "4.5.0",
                "formulas": [{
                    "id": "demo|1.0",
                    "formula": "demo",
                    "version": "1.0",
                    "usage": ["runtime"],
                    "recipe": {"path": "recipes/demo/1.0/formula.rb", "sha256": "b" * 64, "size": 10},
                    "dependencies": [],
                    "inputs": [
                        {
                            "id": "primary",
                            "kind": "archive",
                            "urls": ["https://example.invalid/demo-1.0.tar.gz"],
                            "checksum": {"algorithm": "sha256", "value": sha},
                            "revision": None,
                        },
                        {
                            "id": "patch:0",
                            "kind": "embedded-patch",
                            "strip": "1",
                            "embedded_sha256": "c" * 64,
                        },
                    ],
                }],
            }
            plan_path = root / "plan.json"
            plan_path.write_text(json.dumps(plan), encoding="utf-8")

            def fake_download(_url, dest, timeout=120):
                dest.write_bytes(payload)

            with mock.patch.object(mat, "_download_url", side_effect=fake_download) as dl1:
                manifest1 = mat.materialize_plan(plan_path, out1, out1 / "formula-inputs.json", cache_dir=cache, jobs=2)
                self.assertEqual(dl1.call_count, 1)
                self.assertEqual(manifest1["formulas"][0]["inputs"][0]["payload"]["sha256"], sha)

            # Second run hits cache with zero network downloads
            with mock.patch.object(mat, "_download_url", side_effect=AssertionError("should use cache")):
                manifest2 = mat.materialize_plan(plan_path, out2, out2 / "formula-inputs.json", cache_dir=cache, jobs=2)
                self.assertEqual(manifest2["formulas"][0]["inputs"][0]["payload"]["sha256"], sha)

            # Corrupt download rejected fail-closed
            with mock.patch.object(mat, "_download_url", side_effect=lambda _u, d, timeout=120: d.write_bytes(b"bad")):
                with self.assertRaisesRegex(ValueError, "failed to fetch verified source"):
                    mat.materialize_plan(plan_path, root / "out3", root / "out3/formula-inputs.json", cache_dir=root / "empty-cache")

    def test_trigger_post_release_validates_latest_stable_and_builds_parallel_dispatches(self):
        trig = _load("trigger_post_release", "script/trigger-post-release.py")
        sha = "b" * 40
        with tempfile.TemporaryDirectory(prefix="vw-post-rel-") as temp:
            root = Path(temp)
            (root / ".github/workflows").mkdir(parents=True)
            (root / ".github/workflows/homebrew.yml").write_text(
                "      HOMEBREW_VERSION: 0.1.47\n      HOMEBREW_VERSION: 0.1.47\n",
                encoding="utf-8",
            )

            def fake_runner(cmd):
                if cmd[:3] == ["gh", "release", "list"]:
                    return json.dumps([
                        {"tagName": "v0.1.46", "isDraft": False, "isPrerelease": False},
                        {"tagName": "v0.1.47", "isDraft": False, "isPrerelease": False},
                    ])
                if cmd[:2] == ["git", "ls-remote"]:
                    return f"{sha}\trefs/heads/main\n{sha}\trefs/tags/v0.1.47^{{}}\n"
                raise AssertionError(cmd)

            state = trig.resolve_release_state("v0.1.47", root=root, runner=fake_runner)
            self.assertTrue(state["homebrew_ready"])
            cmds = trig.build_dispatch_commands(state)
            self.assertEqual(len(cmds), 2)
            self.assertIn("publish-package-repository.yml", cmds[0])
            self.assertIn("homebrew.yml", cmds[1])

            # Reject rolling back to an older release
            with self.assertRaisesRegex(ValueError, "older release"):
                trig.resolve_release_state("v0.1.46", root=root, runner=fake_runner)


if __name__ == "__main__":
    unittest.main()
