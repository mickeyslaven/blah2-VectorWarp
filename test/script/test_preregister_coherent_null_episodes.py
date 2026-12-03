"""Regression contract for metadata-only negative-episode preregistration."""

import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "preregister-coherent-null-episodes.py"
SPEC = importlib.util.spec_from_file_location("null_episodes", SCRIPT)
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)


def identity(value):
    return hashlib.sha256(str(value).encode()).hexdigest()


def preregistration():
    contract = {"fit_windows": 32, "joint_windows": 32, "evaluation_windows": 2,
                "sample_rate_hz": 1024, "cpi_samples": 1024, "hop_samples": 1024,
                "radar_plan_sha256": identity("radar")}
    return {
        "schema": MODULE.PLAN_SCHEMA, "target_schema": MODULE.SEARCH_SCHEMA,
        "registered_at_unix_ns": 1_000_000_000, "collection_start_unix_ns": 2_000_000_000,
        "cutoff_unix_ns": 100_000_000_000,
        "selection_policy": "scheduled_without_truth_or_radar_selection",
        "minimum_independent_null_groups": 64,
        "radar_plan_sha256": identity("radar"), "frontend_plan_sha256": identity("frontend"),
        "search_contract": contract, "search_contract_sha256": MODULE.digest(contract),
        "null_evaluation_windows": 1, "weak_evaluation_windows": 1,
        "split_policy": "freeze_disjoint_whole_groups_before_replay",
        "truth_scope_sha256": identity("scope"),
        "truth_policy_sha256": identity("truth policy"),
        "reserved_holdout_manifest_sha256": identity("reserved holdout"),
        "capture_sample_rate_hz": 2048, "sample_rate_hz": 1024,
        "cpi_samples": 1024, "hop_samples": 1024,
        "reserved_independence_groups": [identity("reserved group")],
        "reserved_session_sha256": [identity("reserved session")],
        "reserved_recording_sha256": [identity("reserved recording")],
        "reserved_sample_intervals": [{"capture_epoch": 9999, "first_sample": 0, "end_sample": 18432}],
    }


def episode(number=0):
    plan = preregistration()
    # Deliberately above 2**53: JSON numbers must remain exact Python integers.
    first = (1 << 53) + 123
    width = 2048
    return {
        "episode_id": f"episode-{number:04}", "partition": "future_negative_pool",
        "session_sha256": identity(f"session {number}"), "capture_epoch": number + 1,
        "independence_groups": [identity(f"nuisance {number}")],
        "radar_plan_sha256": plan["radar_plan_sha256"], "frontend_plan_sha256": plan["frontend_plan_sha256"],
        "search_contract_sha256": plan["search_contract_sha256"], "selection_policy": plan["selection_policy"],
        "first_sample": first, "end_sample": first + 9 * width, "bootstrap_end_sample": first + width,
        "start_unix_ns": 3_000_000_000, "end_unix_ns": 12_000_000_000,
        "cpi_support": [{"sequence": index + 1, "first_sample": first + index * width,
                         "end_sample": first + (index + 1) * width} for index in range(9)],
        "recording": {"path": "/never-open/retained.iq", "sha256": identity(f"IQ {number}"),
                      "acquisition_sha256": identity(f"acquisition {number}"),
                      "acquisition_manifest_sha256": identity(f"acquisition manifest {number}"),
                      "verification_receipt_sha256": identity(f"verification {number}"),
                      "integrity_status": "verified", "complete": True, "lost_samples": 0,
                      "source_first_sample": first, "sample_count": 9 * width,
                      "source_start_unix_ns": 3_000_000_000, "clock_uncertainty_ns": 1,
                      "replay_profile": {"path": "/never-open/profile.json", "sha256": identity("profile")}},
        "evaluation_truth": {"role": "evaluation_only", "independent_of_radar": True,
                             "used_for_inference": False, "coverage_complete": True,
                             "completeness_basis": "independent_coverage_audit",
                             "scope_sha256": plan["truth_scope_sha256"], "policy_sha256": plan["truth_policy_sha256"],
                             "coverage_receipt_sha256": identity("coverage audit"),
                             "truth_payload_sha256": identity(f"truth {number}"),
                             "start_unix_ns": 2_999_999_999, "end_unix_ns": 12_000_000_001,
                             "finalized_at_unix_ns": 13_000_000_000, "target_count": 0},
    }


