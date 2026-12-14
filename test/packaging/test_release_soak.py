#!/usr/bin/env python3
"""Offline negative controls for exact-candidate promotion (no build or device)."""
import copy
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("release_soak", ROOT / "script/verify-release-soak.py")
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)
SOURCE = "a" * 40
HASH = "b" * 64


def fixture():
    run = {"id": "123", "attempt": 1}
    node = {"release": "/opt/vectorwarp/current", "artifactSha256": HASH,
            "endpoint": "http://127.0.0.1:3000", "ssh": None,
            "disk": {"path": "/var/lib", "minimumFreeBytes": 200_000_000_000},
            "qualifications": {"radar-behavior": HASH, "physical-gpu": HASH},
            "configSha256": HASH, "packageFilename": "vectorwarp_1.2.3_amd64.deb",
            "packageSha256": HASH,
            "hostIdSha256": "c" * 64,
            "acceleration": "vulkan", "clutterAcceleration": "vulkan", "maximumCadenceMs": 600,
            "runtimeModules": {unit: {} for unit in gate.identity.UNITS},
            "runtimeExecutables": {unit: {"path": "/bin/" + unit, "sha256": HASH}
                                   for unit in gate.identity.UNITS}}
    binding = {"schema": 3, "sourceCommit": SOURCE, "candidateRunId": "123",
               "monitorMinimumFreeBytes": 200_000_000_000,
               "regressionPolicySha256": "d" * 64,
               "candidateRunAttempt": 1, "nodes": {name: copy.deepcopy(node)
                                                  for name in ("homeportal", "hp")}}
    binding["nodes"]["hp"]["hostIdSha256"] = "e" * 64
    raw = json.dumps(binding)
    summary = {"schema": 3, "startedEpoch": 99400, "releaseAccepted": True, "startupAccepted": True,
               "steadyStateAccepted": True, "latestHealthy": True,
               "diagnosticWindow": False, "latestFailures": [], "startupFailures": [],
               "releaseBinding": {"expected": binding, "sha256": hashlib.sha256(raw.encode()).hexdigest(),
                   "monitorSha256": gate.identity.file_hash(ROOT / "tools/vectorwarp_two_node_soak.py"),
                   "probeSha256": gate.identity.file_hash(ROOT / "tools/vectorwarp_soak_identity.py")},
               "cleanWindow": {"policy": {"cleanWindowSeconds": 600, "maximumSampleGapSeconds": 180},
                   "cleanSeconds": 600, "cleanSamples": 11, "lastSampleEpoch": 100000,
                   "cleanSinceEpoch": 99400, "startupAccepted": True, "startupFailures": [],
                   "steadyStateAccepted": True},
               "latest": {"epoch": 100000, "healthy": True, "failures": [], "nodes": {},
                   "monitorFreeBytes": 300_000_000_000,
                   "regressionEvidence": {"schema": 3,
                       "evaluationMode": "frozen-baseline-prospective-operational-v1",
                       "bindingSha256": hashlib.sha256(raw.encode()).hexdigest(),
                       "policySha256": "d" * 64,
                       "nodes": {name: {"retiredCpis": 0, "retiredSamples": 0,
                           "checks": {key: {"accepted": True, "status": "accepted", "evidenceSha256": "f" * 64}
                                      for key in gate.monitor.REGRESSION_CHECKS},
                           "qualifications": node["qualifications"]} for name in binding["nodes"]},
                       "evidenceSha256": "f" * 64, "evaluationStartEpoch": 99400,
                       "evaluatedThroughEpoch": 100000, "regressionDetected": False}}}
    for name, expected in binding["nodes"].items():
        summary["latest"]["nodes"][name] = {"status": {"build": {"commit": SOURCE},
            "loadedRevision": HASH, "configRevision": HASH}, "process": copy.deepcopy(expected)}
        summary["latest"]["nodes"][name]["process"]["disk"] = {
            "path": "/var/lib", "freeBytes": 300_000_000_000}
    return {"bindingJson": raw, "summary": summary}, run, binding


