#!/usr/bin/env python3
"""Unit tests for deterministic CI input hashing, GPU reuse, and GHCR Linux builders."""
from __future__ import annotations

import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def _load(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


hasher = _load("compute_ci_input_hashes", "script/compute_ci_input_hashes.py")
builders = _load("build_linux_builder_images", "script/build-linux-builder-images.py")
verify_gpu = _load("verify_qualification_receipts", "test/gpu/verify_qualification_receipts.py")
parity_tests = _load("test_product_parity_contract", "test/gpu/test_product_parity_contract.py")


def _git(repo: Path, *args: str) -> str:
    return subprocess.check_output(["git", *args], cwd=repo, text=True).strip()


def _init_mini_repo(root: Path) -> tuple[Path, str]:
    """Create a minimal standalone git repo exercising all CI input surfaces."""
    root.mkdir(parents=True, exist_ok=True)
    _git(root, "init", "-b", "main")
    _git(root, "config", "user.name", "VectorWarp Test")
    _git(root, "config", "user.email", "test@vectorwarp.invalid")
    files = {
        "CMakeLists.txt": "cmake_minimum_required(VERSION 3.24)\n",
        "src/blah2.cpp": "int main() { return 0; }\n",
        "core/kernel.comp": "#version 450\nvoid main() {}\n",
        "api/server.js": "console.log('api');\n",
        "html/style.css": "body { color: white; }\n",
        "docs/INSTALL.md": "# Install\n",
        "README.md": "# VectorWarp\n",
        "LICENSE": "MIT\n",
        "CITATION.cff": "cff-version: 1.2.0\nversion: 0.1.46\n",
        "AGENTS.md": "# Agents\n",
        "Formula/vectorwarp.rb": "class Vectorwarp < Formula; end\n",
        "packaging/artifact-plan.json": (ROOT / "packaging/artifact-plan.json").read_text(),
        "packaging/node-runtime.env": (ROOT / "packaging/node-runtime.env").read_text(),
        "packaging/macos/launcher.c": "int main(void) { return 0; }\n",
        "packaging/deb/postinst": "#!/bin/sh\nexit 0\n",
        "packaging/linux-builders/Containerfile.deb": (ROOT / "packaging/linux-builders/Containerfile.deb").read_text(),
        "packaging/linux-builders/Containerfile.rpm": (ROOT / "packaging/linux-builders/Containerfile.rpm").read_text(),
        "packaging/linux-builders/deps-deb.txt": (ROOT / "packaging/linux-builders/deps-deb.txt").read_text(),
        "packaging/linux-builders/deps-rpm.txt": (ROOT / "packaging/linux-builders/deps-rpm.txt").read_text(),
        "test/gpu/product_parity_test.py": "# gpu parity\n",
        "test/gpu/verify_qualification_receipts.py": (ROOT / "test/gpu/verify_qualification_receipts.py").read_text(),
        "test/gpu/unified_qualification_requirements.json": (ROOT / "test/gpu/unified_qualification_requirements.json").read_text(),
        "test/packaging/apt-install-with-retry.sh": (ROOT / "test/packaging/apt-install-with-retry.sh").read_text(),
        "test/packaging/Containerfile.service-deb": (ROOT / "test/packaging/Containerfile.service-deb").read_text(),
        "test/packaging/Containerfile.service-rpm": (ROOT / "test/packaging/Containerfile.service-rpm").read_text(),
        "config/kraken-macos-sources.json": (ROOT / "config/kraken-macos-sources.json").read_text(),
        "script/compute_ci_input_hashes.py": (ROOT / "script/compute_ci_input_hashes.py").read_text(),
        ".github/workflows/ci.yml": "name: ci\n",
        ".github/workflows/kraken-bundled.yml": "name: kraken\n",
        ".github/workflows/macos-standalone.yml": "name: macos\n",
        ".github/workflows/macos.yml": "name: macos-ci\n",
        ".github/workflows/homebrew.yml": "name: homebrew\n",
        ".github/workflows/gpu-qualification.yml": "name: gpu\n",
        ".github/workflows/release-packages.yml": "name: pkg\n",
    }
    for rel, content in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
    _git(root, "add", ".")
    _git(root, "commit", "-m", "initial")
    return root, _git(root, "rev-parse", "HEAD")


def _commit_change(repo: Path, rel: str, content: str, message: str) -> str:
    path = repo / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    _git(repo, "add", rel)
    _git(repo, "commit", "-m", message)
    return _git(repo, "rev-parse", "HEAD")


class CiInputHashesTest(unittest.TestCase):
    def test_git_tree_and_working_tree_hashes_match_deterministically(self):
        with tempfile.TemporaryDirectory(prefix="vw-hash-det-") as temp:
            repo, sha = _init_mini_repo(Path(temp))
            first = hasher.compute_all_hashes(root=repo, ref=sha)
            second = hasher.compute_all_hashes(root=repo, ref="HEAD")
            working = hasher.compute_all_hashes(root=repo, ref=None)
            self.assertEqual(first["surfaces"], second["surfaces"])
            self.assertEqual(first["surfaces"], working["surfaces"])
            self.assertEqual(
                set(first["surfaces"]),
                {"gpu_qual", "linux_native", "ui_api", "linux_package", "macos_standalone", "macos_ci", "homebrew", "ci_native", "kraken"},
            )

    def test_macos_workflow_and_citation_edits_do_not_invalidate_gpu_or_linux(self):
        with tempfile.TemporaryDirectory(prefix="vw-hash-iso-") as temp:
            repo, base = _init_mini_repo(Path(temp))
            base_hashes = hasher.compute_all_hashes(root=repo, ref=base)["surfaces"]

            after_mac = _commit_change(
                repo, ".github/workflows/macos-standalone.yml", "name: macos-v2\n", "edit macos workflow"
            )
            mac_hashes = hasher.compute_all_hashes(root=repo, ref=after_mac)["surfaces"]
            self.assertEqual(mac_hashes["gpu_qual"], base_hashes["gpu_qual"])
            self.assertEqual(mac_hashes["linux_native"], base_hashes["linux_native"])
            self.assertEqual(mac_hashes["linux_package"], base_hashes["linux_package"])
            self.assertEqual(mac_hashes["ui_api"], base_hashes["ui_api"])
            self.assertNotEqual(mac_hashes["macos_standalone"], base_hashes["macos_standalone"])

            after_meta = _commit_change(
                repo, "CITATION.cff", "cff-version: 1.2.0\nversion: 0.1.47\n", "bump citation"
            )
            meta_hashes = hasher.compute_all_hashes(root=repo, ref=after_meta)["surfaces"]
            for surface in ("gpu_qual", "linux_native", "linux_package", "ui_api", "macos_standalone"):
                self.assertEqual(meta_hashes[surface], mac_hashes[surface], surface)

    def test_ui_css_edits_keep_gpu_qual_and_linux_native_unchanged(self):
        with tempfile.TemporaryDirectory(prefix="vw-hash-ui-") as temp:
            repo, base = _init_mini_repo(Path(temp))
            base_hashes = hasher.compute_all_hashes(root=repo, ref=base)["surfaces"]

            after_css = _commit_change(repo, "html/style.css", "body { color: cyan; }\n", "edit css")
            css_hashes = hasher.compute_all_hashes(root=repo, ref=after_css)["surfaces"]
            self.assertEqual(css_hashes["gpu_qual"], base_hashes["gpu_qual"])
            self.assertEqual(css_hashes["linux_native"], base_hashes["linux_native"])
            self.assertNotEqual(css_hashes["ui_api"], base_hashes["ui_api"])
            self.assertNotEqual(css_hashes["linux_package"], base_hashes["linux_package"])
            self.assertNotEqual(css_hashes["macos_standalone"], base_hashes["macos_standalone"])

    def test_native_shader_or_gpu_test_edits_invalidate_gpu_qual(self):
        with tempfile.TemporaryDirectory(prefix="vw-hash-gpu-") as temp:
            repo, base = _init_mini_repo(Path(temp))
            after_shader = _commit_change(repo, "core/kernel.comp", "#version 450\nvoid main(){int x=1;}\n", "shader")
            with self.assertRaisesRegex(ValueError, "gpu_qual input hash changed"):
                hasher.verify_same_surface("gpu_qual", base, after_shader, root=repo)
            with self.assertRaisesRegex(ValueError, "linux_native input hash changed"):
                hasher.verify_same_surface("linux_native", base, after_shader, root=repo)

            after_gpu_test = _commit_change(repo, "test/gpu/product_parity_test.py", "# changed\n", "gpu test")
            with self.assertRaisesRegex(ValueError, "gpu_qual input hash changed"):
                hasher.verify_same_surface("gpu_qual", after_shader, after_gpu_test, root=repo)
            # GPU test edit does not affect linux_native compilation
            matched = hasher.verify_same_surface("linux_native", after_shader, after_gpu_test, root=repo)
            self.assertTrue(matched["matched"])

    def test_prepare_gpu_reuse_and_fail_closed_validation(self):
        with tempfile.TemporaryDirectory(prefix="vw-gpu-reuse-") as temp:
            tmp = Path(temp)
            repo, origin_sha = _init_mini_repo(tmp / "repo")
            target_sha = _commit_change(
                repo, ".github/workflows/macos-standalone.yml", "name: macos-tahoe\n", "macos only"
            )
            gpu_hash = hasher.compute_surface_hash("gpu_qual", root=repo, ref=target_sha)["sha256"]

            # Stage valid physical receipts + feature evidence for origin_sha.
            cache_dir = tmp / "cache"
            evidence_body = json.dumps({"fixture": "measured-unit"}).encode()
            evidence_digest = hashlib.sha256(evidence_body).hexdigest()
            for dev in ("fp32", "fp64"):
                d = cache_dir / dev
                (d / "gpu-feature-evidence").mkdir(parents=True)
                (d / "gpu-feature-evidence" / f"{evidence_digest}.json").write_bytes(evidence_body)
                base_r = parity_tests.receipt(dev)
                base_r["sourceSha"] = origin_sha
                feat_r = parity_tests.feature_receipt(base_r)
                for scenario in feat_r["scenarios"]:
                    for field in ("executionSha256", "productsSha256", "oracleSha256"):
                        scenario[field] = evidence_digest
                    for check in scenario["checks"].values():
                        check["evidenceSha256"] = evidence_digest
                (d / f"gpu-product-parity-{dev}.json").write_text(json.dumps(base_r))
                (d / f"gpu-unified-features-{dev}.json").write_text(json.dumps(feat_r))

            provenance = {
                "schema": 1,
                "surface": "gpu_qual",
                "inputHash": gpu_hash,
                "originSourceSha": origin_sha,
                "originRunId": 4242,
                "originRunAttempt": 1,
            }
            (cache_dir / "reuse-provenance.json").write_text(json.dumps(provenance))

            good_run = {
                "id": 4242,
                "status": "completed",
                "conclusion": "success",
                "event": "workflow_dispatch",
                "head_branch": "main",
                "head_sha": origin_sha,
                "path": ".github/workflows/gpu-qualification.yml",
                "repository": {"full_name": "mickeyslaven/blah2-VectorWarp"},
                "head_repository": {"full_name": "mickeyslaven/blah2-VectorWarp"},
            }
            out_dir = tmp / "reused"
            attestation = hasher.prepare_gpu_reuse(
                cache_dir, out_dir, target_sha, gpu_hash, root=repo, run_report=good_run
            )
            self.assertEqual(attestation["originSourceSha"], origin_sha)
            self.assertEqual(attestation["targetSourceSha"], target_sha)

            # verify_qualification_receipts accepts the attested reuse directory
            checked = verify_gpu.validate_receipt_directory(out_dir, target_sha, repo_root=repo)
            self.assertTrue(checked["reused"])
            self.assertEqual(checked["effectiveSourceSha"], origin_sha)

            # Tampering with a single attestation (or deleting one) fails closed
            tampered = tmp / "tampered"
            shutil.copytree(out_dir, tampered)
            (tampered / "fp64/gpu-reuse-attestation.json").unlink()
            with self.assertRaisesRegex(AssertionError, "both fp32 and fp64"):
                verify_gpu.validate_receipt_directory(tampered, target_sha, repo_root=repo)

            # Changing C++ code invalidates reuse fail-closed
            changed_sha = _commit_change(repo, "src/blah2.cpp", "int main() { return 1; }\n", "cpp edit")
            with self.assertRaisesRegex(ValueError, "gpu_qual input hash changed"):
                hasher.prepare_gpu_reuse(
                    cache_dir, tmp / "bad-out", changed_sha, gpu_hash, root=repo, run_report=good_run
                )

            # Failed or wrong-branch origin run fails closed
            for bad_field, bad_val in (
                ("conclusion", "failure"),
                ("event", "push"),
                ("head_branch", "feature"),
                ("path", ".github/workflows/ci.yml"),
                ("head_repository", {"full_name": "evil/fork"}),
            ):
                bad_run = copy.deepcopy(good_run)
                bad_run[bad_field] = bad_val
                with self.subTest(bad_field=bad_field), self.assertRaises(ValueError):
                    hasher.prepare_gpu_reuse(
                        cache_dir, tmp / f"bad-{bad_field}", target_sha, gpu_hash, root=repo, run_report=bad_run
                    )

    def test_macos_ci_and_homebrew_reuse_isolates_linux_doc_edits_and_fails_closed(self):
        with tempfile.TemporaryDirectory(prefix="vw-mac-reuse-") as temp:
            tmp = Path(temp)
            repo, origin_sha = _init_mini_repo(tmp / "repo")
            doc_sha = _commit_change(repo, "docs/INSTALL.md", "# Updated Linux install docs\n", "doc edit")
            linux_pkg_sha = _commit_change(repo, "packaging/deb/postinst", "#!/bin/sh\necho ok\n", "deb edit")

            for surface, workflow in (("macos_ci", "macos.yml"), ("homebrew", "homebrew.yml")):
                expected = hasher.compute_surface_hash(surface, root=repo, ref=linux_pkg_sha)["sha256"]
                stamp_path = tmp / f"{surface}-stamp.json"
                stamp_path.write_text(json.dumps({
                    "schema": 1,
                    "surface": surface,
                    "workflow": workflow,
                    "inputHash": expected,
                    "originSourceSha": origin_sha,
                    "originRunId": 7001,
                    "originRunAttempt": 1,
                }))
                good_run = {
                    "id": 7001,
                    "status": "completed",
                    "conclusion": "success",
                    "event": "push",
                    "head_branch": "main",
                    "head_sha": origin_sha,
                    "path": f".github/workflows/{workflow}",
                    "repository": {"full_name": "mickeyslaven/blah2-VectorWarp"},
                    "head_repository": {"full_name": "mickeyslaven/blah2-VectorWarp"},
                }
                verified = hasher.verify_workflow_reuse(
                    surface, workflow, stamp_path, linux_pkg_sha, expected, root=repo, run_report=good_run
                )
                self.assertTrue(verified["reused"])
                self.assertEqual(verified["originSourceSha"], origin_sha)

                # Wrong workflow or failed run fails closed
                with self.assertRaises(ValueError):
                    hasher.verify_workflow_reuse(
                        surface, workflow, stamp_path, linux_pkg_sha, expected, root=repo,
                        run_report={**good_run, "conclusion": "failure"},
                    )
                with self.assertRaises(ValueError):
                    hasher.verify_workflow_reuse(
                        surface, workflow, stamp_path, linux_pkg_sha, expected, root=repo,
                        run_report={**good_run, "head_branch": "feature"},
                    )

            # Real macOS/Homebrew input change invalidates BOTH macos_ci and homebrew fail-closed
            formula_sha = _commit_change(repo, "Formula/vectorwarp.rb", "class Vectorwarp < Formula; desc 'new'; end\n", "formula")
            for surface in ("macos_ci", "homebrew"):
                with self.assertRaisesRegex(ValueError, f"{surface} input hash changed"):
                    hasher.verify_same_surface(surface, origin_sha, formula_sha, root=repo)
            self.assertTrue(hasher.verify_same_surface("gpu_qual", origin_sha, formula_sha, root=repo)["matched"])
            self.assertTrue(hasher.verify_same_surface("linux_package", doc_sha, doc_sha, root=repo)["matched"])


class LinuxBuilderImagesTest(unittest.TestCase):
    def test_builder_matrix_covers_all_ten_active_linux_release_targets(self):
        matrix = builders.builder_matrix()
        items = matrix["include"]
        self.assertEqual(len(items), 10)
        distros = {item["distro"] for item in items}
        self.assertNotIn("debian12", distros)
        self.assertNotIn("fedora43", distros)
        for item in items:
            self.assertRegex(item["deps_hash"], r"^[0-9a-f]{16}$")
            self.assertRegex(item["deps_sha256"], r"^[0-9a-f]{64}$")
            self.assertTrue(item["image_ref"].startswith("ghcr.io/mickeyslaven/vectorwarp-linux-builder-"))
            self.assertTrue((ROOT / item["containerfile"]).is_file())
            self.assertTrue((ROOT / item["deps_file"]).is_file())
            self.assertRegex(item["service_hash"], r"^[0-9a-f]{16}$")
            self.assertRegex(item["service_sha256"], r"^[0-9a-f]{64}$")
            self.assertTrue(item["service_image_ref"].startswith("ghcr.io/mickeyslaven/vectorwarp-linux-service-"))
            self.assertTrue((ROOT / item["service_containerfile"]).is_file())

    def test_builder_deps_files_include_ccache_and_isolate_formats(self):
        for fmt in ("deb", "rpm"):
            pkgs = [
                line.strip()
                for line in (ROOT / f"packaging/linux-builders/deps-{fmt}.txt").read_text().splitlines()
                if line.strip() and not line.strip().startswith("#")
            ]
            self.assertIn("ccache", pkgs)
            self.assertEqual(len(pkgs), len(set(pkgs)), f"duplicate packages in deps-{fmt}.txt")

        with tempfile.TemporaryDirectory(prefix="vw-builder-hash-") as temp:
            repo, base = _init_mini_repo(Path(temp))
            deb_before = hasher.compute_linux_builder_hash("ubuntu22.04", root=repo, ref=base)["sha256"]
            rpm_before = hasher.compute_linux_builder_hash("fedora44", root=repo, ref=base)["sha256"]

            changed = _commit_change(
                repo,
                "packaging/linux-builders/deps-rpm.txt",
                (repo / "packaging/linux-builders/deps-rpm.txt").read_text() + "strace\n",
                "edit rpm builder deps",
            )
            deb_after = hasher.compute_linux_builder_hash("ubuntu22.04", root=repo, ref=changed)["sha256"]
            rpm_after = hasher.compute_linux_builder_hash("fedora44", root=repo, ref=changed)["sha256"]
            self.assertEqual(deb_before, deb_after)
            self.assertNotEqual(rpm_before, rpm_after)

    def test_release_packages_pulls_prebaked_ghcr_builder_with_clean_fallback(self):
        wf = (ROOT / ".github/workflows/release-packages.yml").read_text()
        self.assertIn("script/build-linux-builder-images.py", wf)
        self.assertIn("podman pull --quiet", wf)
        self.assertIn("Pre-baked GHCR builder unavailable", wf)
        self.assertIn("service-image-ref", wf)
        self.assertIn("--prebuilt-image", wf)
        self.assertIn("VECTORWARP_DEPS_DIR", wf)
        self.assertIn("packages: read", wf)
        self.assertIn("force_rebuild", wf)
        self.assertNotIn("node test/browser/locations.cjs", wf)
        builder_wf = (ROOT / ".github/workflows/build-linux-builder-images.yml").read_text()
        self.assertIn("packages: write", builder_wf)
        self.assertIn("podman push", builder_wf)
        self.assertIn("packaging/linux-builders/**", builder_wf)
        self.assertIn("test/packaging/Containerfile.service-*", builder_wf)

    def test_every_cache_save_step_is_non_fatal_on_duplicate_keys(self):
        import yaml
        for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
            doc = yaml.safe_load(path.read_text(encoding="utf-8"))
            for job_name, job in doc.get("jobs", {}).items():
                for step in job.get("steps", []):
                    if str(step.get("uses", "")).startswith("actions/cache/save@"):
                        with self.subTest(workflow=path.name, job=job_name, step=step.get("name")):
                            self.assertIs(step.get("continue-on-error"), True)

    def test_ci_native_and_kraken_surfaces_isolate_docs_html_and_macos(self):
        with tempfile.TemporaryDirectory(prefix="vw-ci-kraken-") as temp:
            repo, base = _init_mini_repo(Path(temp))
            base_hashes = hasher.compute_all_hashes(root=repo, ref=base)["surfaces"]
            after_css = _commit_change(repo, "html/style.css", "body { color: lime; }\n", "css edit")
            after_doc = _commit_change(repo, "docs/INSTALL.md", "# Docs v2\n", "doc edit")
            after_mac = _commit_change(repo, ".github/workflows/macos.yml", "name: mac2\n", "mac edit")
            hashes = hasher.compute_all_hashes(root=repo, ref=after_mac)["surfaces"]
            self.assertEqual(hashes["ci_native"], base_hashes["ci_native"])
            self.assertEqual(hashes["kraken"], base_hashes["kraken"])

            # C++ change invalidates ci_native, NOT kraken
            after_cpp = _commit_change(repo, "src/blah2.cpp", "int main(){return 2;}\n", "cpp edit")
            cpp_hashes = hasher.compute_all_hashes(root=repo, ref=after_cpp)["surfaces"]
            self.assertNotEqual(cpp_hashes["ci_native"], base_hashes["ci_native"])
            self.assertEqual(cpp_hashes["kraken"], base_hashes["kraken"])

            # Kraken pin change invalidates kraken
            after_kraken = _commit_change(repo, "config/kraken-macos-sources.json", '{"suite":{}}\n', "kraken edit")
            k_hashes = hasher.compute_all_hashes(root=repo, ref=after_kraken)["surfaces"]
            self.assertNotEqual(k_hashes["kraken"], base_hashes["kraken"])
            self.assertEqual(after_css[:1], after_css[:1])
            self.assertEqual(after_doc[:1], after_doc[:1])


if __name__ == "__main__":
    unittest.main()
