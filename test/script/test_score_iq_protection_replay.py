import importlib.util
import copy
import gzip
import json
from pathlib import Path
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "score_iq_protection_replay", ROOT / "script/score-iq-protection-replay.py")
SCORE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(SCORE)
COHORT_SPEC = importlib.util.spec_from_file_location('causal_cohort_fixture', ROOT / 'test/causal_cohort_fixture.py')
COHORT = importlib.util.module_from_spec(COHORT_SPEC)
COHORT_SPEC.loader.exec_module(COHORT)


class TimelineLoading(unittest.TestCase):
    def test_gzip_jsonl_timeline_is_normalized_without_dropping_lineage(self):
        with self.subTest("gzip-jsonl"):
            from tempfile import TemporaryDirectory
            with TemporaryDirectory() as temporary:
                path = Path(temporary) / "recording.timeline.jsonl.gz"
                records = [
                    {"type": "header", "value": {
                        "schema": "vectorwarp-recording-timeline-v2",
                        "sample_rate_hz": 2400000, "start_ms": 1000}},
                    {"type": "frame", "value": {
                        "timestamp_ms": 1500, "first_input_sample": 0,
                        "end_input_sample": 1200000, "illuminator": "lane",
                        "capture_epoch": "7"}},
                    {"type": "footer", "value": {"end_ms": 1600}},
                ]
                with gzip.open(path, "wt", encoding="utf-8") as output:
                    output.write("".join(json.dumps(row) + "\n" for row in records))
                timeline = SCORE.load_timeline(path)
                self.assertEqual(timeline["sample_rate_hz"], 2400000)
                self.assertEqual(timeline["frames"], [records[1]["value"]])
                self.assertEqual(timeline["footer"], {"end_ms": 1600})

    def test_jsonl_requires_one_ordered_header_and_footer(self):
        from tempfile import TemporaryDirectory
        with TemporaryDirectory() as temporary:
            path = Path(temporary) / "timeline.jsonl"
            path.write_text(json.dumps({"type": "frame", "value": {}}) + "\n")
            with self.assertRaisesRegex(ValueError, "bounded header/footer"):
                SCORE.load_timeline(path)

    def test_jsonl_refuses_invalid_metadata_order_and_bounds(self):
        from tempfile import TemporaryDirectory
        valid = [
            {"type": "header", "value": {"schema": "vectorwarp-recording-timeline-v2",
                "sample_rate_hz": 2400000, "start_ms": 1000}},
            {"type": "frame", "value": {"timestamp_ms": 1500,
                "first_input_sample": 0, "end_input_sample": 1200000,
                "illuminator": "lane", "capture_epoch": "7"}},
            {"type": "footer", "value": {"end_ms": 1600}},
        ]
        cases = {
            "finite and positive": lambda rows: rows[0]["value"].update(sample_rate_hz=True),
            "recording bounds": lambda rows: rows[-1].update(value={}),
            "invalid timestamp": lambda rows: rows[-1]["value"].update(end_ms=1400),
            "not chronological": lambda rows: rows.insert(1, {"type": "frame", "value": {
                "timestamp_ms": 1400, "first_input_sample": 1200001,
                "end_input_sample": 2400000, "illuminator": "lane",
                "capture_epoch": "7"}}),
        }
        for message, mutate in cases.items():
            with self.subTest(message=message), TemporaryDirectory() as temporary:
                rows = copy.deepcopy(valid)
                mutate(rows)
                path = Path(temporary) / "timeline.jsonl.gz"
                with gzip.open(path, "wt", encoding="utf-8") as output:
                    output.write("".join(json.dumps(row) + "\n" for row in rows))
                with self.assertRaisesRegex(ValueError, message):
                    SCORE.load_timeline(path)

    def test_jsonl_refuses_oversized_decoded_input(self):
        from tempfile import TemporaryDirectory
        with TemporaryDirectory() as temporary, patch.object(
                SCORE, "MAX_TIMELINE_BYTES", 512):
            path = Path(temporary) / "timeline.jsonl.gz"
            records = [
                {"type": "header", "value": {"schema": "vectorwarp-recording-timeline-v2",
                    "sample_rate_hz": 1, "start_ms": 1}},
                {"type": "frame", "value": {"timestamp_ms": 2,
                    "first_input_sample": 0, "end_input_sample": 1,
                    "illuminator": "lane", "capture_epoch": "7", "padding": "x" * 1000}},
                {"type": "footer", "value": {"end_ms": 3}},
            ]
            with gzip.open(path, "wt", encoding="utf-8") as output:
                output.write("".join(json.dumps(row) + "\n" for row in records))
            with self.assertRaisesRegex(ValueError, "decoded timeline"):
                SCORE.load_timeline(path)

    def test_v2_normalizes_async_rows_and_refuses_ambiguous_support(self):
        base = {"schema": "vectorwarp-recording-timeline-v2", "sample_rate_hz": 10,
            "start_ms": 1000, "end_ms": 2000, "frames": [
                {"timestamp_ms": 1500, "first_input_sample": 5, "end_input_sample": 9,
                    "illuminator": "lane", "capture_epoch": "7"},
                {"timestamp_ms": 1200, "first_input_sample": 0, "end_input_sample": 4,
                    "illuminator": "lane", "capture_epoch": "7"}]}
        with self.subTest("normalizes"):
            value = SCORE.validate_timeline(copy.deepcopy(base))
            self.assertEqual([row["timestamp_ms"] for row in value["frames"]], [1200, 1500])
        cases = [
            ("overlap or repeat", lambda value: value["frames"][0].update(
                first_input_sample=3, end_input_sample=7)),
            ("capture epoch", lambda value: value["frames"][1].update(capture_epoch="8")),
            ("capture epoch", lambda value: value["frames"][1].pop("capture_epoch")),
            ("capture epoch", lambda value: value["frames"][1].update(capture_epoch="0")),
            ("one illuminator", lambda value: value["frames"][1].update(
                illuminator="other")),
            ("one illuminator", lambda value: value["frames"][1].pop("illuminator")),
            ("one illuminator", lambda value: value["frames"][1].update(illuminator=None)),
            ("invalid sample identity", lambda value: value["frames"][1].update(
                first_input_sample=5, end_input_sample=5)),
        ]
        for message, mutate in cases:
            with self.subTest(message=message):
                value = copy.deepcopy(base)
                mutate(value)
                with self.assertRaisesRegex(ValueError, message):
                    SCORE.validate_timeline(value)


