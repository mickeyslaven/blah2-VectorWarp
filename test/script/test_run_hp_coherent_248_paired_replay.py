import copy
import hashlib
import importlib.util
import json
import math
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("hp_coherent", ROOT / "tools" / "run-hp-coherent-248-paired-replay.py")
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)


def receipt_fixture(inputs):
    peaks = []
    policy = "a" * 64
    for frame, pin in enumerate(inputs, 1):
        banks = []
        for depth in (2, 4, 8):
            peak = None
            if frame >= depth:
                support = [{"sequence": str(frame - age),
                    "first_sample": str(9007199254741001 + (frame - age - 1) * 512),
                    "end_sample": str(9007199254741001 + (frame - age - 1) * 512 + 1088)}
                    for age in range(depth)]
                peak = {"cell": depth, "epoch": "1", "newest_sequence": str(frame),
                        "power": 1.0, "support": support}
                peak["same_cell_noncoherent"] = {**copy.deepcopy(peak), "valid": True, "depth": depth}
            banks.append({"depth": depth, "ready": frame >= depth, "peak": peak})
        peaks.append({"schema": "vectorwarp-coherent-paired-peak-v2", "frame": frame,
            "rate_index": 0, "migration_rate_bins_per_second": 0,
            "snapshot_sha256": pin["snapshot_sha256"],
            "configuration_sha256": "b" * 64 if frame == 1 else policy,
            "null_calibrated": False, "banks": banks})
    input_hash = hashlib.sha256(("native-audit-input-v1\n" + "".join(
        f"{pin['snapshot_sha256']} {pin['sidecar_sha256']}\n" for pin in inputs)).encode()).hexdigest()
    selection = {**inputs[-1], "input_sha256": input_hash, "inputs": copy.deepcopy(inputs),
                 "sequence": len(inputs)}
    audit = {"schema": "vectorwarp-coherent-native-cell-audit-v1", "available": True,
             "complete": True, "production_qualified": False, "cells": [{"cell": 1}],
             "selection_snapshot_sha256": inputs[-1]["snapshot_sha256"],
             "input_sha256": input_hash, "policy_sha256": policy}
    return peaks, selection, audit


def dyadic_fixture(inputs, lengths=(4, 2, 1, 1), threshold=.8):
    peaks, selection, audit = receipt_fixture(inputs)
    hypothesis = {"cell": 8, "depth": 8, "beam": 0, "phase": 0, "delay_motion": 0, "doppler_motion": 0}
    selection.update({"policy": "final-native-current-nc248-power-descending-cell-ascending-round-robin-dedup-v1",
        "selection_coherent_outputs_consumed": False, "dyadic_selection_policy": MODULE.DYADIC_SELECTION,
        "cells": [8], "requested_cells": 1, "dyadic_hypotheses": [hypothesis]})
    peak = peaks[-1]["banks"][2]["peak"]
    lineage = {key: copy.deepcopy(peak[key]) for key in ("epoch", "newest_sequence", "support")}
    lineage.update({"depth": 8, "delay_motion": 0, "doppler_motion": 0})
    segments, age = [], 0
    for length in lengths:
        segments.append({"first_age": age, "length": length, "power": float(length), "coherence": 1.,
            "lineage": {**copy.deepcopy(lineage), "depth": length,
                "newest_sequence": lineage["support"][age]["sequence"],
                "support": copy.deepcopy(lineage["support"][age:age + length])}})
        age += length
    score = sum(length * length / 8 for length in lengths)
    row = {"cell": 8, "beam": 0, "phase": 0, "supported": True,
           "canonical_noncoherent_power": 1., "canonical_nc_comparable": True,
           "score": score, "matched_noncoherent_power": 1.,
           "coherent_to_matched_noncoherent_ratio": score,
           "coherent_gain_over_matched_noncoherent_db": 10 * math.log10(score),
           "segment_count": len(lengths), "examined_segments": 2 * len(lengths) - 1,
           "lineage": lineage, "segments": segments}
    report = {"schema": "vectorwarp-coherent-dyadic-expiry-audit-v1",
        "selection_policy": MODULE.DYADIC_SELECTION, "partition_policy": MODULE.DYADIC_PARTITION,
        "support_policy": "retain-frozen-selection-exclude-unsupported-fractional-path-v1",
        "score_definition": "(1/8)*sum_g(abs(sum_{i_in_g}(z_i))^2)",
        "frame": 8, "depth": 8, "sequence": "8", "rate_index": 0,
        "delay_rate_bins_per_second": 0.0, "minimum_coherence": threshold, "sample_rate_hz": 2400000,
        "snapshot_sha256": inputs[-1]["snapshot_sha256"], "input_sha256": selection["input_sha256"],
        "configuration_sha256": audit["policy_sha256"], "null_calibrated": False,
        "detector_mutation": False, "production_qualified": False,
        "selected_hypotheses": 1, "supported_hypotheses": 1, "hypotheses": [row]}
    return peaks, selection, audit, report


