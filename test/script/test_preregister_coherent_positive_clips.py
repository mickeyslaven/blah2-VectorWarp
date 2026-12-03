"""Regression consumer for prospective, outcome-blind 2/4/8 metadata selection."""

import copy
import gzip
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("positive_preregistration", ROOT / "tools" / "preregister-coherent-positive-clips.py")
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)
NULL_SPEC = importlib.util.spec_from_file_location("null_fixtures", Path(__file__).with_name("test_preregister_coherent_null_episodes.py"))
NULL_FIXTURES = importlib.util.module_from_spec(NULL_SPEC)
NULL_SPEC.loader.exec_module(NULL_FIXTURES)
RECORDING_SPEC = importlib.util.spec_from_file_location("manual_recording_fixtures", ROOT / "test/recording/test_replay_experiment_ledger.py")
RECORDING_FIXTURES = importlib.util.module_from_spec(RECORDING_SPEC)
RECORDING_SPEC.loader.exec_module(RECORDING_FIXTURES)


def sha(value):
    return hashlib.sha256(str(value).encode()).hexdigest()


def spec():
    return {"cutoff_unix_ns": 100, "count": 2, "partition": "development_calibration",
            "radar_plan_sha256": sha("radar"), "frontend_plan_sha256": sha("frontend"),
            "partition_manifest": {key: [] for key in MODULE.PARTITIONS}}


def package(index=0):
    return {"package_id": f"clip-{index}", "pass_id": f"pass-{index}",
            "recording_sha256": sha(f"iq-{index}"), "capture_epoch_sha256": sha("epoch"),
            "first_sample": index * 80, "end_sample": (index + 1) * 80,
            "partition": "development_calibration", "capture_start_unix_ns": 101 + index * 20,
            "capture_end_unix_ns": 110 + index * 20, "finalized_at_unix_ns": 111 + index * 20,
            "whole_pass": True, "complete": True, "integrity_status": "verified", "lost_samples": 0,
            "admitted_contiguous_cpis": 8, "recording_bytes": 1024,
            "radar_plan_sha256": sha("radar"), "frontend_plan_sha256": sha("frontend"),
            "sidecar_sha256": {key: sha(f"{index}-{key}") for key in MODULE.SIDECARS}}


def inventory(items):
    return {"schema": MODULE.INVENTORY_SCHEMA, "as_of_unix_ns": 1000,
            "enumeration_policy": "all-packages-without-outcome-filtering", "packages": items}


def receipt(items, plan=None):
    plan = plan or MODULE.freeze(spec(), 90)
    return MODULE.build_receipt(plan, inventory(items), MODULE.digest(plan))


def collection_snapshot():
    config = {"capture": {"fs": 2400000, "device": {"channel_count": 5}},
              "process": {"data": {"cpi": .5}},
              "save": {"retention": {"maximum_manual_seconds": 300, "automatic_cleanup": True}}}
    return {"schema": "vectorwarp-coherent-collection-snapshot-v1", "observed_at_unix_ns": 100_000_000_000,
        "config": config, "runtime_config": copy.deepcopy(config),
        "system_status": {"radar": "receiving", "processorFresh": True, "errors": [],
                          "configRevision": sha("config"), "loadedRevision": sha("config")},
        "capture_status": {**{key: True for key in ("supported", "available", "acknowledged", "processorFresh")},
            **{key: False for key in ("requested", "paused", "recording", "pendingStop")}, "recordingError": None,
            "storage": {"allowed": True, "estimated_write_bytes_per_second": 96000000,
                        "free_bytes": 200 << 30, "configured_reserve_bytes": 5 << 30}},
        "timing": {"timestamp": 100000, "inputDiscontinuity": False, "captureTerminal": False,
            **{key: [0] * 5 for key in ("captureDroppedSamples", "captureBoundaryDiscardedSamples", "captureStopDiscardedSamples")},
            "eventTime": {"epoch": "12", "firstSample": "24000000", "endSample": "25200000",
                          "sampleRateHz": 2400000, "uncertaintyBounded": True, "uncertaintyNs": "1000000"}}}