class ExactCandidatePromotion(unittest.TestCase):
    def test_candidate_must_be_successful_same_source_main_workflow(self):
        valid = {"id": 123, "run_attempt": 1, "status": "completed", "conclusion": "success",
                 "event": "workflow_dispatch", "head_branch": "main", "head_sha": SOURCE,
                 "path": ".github/workflows/release-packages.yml",
                 "repository": {"full_name": gate.REPOSITORY},
                 "head_repository": {"full_name": gate.REPOSITORY}}
        self.assertEqual(gate.candidate(valid, SOURCE, "123", "456")["id"], "123")
        for key, value in (("event", "pull_request"), ("head_sha", "c" * 40),
                           ("head_branch", "other"), ("conclusion", "failure"),
                           ("path", "untrusted.yml"), ("run_attempt", 0),
                           ("head_repository", {"full_name": "fork/repo"})):
            with self.subTest(key=key), self.assertRaises(ValueError):
                gate.candidate({**valid, key: value}, SOURCE, "123", "456")
        with self.assertRaises(ValueError):
            gate.candidate(valid, SOURCE, "123", "123")

    def test_complete_ten_minute_receipt_is_accepted(self):
        envelope, run, binding = fixture()
        self.assertEqual(gate.receipt(envelope, run, SOURCE), binding)

    def test_receipt_matches_arbitrary_reviewed_topology_and_qualification_set(self):
        for count in (1, 2, 3):
            envelope, run, binding = fixture()
            latest = envelope["summary"]["latest"]
            template = copy.deepcopy(binding["nodes"]["homeportal"])
            measured = copy.deepcopy(latest["nodes"]["homeportal"])
            binding["nodes"] = {}; latest["nodes"] = {}
            regression = latest["regressionEvidence"]; regression["nodes"] = {}
            for index in range(count):
                name = f"site-{index}"
                binding["nodes"][name] = copy.deepcopy(template)
                binding["nodes"][name]["hostIdSha256"] = f"{index + 1:064x}"
                latest["nodes"][name] = copy.deepcopy(measured)
                latest["nodes"][name]["process"]["hostIdSha256"] = f"{index + 1:064x}"
                regression["nodes"][name] = {"retiredCpis": 0, "retiredSamples": 0,
                                           "checks": {key: {"accepted": True, "status": "accepted", "evidenceSha256": "f" * 64}
                                                      for key in gate.monitor.REGRESSION_CHECKS},
                                           "qualifications": template["qualifications"]}
            envelope["bindingJson"] = json.dumps(binding)
            digest = hashlib.sha256(envelope["bindingJson"].encode()).hexdigest()
            envelope["summary"]["releaseBinding"].update(expected=binding, sha256=digest)
            regression["bindingSha256"] = digest
            self.assertEqual(gate.receipt(envelope, run, SOURCE), binding)
            for field, value in (("nodes", {}), ("monitorFreeBytes", 0)):
                bad = copy.deepcopy(envelope); bad["summary"]["latest"][field] = value
                with self.assertRaises(ValueError): gate.receipt(bad, run, SOURCE)
            bad = copy.deepcopy(envelope)
            bad["summary"]["latest"]["regressionEvidence"]["nodes"]["site-0"]["qualifications"] = {}
            with self.assertRaises(ValueError): gate.receipt(bad, run, SOURCE)

    def test_missing_short_diagnostic_or_inconsistent_soak_is_rejected(self):
        for field, value in (("releaseAccepted", False), ("startupAccepted", False),
                             ("steadyStateAccepted", False), ("latestHealthy", False),
                             ("diagnosticWindow", True), ("startupFailures", ["loss"]),
                             ("latestFailures", ["fault"])):
            envelope, run, _ = fixture()
            envelope["summary"][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                gate.receipt(envelope, run, SOURCE)
        for field, value in (("cleanSeconds", 599), ("cleanSamples", 2),
                             ("cleanSinceEpoch", 1), ("startupAccepted", False)):
            envelope, run, _ = fixture()
            envelope["summary"]["cleanWindow"][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                gate.receipt(envelope, run, SOURCE)
        for field, value in (("cleanWindowSeconds", 599), ("maximumSampleGapSeconds", 181),
                             ("maximumSampleGapSeconds", float("nan"))):
            envelope, run, _ = fixture()
            envelope["summary"]["cleanWindow"]["policy"][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                gate.receipt(envelope, run, SOURCE)

    def test_binding_source_run_monitor_and_live_identity_are_immutable(self):
        for case in ("raw", "source", "run", "attempt", "monitor", "probe", "live"):
            envelope, run, _ = fixture()
            source = SOURCE
            if case == "raw": envelope["bindingJson"] += "\n"
            if case == "source": source = "c" * 40
            if case == "run": run["id"] = "789"
            if case == "attempt": run["attempt"] = 2
            if case in ("monitor", "probe"):
                envelope["summary"]["releaseBinding"][case + "Sha256"] = "c" * 64
            if case == "live":
                envelope["summary"]["latest"]["nodes"]["hp"]["process"]["artifactSha256"] = "c" * 64
            with self.subTest(case=case), self.assertRaises(ValueError):
                gate.receipt(envelope, run, source)

    def test_signing_gate_requires_fresh_bound_nonregressing_evaluation(self):
        for key, value in (("bindingSha256", "0" * 64), ("policySha256", "0" * 64),
                           ("evaluatedThroughEpoch", 99000), ("regressionDetected", True),
                           ("nodes", {"homeportal": {"retiredCpis": 0, "retiredSamples": 0}})):
            envelope, run, _ = fixture()
            envelope["summary"]["latest"]["regressionEvidence"][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                gate.receipt(envelope, run, SOURCE)

        for key in gate.monitor.REGRESSION_CHECKS:
            envelope, run, _ = fixture()
            envelope["summary"]["latest"]["regressionEvidence"]["nodes"]["hp"]["checks"][key]["accepted"] = False
            with self.subTest(check=key), self.assertRaises(ValueError):
                gate.receipt(envelope, run, SOURCE)
            envelope["summary"]["latest"]["regressionEvidence"]["nodes"]["hp"]["checks"][key]["status"] = "inconclusive"
            with self.subTest(inconclusive=key), self.assertRaises(ValueError):
                gate.receipt(envelope, run, SOURCE)

    def test_functional_authorization_cannot_promote_another_version(self):
        envelope, run, binding = fixture()
        binding.update(evaluationMode=gate.monitor.FUNCTIONAL_MODE, releaseVersion="1.2.3",
                       candidateRunId=123, functionalAuthorizationSha256="1" * 64)
        raw = json.dumps(binding)
        envelope["bindingJson"] = raw
        bound = envelope["summary"]["releaseBinding"]
        bound.update(expected=binding, sha256=hashlib.sha256(raw.encode()).hexdigest())
        regression = envelope["summary"]["latest"]["regressionEvidence"]
        regression.update(evaluationMode=gate.monitor.FUNCTIONAL_MODE,
            bindingSha256=bound["sha256"], functionalAuthorizationSha256="1" * 64,
            passYieldNonRegression="not-evaluated", windowSeconds=600)
        self.assertEqual(gate.receipt(envelope, run, SOURCE, "1.2.3"), binding)
        for version in (None, "1.2.4", "v1.2.3"):
            with self.subTest(version=version), self.assertRaisesRegex(ValueError, "version mismatch"):
                gate.receipt(envelope, run, SOURCE, version)

    def test_steady_state_authorization_pins_exact_version_and_excludes_startup_only(self):
        envelope, run, binding = fixture()
        binding.update(evaluationMode=gate.monitor.STEADY_STATE_MODE, releaseVersion="1.2.3",
                       candidateRunId=123, steadyStateAuthorizationSha256="1" * 64)
        raw = json.dumps(binding)
        envelope["bindingJson"] = raw
        bound = envelope["summary"]["releaseBinding"]
        bound.update(expected=binding, sha256=hashlib.sha256(raw.encode()).hexdigest())
        regression = envelope["summary"]["latest"]["regressionEvidence"]
        regression.update(evaluationMode=gate.monitor.STEADY_STATE_MODE,
            bindingSha256=bound["sha256"], steadyStateAuthorizationSha256="1" * 64,
            passYieldNonRegression="not-evaluated", startupSpikesExcluded=True, windowSeconds=600)
        self.assertEqual(gate.receipt(envelope, run, SOURCE, "1.2.3"), binding)
        for version in (None, "1.2.4", "v1.2.3"):
            with self.subTest(version=version), self.assertRaisesRegex(ValueError, "version mismatch"):
                gate.receipt(envelope, run, SOURCE, version)
    def test_rebuild_or_deployment_mutation_cannot_replace_soaked_package(self):
        _, _, binding = fixture()
        name = binding["nodes"]["hp"]["packageFilename"]
        package = {"packageSha256": HASH, "artifactSha256": HASH,
                   "runtimeSha256": {unit: HASH for unit in gate.identity.UNITS}}
        gate.bind_packages(binding, {name: package})
        for field in ("packageSha256", "artifactSha256", "runtimeSha256"):
            modified = copy.deepcopy(package)
            modified[field] = ({unit: "c" * 64 for unit in gate.identity.UNITS}
                               if field == "runtimeSha256" else "c" * 64)
            with self.subTest(field=field), self.assertRaises(ValueError):
                gate.bind_packages(binding, {name: modified})

    def test_signatures_may_change_only_rpm_container_bytes(self):
        payload = {"packageSha256": HASH, "artifactSha256": HASH,
                   "runtimeSha256": {unit: HASH for unit in gate.identity.UNITS}}
        before = {"vectorwarp.rpm": payload, "vectorwarp.deb": copy.deepcopy(payload)}
        after = copy.deepcopy(before)
        after["vectorwarp.rpm"]["packageSha256"] = "c" * 64
        result = gate.signed_packages(before, after)
        self.assertEqual(result["vectorwarp.rpm"]["packageSha256"], HASH)
        for name, field in (("vectorwarp.rpm", "artifactSha256"),
                            ("vectorwarp.deb", "packageSha256")):
            changed = copy.deepcopy(after)
            changed[name][field] = "d" * 64
            with self.subTest(name=name, field=field), self.assertRaises(ValueError):
                gate.signed_packages(before, changed)

    def test_payload_measures_real_tree_and_rejects_dirty_source(self):
        def extract(package, root):
            release = root / "opt/vectorwarp/current"
            (release / "bin").mkdir(parents=True)
            (release / "bin/blah2").write_bytes(b"candidate processor")
            (release / ".vectorwarp-build").write_text(f"source_commit={SOURCE}\nsource_clean=true\n")
            (release / "BUILD-RECEIPT.json").write_text(json.dumps({"sourceCommit": SOURCE, "version": "1.2.3"}))
            node = root / "opt/vectorwarp/runtime/node/bin/node"
            node.parent.mkdir(parents=True)
            node.write_bytes(b"private runtime")
        with patch.object(gate, "unpack", side_effect=extract):
            first = gate.payload(Path("candidate.deb"), SOURCE, "1.2.3")
            self.assertRegex(first["artifactSha256"], r"^[0-9a-f]{64}$")
            with self.assertRaises(ValueError):
                gate.payload(Path("candidate.deb"), "c" * 40, "1.2.3")
        def dirty(package, root):
            extract(package, root)
            (root / "opt/vectorwarp/current/.vectorwarp-build").write_text(
                f"source_commit={SOURCE}\nsource_clean=false\n")
        with patch.object(gate, "unpack", side_effect=dirty), self.assertRaises(ValueError):
            gate.payload(Path("candidate.deb"), SOURCE, "1.2.3")

    def test_inventory_checks_actual_bytes_not_only_sidecar_claim(self):
        with tempfile.TemporaryDirectory(prefix="vectorwarp-promotion-test-") as directory:
            root = Path(directory)
            entries = []
            for name in sorted(gate.artifact_plan.release_filenames("1.2.3")):
                (root / name).write_bytes(b"candidate package")
                entries.append({"filename": name, "sha256": gate.identity.file_hash(root / name),
                                "size": (root / name).stat().st_size})
            manifest = {"source_commit": SOURCE, "version": "1.2.3", "packages": entries}
            with patch.object(gate, "payload", return_value={"artifactSha256": HASH}):
                self.assertEqual(len(gate.inventory(root, manifest, SOURCE, "1.2.3")), 12)
                with self.assertRaisesRegex(ValueError, "complete exact"):
                    gate.inventory(root, {**manifest, "packages": entries[:-1]}, SOURCE, "1.2.3")
                unexpected = root / "vectorwarp_1.2.3_unreviewed.deb"
                unexpected.write_bytes(b"candidate package")
                wrong = {**entries[0], "filename": unexpected.name}
                with self.assertRaisesRegex(ValueError, "complete exact"):
                    gate.inventory(root, {**manifest, "packages": [wrong, *entries[1:]]}, SOURCE, "1.2.3")
                (root / entries[0]["filename"]).write_bytes(b"same-SHA rebuild is not the same package")
                with self.assertRaises(ValueError):
                    gate.inventory(root, manifest, SOURCE, "1.2.3")

    def test_event_path_loading_and_public_attestation_redact_private_canary(self):
        canaries = (
            "198.51.100.77",
            "canary-host.private.invalid",
            "canary-site-alpha",
            "canary-site-beta",
            "canary-rel-7f9a",
            "bindingJson",
        )
        envelope, _, binding = fixture()
        real_filenames = sorted(gate.artifact_plan.release_filenames("1.2.3"))
        deb_name = next(n for n in real_filenames if n.endswith(".deb"))
        rpm_name = next(n for n in real_filenames if n.endswith(".rpm"))
        # Inject synthetic private canaries into node names, endpoints, SSH targets, and release paths.
        old_nodes = list(binding["nodes"].items())
        new_names = ("canary-site-alpha", "canary-site-beta")
        new_pkgs = (deb_name, rpm_name)
        new_binding_nodes = {}
        new_latest_nodes = {}
        new_reg_nodes = {}
        for idx, (old_name, node) in enumerate(old_nodes):
            new_name = new_names[idx]
            cloned = copy.deepcopy(node)
            cloned["endpoint"] = f"http://198.51.100.{77 + idx}:3000"
            cloned["ssh"] = "ops@canary-host.private.invalid"
            cloned["release"] = f"/opt/vectorwarp/canary-rel-7f9a/{new_name}"
            cloned["packageFilename"] = new_pkgs[idx]
            cloned["runtimeModules"] = {unit: {} for unit in gate.identity.UNITS}
            new_binding_nodes[new_name] = cloned
            measured = copy.deepcopy(envelope["summary"]["latest"]["nodes"][old_name])
            measured["process"] = copy.deepcopy(cloned)
            measured["process"]["disk"] = {"path": "/var/lib", "freeBytes": 300_000_000_000}
            new_latest_nodes[new_name] = measured
            new_reg_nodes[new_name] = copy.deepcopy(
                envelope["summary"]["latest"]["regressionEvidence"]["nodes"][old_name]
            )
        binding["nodes"] = new_binding_nodes
        raw_binding = json.dumps(binding)
        binding_sha = hashlib.sha256(raw_binding.encode("utf-8")).hexdigest()
        envelope["bindingJson"] = raw_binding
        envelope["summary"]["releaseBinding"].update(expected=binding, sha256=binding_sha)
        envelope["summary"]["latest"]["nodes"] = new_latest_nodes
        envelope["summary"]["latest"]["regressionEvidence"]["nodes"] = new_reg_nodes
        envelope["summary"]["latest"]["regressionEvidence"]["bindingSha256"] = binding_sha
        raw_receipt = json.dumps(envelope)

        with tempfile.TemporaryDirectory(prefix="vectorwarp-soak-canary-") as directory:
            root = Path(directory)
            event_file = root / "event.json"
            event_file.write_text(json.dumps({"inputs": {"soak_receipt": raw_receipt}}))
            self.assertEqual(gate.load_soak_receipt(event_file), raw_receipt)

            # Fail closed on missing/empty/symlink event payload.
            with self.assertRaises(ValueError):
                gate.load_soak_receipt(root / "missing.json")
            empty_event = root / "empty.json"
            empty_event.write_text(json.dumps({"inputs": {"soak_receipt": "   "}}))
            with self.assertRaises(ValueError):
                gate.load_soak_receipt(empty_event)
            no_inputs = root / "no-inputs.json"
            no_inputs.write_text(json.dumps({"action": "workflow_dispatch"}))
            with self.assertRaises(ValueError):
                gate.load_soak_receipt(no_inputs)
            link_event = root / "link.json"
            link_event.symlink_to(event_file)
            with self.assertRaises(ValueError):
                gate.load_soak_receipt(link_event)

            # Verify public attestation schema contains only allowlisted digests/scalars and zero canaries.
            attestation = gate.public_soak_attestation(raw_receipt, envelope, binding)
            self.assertEqual(attestation["receiptSha256"], hashlib.sha256(raw_receipt.encode("utf-8")).hexdigest())
            self.assertEqual(attestation["bindingSha256"], binding_sha)
            self.assertEqual(attestation["policySha256"], binding["regressionPolicySha256"])
            self.assertEqual(attestation["evaluationMode"], "frozen-baseline-prospective-operational-v1")
            self.assertEqual(attestation["nodeCount"], 2)
            self.assertTrue(attestation["releaseAccepted"])
            attestation_text = json.dumps(attestation, sort_keys=True)
            for canary in canaries:
                self.assertNotIn(canary, attestation_text)

            # Exercise real main() verify + signed paths via mocked inventory/payload & GITHUB_EVENT_PATH.
            run_file = root / "candidate-run.json"
            run_file.write_text(json.dumps({
                "id": 123, "run_attempt": 1, "status": "completed", "conclusion": "success",
                "event": "workflow_dispatch", "head_branch": "main", "head_sha": SOURCE,
                "path": ".github/workflows/release-packages.yml",
                "repository": {"full_name": gate.REPOSITORY},
                "head_repository": {"full_name": gate.REPOSITORY},
            }))
            pkg_dir = root / "packages"
            pkg_dir.mkdir()
            manifest_entries = []
            fake_packages = {}
            for name in real_filenames:
                (pkg_dir / name).write_bytes(b"candidate package")
                pkg_sha = HASH if name in new_pkgs else gate.identity.file_hash(pkg_dir / name)
                manifest_entries.append({"filename": name, "sha256": pkg_sha, "size": 17})
                fake_packages[name] = {
                    "packageSha256": pkg_sha,
                    "artifactSha256": HASH,
                    "runtimeSha256": {unit: HASH for unit in gate.identity.UNITS},
                }
            manifest_path = pkg_dir / "package-manifest.json"
            manifest_path.write_text(json.dumps({"source_commit": SOURCE, "version": "1.2.3", "packages": manifest_entries}))
            out_path = root / "release-soak-provenance.json"

            base_env = {
                "GITHUB_SHA": SOURCE,
                "VERSION": "1.2.3",
                "CANDIDATE_RUN_ID": "123",
                "GITHUB_RUN_ID": "456",
                "GITHUB_EVENT_PATH": str(event_file),
                # Ensure legacy env var is ignored if ever present.
                "VECTORWARP_SOAK_RECEIPT": "not-valid-json-ignored",
            }
            import io
            from contextlib import redirect_stdout, redirect_stderr

            stdout_buf, stderr_buf = io.StringIO(), io.StringIO()
            with patch.dict(os.environ, base_env, clear=False), \
                 patch.object(sys, "argv", ["verify-release-soak.py", "verify",
                                            "--run", str(run_file), "--packages", str(pkg_dir),
                                            "--manifest", str(manifest_path), "--output", str(out_path)]), \
                 patch.object(gate, "inventory", return_value=fake_packages), \
                 redirect_stdout(stdout_buf), redirect_stderr(stderr_buf):
                gate.main()

            provenance_text = out_path.read_text()
            provenance = json.loads(provenance_text)
            self.assertEqual(provenance["schema"], 1)
            self.assertEqual(provenance["source_commit"], SOURCE)
            self.assertEqual(provenance["version"], "1.2.3")
            self.assertNotIn("soakEvidence", provenance)
            self.assertIn("soakAttestation", provenance)
            self.assertEqual(provenance["soakAttestation"]["bindingSha256"], binding_sha)
            for canary in canaries:
                self.assertNotIn(canary, provenance_text)
                self.assertNotIn(canary, stdout_buf.getvalue())
                self.assertNotIn(canary, stderr_buf.getvalue())

            # Exercise signed mode and verify publish-package-repository.yml jq compatibility.
            signed_fake = copy.deepcopy(fake_packages)
            for name in signed_fake:
                if name.endswith(".rpm"):
                    signed_fake[name]["packageSha256"] = "9" * 64
            with patch.object(sys, "argv", ["verify-release-soak.py", "signed",
                                            "--packages", str(pkg_dir),
                                            "--manifest", str(manifest_path), "--output", str(out_path)]), \
                 patch.object(gate, "inventory", return_value=signed_fake):
                gate.main()
            signed_text = out_path.read_text()
            signed_doc = json.loads(signed_text)
            self.assertNotIn("soakEvidence", signed_doc)
            self.assertEqual(signed_doc["soakAttestation"]["bindingSha256"], binding_sha)
            for canary in canaries:
                self.assertNotIn(canary, signed_text)
            signed_manifest = root / "signed-manifest.json"
            signed_manifest.write_text(json.dumps({
                "source_commit": SOURCE, "version": "1.2.3",
                "packages": [{"filename": n, "sha256": v["signedPackageSha256"]}
                             for n, v in signed_doc["packages"].items()],
            }))
            jq_check = subprocess.run([
                "jq", "-e", "--arg", "source", SOURCE, "--arg", "version", "1.2.3",
                "--slurpfile", "manifest", str(signed_manifest),
                '.schema == 1 and .source_commit == $source and .version == $version and '
                '(.packages | type == "object") and '
                '((.packages | with_entries(.value = .value.signedPackageSha256)) == '
                '($manifest[0].packages | map({key: .filename, value: .sha256}) | from_entries))',
                str(out_path),
            ], capture_output=True, text=True, timeout=5)
            self.assertEqual(jq_check.returncode, 0, jq_check.stderr)

            # Failure paths must fail closed with fixed stage labels, no traceback, and never emit private canaries.
            nested_canary = "SYNTHETIC-PRIVATE-CANARY"
            all_canaries = (*canaries, nested_canary)
            bad_json_event = root / "bad-json-event.json"
            bad_json_event.write_text(json.dumps({"inputs": {"soak_receipt": f"{{{nested_canary} 198.51.100.77"}}))
            bad_event_file = root / "corrupt-event.json"
            bad_event_file.write_text(f"{{{nested_canary}")
            non_obj_receipt = root / "non-obj-receipt.json"
            non_obj_receipt.write_text(json.dumps({"inputs": {"soak_receipt": json.dumps([nested_canary])}}))

            def make_bad_event(filename, mutated_envelope):
                p = root / filename
                p.write_text(json.dumps({"inputs": {"soak_receipt": json.dumps(mutated_envelope)}}))
                return p

            bracket_binding = copy.deepcopy(binding)
            bracket_binding["nodes"]["canary-site-alpha"]["endpoint"] = f"http://[{nested_canary}]"
            bracket_env = copy.deepcopy(envelope)
            bracket_env["bindingJson"] = json.dumps(bracket_binding)

            bad_port_binding = copy.deepcopy(binding)
            bad_port_binding["nodes"]["canary-site-alpha"]["endpoint"] = f"http://{nested_canary}:notaport"
            bad_port_env = copy.deepcopy(envelope)
            bad_port_env["bindingJson"] = json.dumps(bad_port_binding)

            bad_binding_json_env = copy.deepcopy(envelope)
            bad_binding_json_env["bindingJson"] = f'{{"{nested_canary}": '
            dup_binding_json_env = copy.deepcopy(envelope)
            dup_binding_json_env["bindingJson"] = f'{{"{nested_canary}": 1, "{nested_canary}": 2}}'
            list_binding_json_env = copy.deepcopy(envelope)
            list_binding_json_env["bindingJson"] = json.dumps([nested_canary])

            bad_summary_env = copy.deepcopy(envelope)
            bad_summary_env["summary"] = nested_canary
            bad_bound_env = copy.deepcopy(envelope)
            bad_bound_env["summary"]["releaseBinding"] = [nested_canary]
            bad_window_env = copy.deepcopy(envelope)
            bad_window_env["summary"]["cleanWindow"] = nested_canary
            bad_policy_env = copy.deepcopy(envelope)
            bad_policy_env["summary"]["cleanWindow"]["policy"] = nested_canary
            bad_latest_env = copy.deepcopy(envelope)
            bad_latest_env["summary"]["latest"] = nested_canary
            bad_nodes_env = copy.deepcopy(envelope)
            bad_nodes_env["summary"]["latest"]["nodes"] = {
                "canary-site-alpha": {"status": nested_canary, "process": nested_canary},
                "canary-site-beta": {"status": nested_canary, "process": nested_canary},
            }
            bad_reg_env = copy.deepcopy(envelope)
            bad_reg_env["summary"]["latest"]["regressionEvidence"] = nested_canary

            bad_env_cases = [
                ("missing-event", {**base_env, "GITHUB_EVENT_PATH": ""}, "error[soak-receipt-load]:"),
                ("corrupt-event", {**base_env, "GITHUB_EVENT_PATH": str(bad_event_file)}, "error[soak-receipt-load]:"),
                ("bad-receipt-json", {**base_env, "GITHUB_EVENT_PATH": str(bad_json_event)}, "error[soak-receipt-parse]:"),
                ("non-object-receipt", {**base_env, "GITHUB_EVENT_PATH": str(non_obj_receipt)}, "error[soak-receipt-parse]:"),
                ("urlsplit-bracket-canary", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-bracket.json", bracket_env))}, "error[soak-receipt-validate]:"),
                ("urlsplit-port-canary", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-port.json", bad_port_env))}, "error[soak-receipt-validate]:"),
                ("bad-binding-json", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-bjson.json", bad_binding_json_env))}, "error[soak-receipt-validate]:"),
                ("dup-binding-key", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-bdup.json", dup_binding_json_env))}, "error[soak-receipt-validate]:"),
                ("list-binding-json", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-blist.json", list_binding_json_env))}, "error[soak-receipt-validate]:"),
                ("bad-summary-type", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-summary.json", bad_summary_env))}, "error[soak-receipt-validate]:"),
                ("bad-bound-type", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-bound.json", bad_bound_env))}, "error[soak-receipt-validate]:"),
                ("bad-window-type", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-window.json", bad_window_env))}, "error[soak-receipt-validate]:"),
                ("bad-policy-type", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-policy.json", bad_policy_env))}, "error[soak-receipt-validate]:"),
                ("bad-latest-type", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-latest.json", bad_latest_env))}, "error[soak-receipt-validate]:"),
                ("bad-nodes-type", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-nodes.json", bad_nodes_env))}, "error[soak-receipt-validate]:"),
                ("bad-regression-type", {**base_env, "GITHUB_EVENT_PATH": str(make_bad_event("e-reg.json", bad_reg_env))}, "error[soak-receipt-validate]:"),
            ]
            for label, env_case, expected_stage in bad_env_cases:
                with self.subTest(case=label):
                    proc = subprocess.run(
                        [sys.executable, str(ROOT / "script/verify-release-soak.py"), "verify",
                         "--run", str(run_file), "--packages", str(pkg_dir),
                         "--manifest", str(manifest_path), "--output", str(root / "fail-out.json")],
                        env={**os.environ, **env_case},
                        capture_output=True, text=True, timeout=10,
                    )
                    self.assertNotEqual(proc.returncode, 0)
                    self.assertIn(expected_stage, proc.stderr)
                    self.assertNotIn("Traceback", proc.stderr)
                    for canary in all_canaries:
                        self.assertNotIn(canary, proc.stdout)
                        self.assertNotIn(canary, proc.stderr)

            # Public package diagnostics remain intact and unmasked when inventory fails after receipt validation.
            bad_manifest = root / "bad-manifest.json"
            bad_manifest.write_text(json.dumps({"source_commit": "0" * 40, "version": "1.2.3", "packages": []}))
            inv_proc = subprocess.run(
                [sys.executable, str(ROOT / "script/verify-release-soak.py"), "verify",
                 "--run", str(run_file), "--packages", str(pkg_dir),
                 "--manifest", str(bad_manifest), "--output", str(root / "fail-inv.json")],
                env={**os.environ, **base_env},
                capture_output=True, text=True, timeout=10,
            )
            self.assertNotEqual(inv_proc.returncode, 0)
            self.assertIn("aggregate package source/version mismatch", inv_proc.stderr)
            for canary in all_canaries:
                self.assertNotIn(canary, inv_proc.stdout)
                self.assertNotIn(canary, inv_proc.stderr)

            # Package binding mismatch failure must exit with fixed stage label and never leak node names or endpoints.
            mismatched = copy.deepcopy(fake_packages)
            mismatched[deb_name]["packageSha256"] = "0" * 64
            with patch.dict(os.environ, base_env, clear=False), \
                 patch.object(sys, "argv", ["verify-release-soak.py", "verify",
                                            "--run", str(run_file), "--packages", str(pkg_dir),
                                            "--manifest", str(manifest_path), "--output", str(root / "fail-bind.json")]), \
                 patch.object(gate, "inventory", return_value=mismatched):
                with self.assertRaises(SystemExit) as ctx:
                    gate.main()
            self.assertIn("error[package-binding]: candidate package changed", str(ctx.exception))
            for canary in all_canaries:
                self.assertNotIn(canary, str(ctx.exception))


if __name__ == "__main__":
    unittest.main()
