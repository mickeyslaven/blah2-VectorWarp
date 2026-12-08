#!/usr/bin/env python3
"""Unit tests for Tag-Last release readiness guardrails and macOS agent fallback."""
from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]


def _load(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


readiness = _load("verify_release_readiness", "script/verify-release-readiness.py")
agent = _load("macos_release_agent", "script/macos-release-agent.py")
soak_tests = _load("test_release_soak", "test/packaging/test_release_soak.py")
release_ci = _load("verify_release_ci", "script/verify-release-ci.py")


def _git(repo: Path, *args: str) -> str:
    return subprocess.check_output(["git", *args], cwd=repo, text=True).strip()


def _create_release_fixture_repo(root: Path, version: str = "0.1.47") -> tuple[Path, str]:
    _git(root, "init", "-b", "main")
    _git(root, "config", "user.name", "VectorWarp Test")
    _git(root, "config", "user.email", "test@vectorwarp.invalid")
    citation = (
        "cff-version: 1.2.0\n"
        "title: VectorWarp\n"
        "message: Cite VectorWarp\n"
        "repository-code: https://github.com/mickeyslaven/blah2-VectorWarp\n"
        "license: MIT\n"
        f"version: \"{version}\"\n"
        "date-released: \"2026-12-08\"\n"
        "authors:\n"
        "  - family-names: Slaven\n"
        "    given-names: Michael\n"
    )
    homebrew = f"env:\n  HOMEBREW_VERSION: {version}\n  HOMEBREW_VERSION: {version}\n"
    files = {
        "CITATION.cff": citation,
        "README.md": "# VectorWarp\n",
        "CMakeLists.txt": "cmake_minimum_required(VERSION 3.24)\n",
        "src/blah2.cpp": "int main() { return 0; }\n",
        "api/server.js": "console.log('api');\n",
        "html/index.html": "<html></html>\n",
        "packaging/artifact-plan.json": (ROOT / "packaging/artifact-plan.json").read_text(),
        "packaging/node-runtime.env": (ROOT / "packaging/node-runtime.env").read_text(),
        "packaging/macos/launcher.c": "int main(void) { return 0; }\n",
        "test/gpu/product_parity_test.py": "# parity\n",
        "script/compute_ci_input_hashes.py": (ROOT / "script/compute_ci_input_hashes.py").read_text(),
        "script/verify-release-citation.py": (ROOT / "script/verify-release-citation.py").read_text(),
        "script/verify-release-ci.py": (ROOT / "script/verify-release-ci.py").read_text(),
        "script/verify-release-soak.py": (ROOT / "script/verify-release-soak.py").read_text(),
        "script/artifact-plan.py": (ROOT / "script/artifact-plan.py").read_text(),
        "tools/vectorwarp_soak_identity.py": (ROOT / "tools/vectorwarp_soak_identity.py").read_text(),
        "tools/vectorwarp_two_node_soak.py": (ROOT / "tools/vectorwarp_two_node_soak.py").read_text(),
        ".github/workflows/homebrew.yml": homebrew,
    }
    for rel, content in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
    _git(root, "add", ".")
    _git(root, "commit", "-m", f"prepare {version}")
    return root, _git(root, "rev-parse", "HEAD")


class ReleaseReadinessTest(unittest.TestCase):
    def test_tag_last_readiness_passes_when_all_pins_and_main_workflows_are_green(self):
        with tempfile.TemporaryDirectory(prefix="vw-ready-ok-") as temp:
            repo, sha = _create_release_fixture_repo(Path(temp), version="0.1.47")

            def fake_collect(source, exclude_run_id="", workflows=(), branch="main"):
                self.assertEqual(source, sha)
                self.assertEqual(branch, "main")
                return {
                    "schema": 1,
                    "repository": readiness.REPOSITORY,
                    "sourceCommit": source,
                    "workflows": [
                        {"workflow": wf, "runId": 500 + idx, "runAttempt": 1, "url": f"https://example/{idx}"}
                        for idx, wf in enumerate(workflows)
                    ],
                }

            report = readiness.evaluate_readiness(
                "0.1.47",
                root=repo,
                check_remote=False,
                collector=fake_collect,
            )
            self.assertTrue(report["readyToTag"])
            self.assertEqual(report["tag"], "v0.1.47")
            self.assertEqual(report["sourceCommit"], sha)
            self.assertEqual(len(report["workflows"]["workflows"]), len(readiness.REQUIRED_MAIN_WORKFLOWS))
            cmds = readiness.format_publish_commands(report)
            self.assertIn(f"git tag -a v0.1.47 {sha}", cmds)
            self.assertIn("publish=true", cmds)

    def test_refuses_dirty_tree_or_existing_tag_or_version_pin_drift(self):
        with tempfile.TemporaryDirectory(prefix="vw-ready-fail-") as temp:
            repo, sha = _create_release_fixture_repo(Path(temp), version="0.1.47")

            # Dirty working tree rejected
            (repo / "README.md").write_text("# dirty\n")
            with self.assertRaisesRegex(ValueError, "dirty"):
                readiness.evaluate_readiness("0.1.47", root=repo, local_only=True)
            _git(repo, "checkout", "--", "README.md")

            # Mismatched CITATION / Homebrew version rejected
            with self.assertRaisesRegex(ValueError, "does not match release tag"):
                readiness.evaluate_readiness("0.1.48", root=repo, local_only=True)

            # Homebrew pin drift rejected even when CITATION matches
            (repo / ".github/workflows/homebrew.yml").write_text("env:\n  HOMEBREW_VERSION: 0.1.46\n")
            _git(repo, "add", ".github/workflows/homebrew.yml")
            _git(repo, "commit", "-m", "drift homebrew pin")
            with self.assertRaisesRegex(ValueError, "HOMEBREW_VERSION pins"):
                readiness.evaluate_readiness("0.1.47", root=repo, local_only=True)

            # Fix Homebrew pin, then create existing tag -> burned tag guard rejects
            (repo / ".github/workflows/homebrew.yml").write_text("env:\n  HOMEBREW_VERSION: 0.1.47\n")
            _git(repo, "add", ".github/workflows/homebrew.yml")
            _git(repo, "commit", "-m", "fix homebrew pin")
            _git(repo, "tag", "v0.1.47")
            with self.assertRaisesRegex(ValueError, "already exists locally"):
                readiness.evaluate_readiness("0.1.47", root=repo, local_only=True)

    def test_refuses_when_candidate_run_id_or_workflow_fails(self):
        with tempfile.TemporaryDirectory(prefix="vw-ready-wf-") as temp:
            repo, sha = _create_release_fixture_repo(Path(temp), version="0.1.47")

            def failing_collect(source, exclude_run_id="", workflows=(), branch="main"):
                raise ValueError("macos-standalone.yml: no main run for exact source " + source)

            with self.assertRaisesRegex(ValueError, "macos-standalone.yml"):
                readiness.evaluate_readiness("0.1.47", root=repo, check_remote=False, collector=failing_collect)

            def passing_collect(source, exclude_run_id="", workflows=(), branch="main"):
                return {
                    "schema": 1,
                    "repository": readiness.REPOSITORY,
                    "sourceCommit": source,
                    "workflows": [
                        {"workflow": wf, "runId": 999 if wf == "release-packages.yml" else 100, "runAttempt": 1}
                        for wf in workflows
                    ],
                }

            with self.assertRaisesRegex(ValueError, "does not match latest green"):
                readiness.evaluate_readiness(
                    "0.1.47",
                    root=repo,
                    candidate_run_id="888",
                    check_remote=False,
                    collector=passing_collect,
                )

    def test_macos_release_agent_tag_last_fallback_and_fail_closed_tag_failure(self):
        sha, tag = "a" * 40, "v1.2.3"
        job = dict(
            name="Sign RPMs and create reviewable draft release",
            status="completed",
            conclusion="success",
            head_sha=sha,
            run_id=77,
        )
        hosted = {"workflows": [{"workflow": "ci.yml", "runId": 1}]}
        mac_main = {"workflows": [{"workflow": "macos-standalone.yml", "runId": 44}]}
        signed = {"workflows": [{"runId": 77, "runAttempt": 1}]}

        # When no tag run of macos-standalone exists, fall back cleanly to exact-SHA main run.
        collect = mock.Mock(side_effect=[
            hosted,
            ValueError(f"macos-standalone.yml: no {tag} run for exact source {sha}"),
            mac_main,
            signed,
        ])
        with mock.patch.object(agent.runpy, "run_path",
                return_value={"collect": collect, "require": release_ci.require}), \
                mock.patch.object(agent, "json_command", return_value={"total_count": 1, "jobs": [job]}):
            self.assertEqual(agent.reviewed_runs(tag, sha), {"linux_run": 77, "mac_run": 44})

        # When a tag run DOES exist and failed, DO NOT fall back to an older green main run!
        collect_failed = mock.Mock(side_effect=[
            hosted,
            ValueError(f"macos-standalone.yml: latest same-source {tag} run 99 is completed/failure"),
            mac_main,
            signed,
        ])
        with mock.patch.object(agent.runpy, "run_path",
                return_value={"collect": collect_failed, "require": release_ci.require}), \
                mock.patch.object(agent, "json_command", return_value={"total_count": 1, "jobs": [job]}):
            with self.assertRaisesRegex(ValueError, "completed/failure"):
                agent.reviewed_runs(tag, sha)


if __name__ == "__main__":
    unittest.main()