class CollectionPreflight(unittest.TestCase):
    def run_preflight(self, snapshot=None, **overrides):
        arguments = dict(duration_seconds=240, minimum_free_gib=80,
            maximum_clock_uncertainty_ns=2_000_000, expected_config_sha256=sha("config"), now_ns=101_000_000_000)
        return MODULE.collection_preflight(snapshot or collection_snapshot(), **dict(arguments, **overrides))

    def test_sizes_full_window_and_retains_external_adjudication_requirements(self):
        result = self.run_preflight()
        self.assertEqual(result["status"], "collection_settings_ready")
        self.assertEqual(result["required_free_bytes"], (81 << 30) + 255 * 96000000)
        self.assertTrue(result["warnings"])
        for key in ("recording_started", "replay_authorized", "production_qualified", "whole_pass_verified", "negative_coverage_verified"):
            self.assertFalse(result[key])

    def test_current_unbounded_host_arrival_clock_and_zero_epoch_block(self):
        value = collection_snapshot()
        value["timing"]["eventTime"].update(epoch="0", uncertaintyBounded=False, uncertaintyNs=None)
        result = self.run_preflight(value)
        self.assertEqual(result["status"], "blocked")
        self.assertEqual(result["issues"], ["capture_epoch_missing_or_zero", "rf_utc_uncertainty_unbounded_or_over_policy"])

    def test_refuses_stale_future_or_malformed_snapshots(self):
        for now in (99_999_999_999, 160_000_000_001):
            with self.subTest(now=now), self.assertRaisesRegex(ValueError, "60 seconds"):
                self.run_preflight(now_ns=now)
        for malformed in (True, -1, 2.0):
            with self.subTest(malformed=malformed), self.assertRaises(ValueError):
                self.run_preflight(duration_seconds=malformed)

    def test_configuration_loss_active_capture_and_entire_job_disk_are_fail_closed(self):
        cases = [
            (lambda s: s["runtime_config"]["capture"].update(fs=1200000), "configuration_identity_mismatch"),
            (lambda s: s["system_status"].update(loadedRevision=sha("other")), "configuration_identity_mismatch"),
            (lambda s: s["capture_status"].update(recording=True), "capture_not_idle_and_acknowledged"),
            (lambda s: s["timing"].update(captureDroppedSamples=[0, 0, 1, 0, 0]), "captureDroppedSamples_not_zero"),
            (lambda s: s["timing"].update(timestamp=1), "timing_snapshot_not_fresh"),
            (lambda s: s["capture_status"]["storage"].update(free_bytes=90 << 30), "insufficient_full_window_disk_headroom"),
            (lambda s: s["timing"]["eventTime"].update(uncertaintyNs="3000000"), "rf_utc_uncertainty_unbounded_or_over_policy"),
            (lambda s: s["timing"]["eventTime"].update(firstSample=1.5), "invalid_sample_clock_support")]
        for mutate, issue in cases:
            value = collection_snapshot(); mutate(value)
            with self.subTest(issue=issue):
                self.assertIn(issue, self.run_preflight(value)["issues"])
        self.assertIn("duration_exceeds_manual_limit_with_stop_margin", self.run_preflight(duration_seconds=300)["issues"])
        self.assertIn("duration_lacks_bootstrap_plus_eight_cpis", self.run_preflight(duration_seconds=4)["issues"])

    def test_cli_emits_blocked_hashed_receipt_without_overwrite(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); source, output = root / "snapshot.json", root / "receipt.json"
            value = collection_snapshot(); value["timing"]["eventTime"]["epoch"] = "0"
            source.write_bytes(MODULE.encoded(value))
            args = ["preflight", "--snapshot", str(source), "--duration-seconds", "240",
                "--minimum-free-gib", "80", "--maximum-clock-uncertainty-ns", "2000000",
                "--expected-config-sha256", sha("config"), "--receipt", str(output)]
            with patch.object(MODULE.time, "time_ns", return_value=101_000_000_000):
                self.assertEqual(MODULE.main(args), 3)
                original = output.read_bytes(); result = json.loads(original)
                self.assertEqual(result["receipt_sha256"], MODULE.digest(result["receipt"]))
                self.assertEqual(result["receipt"]["snapshot_sha256"], hashlib.sha256(source.read_bytes()).hexdigest())
                self.assertEqual(MODULE.main(args), 2)
                self.assertEqual(output.read_bytes(), original)


