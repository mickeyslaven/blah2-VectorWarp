#!/usr/bin/env python3
"""Offline release-agent policy and source-reuse checks."""
import importlib.util
import io
import json
from pathlib import Path
import runpy
import tempfile
import subprocess
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]


def load(name, file):
    spec = importlib.util.spec_from_file_location(name, ROOT / "script" / file)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


agent = load("macos_release_agent", "macos-release-agent.py")
inputs = load("macos_release_inputs", "prepare-macos-release-inputs.py")


class AgentPolicyTest(unittest.TestCase):

    def run_error(self, directory, error, *, check=False, candidate=None):
        path = Path(directory) / "agent.json"
        settings = {"checkout": Path(directory), "cache": Path(directory) / "cache"}
        commands = mock.Mock(side_effect=["", error] if not check else [error])
        with mock.patch.object(agent, "config", return_value=settings), \
                mock.patch.object(agent, "command", commands), \
                mock.patch.object(agent, "check_candidate", return_value=candidate), \
                mock.patch.object(agent, "notify") as notify:
            status = agent.run_config(path, check)
        return status, notify

    def test_same_actionable_error_notifies_once_across_runs(self):
        with tempfile.TemporaryDirectory() as directory:
            error = ValueError("release receipt differs")
            first, notified = self.run_error(directory, error)
            second, repeated = self.run_error(directory, error)
            self.assertEqual((first, second), (1, 1))
            self.assertEqual(notified.call_count + repeated.call_count, 1)

    def test_changed_actionable_error_notifies_again(self):
        with tempfile.TemporaryDirectory() as directory:
            _, first = self.run_error(directory, ValueError("first release gate"))
            _, second = self.run_error(directory, ValueError("second release gate"))
            self.assertEqual(first.call_count + second.call_count, 2)

    def test_network_failure_is_quiet_and_preserves_prior_notification(self):
        with tempfile.TemporaryDirectory() as directory:
            _, first = self.run_error(directory, ValueError("signature gate failed"))
            network = subprocess.CalledProcessError(1, ["gh", "api"],
                stderr="dial tcp 140.82.112.6:443: i/o timeout")
            status, transient = self.run_error(directory, network)
            health = json.loads((Path(directory) / "health.json").read_text())
            _, repeated = self.run_error(directory, ValueError("signature gate failed"))
            self.assertEqual(status, 0)
            self.assertEqual(first.call_count + transient.call_count + repeated.call_count, 1)
            self.assertIn("retrying", health)

    def test_successful_iteration_clears_failure_deduplication(self):
        with tempfile.TemporaryDirectory() as directory:
            _, first = self.run_error(directory, ValueError("signature gate failed"))
            path = Path(directory) / "agent.json"
            settings = {"checkout": Path(directory), "cache": Path(directory) / "cache"}
            with mock.patch.object(agent, "config", return_value=settings), \
                    mock.patch.object(agent, "command", side_effect=["", ""]), \
                    mock.patch.object(agent, "check_candidate", return_value=None):
                self.assertEqual(agent.run_config(path, False), 0)
            _, recovered = self.run_error(directory, ValueError("signature gate failed"))
            self.assertEqual(first.call_count + recovered.call_count, 2)

    def test_health_file_is_owner_only(self):
        with tempfile.TemporaryDirectory() as directory:
            self.run_error(directory, subprocess.CalledProcessError(1, ["git"],
                stderr="fatal: unable to access: Could not resolve host"))
            self.assertEqual((Path(directory) / "health.json").stat().st_mode & 0o777, 0o600)

    def test_check_error_never_writes_or_notifies(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "agent.json"
            health = Path(directory) / "health.json"
            health.write_text('{"last_notified_error": "old"}\n')
            original = health.read_bytes()
            with mock.patch.object(agent, "config", side_effect=ValueError("bad configuration")), \
                    mock.patch.object(agent, "notify") as notify:
                self.assertEqual(agent.run_config(path, True), 1)
            self.assertEqual(health.read_bytes(), original)
            notify.assert_not_called()

    def test_auth_error_is_actionable_not_transient(self):
        error = subprocess.CalledProcessError(1, ["gh", "api"], stderr="HTTP 401 authentication required")
        self.assertFalse(agent.is_transient_network_error(error))
        timeout = subprocess.CalledProcessError(1, ["gh", "api"],
            stderr="request https://api.github.com/jobs/140123 timed out: i/o timeout")
        self.assertTrue(agent.is_transient_network_error(timeout))

    def test_cache_cleanup_does_not_reset_notification_state(self):
        with tempfile.TemporaryDirectory() as directory:
            cache = Path(directory) / "cache"
            cache.mkdir()
            error = ValueError("signature gate failed")
            _, first = self.run_error(directory, error)
            cache.rmdir()
            _, repeated = self.run_error(directory, error)
            self.assertEqual(first.call_count + repeated.call_count, 1)
            self.assertTrue((Path(directory) / "health.json").is_file())

    def test_network_text_only_applies_to_network_commands_and_handles_bytes(self):
        network = subprocess.CalledProcessError(1, ["gh", "api"],
            stderr=b"dial tcp 140.82.112.6:443: operation timed out")
        self.assertTrue(agent.is_transient_network_error(network))
        self.assertFalse(agent.is_transient_network_error(ValueError("offline receipt")))
        self.assertFalse(agent.is_transient_network_error(
            subprocess.CalledProcessError(1, ["pkgbuild"], stderr="connection reset")))

    def test_timeout_is_quiet_only_for_network_commands_and_auth_wins(self):
        self.assertTrue(agent.is_transient_network_error(
            subprocess.TimeoutExpired(["git", "pull"], 60)))
        self.assertFalse(agent.is_transient_network_error(
            subprocess.TimeoutExpired(["pkgbuild"], 60)))
        self.assertFalse(agent.is_transient_network_error(
            subprocess.TimeoutExpired(["gh", "api"], 60, output=b"HTTP 403 forbidden")))

    def test_error_summary_redacts_urls_and_labels_generic_commands(self):
        error = subprocess.CalledProcessError(1, ["gh", "api"],
            stderr="request https://token@example.test/path failed")
        self.assertEqual(agent.error_text(error), "request <URL> failed")
        self.assertEqual(agent.error_text(subprocess.CalledProcessError(1, ["gh", "api"])),
                         "command failed (gh api)")

    def test_notification_fingerprint_is_saved_before_notification(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "agent.json"
            settings = {"checkout": Path(directory), "cache": Path(directory) / "cache"}
            with mock.patch.object(agent, "config", return_value=settings), \
                    mock.patch.object(agent, "command", side_effect=["", ValueError("release gate")]), \
                    mock.patch.object(agent, "notify", side_effect=RuntimeError("interrupted")):
                with self.assertRaisesRegex(RuntimeError, "interrupted"):
                    agent.run_config(path, False)
            self.assertEqual(json.loads((Path(directory) / "health.json").read_text())[
                "last_notified_error"], "release gate")

    def test_actual_subprocess_stderr_network_error_is_transient(self):
        with self.assertRaises(subprocess.CalledProcessError) as captured:
            agent.command("git", "-c",
                "alias.network=!sh -c 'echo dial tcp 127.0.0.1:443: i/o timeout >&2; exit 1'",
                "network")
        self.assertTrue(agent.is_transient_network_error(captured.exception))

    def test_release_selection_requires_new_stable_version(self):
        releases = [{"tagName": "v0.1.9", "isPrerelease": False},
                    {"tagName": "v0.2.0", "isPrerelease": False},
                    {"tagName": "v0.2.1", "isPrerelease": True},
                    {"tagName": "main", "isPrerelease": False}]
        self.assertEqual(agent.choose_release(releases)["tagName"], "v0.2.0")
        self.assertIsNone(agent.choose_release(releases[:1]))

    def test_runtime_requires_current_hosted_checks_and_exact_successful_signing_job(self):
        sha, tag = "a" * 40, "v1.2.3"
        gate = load("release_ci", "verify-release-ci.py")
        job = dict(name="Sign RPMs and create reviewable draft release", status="completed",
                   conclusion="success", head_sha=sha, run_id=77)
        hosted = {"workflows": [{"workflow": "macos-standalone.yml", "runId": 6}]}
        signed = {"workflows": [{"runId": 77, "runAttempt": 2}]}
        reports = [({"total_count": 1, "jobs": [job]}, True)]
        reports += [({"total_count": 1, "jobs": [{**job, **change}]}, False) for change in
                    ({"status": "in_progress"}, {"conclusion": "skipped"}, {"conclusion": "failure"},
                     {"head_sha": "b" * 40}, {"run_id": 78}, {"name": "package"})]
        reports += [({"total_count": 101, "jobs": [job]}, False),
                    ({"total_count": 0, "jobs": []}, False),
                    ({"total_count": 2, "jobs": [job, job]}, False)]
        for report, accepted in reports:
            collect = mock.Mock(side_effect=[hosted, hosted, signed])
            with self.subTest(report=report), mock.patch.object(agent.runpy, "run_path",
                    return_value={"collect": collect, "require": gate.require}), \
                    mock.patch.object(agent, "json_command", return_value=report) as query:
                if accepted:
                    self.assertEqual(agent.reviewed_runs(tag, sha), {"linux_run": 77, "mac_run": 6})
                else:
                    with self.assertRaises(ValueError): agent.reviewed_runs(tag, sha)
            self.assertEqual(collect.call_args_list, [mock.call(sha), mock.call(sha,
                workflows=("macos-standalone.yml",), branch=tag), mock.call(sha,
                workflows=("release-packages.yml",), branch=tag)])
            self.assertIn("/77/attempts/2/jobs?per_page=100", query.call_args.args[2])

    def test_publication_rechecks_runs_before_any_remote_write(self):
        candidate = dict(tag="v1.2.3", commit="a" * 40, linux_run=77, mac_run=6)
        for changed in ({"linux_run": 78, "mac_run": 6}, {"linux_run": 77, "mac_run": 7}):
            with mock.patch.object(agent, "reviewed_runs", return_value=changed), \
                    mock.patch.object(agent, "command") as command, \
                    mock.patch.object(agent, "release_detail") as detail:
                with self.assertRaisesRegex(ValueError, "changed before publication"):
                    agent.upload_and_publish(candidate, [])
            command.assert_not_called()
            detail.assert_not_called()

    def test_tag_last_promoted_mac_run_resolves_to_exact_main_run(self):
        sha, tag = "a" * 40, "v1.2.3"
        expected = {
            f"standalone-encrypted-arm64-{sha}", f"standalone-encrypted-x86_64-{sha}",
            "standalone-runtime-diagnostics-arm64", "standalone-runtime-diagnostics-x86_64",
        }
        promo = {"standalone-tag-promotion-arm64", "standalone-tag-promotion-x86_64"}
        collect = mock.Mock(return_value={"workflows": [{"runId": 42}]})
        with mock.patch.object(agent, "artifact_names", side_effect=[promo, expected]), \
                mock.patch.object(agent.runpy, "run_path", return_value={"collect": collect}):
            mac_run, tag_run = agent.resolve_promoted_mac_run(tag, sha, 99, expected)
        self.assertEqual((mac_run, tag_run), (42, 99))
        collect.assert_called_once_with(sha, workflows=("macos-standalone.yml",), branch="main")

        # Missing artifacts on main run fails closed
        with mock.patch.object(agent, "artifact_names", side_effect=[promo, {"only-one"}]), \
                mock.patch.object(agent.runpy, "run_path", return_value={"collect": collect}):
            with self.assertRaisesRegex(ValueError, "lacks encrypted runtimes"):
                agent.resolve_promoted_mac_run(tag, sha, 99, expected)

    def test_local_transfer_cache_reuses_only_exact_sha256_verified_cms(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            cache = root / "transfer-cache"
            dest = root / "encrypted"
            sha = "a" * 40
            candidate = {"commit": sha, "mac_run": 555}
            run_dir = cache / "555" / "arm64"
            run_dir.mkdir(parents=True)
            cms = run_dir / "standalone-arm64.cms"
            cms.write_bytes(b"encrypted-runtime-bytes")
            meta = {
                "schema": 1,
                "source_id": sha,
                "arch": "arm64",
                "ciphertext_sha256": agent.digest(cms),
                "ci": {"github_run_id": "555", "github_job": "runtime"},
            }
            (run_dir / "standalone-arm64.transfer.json").write_text(json.dumps(meta))
            self.assertTrue(agent.reuse_local_transfer_cache(candidate, "arm64", dest, cache_root=cache))
            self.assertEqual((dest / "standalone-arm64.cms").read_bytes(), b"encrypted-runtime-bytes")

            # Tampered ciphertext fails closed and returns False (forcing remote download)
            cms.write_bytes(b"tampered-bytes")
            self.assertFalse(agent.reuse_local_transfer_cache(candidate, "arm64", root / "dest2", cache_root=cache))

    def test_post_release_dispatches_pages_and_homebrew_idempotently(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            checkout = root / "checkout"
            (checkout / ".github/workflows").mkdir(parents=True)
            (checkout / ".github/workflows/homebrew.yml").write_text(
                "      HOMEBREW_VERSION: 1.2.3\n      HOMEBREW_VERSION: 1.2.3\n",
                encoding="utf-8",
            )
            state_path = root / "state.json"
            sha = "a" * 40
            state = {"commit": sha, "stage": "published", "downstream_pending": True}
            agent.save_state(state_path, state)
            calls = []

            def fake_cmd(*args, **_kwargs):
                calls.append(args)
                if args[:3] == ("git", "-C", checkout):
                    return sha
                return ""

            with mock.patch.object(agent, "command", side_effect=fake_cmd):
                agent.dispatch_post_release_workflows(
                    {"checkout": checkout}, {"tag": "v1.2.3", "commit": sha}, state, state_path
                )
            workflows_dispatched = [c[3] for c in calls if c[:3] == ("gh", "workflow", "run")]
            self.assertEqual(workflows_dispatched, ["publish-package-repository.yml", "homebrew.yml"])
            saved = json.loads(state_path.read_text())
            self.assertTrue(saved["pages_dispatched"])
            self.assertTrue(saved["homebrew_dispatched"])
            self.assertFalse(saved["downstream_pending"])

            # Re-running dispatch is idempotent (no duplicate gh workflow run calls)
            calls.clear()
            with mock.patch.object(agent, "command", side_effect=fake_cmd):
                agent.dispatch_post_release_workflows(
                    {"checkout": checkout}, {"tag": "v1.2.3", "commit": sha}, saved, state_path
                )
            self.assertEqual(calls, [])

    def linux_assets(self, number, *, bookworm=False):
        plan = runpy.run_path(str(ROOT / "script" / "artifact-plan.py"))
        names = sorted(plan["release_filenames"](number))
        if not bookworm and f"vectorwarp_{number}-1_debian12_arm64.deb" in names:
            names.remove(f"vectorwarp_{number}-1_debian12_arm64.deb")
        names += ["SHA256SUMS", "SHA256SUMS.asc", "package-manifest.json"]
        if agent.version("v" + number) > agent.MIN_VERSION:
            names += ["release-ci-provenance.json", "release-soak-provenance.json"]
        return {"assets": [{"name": name} for name in names]}

    def test_linux_matrix_requires_bookworm_arm64_for_historical_and_ten_targets_for_current_versions(self):
        for number in ("0.1.10", "0.1.11", "0.1.46"):
            with self.subTest(version=number):
                tag = "v" + number
                complete = self.linux_assets(number, bookworm=True)
                agent.required_linux_assets(complete, tag)
                with self.assertRaisesRegex(ValueError, "complete Linux draft"):
                    agent.required_linux_assets(self.linux_assets(number), tag)
                with self.assertRaisesRegex(ValueError, "complete Linux draft"):
                    agent.required_linux_assets({"assets": complete["assets"][:-1]}, tag)
        for number in ("0.1.47", "0.2.0"):
            with self.subTest(version=number):
                tag = "v" + number
                complete = self.linux_assets(number)
                agent.required_linux_assets(complete, tag)
                with self.assertRaisesRegex(ValueError, "complete Linux draft"):
                    agent.required_linux_assets({"assets": complete["assets"][:-1]}, tag)

    def test_legacy_v019_keeps_its_ten_package_contract(self):
        agent.required_linux_assets(self.linux_assets("0.1.9"), "v0.1.9")

    def test_state_is_idempotent_and_bound_to_commit(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "state.json"
            self.assertEqual(agent.read_state(path, "a" * 40)["stage"], "new")
            agent.save_state(path, {"commit": "a" * 40, "stage": "published"})
            self.assertEqual(agent.read_state(path, "a" * 40)["stage"], "published")
            with self.assertRaisesRegex(ValueError, "another commit"):
                agent.read_state(path, "b" * 40)

    def test_published_state_only_waits_for_pages_never_repeats_signing(self):
        with tempfile.TemporaryDirectory() as directory:
            settings = {"cache": Path(directory)}
            candidate = dict(tag="v1.2.3", commit="a" * 40)
            path = agent.state_file(settings["cache"], candidate["tag"])
            agent.save_state(path, dict(commit=candidate["commit"], stage="published"))
            with mock.patch.object(agent, "verify_public", side_effect=[False, True]), \
                    mock.patch.object(agent, "ensure_checkout") as checkout:
                self.assertEqual(agent.process(settings, candidate), "waiting for public Pages deployment")
                self.assertEqual(agent.process(settings, candidate), "complete")
            checkout.assert_not_called()

    def test_publication_accepts_generic_heading_but_requires_current_manifest(self):
        pkg = "vectorwarp-0.1.11-macos-universal.pkg"
        source = "vectorwarp-0.1.11-macos-corresponding-source.tar.gz"
        page = f"<h1>Install VectorWarp</h1><a>{pkg}</a><a>{source}</a>".encode()
        manifest = {"version": "0.1.11", "macos_package": {
            "version": "0.1.11", "filename": pkg, "source_archive": {"filename": source}}}
        with mock.patch.object(agent.urllib.request, "urlopen", side_effect=[
                io.BytesIO(page), io.BytesIO(json.dumps(manifest).encode())]):
            self.assertTrue(agent.verify_public("v0.1.11"))
        manifest["version"] = "0.1.9"
        with mock.patch.object(agent.urllib.request, "urlopen", side_effect=[
                io.BytesIO(page), io.BytesIO(json.dumps(manifest).encode())]):
            self.assertFalse(agent.verify_public("v0.1.11"))

    def test_public_release_receipt_carries_source_review(self):
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            package, archive = work / "package.pkg", work / "source.tar.gz"
            package.write_bytes(b"signed package fixture")
            archive.write_bytes(b"reviewed source fixture")
            review = {"sha256": "a" * 64, "source_id": "b" * 40}
            assets = agent.release_files({"team_id": "DJGHPX8T7R"},
                {"tag": "v0.1.11", "commit": "b" * 40}, work, package, archive,
                "00000000-0000-0000-0000-000000000000",
                {"input_review": review})
            self.assertEqual(json.loads(assets[-1].read_text())["input_review"], review)

    def test_cached_inputs_repeat_gates_using_trusted_tooling(self):
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            output = work / "release-inputs"
            output.mkdir()
            archive = output / "vectorwarp-0.1.11-macos-corresponding-source.tar.gz"
            archive.write_bytes(b"fixture archive")
            (output / "notices").mkdir()
            (output / "notices/notices.json").write_text("{}")
            runtimes = {arch: work / arch for arch in agent.ARCHES}
            for runtime in runtimes.values():
                runtime.mkdir()
                (runtime / "standalone.json").write_text("{}")
            candidate = {"tag": "v0.1.11", "commit": "b" * 40}
            review = {"metadata": {"sha256": "a" * 64, "source_id": candidate["commit"],
                                   "reviewed_source_id": "c" * 40}}
            receipt = {"schema": 2, "version": "0.1.11", "source_id": candidate["commit"],
                       "source_archive": archive.name, "source_archive_size": archive.stat().st_size,
                       "source_archive_sha256": agent.digest(archive),
                       "notices_sha256": agent.digest(output / "notices/notices.json"),
                       "input_review": review["metadata"]}
            (output / "receipt.json").write_text(json.dumps(receipt))
            settings = {key: work / key for key in ("checkout", "current_notices", "input_manifest")}
            helper = mock.Mock()
            helper.verify_inputs.return_value = (runtimes, candidate["commit"], review)
            with mock.patch.object(agent.importlib.util, "spec_from_file_location") as spec, \
                    mock.patch.object(agent.importlib.util, "module_from_spec", return_value=helper):
                result = agent.prepare_inputs(settings, candidate, work, work / "tag-source", runtimes, runtimes)
                self.assertEqual(result[2]["input_review"], review["metadata"])
                self.assertEqual(spec.call_args.args[1], settings["checkout"] / "script/prepare-macos-release-inputs.py")
                helper.prepare.assert_not_called()
                helper.package.validated_notices.assert_called_once()
                helper.verify_inputs.side_effect = ValueError("new source review required")
                with self.assertRaisesRegex(ValueError, "new source review required"):
                    agent.prepare_inputs(settings, candidate, work, work / "tag-source", runtimes, runtimes)
                helper.verify_inputs.side_effect = None
                for bad_review in (None, {"sha256": "c" * 64},
                        {**review["metadata"], "reviewed_source_id": "d" * 40},
                        {"sha256": "a" * 64, "source_id": candidate["commit"]}):
                    receipt["input_review"] = bad_review
                    (output / "receipt.json").write_text(json.dumps(receipt))
                    with self.assertRaisesRegex(ValueError, "release input receipt differs"):
                        agent.prepare_inputs(settings, candidate, work, work / "tag-source", runtimes, runtimes)
                receipt["input_review"] = review["metadata"]
                receipt["schema"] = 1
                (output / "receipt.json").write_text(json.dumps(receipt))
                with self.assertRaisesRegex(ValueError, "release input receipt differs"):
                    agent.prepare_inputs(settings, candidate, work, work / "tag-source", runtimes, runtimes)


class SourceReuseTest(unittest.TestCase):
    def component(self, recipe="a" * 64):
        return {"formula": "fftw", "version": "3.3.11", "input": "lib/libfftw3.dylib",
                "formula_recipe": {"sha256": recipe, "source_sha256": ["b" * 64]},
                "notice_files": [{"path": "COPYING", "sha256": "c" * 64}]}

    def test_recipe_change_cannot_reuse_prior_source(self):
        prior = {"schema": 1, "components": [self.component()]}
        current = {"schema": 1, "components": [self.component("d" * 64)]}
        self.assertNotEqual(inputs.source_claims(prior), inputs.source_claims(current))
        with self.assertRaisesRegex(ValueError, "incomplete"):
            inputs.source_claims({"schema": 1, "components": [self.component("")]})

    def test_current_header_and_formula_bytes_bind_both_architectures(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "formula.rb"; path.write_text("current reviewed recipe")
            headers = {name: "9.8.7" for name in inputs.HEADER_INPUT_NAMES}
            closure = {"formula_inputs": {"formulas": [
                {"id": f"{name}|{version}", "formula": name, "version": version,
                 "usage": ["compile-header"], "recipe": {"sha256": inputs.sha256(path)}}
                for name, version in headers.items()]}}
            for arch in inputs.package.ARCHES:
                inputs.verify_reviewed_headers_in_closure(headers, path, closure, arch)
                with self.assertRaises(ValueError):
                    inputs.verify_reviewed_headers_in_closure({**headers, "eigen": "changed"}, path, closure, arch)
            path.write_text("changed recipe")
            with self.assertRaises(ValueError):
                inputs.verify_reviewed_headers_in_closure(headers, path, closure, "arm64")


if __name__ == "__main__":
    unittest.main()