def receipt_output(peaks, selection, audit, dyadic=None):
    def line(name, receipt):
        encoded = json.dumps(receipt, separators=(",", ":"))
        sha = hashlib.sha256(encoded.encode()).hexdigest()
        return f'{name} {{"receipt_sha256":"{sha}","receipt":{encoded}}}'
    lines = ["audit_selection " + json.dumps(selection),
             *(line("peak_result", peak) for peak in peaks), line("audit_result", audit)]
    if dyadic is not None:
        lines.append(line("dyadic_result", dyadic))
    return "\n".join(lines)


class HpCoherentCorpusContract(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.corpus = self.root / "corpus"; self.corpus.mkdir()
        self.clip = "kraken-clip-r4-1.mchq"
        recording = self.corpus / self.clip; recording.write_bytes(b"exact iq")
        sha = hashlib.sha256(b"exact iq").hexdigest()
        (self.corpus / (self.clip + ".json")).write_text(json.dumps({
            "format": "mchq", "channels": 5, "sampleRate": 2400000,
            "frequency": 509000000, "dataSha256": sha}))
        (self.corpus / (self.clip + ".acquisition.json")).write_text(json.dumps({
            "schema": "vectorwarp-acquisition-manifest-v1", "complete": True,
            "recordingSha256": sha, "acquisitionSha256": "a" * 64,
            "acquisition": {}}))
        (self.corpus / (self.clip + ".replay.json")).write_text(json.dumps({
            "configuration_complete": True,
            "capture": {"source_receiver": "Kraken", "channel_count": 5,
                        "sample_rate_hz": 2400000, "frequency_hz": 509000000,
                        "surveillance_channels": [0, 1, 2, 3, 4]},
            "process": {"detection": {
                "pfa": 1e-6, "nGuard": 2, "nTrain": 8,
                "minDelay": 0, "minDoppler": 0}}}))
        (self.corpus / (self.clip + ".admission.json")).write_text(json.dumps({
            "captures": {"a": {"valid": True, "cpis": [{"timestamp_ms": 1}]}}}))
        (self.corpus / (self.clip + ".timeline.json")).write_text("{}")
        self.inventory = self.root / "inventory.json"
        self.inventory.write_text(json.dumps({"schema": "hp-existing-corpus-inventory-v1", "partitions": {
            "fit": {"files": [self.clip], "clips": 1, "unique_passes": 1,
                    "admitted_cpis": 1, "truth_sample_supported_cpis": 1},
            "development_calibration": {"files": []},
            "reserved_holdout": {"files": ["kraken-clip-r1-holdout.mchq"]}}}))

    def args(self, partition="fit", clip=None):
        return type("Args", (), {"inventory": self.inventory, "partition": partition,
            "clip": clip or self.clip, "corpus": self.corpus})()

    def test_preflight_accepts_only_exact_fit_package(self):
        entry, paths, sha, acquisition_sha = MODULE.preflight(self.args())
        self.assertEqual(entry["clips"], 1)
        self.assertEqual(sha, hashlib.sha256(b"exact iq").hexdigest())
        self.assertEqual(acquisition_sha, "a" * 64)
        self.assertEqual(paths["recording"].name, self.clip)

    def test_preflight_never_admits_reserved_holdout(self):
        with self.assertRaisesRegex(ValueError, "reserved holdout"):
            MODULE.cohort_entry(json.loads(self.inventory.read_text()), "reserved_holdout",
                                "kraken-clip-r1-holdout.mchq")
        inventory = json.loads(self.inventory.read_text())
        inventory["partitions"]["reserved_holdout"]["files"].append(self.clip)
        with self.assertRaisesRegex(ValueError, "reserved holdout"):
            MODULE.cohort_entry(inventory, "fit", self.clip)

    def test_preflight_rejects_changed_iq_bytes(self):
        (self.corpus / self.clip).write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "differ from metadata"):
            MODULE.preflight(self.args())

    def test_coherent_summary_requires_every_depth(self):
        line = ("frame=1 depth2_ready=1 depth2_valid=2 depth2_peak=1 "
                "depth2_max_coherence=1 depth2_hybrid_coherent=2 depth2_hybrid_fallback=0 "
                "depth4_ready=0 depth4_valid=0 depth4_peak=0 depth4_max_coherence=0 "
                "depth4_hybrid_coherent=0 depth4_hybrid_fallback=0 depth8_ready=0 depth8_valid=0 "
                "depth8_peak=0 depth8_max_coherence=0 depth8_hybrid_coherent=0 depth8_hybrid_fallback=0")
        summary = MODULE.coherent_summary(line)
        self.assertEqual(summary["banks"][2]["valid_cells"], 2)
        with self.assertRaisesRegex(ValueError, "required 2/4/8"):
            MODULE.coherent_summary("frame=1 depth2_ready=1")

    def test_structured_receipts_are_hashed_complete_and_paired(self):
        inputs = self.receipt_inputs()
        peaks, selection, audit = receipt_fixture(inputs)
        parsed = MODULE.structured_receipts(receipt_output(peaks, selection, audit), inputs)
        self.assertEqual([row["receipt"]["frame"] for row in parsed["paired_peaks"]], list(range(1, 9)))
        # A ready bank can legitimately have no valid coherent cell.
        peaks[-1]["banks"][2]["peak"] = None
        MODULE.structured_receipts(receipt_output(peaks, selection, audit), inputs)
        changed = receipt_output(peaks, selection, audit).replace('"cell":2', '"cell":3', 1)
        with self.assertRaisesRegex(ValueError, "hash differs"):
            MODULE.structured_receipts(changed, inputs)
        audit["complete"] = False
        with self.assertRaisesRegex(ValueError, "unavailable or incomplete"):
            MODULE.structured_receipts(receipt_output(peaks, selection, audit), inputs)

    def receipt_inputs(self):
        return [{"snapshot": str(self.root / f"frame-{frame}.vwrps"),
                 "snapshot_sha256": hashlib.sha256(f"snapshot-{frame}".encode()).hexdigest(),
                 "sidecar_sha256": hashlib.sha256(f"sidecar-{frame}".encode()).hexdigest()}
                for frame in range(1, 9)]

    def test_dyadic_acceptance_keeps_exact_comparator_and_all_selected_outcomes(self):
        inputs = self.receipt_inputs()
        for lengths in ((8,), (4, 2, 1, 1), (1,) * 8):
            with self.subTest(lengths=lengths):
                fixture = dyadic_fixture(inputs, lengths)
                parsed = MODULE.structured_receipts(receipt_output(*fixture), inputs, .8)
                self.assertEqual(parsed["dyadic"]["receipt"], fixture[-1])
                self.assertEqual(parsed["selection"], fixture[1])
                self.assertEqual(parsed["acceptance"]["status"], "paired_diagnostic_validated")
                self.assertFalse(parsed["acceptance"]["promotion_eligible"])
                self.assertEqual(parsed["acceptance"]["radar_acceptance"], "not_evaluated")
        peaks, selection, audit, report = dyadic_fixture(inputs)
        report["hypotheses"][0].update({"canonical_nc_comparable": False, "canonical_noncoherent_power": None})
        selection["cells"].append(9); selection["requested_cells"] += 1
        selection["dyadic_hypotheses"].append({**selection["dyadic_hypotheses"][0], "cell": 9})
        report["selected_hypotheses"] += 1
        report["hypotheses"].append({"cell": 9, "beam": 0, "phase": 0, "supported": False,
            "canonical_noncoherent_power": None, "reason": "fractional_coherent_path_outside_retained_source_support"})
        parsed = MODULE.structured_receipts(receipt_output(peaks, selection, audit, report), inputs, .8)
        self.assertEqual(parsed["acceptance"]["selected_hypotheses"], 2)
        self.assertEqual(parsed["acceptance"]["supported_hypotheses"], 1)
        self.assertEqual(parsed["acceptance"]["score_comparison_counts"]["unsupported"], 1)

    def test_dyadic_acceptance_refuses_changed_policy_selection_partition_or_comparator(self):
        inputs = self.receipt_inputs()
        mutations = [
            ("threshold", lambda s, d, r: d.__setitem__("minimum_coherence", .9)),
            ("input", lambda s, d, r: d.__setitem__("input_sha256", "f" * 64)),
            ("configuration", lambda s, d, r: d.__setitem__("configuration_sha256", "f" * 64)),
            ("frame", lambda s, d, r: d.__setitem__("frame", 7)),
            ("rate", lambda s, d, r: d.__setitem__("rate_index", 1)),
            ("boolean rate", lambda s, d, r: d.__setitem__("delay_rate_bins_per_second", False)),
            ("qualified", lambda s, d, r: d.__setitem__("production_qualified", True)),
            ("retuned selection", lambda s, d, r: s.__setitem__("selection_coherent_outputs_consumed", True)),
            ("new policy", lambda s, d, r: s.__setitem__("dyadic_selection_policy", "adapted")),
            ("refit phase", lambda s, d, r: s["dyadic_hypotheses"][0].__setitem__("phase", 1)),
            ("changed motion", lambda s, d, r: s["dyadic_hypotheses"][0].__setitem__("delay_motion", 1)),
            ("replaced cell", lambda s, d, r: r.__setitem__("cell", 9)),
            ("missing hypothesis", lambda s, d, r: d["hypotheses"].clear()),
            ("changed denominator", lambda s, d, r: d.__setitem__("supported_hypotheses", 2)),
            ("NaN score", lambda s, d, r: r.__setitem__("score", float("nan"))),
            ("negative comparator", lambda s, d, r: r.__setitem__("matched_noncoherent_power", -1)),
            ("canonical substituted", lambda s, d, r: r.__setitem__("canonical_noncoherent_power", 2)),
            ("unmatched canonical retained", lambda s, d, r: r.__setitem__("canonical_nc_comparable", False)),
            ("wrong gain", lambda s, d, r: r.__setitem__("coherent_to_matched_noncoherent_ratio", 200)),
            ("unweighted score", lambda s, d, r: r.__setitem__("score", 8)),
            ("overlap", lambda s, d, r: r["segments"][1].__setitem__("first_age", 0)),
            ("non-dyadic", lambda s, d, r: r["segments"][0].__setitem__("length", 3)),
            ("expired segment", lambda s, d, r: r["segments"][0].__setitem__("coherence", .7)),
            ("segment lineage", lambda s, d, r: r["segments"][1]["lineage"].__setitem__("epoch", "2")),
            ("segment refit", lambda s, d, r: r["segments"][1]["lineage"].__setitem__("delay_motion", 1)),
            ("missing segment", lambda s, d, r: r["segments"].pop()),
            ("excess work", lambda s, d, r: r.__setitem__("examined_segments", 16)),
            ("unsupported score", lambda s, d, r: r.__setitem__("supported", False)),
        ]
        for name, mutate in mutations:
            with self.subTest(name=name):
                peaks, selection, audit, report = dyadic_fixture(inputs)
                mutate(selection, report, report["hypotheses"][0])
                with self.assertRaises(ValueError):
                    MODULE.structured_receipts(receipt_output(peaks, selection, audit, report), inputs, .8)
        fixture = dyadic_fixture(inputs)
        encoded = receipt_output(*fixture)
        for output in (receipt_output(*fixture[:3]), encoded + "\n" + encoded.splitlines()[-1],
                       encoded.replace('"score":2.75', '"score":3.75')):
            with self.assertRaises(ValueError):
                MODULE.structured_receipts(output, inputs, .8)
        with self.assertRaisesRegex(ValueError, "predeclared"):
            MODULE.structured_receipts(encoded, inputs)

    def test_dyadic_zero_energy_does_not_invent_gain(self):
        inputs = self.receipt_inputs()
        peaks, selection, audit, report = dyadic_fixture(inputs, (1,) * 8)
        row = report["hypotheses"][0]
        row.update({"score": 0., "matched_noncoherent_power": 0., "canonical_noncoherent_power": 0.,
                    "coherent_to_matched_noncoherent_ratio": None, "coherent_gain_over_matched_noncoherent_db": None})
        for segment in row["segments"]:
            segment.update({"power": 0., "coherence": 0.})
        parsed = MODULE.structured_receipts(receipt_output(peaks, selection, audit, report), inputs, .8)
        self.assertEqual(parsed["acceptance"]["score_comparison_counts"]["equal"], 1)
        row["coherent_to_matched_noncoherent_ratio"] = 1.
        with self.assertRaisesRegex(ValueError, "gain"):
            MODULE.structured_receipts(receipt_output(peaks, selection, audit, report), inputs, .8)

    def test_run_refuses_invalid_threshold_before_creating_output(self):
        for threshold in (None, True, 0., -1., 1.1, float("nan"), float("inf")):
            with self.subTest(threshold=threshold):
                args = self.args()
                args.dyadic_minimum_coherence = threshold
                with patch.object(MODULE.subprocess, "run") as run:
                    with self.assertRaisesRegex(ValueError, "coherence"):
                        MODULE.run(args)
                    run.assert_not_called()

    def test_structured_receipts_reject_stale_or_incomplete_provenance(self):
        inputs = self.receipt_inputs()
        changes = [
            ("missing frame", lambda p, s, a: p.pop()),
            ("duplicate frame", lambda p, s, a: p.__setitem__(2, copy.deepcopy(p[1]))),
            ("reordered frames", lambda p, s, a: p.reverse()),
            ("stale frame", lambda p, s, a: p[-1].__setitem__("frame", 888)),
            ("boolean frame", lambda p, s, a: p[0].__setitem__("frame", True)),
            ("stale rate", lambda p, s, a: p[-1].__setitem__("rate_index", 7)),
            ("boolean rate", lambda p, s, a: p[-1].__setitem__("rate_index", False)),
            ("migration", lambda p, s, a: p[-1].__setitem__("migration_rate_bins_per_second", 1)),
            ("old schema", lambda p, s, a: p[-1].__setitem__("schema", "vectorwarp-coherent-paired-peak-v1")),
            ("missing snapshot", lambda p, s, a: p[-1].pop("snapshot_sha256")),
            ("stale snapshot", lambda p, s, a: p[-1].__setitem__("snapshot_sha256", "c" * 64)),
            ("missing configuration", lambda p, s, a: p[-1].pop("configuration_sha256")),
            ("stale configuration", lambda p, s, a: p[1].__setitem__("configuration_sha256", "c" * 64)),
            ("stale audit policy", lambda p, s, a: a.__setitem__("policy_sha256", "c" * 64)),
            ("stale audit snapshot", lambda p, s, a: a.__setitem__("selection_snapshot_sha256", "c" * 64)),
            ("missing audit input", lambda p, s, a: a.pop("input_sha256")),
            ("stale audit input", lambda p, s, a: a.__setitem__("input_sha256", "c" * 64)),
            ("reordered selection", lambda p, s, a: s["inputs"].reverse()),
            ("stale sidecar", lambda p, s, a: s["inputs"][0].__setitem__("sidecar_sha256", "c" * 64)),
            ("missing selection input", lambda p, s, a: s.pop("input_sha256")),
            ("stale selection sequence", lambda p, s, a: s.__setitem__("sequence", 9)),
        ]
        for name, change in changes:
            with self.subTest(name=name):
                peaks, selection, audit = receipt_fixture(inputs)
                change(peaks, selection, audit)
                with self.assertRaises(ValueError):
                    MODULE.structured_receipts(receipt_output(peaks, selection, audit), inputs)

    def test_structured_receipts_reject_invalid_lineage_and_power(self):
        inputs = self.receipt_inputs()
        changes = [(key, value) for key, values in {
            "cell": (None, True, -1, 1.0, "2", 1 << 64),
            "epoch": (None, 1, "01", "-1", str(1 << 64)),
            "newest_sequence": (None, 8, "7", "08"),
            "power": (None, True, -1.0, float("nan"), float("inf"), "1", 10 ** 400),
            "support": (None, {}, [{}, {}], [{"sequence": "8"}, {"sequence": "7"}]),
        }.items() for value in values]
        for arm in ("coherent", "noncoherent"):
            for key, value in changes:
                with self.subTest(arm=arm, key=key, value=value):
                    peaks, selection, audit = receipt_fixture(inputs)
                    peak = peaks[-1]["banks"][0]["peak"]
                    target = peak if arm == "coherent" else peak["same_cell_noncoherent"]
                    if value is None:
                        target.pop(key)
                    else:
                        target[key] = value
                    with self.assertRaises(ValueError):
                        MODULE.structured_receipts(receipt_output(peaks, selection, audit), inputs)
        for kind in ("reordered", "missing counter", "numeric counter", "empty range", "unequal span"):
            with self.subTest(support=kind):
                peaks, selection, audit = receipt_fixture(inputs)
                peak = peaks[-1]["banks"][0]["peak"]
                support = peak["support"]
                if kind == "reordered":
                    support.reverse()
                elif kind == "missing counter":
                    support[0].pop("first_sample")
                elif kind == "numeric counter":
                    support[0]["sequence"] = 8
                elif kind == "empty range":
                    support[0]["end_sample"] = support[0]["first_sample"]
                else:
                    support[0]["end_sample"] = str(int(support[0]["end_sample"]) + 1)
                peak["same_cell_noncoherent"]["support"] = copy.deepcopy(support)
                with self.assertRaises(ValueError):
                    MODULE.structured_receipts(receipt_output(peaks, selection, audit), inputs)

    def test_snapshot_pins_reject_changed_bytes_and_reordered_exports(self):
        exported = []
        for frame in range(1, 3):
            path = self.root / f"frame-{frame}.vwrps"
            sidecar = Path(str(path) + ".vwrl")
            path.write_bytes(f"snapshot-{frame}".encode())
            sidecar.write_bytes(f"sidecar-{frame}".encode())
            exported.append({"logical_frame": frame, "path": str(path), "lineage": str(sidecar),
                             "sha256": MODULE.digest(path), "lineage_sha256": MODULE.digest(sidecar)})
        self.assertEqual(len(MODULE.snapshot_pins(exported)), 2)
        with self.assertRaisesRegex(ValueError, "reordered"):
            MODULE.snapshot_pins(list(reversed(exported)))
        for key in ("path", "lineage"):
            path = Path(exported[0][key]); original = path.read_bytes()
            path.write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "differs"):
                MODULE.snapshot_pins(exported)
            path.write_bytes(original)

    def test_authenticated_five_channel_package_preserves_both_arms(self):
        binary = self.root / "binary"; binary.write_bytes(b"binary")
        inspector = self.root / "inspector"; inspector.write_bytes(b"inspector")
        output = self.root / "output"
        args = type("Args", (), {"inventory": self.inventory, "partition": "fit",
            "clip": self.clip, "corpus": self.corpus, "binary": binary,
            "coherent_inspector": inspector, "output": output, "timeout": 1,
            "dyadic_minimum_coherence": .8})()
        commands = []
        exported = []

        def fake_run(command, **kwargs):
            commands.append(command)
            plan = json.loads((output / "acceptance-plan.json").read_text())
            self.assertEqual(plan["minimum_coherence"], .8)
            self.assertEqual(plan["maximum_cpis"], 8)
            if command[0] == str(inspector):
                self.assertEqual(command[command.index("--cfar-audit-native") + 1],
                                 str(MODULE.CFAR_AUDIT_CELLS))
                self.assertEqual(command[command.index("--dyadic-minimum-coherence") + 1], "0.8")
                self.assertEqual(kwargs["timeout"], 1)
                coherent_stdout = "\n".join(" ".join([f"frame={frame}", *(
                    f"depth{depth}_ready={int(frame >= depth)} depth{depth}_valid={int(frame >= depth)} "
                    f"depth{depth}_hybrid_coherent={int(frame >= depth)} depth{depth}_hybrid_fallback=0"
                    for depth in (2, 4, 8))]) for frame in range(1, 9)) + "\n"
                coherent_stdout += receipt_output(*dyadic_fixture(MODULE.snapshot_pins(exported)))
                return type("Completed", (), {"stdout": coherent_stdout})()
            profile = Path(command[command.index("--profile") + 1])
            exported_profile = json.loads(profile.read_text())
            self.assertEqual(exported_profile["capture"]["surveillance_channels"], [0, 1, 2, 3, 4])
            self.assertEqual(command[command.index("--acquisition-sha256") + 1], "a" * 64)
            self.assertEqual(command[command.index("--resident-snapshot-max-bytes") + 1],
                             str(512 << 20))
            snapshots = Path(command[command.index("--resident-snapshot-directory") + 1])
            for frame in range(1, 9):
                path = snapshots / f"frame-{frame}.vwrps"; path.write_bytes(f"snapshot-{frame}".encode())
                sidecar = Path(str(path) + ".vwrl"); sidecar.write_bytes(f"sidecar-{frame}".encode())
                exported.append({"logical_frame": frame, "path": str(path), "lineage": str(sidecar),
                                 "sha256": MODULE.digest(path), "lineage_sha256": MODULE.digest(sidecar)})
            baseline = Path(command[command.index("--output") + 1])
            baseline.write_text(json.dumps({"resident_snapshot_export": {"files": exported}}))
            return type("Completed", (), {})()

        with patch.object(MODULE.subprocess, "run", side_effect=fake_run):
            receipt = json.loads(MODULE.run(args).read_text())

        self.assertEqual(commands[1][:5], [str(inspector), "--channels", "0,1,2,3,4", "--anchor", "0"])
        self.assertEqual(receipt["candidate"]["channels"], [0, 1, 2, 3, 4])
        self.assertEqual(receipt["candidate"]["noncoherent_source"],
                         "dyadic comparator uses the exact same eight projected samples; canonical 2/4/8 peak peers are separate diagnostics")
        self.assertEqual(receipt["acceptance"]["status"], "paired_diagnostic_validated")
        self.assertEqual(receipt["acceptance_plan"]["sha256"], MODULE.digest(output / "acceptance-plan.json"))
        self.assertEqual(receipt["candidate"]["evidence"]["paired_peaks"][0]
                         ["receipt"]["banks"][2]["depth"], 8)

        # A plausible native result cannot certify inputs changed after freeze.
        for target in ("binary", "plan", "inventory", "profile"):
            with self.subTest(changed_during_replay=target):
                output = self.root / ("changed-" + target)
                args.output = output
                exported.clear()
                changed = {"binary": binary, "plan": output / "acceptance-plan.json",
                           "inventory": self.inventory, "profile": self.corpus / (self.clip + ".replay.json")}[target]
                original = changed.read_bytes() if target != "plan" else None

                def changed_run(command, **kwargs):
                    completed = fake_run(command, **kwargs)
                    if command[0] == str(inspector):
                        changed.write_bytes(changed.read_bytes() + b"\n")
                    return completed

                with patch.object(MODULE.subprocess, "run", side_effect=changed_run):
                    with self.assertRaisesRegex(ValueError, "changed during replay"):
                        MODULE.run(args)
                self.assertFalse((output / "paired-receipt.json").exists())
                if original is not None:
                    changed.write_bytes(original)


if __name__ == "__main__":
    unittest.main()