class ManualPackageAdmission(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.inspector = Path(os.environ.get("VECTORWARP_TEST_RECORDING_INSPECTOR", ROOT / "bin/inspectRecordingProvenance"))
        if not self.inspector.is_file():
            self.skipTest("Set VECTORWARP_TEST_RECORDING_INSPECTOR to the built canonical read-only inspector")
        self.inspector_sha = hashlib.sha256(self.inspector.read_bytes()).hexdigest()
        self.null_plan = NULL_FIXTURES.preregistration()
        self.null_path = self.root / "null-plan.json"; self.null_path.write_bytes(MODULE.encoded(self.null_plan))
        contract = RECORDING_FIXTURES.acquisition_contract(receiver="Usrp", channels=2)
        contract.update(sampleRateHz=2048, firstSample="1000", endSample="33768")
        contract["frames"] = [{"sequence": "17", "sourceFirst": "1000", "sourceCount": "32768", "sliceOffset": "0", "count": "32768"}]
        self.recording = self.root / "manual.blah2iq"
        RECORDING_FIXTURES.write_blah2iq(self.recording, channels=2, sample_rate=2048, samples=32768)
        RECORDING_FIXTURES.write_acquisition_manifest(self.recording, contract)
        fingerprint = 1469598103934665603
        for byte in b"{}|2|2048|509000000":
            fingerprint = ((fingerprint ^ byte) * 1099511628211) & ((1 << 64) - 1)
        provenance = {"schema": "vectorwarp-recording-provenance-v2", "receiver": "Usrp", "backend": "uhd",
            "channels": 2, "sampleRateHz": 2048, "frequencyHz": 509000000,
            "channelSettings": [{}, {}], "receiverDetails": {}, "device": {}, "topology": {},
            "recording": {"complete": True, "samples": "32768", "error": ""},
            "timing": {"source": "synthetic-unqualified-utc", "exact": False, "uncertaintyBounded": False,
                "uncertaintyNs": None, "continuous": True, "gaps": [], "discontinuities": [],
                "epoch": "7", "firstSample": "0", "endSample": "32768", "sourceFirstSample": "1000"},
            "fingerprints": {"configuration": f"fnv1a64:{fingerprint:016x}", "code": "synthetic-fixture-not-rf-evidence"}}
        self.profile = {"schema": "vectorwarp-replay-profile-v2", "configuration_complete": True,
            "capture": {"sample_rate_hz": 2048, "frequency_hz": 509000000, "channel_count": 2,
                        "source_receiver": "Usrp", "reference_channel": 0, "surveillance_channels": [1]},
            "process": {"data": {"cpi": 1}}}
        self.policy = {"manual_admission": {"minimum_warmup_cpis": 8, "minimum_tail_cpis": 1,
            "maximum_clock_uncertainty_ns": 1000, "truth_scope_sha256": self.null_plan["truth_scope_sha256"],
            "truth_policy_sha256": self.null_plan["truth_policy_sha256"]}}
        self.paths = {"recording": self.recording, "acquisition": Path(str(self.recording) + ".acquisition.json"),
            "provenance": Path(str(self.recording) + ".provenance.json"), "profile": Path(str(self.recording) + ".replay.json"),
            "timeline": Path(str(self.recording) + ".timeline.jsonl.gz"),
            **{role: self.root / (role + ".json") for role in ("review", "metric_policy", "pass_evidence", "timing_evidence", "coverage_evidence")}}
        for role, value in (("provenance", provenance), ("profile", self.profile), ("metric_policy", self.policy)):
            self.paths[role].write_bytes(MODULE.encoded(value))
        for role in ("pass_evidence", "timing_evidence", "coverage_evidence"):
            self.paths[role].write_bytes(MODULE.encoded({"synthetic_fixture": True, "role": role, "not_rf_evidence": True}))
        self.frames = [{"timestamp_ms": 3500 + index * 1000, "illuminator": "lane-a", "capture_epoch": "7",
            "first_input_sample": str(1000 + index * 2048), "end_input_sample": str(1000 + (index + 1) * 2048),
            "truth": {"evaluation": {"state": "unavailable"}}, "products": {}}
            for index in range(16)]
        self.write_timeline()
        self.package = {"package_id": "manual-1", "pass_id": "independent-pass-1",
            "recording_sha256": hashlib.sha256(self.recording.read_bytes()).hexdigest(), "capture_epoch_sha256": sha("epoch-7"),
            "first_sample": 1000, "end_sample": 33768, "capture_epoch": 7, "format": "blah2iq-v1",
            "partition": "development_calibration", "radar_plan_sha256": sha("radar"), "frontend_plan_sha256": sha("frontend"),
            "session_sha256": sha("manual session"), "independence_groups": [sha("manual nuisance")],
            "capture_start_unix_ns": 3_000_000_000, "capture_end_unix_ns": 19_000_000_000, "finalized_at_unix_ns": 20_000_000_000}
        requested = spec()
        requested.update(count=1, cutoff_unix_ns=2_000_000_000, selection_as_of_unix_ns=100_000_000_000,
            comparison_contract={"schema": "vectorwarp-coherent-paired-evaluation-contract-v1", "baseline_policy": "canonical_power_2_4_8",
                "output_accounting_policy": "all_frozen_cuts_refusals_and_declared_trials_no_replacement",
                **{key: sha(key) for key in MODULE.COMPARISON_HASHES}})
        requested["comparison_contract"].update(null_preregistration_sha256=hashlib.sha256(self.null_path.read_bytes()).hexdigest(),
            candidate_contract_sha256=self.null_plan["search_contract_sha256"],
            positive_metric_policy_sha256=hashlib.sha256(self.paths["metric_policy"].read_bytes()).hexdigest())
        self.plan = MODULE.freeze(requested, 1_500_000_000)
        self.review = {"schema": "vectorwarp-manual-recording-adjudication-v1", "package_sha256": MODULE.digest(self.package),
            "artifact_sha256": {}, "reviewed": True, "reviewer_id": "synthetic-independent-reviewer",
            "reviewed_at_unix_ns": 21_000_000_000, "independent_of_radar": True, "used_for_inference": False,
            "selection_independent_of_truth_and_radar": True, "lost_samples": 0, "source_prefix_verified": True, "quarantined": False,
            "whole_pass": {"complete": True, "entry_sample": 17384, "exit_sample": 27624},
            "timing": {"independently_attested": True, "first_sample_unix_ns": 3_000_000_000, "uncertainty_ns": 1000},
            "coverage": {"complete": True, "basis": "independent_coverage_audit",
                "scope_sha256": self.policy["manual_admission"]["truth_scope_sha256"],
                "policy_sha256": self.policy["manual_admission"]["truth_policy_sha256"],
                "start_unix_ns": 2_999_999_000, "end_unix_ns": 19_000_001_000}}
        self.repin()

    def write_timeline(self, footer=True):
        header = {"schema": "vectorwarp-recording-timeline-v2", "start_ms": 3000,
                  "sample_rate_hz": 2048, "replay_profile": self.profile}
        rows = [{"type": "header", "value": header}] + [{"type": "frame", "value": value} for value in self.frames]
        if footer: rows.append({"type": "footer", "value": {"end_ms": 19000}})
        self.paths["timeline"].write_bytes(gzip.compress(b"\n".join(MODULE.encoded(row) for row in rows) + b"\n"))

    def repin(self):
        refs = {role: {"path": path.name, "bytes": path.stat().st_size,
                      "sha256": hashlib.sha256(path.read_bytes()).hexdigest()} for role, path in self.paths.items() if role != "review"}
        self.review["artifact_sha256"] = {role: value["sha256"] for role, value in refs.items()}
        self.review["package_sha256"] = MODULE.digest(self.package)
        self.paths["review"].write_bytes(MODULE.encoded(self.review))
        path = self.paths["review"]
        refs["review"] = {"path": path.name, "bytes": path.stat().st_size, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
        self.manifest = {"schema": "vectorwarp-manual-package-manifest-v1", "preregistration_sha256": MODULE.digest(self.plan),
            "package": self.package, "artifacts": refs}

    def admit(self):
        return MODULE.admit_manual(self.plan, MODULE.digest(self.plan), self.manifest, self.null_path,
            self.root, self.inspector, self.inspector_sha, 22_000_000_000)

    def test_real_native_inspector_authenticates_manual_package_without_upgrading_native_utc(self):
        result = self.admit()
        self.assertEqual(result["status"], "reviewed_manual_evidence_authenticated")
        self.assertTrue(result["native_inspection"]["exact_acquisition"])
        self.assertFalse(result["native_inspection"]["exact_utc"])
        self.assertEqual(result["contiguous_timeline_cpis"], 16)
        self.assertFalse(result["positive_labels_assessed"])
        self.assertFalse(result["replay_authorized"])
        self.assertFalse(Path(str(self.recording) + ".admission.json").exists())

    def test_independent_review_is_required_and_cannot_be_replaced_by_empty_adsb(self):
        original = copy.deepcopy(self.review)
        for mutate in (lambda r: r.update(reviewed=False), lambda r: r.update(independent_of_radar=False),
                       lambda r: r["coverage"].update(basis="empty-adsb-feed"), lambda r: r["coverage"].update(complete=False),
                       lambda r: r["timing"].update(independently_attested=False), lambda r: r["timing"].update(uncertainty_ns=1001),
                       lambda r: r["whole_pass"].update(entry_sample=1001), lambda r: r.update(lost_samples=1)):
            self.review = copy.deepcopy(original); mutate(self.review); self.repin()
            with self.subTest(review=self.review), self.assertRaises(ValueError): self.admit()

    def test_same_admission_contract_applies_to_every_supported_receiver(self):
        for receiver in ("Kraken", "Usrp", "RspDuo", "HackRF"):
            contract = json.loads(self.paths["acquisition"].read_bytes())["acquisition"]
            contract["receiver"] = receiver
            RECORDING_FIXTURES.write_acquisition_manifest(self.recording, contract)
            provenance = json.loads(self.paths["provenance"].read_bytes()); provenance["receiver"] = receiver
            self.paths["provenance"].write_bytes(MODULE.encoded(provenance))
            self.profile["capture"]["source_receiver"] = receiver
            self.paths["profile"].write_bytes(MODULE.encoded(self.profile)); self.write_timeline(); self.repin()
            with self.subTest(receiver=receiver):
                self.assertEqual(self.admit()["status"], "reviewed_manual_evidence_authenticated")

    def test_payload_tampering_and_reserved_alias_refuse_before_large_iq_authentication(self):
        for role in self.paths:
            path = self.paths[role]; original = path.read_bytes(); path.write_bytes(original + b" ")
            with self.subTest(role=role), self.assertRaises(ValueError): self.admit()
            path.write_bytes(original)
        self.package["session_sha256"] = self.null_plan["reserved_session_sha256"][0]; self.repin()
        with patch.object(MODULE, "authenticate_file", side_effect=AssertionError("opened reserved payload")):
            with self.assertRaisesRegex(ValueError, "reserved"): self.admit()

    def test_missing_footer_sample_gap_and_native_framing_fault_are_rejected(self):
        self.write_timeline(footer=False); self.repin()
        with self.assertRaisesRegex(ValueError, "header/footer"): self.admit()
        self.frames.pop(9); self.write_timeline(); self.repin()
        with self.assertRaisesRegex(ValueError, "contiguous"): self.admit()
        raw = bytearray(self.recording.read_bytes()); raw[48] = 0; self.recording.write_bytes(raw)
        self.package["recording_sha256"] = hashlib.sha256(raw).hexdigest()
        acquisition = json.loads(self.paths["acquisition"].read_bytes())
        acquisition["recordingSha256"] = self.package["recording_sha256"]
        self.paths["acquisition"].write_bytes(MODULE.encoded(acquisition)); self.repin()
        with self.assertRaisesRegex(ValueError, "incomplete"): self.admit()

    def test_changed_plan_profile_clock_and_missing_evidence_fail_closed(self):
        self.package["frontend_plan_sha256"] = sha("changed frontend"); self.repin()
        with self.assertRaisesRegex(ValueError, "plan identity"): self.admit()
        self.package["frontend_plan_sha256"] = sha("frontend"); self.repin()
        self.review["coverage"]["end_unix_ns"] -= 1; self.repin()
        with self.assertRaisesRegex(ValueError, "clock uncertainty"): self.admit()
        self.review["coverage"]["end_unix_ns"] += 1; self.repin()
        self.profile["capture"]["sample_rate_hz"] = 1024
        self.paths["profile"].write_bytes(MODULE.encoded(self.profile)); self.write_timeline(); self.repin()
        with self.assertRaisesRegex(ValueError, "geometry differs"): self.admit()
        self.manifest["artifacts"].pop("timing_evidence")
        with self.assertRaisesRegex(ValueError, "artifact roles"): self.admit()

    def test_escaping_linked_paths_and_wrong_inspector_pin_are_refused(self):
        ref = self.manifest["artifacts"]["pass_evidence"]
        original = ref["path"]; ref["path"] = "../outside"
        with self.assertRaisesRegex(ValueError, "explicit root"): self.admit()
        linked = self.root / "linked"; linked.symlink_to(original); ref["path"] = "linked"
        with self.assertRaisesRegex(ValueError, "symlink"): self.admit()
        ref["path"] = original; self.inspector_sha = sha("wrong inspector")
        with self.assertRaisesRegex(ValueError, "SHA256 differs"): self.admit()

    def test_cli_pins_inputs_and_writes_only_new_admission_receipt(self):
        plan = self.root / "positive-plan.json"; plan.write_bytes(MODULE.encoded(self.plan))
        manifest = self.root / "manifest.json"; manifest.write_bytes(MODULE.encoded(self.manifest))
        output = self.root / "admission-receipt.json"
        args = ["admit-manual", "--preregistration", str(plan), "--sha256", MODULE.digest(self.plan),
            "--manifest", str(manifest), "--manifest-sha256", MODULE.digest(self.manifest),
            "--null-preregistration", str(self.null_path), "--root", str(self.root),
            "--recording-inspector", str(self.inspector), "--recording-inspector-sha256", self.inspector_sha,
            "--receipt", str(output)]
        with patch.object(MODULE.time, "time_ns", return_value=22_000_000_000):
            self.assertEqual(MODULE.main(args), 0)
            original = output.read_bytes(); result = json.loads(original)
            self.assertEqual(result["receipt_sha256"], MODULE.digest(result["receipt"]))
            self.assertEqual(MODULE.main(args), 2)
            self.assertEqual(output.read_bytes(), original)
            manifest.write_bytes(manifest.read_bytes() + b" ")
            self.assertEqual(MODULE.main(args[:-1] + [str(self.root / "forbidden.json")]), 2)
            self.assertFalse((self.root / "forbidden.json").exists())


class ProspectivePositiveSelection(unittest.TestCase):
    def paired(self, root):
        negative_plan = NULL_FIXTURES.preregistration()
        episode = NULL_FIXTURES.episode()
        episode["capture_epoch_sha256"] = sha("null epoch")
        null_path = root / "null-plan.json"; null_path.write_bytes(MODULE.encoded(negative_plan))
        null_hash = hashlib.sha256(null_path.read_bytes()).hexdigest()
        requested = spec()
        requested.update(count=1, cutoff_unix_ns=negative_plan["collection_start_unix_ns"],
            selection_as_of_unix_ns=negative_plan["cutoff_unix_ns"], comparison_contract={
                "schema": "vectorwarp-coherent-paired-evaluation-contract-v1",
                "baseline_policy": "canonical_power_2_4_8",
                "output_accounting_policy": "all_frozen_cuts_refusals_and_declared_trials_no_replacement",
                **{key: sha(key) for key in MODULE.COMPARISON_HASHES}})
        requested["comparison_contract"].update(null_preregistration_sha256=null_hash,
            candidate_contract_sha256=negative_plan["search_contract_sha256"])
        item = package()
        item.update(capture_start_unix_ns=3_000_000_000, capture_end_unix_ns=12_000_000_000,
            finalized_at_unix_ns=13_000_000_000, group_identity={"session_sha256": sha("positive session"),
                "independence_groups": [sha("positive nuisance")]})
        locations = {"schema": "vectorwarp-coherent-paired-payload-locations-v1", "positive": {}, "null": {}}
        for cohort, member, roles in (("positive", item["package_id"], MODULE.SIDECARS | {"recording"}),
                                     ("null", episode["episode_id"], {"recording", "profile", "acquisition", "verification", "truth", "coverage"})):
            references = locations[cohort][member] = {}
            for role in roles:
                path = root / (cohort + "-" + role)
                payload = (cohort + " " + role).encode(); path.write_bytes(payload)
                references[role] = {"path": path.name, "bytes": len(payload), "sha256": hashlib.sha256(payload).hexdigest()}
        item["recording_sha256"] = locations["positive"][item["package_id"]]["recording"]["sha256"]
        item["recording_bytes"] = locations["positive"][item["package_id"]]["recording"]["bytes"]
        item["sidecar_sha256"] = {key: locations["positive"][item["package_id"]][key]["sha256"] for key in MODULE.SIDECARS}
        pins = locations["null"][episode["episode_id"]]
        episode["recording"].update(sha256=pins["recording"]["sha256"],
            acquisition_manifest_sha256=pins["acquisition"]["sha256"], verification_receipt_sha256=pins["verification"]["sha256"])
        episode["recording"]["replay_profile"]["sha256"] = pins["profile"]["sha256"]
        episode["evaluation_truth"].update(truth_payload_sha256=pins["truth"]["sha256"], coverage_receipt_sha256=pins["coverage"]["sha256"])
        plan = MODULE.freeze(requested, 1_500_000_000)
        population = inventory([item]); population["as_of_unix_ns"] = requested["selection_as_of_unix_ns"]
        null_inventory = NULL_FIXTURES.inventory([episode], null_hash)
        null_inventory_path = root / "null-inventory.json"; null_inventory_path.write_bytes(MODULE.encoded(null_inventory))
        locations.update(preregistration_sha256=MODULE.digest(plan), inventory_sha256=MODULE.digest(population),
            null_inventory_sha256=hashlib.sha256(null_inventory_path.read_bytes()).hexdigest())
        return [plan, population, MODULE.digest(plan), MODULE.digest(population), null_path, null_inventory_path, locations, root]

    def test_paired_authentication_verifies_every_selected_payload_without_qualifying_efficacy(self):
        with tempfile.TemporaryDirectory() as temporary:
            values = self.paired(Path(temporary))
            result = MODULE.authenticate(*values)
            self.assertEqual(len(result["authenticated_payloads"]), 12)
            self.assertTrue(result["payloads_authenticated"])
            self.assertEqual(result["null_readiness"]["independent_null_groups"], 1)
            self.assertEqual(len(result["positive_selection"]["decisions"]), 1)
            self.assertEqual(len(result["null_readiness"]["episodes"]), 1)
            for key in ("null_pool_ready", "production_qualified", "replay_authorized", "reserved_holdout_consumed", "truth_used_for_inference"):
                self.assertFalse(result[key])
            for cohort in ("positive", "null"):
                for member, refs in values[6][cohort].items():
                    for role, ref in refs.items():
                        path = values[-1] / ref["path"]; original = path.read_bytes()
                        path.write_bytes(b"X" * len(original))
                        with self.subTest(cohort=cohort, role=role), self.assertRaisesRegex(ValueError, "SHA256 differs"):
                            MODULE.authenticate(*values)
                        path.write_bytes(original)

    def test_paired_freeze_refuses_changed_cutoff_contract_mapping_and_payload_paths(self):
        for defect in ("cutoff", "contract", "null-plan", "mapping", "escape", "symlink", "size", "group"):
            with tempfile.TemporaryDirectory() as temporary:
                values = self.paired(Path(temporary)); ref = values[6]["positive"]["clip-0"]["recording"]
                if defect == "cutoff": values[1]["as_of_unix_ns"] += 1
                elif defect == "contract": values[0]["comparison_contract"]["trial_manifest_sha256"] = sha("changed")
                elif defect == "null-plan": values[4].write_bytes(values[4].read_bytes() + b" ")
                elif defect == "mapping": values[6]["null"]["unselected"] = {}
                elif defect == "escape": ref["path"] = "../outside"
                elif defect == "symlink":
                    (values[-1] / "linked").symlink_to(ref["path"]); ref["path"] = "linked"
                elif defect == "size": ref["bytes"] += 1
                else: values[1]["packages"][0].pop("group_identity")
                with self.subTest(defect=defect), self.assertRaises(ValueError):
                    MODULE.authenticate(*values)

    def test_unknown_null_bridge_and_reserved_alias_cannot_create_cross_cohort_independence(self):
        for defect in ("recording", "session", "nuisance", "overlap", "reserved"):
            with tempfile.TemporaryDirectory() as temporary:
                values = self.paired(Path(temporary)); item = values[1]["packages"][0]
                data = json.loads(values[5].read_bytes()); episode = data["episodes"][0]
                episode.pop("evaluation_truth")  # Unknown records still own independence.
                if defect == "recording": episode["recording"]["sha256"] = item["recording_sha256"]
                elif defect == "session": episode["session_sha256"] = item["group_identity"]["session_sha256"]
                elif defect == "nuisance": episode["independence_groups"] = item["group_identity"]["independence_groups"]
                elif defect == "overlap":
                    episode.update(capture_epoch_sha256=item["capture_epoch_sha256"], first_sample=0, end_sample=80)
                else: item["group_identity"]["session_sha256"] = NULL_FIXTURES.preregistration()["reserved_session_sha256"][0]
                values[5].write_bytes(MODULE.encoded(data))
                values[6]["null_inventory_sha256"] = hashlib.sha256(values[5].read_bytes()).hexdigest()
                with self.subTest(defect=defect), self.assertRaisesRegex(ValueError, "cohort"):
                    MODULE.authenticate(*values)

    def test_authentication_cli_retains_partial_readiness_and_never_overwrites(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); values = self.paired(root)
            plan_path, inventory_path, locations_path, output = [root / name for name in
                ("positive-plan.json", "positive-inventory.json", "locations.json", "authentication.json")]
            for path, value in ((plan_path, values[0]), (inventory_path, values[1]), (locations_path, values[6])):
                path.write_bytes(MODULE.encoded(value))
            args = ["authenticate", "--preregistration", str(plan_path), "--sha256", values[2],
                "--inventory", str(inventory_path), "--null-preregistration", str(values[4]),
                "--null-inventory", str(values[5]), "--payload-locations", str(locations_path),
                "--payload-locations-sha256", hashlib.sha256(locations_path.read_bytes()).hexdigest(),
                "--root", str(root), "--receipt", str(output)]
            with patch.object(MODULE.time, "time_ns", return_value=1), patch.object(
                    MODULE, "authenticate", side_effect=AssertionError("future inventory opened payloads")):
                self.assertEqual(MODULE.main(args), 2)
            self.assertFalse(output.exists())
            self.assertEqual(MODULE.main(args), 3, "One authenticated null cannot satisfy 65 independent groups")
            envelope = json.loads(output.read_bytes())
            self.assertEqual(envelope["receipt_sha256"], MODULE.digest(envelope["receipt"]))
            self.assertTrue(envelope["receipt"]["payloads_authenticated"])
            self.assertFalse(envelope["receipt"]["null_pool_ready"])
            original = output.read_bytes()
            self.assertEqual(MODULE.main(args), 2)
            self.assertEqual(output.read_bytes(), original)
            locations_path.write_bytes(locations_path.read_bytes() + b" ")
            self.assertEqual(MODULE.main(args[:-1] + [str(root / "forbidden.json")]), 2)
            self.assertFalse((root / "forbidden.json").exists())

    def test_frozen_cutoff_and_exact_first_n_are_order_independent(self):
        items = [package(index) for index in range(4)]
        earlier = copy.deepcopy(items[0]); earlier.update(package_id="before", pass_id="before",
            recording_sha256=sha("before"), capture_epoch_sha256=sha("earlier"),
            capture_start_unix_ns=90, capture_end_unix_ns=99, finalized_at_unix_ns=101)
        items.append(earlier)
        result = receipt(list(reversed(items)))
        self.assertEqual([item["package_id"] for item in result["selected"]], ["clip-0", "clip-1"])
        self.assertEqual(result["selected"], receipt(items)["selected"])
        self.assertEqual(result["partition_sha256"], receipt(items)["partition_sha256"])
        self.assertEqual(result["status"], "metadata_selection_complete")
        self.assertFalse(result["replay_authorized"])
        self.assertFalse(result["positive_labels_assessed"])

    def test_ties_use_package_identity_not_finalization_time(self):
        items = [package(index) for index in range(3)]
        for item in items:
            item["capture_start_unix_ns"] = 101
        items[0]["finalized_at_unix_ns"] = 900
        self.assertEqual([item["package_id"] for item in receipt(items[::-1])["selected"]], ["clip-0", "clip-1"])

    def test_incomplete_and_ineligible_packages_do_not_count(self):
        mutations = [lambda row: row.update(complete=False), lambda row: row.update(whole_pass=False),
            lambda row: row.update(finalized_at_unix_ns=None), lambda row: row.update(recording_bytes=0),
            lambda row: row["sidecar_sha256"].update(metadata=None), lambda row: row.update(lost_samples=1),
            lambda row: row.update(integrity_status="quarantined"), lambda row: row.update(admitted_contiguous_cpis=7),
            lambda row: row.update(radar_plan_sha256=sha("other")), lambda row: row.update(frontend_plan_sha256=sha("other"))]
        for mutation in mutations:
            items = [package(index) for index in range(3)]; mutation(items[0])
            with self.subTest(mutation=mutation):
                self.assertEqual([row["package_id"] for row in receipt(items)["selected"]], ["clip-1", "clip-2"])
        result = receipt([package()])
        self.assertEqual(result["status"], "blocked_insufficient_packages")

    def test_duplicate_pass_recording_and_overlap_fail_even_on_rejected_members(self):
        mutations = [lambda row: row.update(pass_id="pass-0"),
                     lambda row: row.update(recording_sha256=sha("iq-0")),
                     lambda row: row.update(first_sample=79)]
        for mutation in mutations:
            items = [package(), package(1)]; mutation(items[1]); items[1]["complete"] = False
            with self.subTest(mutation=mutation), self.assertRaisesRegex(ValueError, "duplicate whole-pass"):
                receipt(items)
        self.assertEqual(len(receipt([package(), package(1)])["selected"]), 2)  # Touching is allowed.

    def test_reserved_aliases_and_existing_partitions_are_never_selected(self):
        for partition in MODULE.PARTITIONS:
            for field in ("pass_id", "recording_sha256", "first_sample"):
                frozen = spec()
                prior = {key: package()[key] for key in MODULE.IDENTITY_FIELDS}
                if field != "first_sample":
                    prior.update(pass_id="other", recording_sha256=sha("other"),
                                 capture_epoch_sha256=sha("other"))
                    prior[field] = package()[field]
                frozen["partition_manifest"][partition] = [prior]
                with self.subTest(partition=partition, alias=field):
                    self.assertEqual(receipt([package(), package(1)], MODULE.freeze(frozen, 90))["selected"][0]["package_id"], "clip-1")
        row = package(); row["partition"] = "reserved_holdout"
        self.assertEqual(receipt([row])["selected"], [])
        frozen = spec(); frozen["partition"] = "reserved_holdout"
        with self.assertRaisesRegex(ValueError, "holdout"):
            MODULE.freeze(frozen, 90)

    def test_plan_and_package_bindings_change_with_every_sidecar(self):
        baseline = receipt([package(), package(1)])
        for key in MODULE.SIDECARS:
            item = package(); item["sidecar_sha256"][key] = sha("different")
            changed = receipt([item, package(1)])
            with self.subTest(sidecar=key):
                self.assertNotEqual(changed["selected"][0]["package_metadata_sha256"], baseline["selected"][0]["package_metadata_sha256"])
                self.assertNotEqual(changed["partition_sha256"], baseline["partition_sha256"])
        plan = MODULE.freeze(spec(), 90)
        plan["partition_manifest"]["fit"].append({key: package()[key] for key in MODULE.IDENTITY_FIELDS})
        with self.assertRaisesRegex(ValueError, "partition manifest hash differs"):
            receipt([], plan)

    def test_outcomes_and_adsb_features_are_not_accepted_as_metadata(self):
        for key in ("radar_score", "candidate_outcomes", "adsb_position", "positive_label", "truth"):
            item = package(); item[key] = "forbidden selector input"
            with self.subTest(key=key), self.assertRaisesRegex(ValueError, "unexpected or missing"):
                receipt([item])
        plan = MODULE.freeze(spec(), 90); plan["truth_policy"] = "ADS-B inference"
        with self.assertRaisesRegex(ValueError, "evaluation-only"):
            receipt([], plan)

    def test_metadata_api_cannot_open_any_payload(self):
        with patch.object(Path, "open", side_effect=AssertionError("payload opened")):
            self.assertEqual(len(receipt([package(), package(1)])["selected"]), 2)

    def test_malformed_cutoff_fields_and_exhaustiveness_fail_closed(self):
        with self.assertRaisesRegex(ValueError, "cutoff must follow"):
            MODULE.freeze(spec(), 101)
        for key, value in (("first_sample", False), ("complete", 1), ("capture_start_unix_ns", 1.5),
                           ("finalized_at_unix_ns", 9999), ("sidecar_sha256", {})):
            row = package(); row[key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                receipt([row])
        data = inventory([]); data["enumeration_policy"] = "best radar outcomes"
        with self.assertRaisesRegex(ValueError, "exhaustive"):
            MODULE.build_receipt(MODULE.freeze(spec(), 90), data, sha("plan"))

    def test_cli_pins_plan_never_overwrites_and_hashes_receipt(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            plan_path, spec_path, inventory_path, output = [root / name for name in ("plan.json", "spec.json", "inventory.json", "receipt.json")]
            spec_path.write_bytes(MODULE.encoded(spec()))
            with patch.object(MODULE.time, "time_ns", return_value=90):
                self.assertEqual(MODULE.main(["freeze", "--spec", str(spec_path), "--preregistration", str(plan_path)]), 0)
            pin = hashlib.sha256(plan_path.read_bytes()).hexdigest()
            inventory_path.write_bytes(MODULE.encoded(inventory([package(), package(1)])))
            args = ["select", "--preregistration", str(plan_path), "--sha256", pin,
                    "--inventory", str(inventory_path), "--receipt", str(output)]
            self.assertEqual(MODULE.main(args), 0)
            result = json.loads(output.read_text())
            self.assertEqual(result["receipt_sha256"], MODULE.digest(result["receipt"]))
            original = output.read_bytes()
            self.assertEqual(MODULE.main(args), 2)
            self.assertEqual(output.read_bytes(), original)
            plan_path.write_bytes(plan_path.read_bytes() + b" ")
            self.assertEqual(MODULE.main(args[:-1] + [str(root / "other.json")]), 2)
            self.assertFalse((root / "other.json").exists())

    def test_duplicate_json_and_nonfinite_metadata_are_refused(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "invalid.json"
            for payload in (b'{"a":1,"a":2}', b'{"a":NaN}', b'{"a":Infinity}'):
                path.write_bytes(payload)
                with self.subTest(payload=payload), self.assertRaises(ValueError):
                    MODULE.load_json(path)


if __name__ == "__main__":
    unittest.main()