def inventory(episodes, pin=None):
    return {"schema": MODULE.INVENTORY_SCHEMA,
            "preregistration_sha256": pin or identity("frozen plan bytes"), "episodes": episodes}


def receipt(episodes, plan=None):
    return MODULE.build_receipt(plan or preregistration(), inventory(episodes), identity("frozen plan bytes"))


class NullPreregistrationTests(unittest.TestCase):
    def test_64_floor_does_not_waive_disjoint_null_evaluation_or_weak_cohort(self):
        empty = receipt([])
        self.assertEqual((empty["status"], empty["independent_null_groups"]), ("empty_blocked", 0))
        self.assertIn("65 more", empty["blockers"][0])
        for count in (63, 64):
            self.assertEqual(receipt([episode(n) for n in range(count)])["status"], "blocked")
        ready = receipt([episode(n) for n in range(65)])
        self.assertEqual((ready["status"], ready["independent_null_groups"]), ("null_metadata_ready", 65))
        self.assertEqual(ready["required_windows"], {"fit": 32, "joint": 32, "null_evaluation": 1, "weak_evaluation": 1})
        self.assertEqual(ready["search_readiness"], "blocked")
        self.assertTrue(ready["null_pool_ready"])
        self.assertIn("weak-positive", ready["blockers"][0])
        for flag in ("payloads_read", "recording_started", "calibration_complete", "production_qualified",
                     "reserved_holdout_consumed", "truth_used_for_inference"):
            self.assertFalse(ready[flag], flag)
        self.assertEqual(ready["cutoff_unix_ns"], preregistration()["cutoff_unix_ns"])
        self.assertEqual(ready["reserved_independence_groups"], preregistration()["reserved_independence_groups"])

    def test_exact_sample_integer_and_bootstrap_identity_are_preserved(self):
        item = episode()
        candidate = receipt([item])["candidate_episodes"][0]
        self.assertEqual(candidate["first_sample_including_bootstrap"], (1 << 53) + 123)
        self.assertEqual(candidate["end_sample"], item["end_sample"])
        self.assertEqual(candidate["first_sample_offset"], 0)
        self.assertEqual(candidate["acquisition_sha256"], item["recording"]["acquisition_sha256"])

    def test_missing_incomplete_and_adsb_absence_truth_remain_unknown(self):
        mutations = [lambda item: item.pop("evaluation_truth"),
                     lambda item: item["evaluation_truth"].update(coverage_complete=False),
                     lambda item: item["evaluation_truth"].update(completeness_basis="no_adsb_messages"),
                     lambda item: item["evaluation_truth"].update(scope_sha256=identity("other scope")),
                     lambda item: item["evaluation_truth"].update(policy_sha256=identity("other policy")),
                     lambda item: item["evaluation_truth"].update(independent_of_radar=False),
                     lambda item: item["evaluation_truth"].update(used_for_inference=True),
                     lambda item: item["evaluation_truth"].update(role="inference"),
                     lambda item: item["evaluation_truth"].update(coverage_receipt_sha256=None),
                     lambda item: item["evaluation_truth"].update(start_unix_ns=3_000_000_000),
                     lambda item: item["evaluation_truth"].update(end_unix_ns=12_000_000_000),
                     lambda item: item["evaluation_truth"].update(finalized_at_unix_ns=3_000_000_000),
                     lambda item: item["evaluation_truth"].update(target_count=False)]
        for mutation in mutations:
            item = episode(); mutation(item)
            with self.subTest(item=item):
                result = receipt([item])
                self.assertEqual(result["episodes"][0]["label"], "unknown")
                self.assertEqual(result["independent_null_groups"], 0)

    def test_positive_truth_does_not_become_null(self):
        item = episode(); item["evaluation_truth"]["target_count"] = 1
        result = receipt([item])
        self.assertEqual(result["episodes"][0]["label"], "positive")
        self.assertEqual(result["independent_null_groups"], 0)

    def test_invalid_support_cannot_be_counted(self):
        mutations = [lambda item: item["recording"].update(complete=False),
                     lambda item: item["recording"].update(lost_samples=1),
                     lambda item: item["recording"].update(lost_samples=False),
                     lambda item: item["recording"].update(integrity_status="quarantined"),
                     lambda item: item["recording"].update(verification_receipt_sha256=None),
                     lambda item: item["recording"].update(acquisition_manifest_sha256=None),
                     lambda item: item["recording"].update(sample_count=16384),
                     lambda item: item["recording"].update(source_start_unix_ns=1),
                     lambda item: item["cpi_support"][4].update(sequence=99),
                     lambda item: item["cpi_support"][0].update(first_sample=item["first_sample"] + 1),
                     lambda item: item["cpi_support"].pop(0),
                     lambda item: item.update(bootstrap_end_sample=0),
                     lambda item: item.update(start_unix_ns=1),
                     lambda item: item.update(frontend_plan_sha256=identity("wrong frontend")),
                     lambda item: item.update(search_contract_sha256=identity("wrong search")),
                     lambda item: item.update(selection_policy="radar_selected")]
        for mutation in mutations:
            item = episode(); mutation(item)
            with self.subTest(item=item):
                self.assertEqual(receipt([item])["independent_null_groups"], 0)

    def test_cutoff_and_registration_cannot_be_relaxed(self):
        for key, value in (("cutoff_unix_ns", 12_000_000_000),
                           ("collection_start_unix_ns", 3_000_000_000)):
            plan = preregistration(); plan[key] = value
            self.assertEqual(receipt([episode()], plan)["independent_null_groups"], 0)
        plan = preregistration(); plan["minimum_independent_null_groups"] = 63
        with self.assertRaisesRegex(ValueError, "at least 64"):
            receipt([], plan)
        plan = preregistration(); plan["registered_at_unix_ns"] = plan["collection_start_unix_ns"] + 1
        with self.assertRaisesRegex(ValueError, "registration"):
            receipt([], plan)

    def test_shared_session_recording_nuisance_and_overlap_merge_transitively(self):
        items = [episode(n) for n in range(5)]
        items[1]["session_sha256"] = items[0]["session_sha256"]
        items[2]["recording"]["sha256"] = items[1]["recording"]["sha256"]
        items[3]["independence_groups"] = items[2]["independence_groups"]
        items[4]["capture_epoch"] = items[3]["capture_epoch"]
        result = receipt(items)
        self.assertEqual(result["independent_null_groups"], 1)
        self.assertEqual(len(result["independence_groups"][0]["episode_ids"]), 5)
        self.assertEqual(result["candidate_episodes"][0]["episode_id"], "episode-0000")
        reordered = receipt(list(reversed(items)))
        for key in ("independence_groups", "candidate_episodes", "episodes"):
            self.assertEqual(result[key], reordered[key])

    def test_unknown_bridge_does_not_create_false_independence(self):
        items = [episode(n) for n in range(3)]
        items[1]["session_sha256"] = items[0]["session_sha256"]
        items[1]["independence_groups"] = items[2]["independence_groups"]
        items[1].pop("evaluation_truth")
        result = receipt(items)
        self.assertEqual(len(result["independence_groups"]), 1)
        self.assertEqual(result["independent_null_groups"], 0)

    def test_overlap_including_bootstrap_merges_but_touching_intervals_do_not(self):
        for overlap in (0, 2048):
            items = [episode(0), episode(1)]
            items[1]["capture_epoch"] = items[0]["capture_epoch"]
            delta = 9 * 2048 - overlap
            for key in ("first_sample", "end_sample", "bootstrap_end_sample"):
                items[1][key] += delta
            items[1]["recording"]["source_first_sample"] += delta
            for frame in items[1]["cpi_support"]:
                frame["first_sample"] += delta
                frame["end_sample"] += delta
            with self.subTest(overlap=overlap):
                self.assertEqual(receipt(items)["independent_null_groups"], 1 if overlap else 2)

    def test_merged_group_identity_can_itself_be_reserved(self):
        item = episode()
        group = receipt([item])["independence_groups"][0]["independence_group_sha256"]
        plan = preregistration(); plan["reserved_independence_groups"].append(group)
        self.assertEqual(receipt([item], plan)["independent_null_groups"], 0)

    def test_reserved_identities_block_the_whole_connected_group(self):
        mutations = [lambda item: item.update(partition="reserved_holdout"),
                     lambda item: item.update(session_sha256=identity("reserved session")),
                     lambda item: item["recording"].update(sha256=identity("reserved recording")),
                     lambda item: item["independence_groups"].append(identity("reserved group")),
                     lambda item: item.update(capture_epoch=9999, first_sample=0, end_sample=18432)]
        for mutation in mutations:
            items = [episode(0), episode(1)]
            mutation(items[1])
            items[0]["independence_groups"] = [items[1]["independence_groups"][0]]
            items[1]["evaluation_truth"] = "do not inspect reserved truth"
            with self.subTest(mutation=mutation):
                with patch.object(MODULE, "evaluation_label", wraps=MODULE.evaluation_label) as labels:
                    result = receipt(items)
                self.assertEqual(labels.call_count, 1)
                self.assertEqual(labels.call_args.args[1]["episode_id"], "episode-0000")
                self.assertEqual(result["independent_null_groups"], 0)
                self.assertTrue(result["independence_groups"][0]["reserved"])
                self.assertIn("no truth inspected", result["episodes"][1]["reason"])

    def test_missing_grouping_identity_fails_instead_of_dropping_episode(self):
        for key in ("session_sha256", "capture_epoch", "independence_groups"):
            item = episode(); item.pop(key)
            with self.subTest(key=key), self.assertRaises(ValueError):
                receipt([item])
        item = episode(); item["first_sample"] = float(item["first_sample"])
        with self.assertRaisesRegex(ValueError, "exact bounded integer"):
            receipt([item])
        with self.assertRaisesRegex(ValueError, "duplicate episode_id"):
            receipt([episode(), episode()])

    def test_exact_search_population_is_bound_and_both_evaluation_arms_required(self):
        plan = preregistration()
        plan["search_contract"].update(fit_windows=128, joint_windows=128, evaluation_windows=256)
        plan.update(null_evaluation_windows=128, weak_evaluation_windows=128)
        plan["search_contract_sha256"] = MODULE.digest(plan["search_contract"])
        result = receipt([], plan)
        self.assertEqual(result["required_independent_null_groups"], 384)
        plan["search_contract"]["fit_windows"] = 32
        with self.assertRaisesRegex(ValueError, "search contract differs"):
            receipt([], plan)
        plan = preregistration(); plan["weak_evaluation_windows"] = 0
        with self.assertRaises(ValueError):
            receipt([], plan)
        plan = preregistration(); plan["null_evaluation_windows"] = 2
        with self.assertRaisesRegex(ValueError, "disjoint"):
            receipt([], plan)
        plan = preregistration(); plan["minimum_independent_null_groups"] = 100
        self.assertEqual(receipt([], plan)["required_independent_null_groups"], 100)
        for key, value in (("capture_sample_rate_hz", 2049), ("hop_samples", 512)):
            plan = preregistration(); plan[key] = value
            with self.subTest(key=key), self.assertRaisesRegex(ValueError, "integral rates"):
                receipt([], plan)

    def test_metadata_api_never_opens_payload_paths(self):
        with patch.object(Path, "open", side_effect=AssertionError("unexpected file open")):
            self.assertEqual(receipt([episode()])["independent_null_groups"], 1)

    def test_cli_emits_sealed_blocked_receipt_and_never_overwrites(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            plan_path, inventory_path, output = (root / name for name in ("plan.json", "inventory.json", "receipt.json"))
            plan_bytes = json.dumps(preregistration()).encode()
            plan_path.write_bytes(plan_bytes)
            pin = hashlib.sha256(plan_bytes).hexdigest()
            inventory_path.write_text(json.dumps(inventory([], pin)))
            command = [sys.executable, str(SCRIPT), "--preregistration", str(plan_path), "--sha256", pin,
                       "--inventory", str(inventory_path), "--receipt", str(output)]
            result = subprocess.run(command, capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 3, result.stderr)
            envelope = json.loads(output.read_bytes())
            self.assertEqual(envelope["receipt_sha256"], MODULE.digest(envelope["receipt"]))
            self.assertEqual(envelope["receipt"]["status"], "empty_blocked")
            original = output.read_bytes()
            self.assertEqual(subprocess.run(command, capture_output=True, timeout=10).returncode, 2)
            self.assertEqual(output.read_bytes(), original)
            command[-1] = str(root / "wrong-pin.json")
            plan_path.write_bytes(plan_bytes + b" ")
            self.assertEqual(subprocess.run(command, capture_output=True, timeout=10).returncode, 2)
            self.assertFalse((root / "wrong-pin.json").exists())

    def test_json_duplicates_and_nonfinite_values_are_refused(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "metadata.json"
            for text in ('{"episodes":[],"episodes":[]}', '{"value":NaN}'):
                path.write_text(text)
                with self.subTest(text=text), self.assertRaises(ValueError):
                    MODULE.load_json(path)


if __name__ == "__main__":
    unittest.main()