class PairedExecutionContract(unittest.TestCase):
    def test_all_endpoint_accounting_keeps_unlabelled_activity_and_false_tracks_distinct(self):
        replay = {"arm": {}, "frames": {
            "detection": [{"delay": [1., 5.], "doppler": [2., 9.], "snr": [8., 9.]},
                          {"delay": [9.], "doppler": [8.], "snr": [6.]}],
            "track": [{"data": [{"delay": 1., "doppler": 2.},
                                   {"delay": 7., "doppler": 8., "source": "detector", "measured": True}]},
                      {"data": [{"delay": 9., "doppler": 8.}]}]}}
        with patch.object(SCORE, "load", return_value=replay):
            row = SCORE.summarize("unused", {100: (1., 2.)},
                                  [{"timestamp_ms": 100}, {"timestamp_ms": 200}],
                                  SCORE.SPEED_OF_LIGHT_M_S / 1000, .1, .1)
        self.assertEqual(row["total_detections"], 2)
        self.assertEqual(row["all_endpoint_detections"], 3)
        self.assertEqual(row["unscorable_detections"], 1)
        self.assertEqual(row["total_track_entities"], 2)
        self.assertEqual(row["all_endpoint_track_entities"], 3)
        self.assertEqual(row["unscorable_track_entities"], 1)
        self.assertEqual(row["truth_unmatched_detection_samples"], 1)
        self.assertEqual(row["truth_unmatched_track_entities"], 1)
        self.assertEqual(row["truth_unmatched_measured_track_entities"], 1)
        self.assertEqual(row["truth_detection_recall"], 1)
        self.assertFalse(row["unmatched_is_false"])
        gates = SCORE.paired_outcome_gates(row, row)
        self.assertTrue(gates["truth_recall_noninferior"])
        self.assertFalse(gates["measured_endpoint_yield_noninferior"])
        self.assertFalse(gates["whole_pass_continuity_gate"]["passed"])
        self.assertFalse(gates["adjudicated_negative_gate"]["passed"])
        self.assertFalse(gates["production_qualified"])

    def test_malformed_unlabelled_outputs_cannot_disappear_from_accounting(self):
        for defect in ("unequal", "nonfinite", "boolean", "track"):
            replay = {"arm": {}, "frames": {
                "detection": [{"delay": [1.], "doppler": [2.], "snr": [8.]}],
                "track": [{"data": []}]}}
            frame = replay["frames"]["detection"][0]
            if defect == "unequal": frame["snr"] = []
            elif defect == "nonfinite": frame["delay"] = [float("nan")]
            elif defect == "boolean": frame["doppler"] = [True]
            else: replay["frames"]["track"][0]["data"] = [{"delay": 1.}]
            with self.subTest(defect=defect), patch.object(SCORE, "load", return_value=replay):
                with self.assertRaisesRegex(ValueError, "malformed"):
                    SCORE.summarize("unused", {}, [{"timestamp_ms": 100}], 1, .1, .1)

    def test_positive_nonregression_cannot_qualify_unadjudicated_negatives(self):
        baseline = {"scorable_frames": 8, "detection_frames": 10,
                    "truth_detection_frames": 6, "truth_measured_track_frames": 4,
                    "measurement_lineage_available": True, "truth_unmatched_track_entities": 2}
        candidate = {**baseline, "truth_detection_frames": 7, "truth_measured_track_frames": 5}
        gates = SCORE.paired_outcome_gates(baseline, candidate)
        self.assertTrue(gates["truth_recall_noninferior"])
        self.assertTrue(gates["measured_endpoint_yield_noninferior"])
        self.assertFalse(gates["whole_pass_continuity_gate"]["passed"])
        self.assertTrue(gates["unmatched_entity_proxy_nonincrease"])
        self.assertTrue(gates["strict_positive_gain"])
        self.assertFalse(gates["adjudicated_negative_gate"]["passed"])
        self.assertFalse(gates["production_qualified"])
        candidate["truth_unmatched_track_entities"] = 3
        self.assertFalse(SCORE.paired_outcome_gates(baseline, candidate)["unmatched_entity_proxy_nonincrease"])
        candidate["scorable_frames"] = 7
        self.assertFalse(SCORE.paired_outcome_gates(baseline, candidate)["truth_recall_noninferior"])

    def test_routing_peak_audit_keeps_unobserved_tail_distinct_from_no_peak(self):
        peak = {"rank": 1, "row": 2, "column": 3, "delay": 10, "doppler": 40, "routing_score": .2}
        tail = [dict(peak, rank=rank, row=rank, delay=rank + 30, routing_score=.2 / rank) for rank in range(2, 4097)]
        diagnostic = {"available": True, "banks": [
            {"depth": 2, "total_nominations": 5000, "peaks": [peak] + tail},
            {"depth": 4, "total_nominations": 5000, "peaks": [dict(peak, delay=30)] + tail},
            {"depth": 8, "total_nominations": 0, "peaks": []}]}
        replay = {"frames": {"detection": [{"sample_rate_hz": 2997924.58,
            "detector_integration": {"coherent_qualification": {"fixed_union": {"routing_peak_diagnostics": diagnostic}}}}]}}
        before = copy.deepcopy(replay)
        result = SCORE.routing_peak_audit(replay, {100: (1, 40)}, [{"timestamp_ms": 100}], 1, .1, 2)
        families = result["frames"][0]["families"]
        self.assertEqual(families[0]["status"], "local_peak_present")
        self.assertEqual(families[0]["best_truth_gate_rank"], 1)
        self.assertEqual(families[1]["status"], "no_peak_in_top4096_tail_unobserved")
        self.assertEqual(families[2]["status"], "no_eligible_local_peak")
        self.assertEqual(replay, before)
        self.assertIsNone(SCORE.routing_peak_audit({"frames": {"detection": []}}, {}, [], 1, .1, 2))

    def test_selected_cut_audit_joins_truth_posthoc_and_does_not_invent_omitted_energy(self):
        cut = {"depth": 2, "delay": 10, "doppler": 40, "nc_ratio": .5,
               "evaluated_phases": 4, "coherent_ratio": .8, "coherent_power": 20,
               "training_sum": 12, "training_cells": 12, "fate": "below_fixed_cfar_threshold"}
        fixed = {"selected_cut_diagnostics": [cut], "selected_cells": 1,
                 "hypothesis_pfa": 1e-9, "declared_hypotheses": 1000}
        replay = {"frames": {"detection": [{"sample_rate_hz": 2997924.58,
            "detector_integration": {"coherent_qualification": {"fixed_union": fixed}}}]}}
        before = copy.deepcopy(replay)
        result = SCORE.selected_cut_audit(replay, {100: (1, 40)}, [{"timestamp_ms": 100}], 1, .1, 2)
        family = result["frames"][0]["families"]
        self.assertEqual(family[0]["truth_gate_selected_cells"], 1)
        self.assertEqual(family[0]["best_nc_ratio"], .5)
        self.assertEqual(family[0]["best_coherent_ratio"], .8)
        self.assertEqual(family[1]["classification"], "screen_omission")
        self.assertIsNone(family[1]["best_coherent_ratio"])
        self.assertEqual(replay, before)
        self.assertIsNone(SCORE.selected_cut_audit({"frames": {"detection": []}}, {}, [], 1, .1, 2))
        cut.pop("nc_ratio")
        cut["selection_ratio"] = .7
        cut["selection_statistic"] = "uncalibrated_coherent_maximum_cfar_ratio"
        revised = SCORE.selected_cut_audit(replay, {100: (1, 40)}, [{"timestamp_ms": 100}], 1, .1, 2)
        revised_family = revised["frames"][0]["families"][0]
        self.assertIsNone(revised_family["best_nc_ratio"])
        self.assertEqual(revised_family["best_selection_ratio"], .7)
        self.assertEqual(revised_family["selection_statistic"], cut["selection_statistic"])
        fixed["candidate_capacity"] = 4096
        fixed["selected_cut_diagnostics"] = [dict(cut, delay=30)] * 4096
        fixed["selected_cells"] = 4096
        wide = SCORE.selected_cut_audit(replay, {100: (1, 40)}, [{"timestamp_ms": 100}], 1, .1, 2)
        self.assertEqual(wide["frames"][0]["families"][0]["selected_cells"], 4096)
        fixed["candidate_capacity"] = 256
        with self.assertRaises(ValueError):
            SCORE.selected_cut_audit(replay, {100: (1, 40)}, [{"timestamp_ms": 100}], 1, .1, 2)

    def replay(self, backend="cpu", temporal=True, phase=False):
        plan = {"integrationCpis": 8, "integrationMotion": 3221226498,
                "stages.detection": True, "stages.tracking": True}
        if phase:
            plan["coherentIntegration.enabled"] = True
            plan["temporal_statistic_policy"] = SCORE.COHERENT_TEMPORAL_POLICY
        stages = {name: {"backend": backend, "device": "" if backend == "cpu" else "fixture",
                         "execution": {"known": True, "frameBound": True,
                                       "cpuExecuted": backend == "cpu" and (temporal or name != "temporal"),
                                       "gpuExecuted": backend != "cpu" and (temporal or name != "temporal")}}
                  for name in ("fusion", "temporal", "detector", "tracker")}
        frame = {"resolved_product_plan": json.dumps(plan), "product_stage_execution": stages}
        if temporal:
            frame["detector_integration"] = {"cpis": 8, "available_cpis": 1}
        return {"frames": {"detection": [frame]}}

    def test_same_cpu_owner_accepts_only_declared_coherent_family_difference(self):
        result = SCORE.validate_execution_parity([self.replay(), self.replay(phase=True)], require_cpu=True)
        self.assertEqual(result["frames"], 1)

    def test_consumed_v3_receipts_remain_explicitly_readable(self):
        replay = self.replay(phase=True)
        plan = json.loads(replay["frames"]["detection"][0]["resolved_product_plan"])
        plan["temporal_statistic_policy"] = "coherent_power_union_cut_matched_aperture_training_v3"
        replay["frames"]["detection"][0]["resolved_product_plan"] = json.dumps(plan)
        self.assertEqual(len(SCORE.execution_contract(replay)), 1)

    def test_native_primary_hashes_refuse_any_map_detection_or_track_bit_change(self):
        replay = self.replay()
        replay['frames']['detection'][0]['primary_parity'] = {
            'schema': 'native-primary-bytes-v1', 'map': 'a' * 64, 'detection': 'b' * 64, 'track': 'c' * 64}
        self.assertEqual(SCORE.validate_primary_output_parity([replay, copy.deepcopy(replay)])['frames'], 1)
        for field in ('map', 'detection', 'track'):
            changed = copy.deepcopy(replay)
            changed['frames']['detection'][0]['primary_parity'][field] = '0' * 64
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, 'bytes differ'):
                SCORE.validate_primary_output_parity([replay, changed])
        with self.assertRaisesRegex(ValueError, 'exact native'):
            SCORE.validate_primary_output_parity([self.replay()])

    def causal_pair(self, depth=2, identities=32):
        baseline = self.replay()
        frame = baseline['frames']['detection'][0]
        frame.update(timestamp=100, evidence_identity={'epoch_exact': '7', 'newest_sequence_exact': '10'}, primary_parity={
            'schema': 'native-primary-bytes-v1', 'map': 'a'*64, 'detection': 'b'*64, 'track': 'c'*64})
        frame['detector_integration']['power_detector'] = {
            'passes': 4, 'evaluated_cells': 256, 'accepted_cells': 0, 'nonfinite_cells': 0}
        frame['resolved_product_plan'] = json.dumps({**json.loads(frame['resolved_product_plan']),
            'pfa': .01, 'coherentIntegration.upstreamSpatialTrials': 1})
        baseline['frames']['track'] = [{'timestamp': 100, 'trackerDiagnostics': {'initiated': 0, 'promotions': 0},
            'data': [{'id': '001a', 'source': 'prediction', 'measured': False}]}]
        candidate = copy.deepcopy(baseline)
        candidate['frames']['detection'][0]['primary_parity']['track'] = 'd'*64
        evidence = {'epoch_exact': '7', 'newest_sequence_exact': '10', 'cpis': 2, 'bank': 5,
                    'kind': 'phase_coherent', 'delay_motion_bins': 0, 'doppler_motion_bins': 0,
                    'support_sequences_exact': ['10', '9']}
        accepted = {'track_id': '001a', 'frozen_sequence_exact': '8', 'measurement_evidence': evidence,
                    'cell': 0, 'endpoint_model': 0, 'measurement_delay_bins': 1., 'measurement_doppler_hz': 2.}
        consumed = dict(accepted, timestamp=100, previous_state='COASTING', state='ACTIVE')
        pfa = .01 / (4 * 192)
        observation = dict(track_id='001a', frozen_sequence_exact='8', epoch_exact='7', newest_sequence_exact='10',
            depth=2, cell=0, endpoint_model=0, support_sequences_exact=['10', '9'], support_first_samples_exact=['100', '90'],
            support_end_samples_exact=['110', '100'], frozen_end_sample_exact='90', frozen_trial_charge=192,
            cut_power=1 / pfa, training_sum=1., training_count=1, frozen_test_pfa=pfa,
            frozen_test_threshold=1 / pfa - 1, cfar_passed=True)
        candidate['frames']['detection'][0]['detector_integration']['coherent_qualification'] = {
            'causal_continuation': dict(evaluated_frozen_candidates=1, accepted_frozen_candidates=1,
                consumed_frozen_candidates=1, accepted_continuations=[accepted], consumed_continuations=[consumed],
                observations=[observation], charged_trials=192, endpoint_trial_capacity=192,
                frozen_hypotheses=1, pending_trial_capacity=896,
                pending_retention_policy='rolling_prior_frozen_until_due_or_reset_v1',
                endpoint_policy='prior_constant_doppler_and_acceleration_v1',
                maximum_endpoint_models_per_identity_depth=2, maximum_issued_identities_per_depth_per_freeze=32,
                depths=[2, 4, 8], issued_by_depth=[0, 0, 0], issued_identities_by_depth=[0, 0, 0], issued_hypotheses=[],
                cancelled_trials_refunded=False, deduplicated_trials_refunded=False, refused_trials_refunded=False,
                error_control_scope='per_endpoint_only_no_lifetime_fwer_claim',
                births_allowed=False, confirmation_credit_allowed=False, reduced_charge_calibrated=False,
                admission_threshold='frozen_test_threshold', continuation_family_pfa=.01 / 4,
                charge_reason='frozen_endpoint_capacity_192_no_cancellation_refund_uncalibrated')}
        candidate['frames']['track'][0]['data'][0].update(source='detector', measured=True,
            state='ACTIVE', measurement_evidence=evidence, delay=1., doppler=2.)
        prior = copy.deepcopy(candidate['frames']['detection'][0])
        prior.update(timestamp=80, evidence_identity={'epoch_exact': '7', 'newest_sequence_exact': '8'})
        issued = dict(track_id='001a', epoch_exact='7', frozen_sequence_exact='8', due_sequence_exact='10',
            depth=2, future_cell=0, endpoint_model=0, frozen_end_sample_exact='90', raw_fresh_latency_cpis=2,
            measurement_delay_bins=1., measurement_doppler_hz=2.,
            delay_motion=0, doppler_motion=0,
            frozen_trial_charge=192, prior_support_sequences_exact=['8', '7'],
            prior_support_first_samples_exact=['80', '70'], prior_support_end_samples_exact=['90', '80'])
        prior['detector_integration']['coherent_qualification']['causal_continuation'].update(
            evaluated_frozen_candidates=0, accepted_frozen_candidates=0, consumed_frozen_candidates=0,
            charged_trials=0, observations=[], accepted_continuations=[], consumed_continuations=[],
            issued_by_depth=[1, 0, 0], issued_identities_by_depth=[1, 0, 0], issued_hypotheses=[issued])
        for replay in (baseline, candidate):
            replay['frames']['detection'].insert(0, copy.deepcopy(prior))
            replay['frames']['track'].insert(0, dict(timestamp=80, trackerDiagnostics={'initiated': 0, 'promotions': 0},
                data=[dict(id='001a', source='prediction', measured=False, state='COASTING')]))
        if depth != 2:
            newest = 8 + depth
            for replay in (baseline, candidate):
                replay['frames']['detection'][-1]['evidence_identity']['newest_sequence_exact'] = str(newest)
            evidence.update(newest_sequence_exact=str(newest), cpis=depth, bank={4: 6, 8: 7}[depth],
                support_sequences_exact=[str(newest - age) for age in range(depth)])
            observation.update(newest_sequence_exact=str(newest), depth=depth,
                support_sequences_exact=evidence['support_sequences_exact'],
                support_first_samples_exact=[str((newest - age) * 10) for age in range(depth)],
                support_end_samples_exact=[str((newest - age + 1) * 10) for age in range(depth)])
            for replay in (baseline, candidate):
                issuance = replay['frames']['detection'][0]['detector_integration']['coherent_qualification']['causal_continuation']
                token = issuance['issued_hypotheses'][0]
                token.update(depth=depth, due_sequence_exact=str(newest), raw_fresh_latency_cpis=depth,
                    prior_support_sequences_exact=[str(8 - age) for age in range(depth)],
                    prior_support_first_samples_exact=[str((8 - age) * 10) for age in range(depth)],
                    prior_support_end_samples_exact=[str((9 - age) * 10) for age in range(depth)])
                issuance['issued_by_depth'] = issuance['issued_identities_by_depth'] = [int(value == depth) for value in (2, 4, 8)]
        for replay in (baseline, candidate):
            COHORT.apply_cohort_contract(replay['frames']['detection'], identities)
        return baseline, candidate

    def test_causal_pair_preserves_power_and_rejects_new_ids_births_confirmation_or_pass_drift(self):
        baseline, candidate = self.causal_pair()
        evidence = candidate['frames']['track'][-1]['data'][0]['measurement_evidence']
        result = SCORE.validate_causal_primary_parity([baseline, candidate])
        self.assertTrue(result['no_new_track_ids'])
        self.assertTrue(result['no_additional_births_or_confirmations'])
        self.assertEqual(result['populations'][0]['measured_endpoint_track_entities'], 0)
        self.assertEqual(result['populations'][1]['measured_endpoint_track_entities'], 1)
        self.assertEqual(result['consumption']['consumed_continuations'], 1)
        with self.assertRaisesRegex(ValueError, 'bytes differ'):
            SCORE.validate_primary_output_parity([baseline, candidate])
        for fault in ('detection', 'passes', 'missing_counts', 'new_id', 'birth', 'confirmation', 'timestamp'):
            changed = copy.deepcopy(candidate)
            detected, tracked = changed['frames']['detection'][-1], changed['frames']['track'][-1]
            if fault == 'detection': detected['primary_parity']['detection'] = 'e'*64
            elif fault == 'passes': detected['detector_integration']['power_detector']['passes'] += 1
            elif fault == 'missing_counts': detected['detector_integration'].pop('power_detector')
            elif fault == 'new_id': tracked['data'][0]['id'] = '001b'
            elif fault == 'birth': tracked['trackerDiagnostics']['initiated'] += 1
            elif fault == 'confirmation': tracked['trackerDiagnostics']['promotions'] += 1
            else: tracked['timestamp'] += 1
            with self.subTest(fault=fault), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])
        for fault in ('missing', 'overcount', 'unaccepted', 'lineage', 'published', 'bank', 'state', 'timestamp'):
            changed = copy.deepcopy(candidate)
            ledger = changed['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation']
            consumed = ledger['consumed_continuations'][0]
            published = changed['frames']['track'][-1]['data'][0]
            if fault == 'missing': ledger.pop('consumed_continuations')
            elif fault == 'overcount': ledger['consumed_frozen_candidates'] += 1
            elif fault == 'unaccepted': consumed['track_id'] = 'other'
            elif fault == 'lineage': consumed['measurement_evidence'] = dict(evidence, support_sequences_exact=['10', '8'])
            elif fault == 'published': published['measurement_evidence'] = dict(evidence, support_sequences_exact=['10', '7'])
            elif fault == 'bank': published['measurement_evidence'] = {key: value for key, value in evidence.items() if key != 'bank'}
            elif fault == 'state': consumed['previous_state'] = 'TENTATIVE'
            else: consumed['timestamp'] = True
            with self.subTest(fault=fault), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])
        unused = copy.deepcopy(candidate)
        ledger = unused['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation']
        ledger.update(consumed_frozen_candidates=0, consumed_continuations=[])
        unused['frames']['track'] = copy.deepcopy(baseline['frames']['track'])
        self.assertEqual(SCORE.validate_causal_primary_parity([baseline, unused])['consumption']['unconsumed_candidates'], 1)
        for fault in ('missing', 'empty', 'overlap', 'nonfinite', 'threshold', 'pass', 'identity'):
            changed = copy.deepcopy(candidate)
            ledger = changed['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation']
            observed = ledger['observations'][0]
            if fault == 'missing': ledger.pop('observations')
            elif fault == 'empty': ledger['observations'] = []
            elif fault == 'overlap': observed['support_first_samples_exact'][-1] = '89'
            elif fault == 'nonfinite': observed['training_sum'] = float('nan')
            elif fault == 'threshold': observed['frozen_test_threshold'] *= 2
            elif fault == 'pass': observed['cfar_passed'] = False
            else: observed['track_id'] = 'other'
            with self.subTest(observation_fault=fault), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])

    def test_causal_endpoints_with_identical_support_keep_distinct_identity(self):
        baseline, candidate = self.causal_pair()
        ledger = candidate['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation']
        other_observation = dict(ledger['observations'][0], cell=1, endpoint_model=1)
        other_accepted = dict(ledger['accepted_continuations'][0], cell=1, endpoint_model=1,
                              measurement_delay_bins=3., measurement_doppler_hz=4.)
        ledger['observations'].append(other_observation)
        ledger['accepted_continuations'].append(other_accepted)
        ledger.update(evaluated_frozen_candidates=2, accepted_frozen_candidates=2)
        issuance = candidate['frames']['detection'][0]['detector_integration']['coherent_qualification']['causal_continuation']
        issuance['issued_hypotheses'].append(dict(issuance['issued_hypotheses'][0], future_cell=1, endpoint_model=1,
            measurement_delay_bins=3., measurement_doppler_hz=4.))
        issuance['issued_by_depth'] = [2, 0, 0]
        ledger['consumed_continuations'] = [dict(other_accepted, timestamp=100, previous_state='COASTING', state='ACTIVE')]
        candidate['frames']['track'][-1]['data'][0].update(delay=3., doppler=4.)
        result = SCORE.validate_causal_primary_parity([baseline, candidate])['consumption']
        self.assertEqual((result['accepted_candidates'], result['consumed_continuations'], result['unconsumed_candidates']), (2, 1, 1))
        for field, value in (('cell', 0), ('endpoint_model', 0), ('measurement_delay_bins', 1.), ('measurement_doppler_hz', 2.)):
            changed = copy.deepcopy(candidate)
            altered = changed['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation']
            altered['consumed_continuations'][0][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])
        for fault in ('duplicate_cell', 'duplicate_model', 'duplicate_consumption'):
            changed = copy.deepcopy(candidate)
            altered = changed['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation']
            if fault == 'duplicate_consumption':
                altered['consumed_continuations'].append(dict(altered['accepted_continuations'][0],
                    timestamp=100, previous_state='COASTING', state='ACTIVE'))
                altered['consumed_frozen_candidates'] = 2
            else:
                field = 'cell' if fault == 'duplicate_cell' else 'endpoint_model'
                altered['observations'][1][field] = altered['observations'][0][field]
            with self.subTest(fault=fault), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])

    def test_causal_endpoint_ledger_rejects_missing_or_malformed_identity(self):
        baseline, candidate = self.causal_pair()
        for section in ('observations', 'accepted_continuations', 'consumed_continuations'):
            for value in (None, [], 'invalid'):
                changed = copy.deepcopy(candidate)
                changed['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation'][section][0] = value
                with self.subTest(section=section, value=value), self.assertRaises(ValueError):
                    SCORE.validate_causal_primary_parity([baseline, changed])
            for field, value in (('cell', None), ('cell', -1), ('cell', 2**64), ('cell', True), ('cell', '0'),
                                 ('endpoint_model', None), ('endpoint_model', 2), ('endpoint_model', True)):
                changed = copy.deepcopy(candidate)
                entry = changed['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation'][section][0]
                if value is None: entry.pop(field)
                else: entry[field] = value
                with self.subTest(section=section, field=field, value=value), self.assertRaises(ValueError):
                    SCORE.validate_causal_primary_parity([baseline, changed])

    def test_causal_endpoint_reservation_never_refunds_unused_slots(self):
        baseline, candidate = self.causal_pair()
        ledger = candidate['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation']
        for field, value in (('charged_trials_authoritative', True), ('endpoint_trial_capacity', 96),
                             ('cancelled_trials_refunded', True), ('deduplicated_trials_refunded', True),
                             ('refused_trials_refunded', True), ('issued_by_depth', [3, 0, 0]),
                             ('issued_identities_by_depth', [33, 0, 0]), ('evaluated_frozen_candidates', 193),
                             ('pending_trial_capacity', 895), ('frozen_hypotheses', 897),
                             ('pending_retention_policy', 'cancel_on_refresh'),
                             ('maximum_endpoint_models_per_identity_depth', 1)):
            changed = copy.deepcopy(candidate)
            changed['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation'][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])
        for field in ('frozen_trial_charge', 'frozen_test_pfa'):
            changed = copy.deepcopy(candidate)
            observed = changed['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation']['observations'][0]
            if field == 'frozen_trial_charge': observed[field] = 96
            else:
                observed[field] *= 2
                observed['frozen_test_threshold'] = 1 / observed[field] - 1
            with self.subTest(field=field), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])
        ledger['issued_by_depth'] = [0, 0, 0]
        ledger['issued_identities_by_depth'] = [0, 0, 0]
        self.assertEqual(SCORE.validate_causal_primary_parity([baseline, candidate])['consumption']['consumed_continuations'], 1)

    def test_causal_endpoint_must_join_prior_issuance_even_after_coordinated_tampering(self):
        baseline, candidate = self.causal_pair()
        for fault in ('missing_ledger', 'missing_token', 'cell', 'model', 'frozen', 'epoch', 'due', 'depth',
                      'cutoff', 'support', 'late_issuance', 'issued_count', 'duplicate_token', 'coordinates', 'family_pfa', 'motion'):
            changed = copy.deepcopy(candidate)
            prior = changed['frames']['detection'][0]['detector_integration']['coherent_qualification']['causal_continuation']
            ledger = changed['frames']['detection'][-1]['detector_integration']['coherent_qualification']['causal_continuation']
            token = prior['issued_hypotheses'][0]
            if fault == 'missing_ledger': prior.pop('issued_hypotheses')
            elif fault == 'missing_token': prior.update(issued_hypotheses=[], issued_by_depth=[0, 0, 0], issued_identities_by_depth=[0, 0, 0])
            elif fault in ('cell', 'model'):
                field = 'cell' if fault == 'cell' else 'endpoint_model'
                for section in ('observations', 'accepted_continuations', 'consumed_continuations'):
                    ledger[section][0][field] = 1
            elif fault == 'frozen': token['frozen_sequence_exact'] = '7'
            elif fault == 'epoch': token['epoch_exact'] = '8'
            elif fault == 'due': token['due_sequence_exact'] = '11'
            elif fault == 'depth': token['depth'] = 4
            elif fault == 'cutoff': token['frozen_end_sample_exact'] = '89'
            elif fault == 'support': token['prior_support_first_samples_exact'][1] = '71'
            elif fault == 'late_issuance':
                ledger.update(issued_hypotheses=prior['issued_hypotheses'], issued_by_depth=[1, 0, 0], issued_identities_by_depth=[1, 0, 0])
                prior.update(issued_hypotheses=[], issued_by_depth=[0, 0, 0], issued_identities_by_depth=[0, 0, 0])
            elif fault == 'issued_count': prior['issued_by_depth'] = [2, 0, 0]
            elif fault == 'coordinates':
                for section in ('accepted_continuations', 'consumed_continuations'):
                    ledger[section][0]['measurement_delay_bins'] = 2.
                changed['frames']['track'][-1]['data'][0]['delay'] = 2.
            elif fault == 'family_pfa':
                prior['continuation_family_pfa'] *= 2
                ledger['continuation_family_pfa'] *= 2
                ledger['observations'][0]['frozen_test_pfa'] *= 2
                ledger['observations'][0]['frozen_test_threshold'] = 1 / ledger['observations'][0]['frozen_test_pfa'] - 1
            elif fault == 'motion':
                for section in ('accepted_continuations', 'consumed_continuations'):
                    ledger[section][0]['measurement_evidence']['delay_motion_bins'] = 1
                changed['frames']['track'][-1]['data'][0]['measurement_evidence']['delay_motion_bins'] = 1
            else: prior['issued_hypotheses'].append(copy.deepcopy(token)); prior['issued_by_depth'] = [2, 0, 0]
            with self.subTest(fault=fault), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])

    def test_causal_window_uses_prior_tokens_without_refunding_cancellation(self):
        baseline, candidate = self.causal_pair()
        prior = candidate['frames']['detection'][0]['detector_integration']['coherent_qualification']['causal_continuation']
        prior['issued_hypotheses'].append(dict(prior['issued_hypotheses'][0], track_id='cancelled'))
        prior.update(issued_by_depth=[2, 0, 0], issued_identities_by_depth=[2, 0, 0])
        pair = [{'frames': {key: frames[-1:] for key, frames in replay['frames'].items()}}
                for replay in (baseline, candidate)]
        with self.assertRaises(ValueError): SCORE.validate_causal_primary_parity(pair)
        result = SCORE.validate_causal_primary_parity(pair, issuance_frames=candidate['frames']['detection'])['consumption']
        self.assertTrue(result['exact_issuance_join'])
        self.assertEqual(result['issued_hypotheses'], 2)

    def test_causal_all_depths_bind_prior_token_and_full_future_support(self):
        for depth in (2, 4, 8):
            baseline, candidate = self.causal_pair(depth)
            with self.subTest(depth=depth):
                self.assertEqual(SCORE.validate_causal_primary_parity([baseline, candidate])['consumption']['consumed_continuations'], 1)

    def test_causal_endpoint_rejects_malformed_frozen_measurements_and_nominal_pfa(self):
        baseline, candidate = self.causal_pair()
        for section in ('issued_hypotheses', 'accepted_continuations', 'consumed_continuations'):
            for field, value in (('measurement_delay_bins', None), ('measurement_delay_bins', float('nan')),
                                 ('measurement_doppler_hz', True), ('measurement_doppler_hz', float('inf'))):
                changed = copy.deepcopy(candidate)
                frame = changed['frames']['detection'][0 if section == 'issued_hypotheses' else -1]
                entry = frame['detector_integration']['coherent_qualification']['causal_continuation'][section][0]
                if value is None: entry.pop(field)
                else: entry[field] = value
                with self.subTest(section=section, field=field, value=value), self.assertRaises(ValueError):
                    SCORE.validate_causal_primary_parity([baseline, changed])
        for pfa in (None, True, 0, -1, float('nan'), float('inf'), 1):
            changed = copy.deepcopy(candidate)
            changed['frames']['detection'][0]['resolved_product_plan'] = json.dumps({
                'pfa': pfa, 'coherentIntegration.upstreamSpatialTrials': 1})
            with self.subTest(pfa=pfa), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])

    def test_causal_spatial_divisor_restores_nominal_family_pfa(self):
        baseline, candidate = self.causal_pair()
        pfa = 1e-5 / (4 * 192)
        for frame in candidate['frames']['detection']:
            frame['resolved_product_plan'] = json.dumps({'pfa': 1e-5 / 12,
                'coherentIntegration.upstreamSpatialTrials': 12})
            ledger = frame['detector_integration']['coherent_qualification']['causal_continuation']
            ledger['continuation_family_pfa'] = 2.5e-6
            for observed in ledger['observations']:
                observed.update(frozen_test_pfa=pfa, frozen_test_threshold=1 / pfa - 1, cut_power=1 / pfa)
        COHORT.apply_cohort_contract(candidate['frames']['detection'])
        self.assertEqual(SCORE.validate_causal_primary_parity([baseline, candidate])['consumption']['consumed_continuations'], 1)
        for divisor in (None, True, 0, .5, -1, float('nan'), float('inf'), '12', 11, 1e20):
            changed = copy.deepcopy(candidate)
            plan = {'pfa': 1e-5 / 12, 'coherentIntegration.upstreamSpatialTrials': divisor}
            if divisor is None: plan.pop('coherentIntegration.upstreamSpatialTrials')
            changed['frames']['detection'][0]['resolved_product_plan'] = json.dumps(plan)
            with self.subTest(divisor=divisor), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])

    @staticmethod
    def cohort_receipt(replay, index):
        return replay['frames']['detection'][index]['detector_integration']['coherent_qualification']['causal_continuation']

    def test_cohort_one_and_32_identities_reserve_all_depths_and_models(self):
        for identities in (1, 32):
            baseline, candidate = self.causal_pair(identities=identities)
            frozen = self.cohort_receipt(candidate, 0)['frozen_cohort']
            self.assertEqual(frozen['reserved_trials'], 6 * identities)
            self.assertEqual(frozen['frozen_test_pfa'], .01 / (4 * 6 * identities))
            self.assertEqual(frozen['reserved_depths'], [2, 4, 8])
            self.assertEqual(frozen['reserved_endpoint_models'], [0, 1])
            for diagnostic_charge in (0, 6, 192, 576):
                self.cohort_receipt(candidate, -1)['charged_trials'] = diagnostic_charge
                result = SCORE.validate_causal_primary_parity([baseline, candidate])['consumption']
                self.assertEqual(result['reserved_trials'], 6 * identities)
                self.assertEqual(result['consumed_continuations'], 1)

    def test_zero_and_unavailable_cohorts_cannot_issue_or_buy_a_test(self):
        baseline, candidate = self.causal_pair(identities=1)
        empty = copy.deepcopy(candidate['frames']['detection'][-1])
        receipt = empty['detector_integration']['coherent_qualification']['causal_continuation']
        receipt.update(evaluated_frozen_candidates=0, accepted_frozen_candidates=0, consumed_frozen_candidates=0,
            observations=[], accepted_continuations=[], consumed_continuations=[])
        ledger, _, cohorts = SCORE.causal_issuance_ledger([empty])
        self.assertFalse(ledger)
        self.assertEqual(cohorts['7', '10']['reserved_trials'], 0)
        for field, value in (('frozen_test_pfa', .001), ('reserved_trials', 6), ('planned_identity_count', True)):
            changed = copy.deepcopy(empty)
            changed['detector_integration']['coherent_qualification']['causal_continuation']['frozen_cohort'][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError): SCORE.causal_issuance_ledger([changed])
        prior = copy.deepcopy(candidate['frames']['detection'][0])
        refused = prior['detector_integration']['coherent_qualification']['causal_continuation']
        token = refused['issued_hypotheses'][0]
        refused.update(issued_hypotheses=[], issued_by_depth=[0, 0, 0], issued_identities_by_depth=[0, 0, 0])
        refused['frozen_cohort'].update(span_samples_exact='0', hop_samples_exact='0', due_sequences_exact=[])
        refused.update(frozen_hypotheses=0, pending_trial_capacity=0)
        _, _, cohorts = SCORE.causal_issuance_ledger([prior])
        self.assertEqual(cohorts['7', '8']['reserved_trials'], 6)
        refused.update(issued_hypotheses=[token], issued_by_depth=[1, 0, 0], issued_identities_by_depth=[1, 0, 0])
        with self.assertRaises(ValueError): SCORE.causal_issuance_ledger([prior])

    def test_cohort_budget_never_uses_ready_survivor_dedup_or_refusal_counts(self):
        baseline, candidate = self.causal_pair(identities=1)
        for basis, charge in (('ready_depth_only', 2), ('survivors', 1), ('deduplicated', 3), ('refused', 0)):
            changed = copy.deepcopy(candidate)
            prior = self.cohort_receipt(changed, 0)
            cohort = prior['frozen_cohort']
            cohort['reserved_trials'] = charge
            cohort['frozen_test_pfa'] = .0025 / charge if charge else 0
            for receipt in (prior, self.cohort_receipt(changed, -1)):
                for section in ('issued_hypotheses', 'observations', 'accepted_continuations', 'consumed_continuations'):
                    for entry in receipt[section]:
                        entry.update(frozen_trial_charge=charge, frozen_test_pfa=cohort['frozen_test_pfa'])
            with self.subTest(basis=basis), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])

    def test_cohort_seed_slot_charge_probability_and_identity_tampering_refuse(self):
        baseline, candidate = self.causal_pair(identities=1)
        mutations = (
            ('planned_track_ids', []), ('planned_track_ids', ['different']),
            ('planned_track_ids', ['001a', '001a']), ('planned_track_ids', [None]),
            ('planned_identity_count', 2), ('planned_identity_count', 33),
            ('reserved_depths', [2]), ('reserved_depths', [2, 4, 4]),
            ('reserved_endpoint_models', [0]), ('reserved_endpoint_models', [False, 1]),
            ('reserved_trials', 192), ('reserved_trials', True), ('frozen_test_pfa', .0025),
            ('frozen_test_pfa', float('nan')), ('continuation_family_pfa', .005),
            ('cohort_id', {'epoch_exact': '7', 'frozen_sequence_exact': '7'}),
            ('span_samples_exact', '01'), ('hop_samples_exact', '0'), ('due_sequences_exact', ['10']))
        for field, value in mutations:
            changed = copy.deepcopy(candidate)
            self.cohort_receipt(changed, 0)['frozen_cohort'][field] = value
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])
        for malformed in (None, [], 'cohort'):
            changed = copy.deepcopy(candidate)
            self.cohort_receipt(changed, 0)['frozen_cohort'] = malformed
            with self.subTest(malformed=malformed), self.assertRaises(ValueError):
                SCORE.validate_causal_primary_parity([baseline, changed])
        duplicate = copy.deepcopy(candidate['frames']['detection'])
        duplicate.insert(1, copy.deepcopy(duplicate[0]))
        with self.assertRaises(ValueError): SCORE.causal_issuance_ledger(duplicate)
        for section in ('issued_hypotheses', 'observations', 'accepted_continuations', 'consumed_continuations'):
            for field, value in (('cohort_id', {}), ('frozen_trial_charge', 192), ('frozen_test_pfa', .001)):
                changed = copy.deepcopy(candidate)
                self.cohort_receipt(changed, 0 if section == 'issued_hypotheses' else -1)[section][0][field] = value
                with self.subTest(section=section, field=field), self.assertRaises(ValueError):
                    SCORE.validate_causal_primary_parity([baseline, changed])

    def mixed_cohort_replay(self):
        baseline, candidate = self.causal_pair(identities=1)
        _, deeper = self.causal_pair(depth=4)
        prior = deeper['frames']['detection'][0]
        prior.update(timestamp=60, evidence_identity=dict(epoch_exact='7', newest_sequence_exact='6'))
        token = self.cohort_receipt(deeper, 0)['issued_hypotheses'][0]
        token.update(track_id='001b', frozen_sequence_exact='6', due_sequence_exact='10', frozen_end_sample_exact='70',
            prior_support_sequences_exact=['6', '5', '4', '3'],
            prior_support_first_samples_exact=['60', '50', '40', '30'],
            prior_support_end_samples_exact=['70', '60', '50', '40'])
        observed = copy.deepcopy(self.cohort_receipt(deeper, -1)['observations'][0])
        observed.update(track_id='001b', frozen_sequence_exact='6', newest_sequence_exact='10',
            frozen_end_sample_exact='70', support_sequences_exact=['10', '9', '8', '7'],
            support_first_samples_exact=['100', '90', '80', '70'], support_end_samples_exact=['110', '100', '90', '80'])
        receipt = self.cohort_receipt(candidate, -1)
        receipt['observations'].append(observed)
        for value in receipt['observations']: value.update(cut_power=0., cfar_passed=False)
        receipt.update(evaluated_frozen_candidates=2, accepted_frozen_candidates=0, consumed_frozen_candidates=0,
            accepted_continuations=[], consumed_continuations=[], charged_trials=198)
        candidate['frames']['detection'].insert(0, prior)
        candidate['frames']['track'] = copy.deepcopy(baseline['frames']['track'])
        candidate['frames']['track'].insert(0, dict(timestamp=60, data=[]))
        COHORT.apply_cohort_contract(candidate['frames']['detection'], {('7', '6'): 32, ('7', '8'): 1})
        return candidate

    def test_mixed_co_maturing_cohorts_keep_distinct_frozen_charges(self):
        candidate = self.mixed_cohort_replay()
        result = SCORE.validate_causal_consumption(candidate)
        self.assertEqual(result['valid_observed_candidates'], 2)
        self.assertEqual(result['reserved_trials'], 198)
        self.assertEqual({value['frozen_trial_charge'] for value in self.cohort_receipt(candidate, -1)['observations']}, {6, 192})
        # Scoring only the endpoint retains both prior cohorts and their unused reservations.
        window = dict(frames={key: frames[-1:] for key, frames in candidate['frames'].items()})
        self.assertEqual(SCORE.validate_causal_consumption(window,
            issuance_frames=candidate['frames']['detection'])['reserved_trials'], 198)
        with self.assertRaises(ValueError): SCORE.validate_causal_consumption(window)

    def test_same_depth_collision_and_variable_raw_geometry_refuse(self):
        candidate = self.mixed_cohort_replay()
        for fault in ('same_depth_collision', 'span', 'hop'):
            changed = copy.deepcopy(candidate)
            cohort = self.cohort_receipt(changed, 0 if fault == 'same_depth_collision' else -1)['frozen_cohort']
            if fault == 'same_depth_collision': cohort['due_sequences_exact'][0] = '10'
            else:
                span, hop = (20, 10) if fault == 'span' else (10, 5)
                cohort.update(span_samples_exact=str(span), hop_samples_exact=str(hop),
                    due_sequences_exact=[str(10 + (span + hop - 1) // hop + depth - 1) for depth in (2, 4, 8)])
            with self.subTest(fault=fault), self.assertRaises(ValueError): SCORE.validate_causal_consumption(changed)

    def test_causal_policy_is_explicitly_known_without_weakening_other_policy_checks(self):
        replay = self.replay(phase=True)
        plan = json.loads(replay['frames']['detection'][0]['resolved_product_plan'])
        plan['temporal_statistic_policy'] = SCORE.CAUSAL_TEMPORAL_POLICY
        replay['frames']['detection'][0]['resolved_product_plan'] = json.dumps(plan)
        self.assertEqual(len(SCORE.execution_contract(replay)), 1)

    def test_causal_unmatched_guard_rejects_measurement_conversion_and_missing_population(self):
        baseline = dict(scorable_frames=2, detection_frames=2, measurement_lineage_available=True,
                        truth_unmatched_track_entities=1, truth_unmatched_measured_track_entities=0)
        self.assertTrue(SCORE.validate_causal_unmatched_nonincrease(baseline, dict(baseline))['passed'])
        for fault in ('total', 'measured', 'missing', 'lineage', 'exposure', 'zero'):
            candidate = dict(baseline)
            if fault == 'total': candidate['truth_unmatched_track_entities'] += 1
            elif fault == 'measured': candidate['truth_unmatched_measured_track_entities'] += 1
            elif fault == 'missing': candidate.pop('truth_unmatched_measured_track_entities')
            elif fault == 'lineage': candidate['measurement_lineage_available'] = False
            elif fault == 'exposure': candidate['detection_frames'] += 1
            else: candidate['scorable_frames'] = 0
            with self.subTest(fault=fault), self.assertRaises(ValueError):
                SCORE.validate_causal_unmatched_nonincrease(baseline, candidate)

    def test_three_arm_join_requires_same_source_baseline_config_and_gpu_plan(self):
        pair = {'schema': 'vectorwarp-phase-method-pair-v1', 'research_policy': SCORE.COHERENT_TEMPORAL_POLICY,
                'source_profile_sha256': 'a' * 64,
                'source_identity': {key: 'b' * 64 for key in (
                    'recording_sha256', 'timeline_sha256', 'metadata_sha256', 'binary_sha256')},
                'primary_parity': {'schema': 'native-primary-bytes-v1', 'frames': 8, 'sha256': 'c' * 64},
                'coherent_observer': {'identity_qualified': True, 'plan_sha256': 'd' * 64,
                                      'plan': {'device': 'fixture', 'module_sha256': 'e' * 64}}}
        other = copy.deepcopy(pair)
        other['research_policy'] = 'coherent_fractional_observation_only_cut_matched_reinforcement_research_v1'
        self.assertFalse(SCORE.validate_observer_pairs([pair, other])['production_qualified'])
        for key in ('source_profile_sha256', 'source_identity', 'primary_parity', 'coherent_observer'):
            changed = copy.deepcopy(other)
            if key == 'source_profile_sha256': changed[key] = '0' * 64
            elif key == 'source_identity': changed[key]['binary_sha256'] = '0' * 64
            elif key == 'primary_parity': changed[key]['sha256'] = '0' * 64
            else: changed[key]['plan']['device'] = 'other'
            with self.subTest(key=key), self.assertRaisesRegex(ValueError, 'pairs differ'):
                SCORE.validate_observer_pairs([pair, changed])

    def test_resident_current_only_cannot_masquerade_as_eight_cpi_baseline(self):
        with self.assertRaisesRegex(ValueError, "lacks configured temporal execution"):
            SCORE.validate_execution_parity([self.replay("vulkan-resident", temporal=False), self.replay(phase=True)])

    def test_backend_difference_cannot_enter_method_comparison(self):
        with self.assertRaisesRegex(ValueError, "stage backends or temporal plans differ"):
            SCORE.validate_execution_parity([self.replay("vulkan-resident"), self.replay(phase=True)])
        with self.assertRaisesRegex(ValueError, "canonical CPU route"):
            SCORE.validate_execution_parity([self.replay("vulkan-resident")], require_cpu=True)

    def test_missing_or_wrong_depth_or_stale_receipt_fails_closed(self):
        original = self.replay()
        for broken in ("missing", "depth", "stale", "plan"):
            replay = copy.deepcopy(original); frame = replay["frames"]["detection"][0]
            if broken == "missing":
                frame.pop("detector_integration")
            elif broken == "depth":
                frame["detector_integration"]["cpis"] = 1
            elif broken == "stale":
                frame["product_stage_execution"]["temporal"]["execution"]["frameBound"] = False
            else:
                frame["resolved_product_plan"] = "{}"
            with self.subTest(broken=broken), self.assertRaises(ValueError):
                SCORE.validate_execution_parity([original, replay])

    def test_backend_label_must_match_completed_work(self):
        replay = self.replay()
        replay['frames']['detection'][0]['product_stage_execution']['detector']['backend'] = 'vulkan-resident'
        with self.assertRaisesRegex(ValueError, 'backend contradicts execution'):
            SCORE.execution_contract(replay)

    def test_unknown_coherent_policy_is_not_normalized_away(self):
        replay = self.replay(phase=True)
        plan = json.loads(replay["frames"]["detection"][0]["resolved_product_plan"])
        plan["temporal_statistic_policy"] = "unreviewed_coherent_policy"
        replay["frames"]["detection"][0]["resolved_product_plan"] = json.dumps(plan)
        with self.assertRaisesRegex(ValueError, "unknown coherent temporal policy"):
            SCORE.execution_contract(replay)

    def test_fixed_hypothesis_publication_policy_is_explicitly_known(self):
        replay = self.replay(phase=True)
        plan = json.loads(replay["frames"]["detection"][0]["resolved_product_plan"])
        plan["temporal_statistic_policy"] = "coherent_fixed_hypothesis_publication_research_v1"
        replay["frames"]["detection"][0]["resolved_product_plan"] = json.dumps(plan)
        self.assertEqual(len(SCORE.execution_contract(replay)), 1)


def test_track_delay_bins_are_converted_and_missing_measurement_is_unavailable(tmp_path):
    timestamp = 1234
    replay = {
        "arm": {"kind": "baseline", "beams": 0, "index": None},
        "frames": {
            "detection": [{"delay": [], "doppler": [], "snr": []}],
            "track": [{"data": [{"delay": 6.16, "doppler": -90.0,
                                    "state": "ACTIVE"}]}],
        },
    }
    path = tmp_path / "replay.json"
    path.write_text(json.dumps(replay))
    row = SCORE.summarize(path, {timestamp: (0.76947, -90.0)},
                          [{"timestamp_ms": timestamp}], 2_400_000,
                          0.01, 1.0)
    assert abs(row["track_delay_bin_km"] * 6.16 - 0.76947) < 1e-4
    assert row["truth_track_frames"] == 1
    assert row["truth_active_track_frames"] == 1
    assert row["truth_measured_track_frames"] is None


def test_only_admitted_endpoint_truth_enters_denominator(tmp_path):
    replay = {
        "arm": {"kind": "baseline", "beams": 0, "index": None},
        "frames": {
            "detection": [
                {"delay": [1.0], "doppler": [2.0], "snr": [8.0]},
                {"delay": [1.0], "doppler": [2.0], "snr": [9.0]},
            ],
            "track": [{"data": []}, {"data": []}],
        },
    }
    path = tmp_path / "replay.json"
    path.write_text(json.dumps(replay))
    row = SCORE.summarize(path, {2000: (1.0, 2.0)},
                          [{"timestamp_ms": 1000}, {"timestamp_ms": 2000}],
                          2_400_000, 0.01, 0.01)
    assert row["scorable_frames"] == 1
    assert row["truth_detection_frames"] == 1
    assert row["truth_detection_samples"] == 1
    assert row["truth_snr_mean_db"] == 9.0


class MeasuredTrackAccounting(unittest.TestCase):
    def fixture(self):
        detections, tracks, endpoints, truth = [], [], [], {}
        for index in range(5):
            timestamp = 1000 + index * 500
            identity = {"epoch_exact": "7", "newest_sequence_exact": str(index + 1)}
            detections.append({"timestamp": timestamp, "evidence_identity": identity})
            measured = index in (1, 2)
            track = {"id": "one", "delay": 1, "doppler": 2, "state": "ACTIVE",
                     "measured": measured, "source": "detector" if measured else "prediction"}
            if measured:
                track["measurement_evidence"] = {**identity, "cpis": 2,
                    "support_sequences_exact": [str(index + 1), str(index)]}
            tracks.append({"timestamp": timestamp, "data": [track] if index in (1, 2, 3) else []})
            endpoints.append({"timestamp_ms": timestamp})
            truth[timestamp] = (1, 2)
        return detections, tracks, endpoints, truth

    def score(self, values):
        return SCORE.measured_tracks(*values, 1, .1, .1)

    def test_validated_measurements_deduplicate_support_and_exclude_predictions(self):
        result = self.score(self.fixture())
        self.assertEqual(result["truth_measured_track_frames"], 2)
        self.assertEqual(result["truth_measured_support_cpis"], 3)
        self.assertEqual(result["truth_coasted_track_frames"], 1)
        segment = result["measured_track_segments"][0]
        self.assertEqual(segment["last_measured_timestamp_ms"], 2000)
        self.assertEqual(segment["cessation_timestamp_ms"], 3000)
        self.assertFalse(segment["right_censored"])

    def test_missing_malformed_stale_and_duplicate_lineage_remain_unavailable(self):
        for defect in ("missing", "source", "stale", "duplicate", "short", "epoch", "timestamp", "native"):
            values = self.fixture()
            track = values[1][2]["data"][0]
            evidence = track["measurement_evidence"]
            if defect == "missing": track.pop("measurement_evidence")
            elif defect == "source": track.pop("source")
            elif defect == "stale": evidence["newest_sequence_exact"] = "2"
            elif defect == "duplicate": evidence["support_sequences_exact"] = ["3", "3"]
            elif defect == "short": evidence["support_sequences_exact"] = ["3"]
            elif defect == "epoch": evidence["epoch_exact"] = "8"
            elif defect == "timestamp": values[1][2]["timestamp"] += 1
            else: values[0][2]["evidence_identity"] = values[0][1]["evidence_identity"]
            with self.subTest(defect=defect):
                self.assertIsNone(self.score(values)["truth_measured_track_frames"])

    def test_id_reuse_reset_and_truncated_tail_are_separate_censored_segments(self):
        values = self.fixture()
        values[1][4]["data"] = [copy.deepcopy(values[1][3]["data"][0])]
        values[0][4]["evidence_identity"] = {"epoch_exact": "8", "newest_sequence_exact": "1"}
        segments = self.score(values)["measured_track_segments"]
        self.assertEqual(len(segments), 2)
        self.assertTrue(all(segment["right_censored"] for segment in segments))
        self.assertIsNone(segments[0]["cessation_timestamp_ms"])
        values = self.fixture()
        values[1][2]["data"] = []
        segments = self.score(values)["measured_track_segments"]
        self.assertEqual(len(segments), 2, "Reappearing ID after absence starts another lifetime")

    def test_gap_censors_cessation_and_support_cannot_cross_missing_cpi(self):
        values = self.fixture()
        values[0][4]["evidence_identity"]["newest_sequence_exact"] = "9"
        segment = self.score(values)["measured_track_segments"][0]
        self.assertTrue(segment["right_censored"])
        self.assertIsNone(segment["cessation_timestamp_ms"])
        values = self.fixture()
        values[0][0]["evidence_identity"]["epoch_exact"] = "6"
        self.assertIsNone(self.score(values)["truth_measured_track_frames"])
