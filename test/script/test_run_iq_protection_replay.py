"""Bounded configuration/CLI checks: no processor, GPU or sockets are started."""
import contextlib
import copy
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    'run_iq_protection_replay', ROOT/'script'/'run-iq-protection-replay.py')
module = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(module)
COHORT_SPEC = importlib.util.spec_from_file_location('causal_cohort_fixture', ROOT / 'test/causal_cohort_fixture.py')
COHORT = importlib.util.module_from_spec(COHORT_SPEC)
COHORT_SPEC.loader.exec_module(COHORT)


def profile_fixture():
    return {
        'configuration_complete': True,
        'capture': {'source_receiver': 'Kraken', 'sample_rate_hz': 2400000,
                    'frequency_hz': 509000000, 'channel_count': 5,
                    'reference_channel': 0, 'surveillance_channels': [0, 1, 2, 3, 4],
                    'array_geometry': {'kind': 'fixture'}},
        'process': {
            'performance': {'acceleration': 'gpu-resident', 'fft_threads': 8},
            'surveillance_fusion': {'mode': 'noise_whitened_beam_bank', 'beams': 12},
            'reference_synthesis': {'mode': 'eigenbeam'},
            'detection': {'track_before_detect': {'enable': True, 'max_cpis': 8,
                                                 'fractional_delay': True}},
            'tracker': {'initiate': {'stationary_clutter': {'enable': True}}},
        },
        'location': {'latitude': 0, 'longitude': 0},
    }


class PairedMethodProfiles(unittest.TestCase):
    def test_pair_uses_one_explicit_cpu_profile_without_silent_math_changes(self):
        profile = profile_fixture()
        profile['process']['performance']['acceleration'] = 'cpu'
        profile['process']['surveillance_fusion']['mode'] = 'coherent_beam_bank'
        profile['process']['detection']['enable'] = True
        before = copy.deepcopy(profile)
        pair = module.paired_method_profiles(profile)
        self.assertEqual(profile, before)
        for name, phase in (('power', False), ('coherent', True)):
            expected = copy.deepcopy(profile)
            expected['process']['detection']['track_before_detect']['phase_coherent'] = phase
            expected['process']['detection']['track_before_detect']['phase_coherent_policy'] = module.COHERENT_RESEARCH_POLICIES[0]
            self.assertEqual(pair[name], expected)

    def test_fractional_research_requires_explicit_exact_policy(self):
        profile = profile_fixture()
        profile['process']['performance']['acceleration'] = 'cpu'
        profile['process']['surveillance_fusion']['mode'] = 'coherent_beam_bank'
        profile['process']['detection']['enable'] = True
        for fractional in (False, True):
            profile['process']['detection']['track_before_detect']['fractional_delay'] = fractional
            integer = module.paired_method_profiles(profile)
            selected = module.paired_method_profiles(profile, policy=module.COHERENT_RESEARCH_POLICIES[1])
            for name in ('power', 'coherent'):
                self.assertEqual(integer[name]['process']['detection']['track_before_detect']['phase_coherent_policy'], module.COHERENT_RESEARCH_POLICIES[0])
                self.assertEqual(selected[name]['process']['detection']['track_before_detect']['phase_coherent_policy'], module.COHERENT_RESEARCH_POLICIES[1])
                self.assertEqual(selected[name]['process']['detection']['track_before_detect']['fractional_delay'], fractional)
        with self.assertRaisesRegex(ValueError, 'unknown coherent'):
            module.paired_method_profiles(profile, policy='automatic')

    def test_publication_research_requires_explicit_exact_policy(self):
        profile = profile_fixture()
        profile['process']['performance']['acceleration'] = 'cpu'
        profile['process']['surveillance_fusion']['mode'] = 'coherent_beam_bank'
        profile['process']['detection']['enable'] = True
        selected = module.paired_method_profiles(
            profile, policy='coherent_fixed_hypothesis_publication_research_v1')
        for name in ('power', 'coherent'):
            self.assertEqual(selected[name]['process']['detection']['track_before_detect'][
                'phase_coherent_policy'], 'coherent_fixed_hypothesis_publication_research_v1')

    def test_causal_policy_requires_enabled_tracking_and_preserves_the_other_plan_fields(self):
        profile = profile_fixture()
        profile['process']['performance']['acceleration'] = 'cpu'
        profile['process']['surveillance_fusion']['mode'] = 'coherent_beam_bank'
        profile['process']['detection']['enable'] = True
        with self.assertRaisesRegex(ValueError, 'explicitly enabled canonical tracking'):
            module.paired_method_profiles(profile, policy=module.SCORE.CAUSAL_TEMPORAL_POLICY)
        profile['process']['tracker']['enable'] = True
        selected = module.paired_method_profiles(profile, policy=module.SCORE.CAUSAL_TEMPORAL_POLICY)
        for name, enabled in (('power', False), ('coherent', True)):
            expected = copy.deepcopy(profile)
            expected['process']['detection']['track_before_detect'].update(
                phase_coherent=enabled, phase_coherent_policy=module.SCORE.CAUSAL_TEMPORAL_POLICY)
            self.assertEqual(selected[name], expected)

    def test_causal_pair_refuses_dense_gpu_observer_before_starting_replay(self):
        profile = profile_fixture()
        profile['process']['performance']['acceleration'] = 'cpu'
        profile['process']['surveillance_fusion']['mode'] = 'coherent_beam_bank'
        profile['process']['detection']['enable'] = True
        profile['process']['tracker']['enable'] = True
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); source = root/'profile.json'; output = root/'pair.json'
            source.write_text(json.dumps(profile))
            args = type('Args', (), {'profile': source, 'output': output, 'acceleration': None,
                'phase_coherent_policy': module.SCORE.CAUSAL_TEMPORAL_POLICY,
                'resident_snapshot_directory': None, 'complex_cutout': None,
                'manifold_evidence_export': None})()
            with patch.object(module, 'coherent_observer_plan', return_value={'schema': 'fixture'}), \
                 patch.object(module, 'run') as replay, \
                 self.assertRaisesRegex(ValueError, 'causal sparse projections'):
                module.run_method_pair(args)
            replay.assert_not_called()
            self.assertFalse(output.exists())

    def test_policy_cli_cannot_be_a_silent_single_arm_noop(self):
        argv = ['--binary', '/tmp/unused', '--recording', '/tmp/unused',
                '--metadata', '/tmp/unused', '--profile', '/tmp/unused',
                '--timeline', '/tmp/unused', '--sha256', 'a' * 64,
                '--output', '/tmp/unused', '--phase-coherent-policy', module.COHERENT_RESEARCH_POLICIES[1]]
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            module.parse_args(argv)
        args = module.parse_args(argv + ['--compare-phase-coherent'])
        self.assertEqual(args.phase_coherent_policy, module.COHERENT_RESEARCH_POLICIES[1])

    def test_pair_refuses_gpu_only_statistics_and_implicit_backend_changes(self):
        profile = profile_fixture()
        with self.assertRaisesRegex(ValueError, 'explicitly CPU-configured'):
            module.paired_method_profiles(profile, 'cpu')
        profile['process']['performance']['acceleration'] = 'cpu'
        with self.assertRaisesRegex(ValueError, 'GPU-only statistics are not rewritten'):
            module.paired_method_profiles(profile)
        profile['process']['surveillance_fusion']['mode'] = 'coherent_beam_bank'
        profile['process']['detection']['enable'] = True
        profile['process']['detection']['track_before_detect']['enable'] = False
        with self.assertRaisesRegex(ValueError, 'enabled canonical'):
            module.paired_method_profiles(profile)

    def test_pair_runs_both_profiles_and_withholds_receipt_when_native_parity_fails(self):
        profile = profile_fixture()
        profile['process']['performance']['acceleration'] = 'cpu'
        profile['process']['surveillance_fusion']['mode'] = 'coherent_beam_bank'
        profile['process']['detection']['enable'] = True
        for mismatch in (False, True):
            with self.subTest(mismatch=mismatch), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary); source = root / 'profile.json'
                source.write_text(json.dumps(profile)); output = root / 'pair.json'
                args = type('Args', (), {'profile': source, 'output': output, 'acceleration': None,
                    'resident_snapshot_directory': None, 'complex_cutout': None,
                    'manifold_evidence_export': None})()
                phases = []

                def run(arm):
                    configured = json.loads(arm.profile.read_text())
                    phase = configured['process']['detection']['track_before_detect']['phase_coherent']
                    phases.append(phase)
                    receipt = {'binary_sha256': 'a' * 64, 'recording_sha256': 'b' * 64,
                               'resolved_config': {'process': configured['process']}, 'elapsed_seconds': 1,
                               'retention_policy': module.product_retention_policy(phase),
                               'frames': {'detection': [{'primary_parity': {
                                   'schema': 'native-primary-bytes-v1', 'map': 'c' * 64,
                                   'detection': 'd' * 64, 'track': 'e' * 64}}]}}
                    arm.output.write_text(json.dumps(receipt))
                    return receipt

                with patch.object(module, 'run', side_effect=run), patch.object(
                        module.SCORE, 'validate_execution_parity',
                        side_effect=ValueError('native parity differs') if mismatch else None,
                        return_value={'frames': 8}) as parity:
                    if mismatch:
                        with self.assertRaisesRegex(ValueError, 'native parity differs'):
                            module.run_method_pair(args)
                        self.assertFalse(output.exists())
                    else:
                        result = module.run_method_pair(args)
                        self.assertEqual(json.loads(output.read_text()), result)
                        self.assertEqual(set(result['arms']), {'power', 'coherent'})
                        for name, enabled in (('power', False), ('coherent', True)):
                            self.assertEqual(result['arms'][name]['retention_policy_sha256'],
                                             module.product_retention_policy(enabled)['sha256'])
                        self.assertTrue(parity.call_args.kwargs['require_cpu'])
                    self.assertEqual(phases, [False, True])

    def test_publication_pair_allows_primary_product_differences_but_not_execution_drift(self):
        profile = profile_fixture()
        profile['process']['performance']['acceleration'] = 'cpu'
        profile['process']['surveillance_fusion']['mode'] = 'coherent_beam_bank'
        profile['process']['detection']['enable'] = True
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); source = root/'profile.json'; output = root/'pair.json'
            source.write_text(json.dumps(profile))
            args = type('Args', (), {'profile': source, 'output': output, 'acceleration': None,
                'phase_coherent_policy': 'coherent_fixed_hypothesis_publication_research_v1',
                'resident_snapshot_directory': None, 'complex_cutout': None,
                'manifold_evidence_export': None})()
            def run(arm):
                configured = json.loads(arm.profile.read_text())
                coherent = configured['process']['detection']['track_before_detect']['phase_coherent']
                receipt = {'binary_sha256': 'a'*64, 'recording_sha256': 'b'*64,
                    'resolved_config': {'process': configured['process']}, 'elapsed_seconds': 1,
                    'retention_policy': module.product_retention_policy(coherent),
                    'frames': {'detection': [{'primary_parity': {'schema': 'native-primary-bytes-v1',
                        'map': 'c'*64, 'detection': ('d' if coherent else 'e')*64,
                        'track': ('f' if coherent else '0')*64}}]}}
                arm.output.write_text(json.dumps(receipt)); return receipt
            with patch.object(module, 'run', side_effect=run), \
                 patch.object(module.SCORE, 'validate_execution_parity', return_value={'frames': 1}), \
                 patch.object(module.SCORE, 'validate_primary_output_parity') as primary:
                result = module.run_method_pair(args)
            primary.assert_not_called()
            self.assertFalse(result['primary_parity']['required'])

    def test_causal_pair_selects_strict_power_and_track_birth_guard(self):
        profile = profile_fixture()
        profile['process']['performance']['acceleration'] = 'cpu'
        profile['process']['surveillance_fusion']['mode'] = 'coherent_beam_bank'
        profile['process']['detection']['enable'] = True
        profile['process']['tracker']['enable'] = True
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); source = root/'profile.json'; output = root/'pair.json'
            source.write_text(json.dumps(profile))
            args = type('Args', (), {'profile': source, 'output': output, 'acceleration': None,
                'phase_coherent_policy': module.SCORE.CAUSAL_TEMPORAL_POLICY,
                'resident_snapshot_directory': None, 'complex_cutout': None,
                'manifold_evidence_export': None})()
            def run(arm):
                configured = json.loads(arm.profile.read_text())
                coherent = configured['process']['detection']['track_before_detect']['phase_coherent']
                receipt = {'binary_sha256': 'a'*64, 'recording_sha256': 'b'*64,
                    'resolved_config': {'process': configured['process']}, 'elapsed_seconds': 1,
                    'retention_policy': module.product_retention_policy(coherent),
                    'frames': {'detection': [{'timestamp': 100, 'evidence_identity': {'epoch_exact': '7'},
                        'primary_parity': {'schema': 'native-primary-bytes-v1', 'map': 'c'*64,
                            'detection': 'd'*64, 'track': ('e' if coherent else 'f')*64},
                        'detector_integration': {'power_detector': {'passes': 4, 'evaluated_cells': 200,
                            'accepted_cells': 0, 'nonfinite_cells': 0}}}],
                        'track': [{'timestamp': 100, 'trackerDiagnostics': {'initiated': 0, 'promotions': 0},
                            'data': [{'id': '001a', 'source': 'detector' if coherent else 'prediction',
                                      'measured': coherent}]}]}}
                evidence = {'epoch_exact': '7', 'newest_sequence_exact': '10', 'cpis': 2, 'bank': 5,
                            'kind': 'phase_coherent', 'delay_motion_bins': 0, 'doppler_motion_bins': 0,
                            'support_sequences_exact': ['10', '9']}
                accepted = {'track_id': '001a', 'frozen_sequence_exact': '8', 'measurement_evidence': evidence,
                    'cell': 0, 'endpoint_model': 0, 'measurement_delay_bins': 1., 'measurement_doppler_hz': 2.}
                detected = receipt['frames']['detection'][0]
                detected['resolved_product_plan'] = json.dumps({'pfa': .01, 'coherentIntegration.upstreamSpatialTrials': 1})
                detected['evidence_identity']['newest_sequence_exact'] = '10'
                if coherent:
                    pfa = .01 / (4 * 192)
                    observation = dict(track_id='001a', frozen_sequence_exact='8', epoch_exact='7', newest_sequence_exact='10',
                        depth=2, cell=0, endpoint_model=0, support_sequences_exact=['10', '9'], support_first_samples_exact=['100', '90'],
                        support_end_samples_exact=['110', '100'], frozen_end_sample_exact='90', frozen_trial_charge=192,
                        cut_power=1 / pfa, training_sum=1., training_count=1, frozen_test_pfa=pfa,
                        frozen_test_threshold=1 / pfa - 1, cfar_passed=True)
                    detected['detector_integration']['coherent_qualification'] = {'causal_continuation': {
                        'evaluated_frozen_candidates': 1, 'accepted_frozen_candidates': 1, 'consumed_frozen_candidates': 1,
                        'charged_trials': 192, 'endpoint_trial_capacity': 192,
                        'frozen_hypotheses': 1, 'pending_trial_capacity': 896,
                        'pending_retention_policy': 'rolling_prior_frozen_until_due_or_reset_v1',
                        'endpoint_policy': 'prior_constant_doppler_and_acceleration_v1',
                        'maximum_endpoint_models_per_identity_depth': 2,
                        'maximum_issued_identities_per_depth_per_freeze': 32,
                        'depths': [2, 4, 8], 'issued_by_depth': [0, 0, 0], 'issued_identities_by_depth': [0, 0, 0],
                        'issued_hypotheses': [], 'continuation_family_pfa': .01 / 4,
                        'cancelled_trials_refunded': False, 'deduplicated_trials_refunded': False, 'refused_trials_refunded': False,
                        'error_control_scope': 'per_endpoint_only_no_lifetime_fwer_claim',
                        'births_allowed': False, 'confirmation_credit_allowed': False, 'reduced_charge_calibrated': False,
                        'admission_threshold': 'frozen_test_threshold',
                        'charge_reason': 'frozen_endpoint_capacity_192_no_cancellation_refund_uncalibrated',
                        'observations': [observation],
                        'accepted_continuations': [accepted], 'consumed_continuations': [dict(accepted,
                            timestamp=100, previous_state='COASTING', state='ACTIVE')]}}
                    receipt['frames']['track'][0]['data'][0].update(state='ACTIVE', measurement_evidence=evidence, delay=1., doppler=2.)
                prior = copy.deepcopy(detected)
                prior.update(timestamp=80, evidence_identity={'epoch_exact': '7', 'newest_sequence_exact': '8'})
                if coherent:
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
                receipt['frames']['detection'].insert(0, prior)
                receipt['frames']['track'].insert(0, dict(timestamp=80, trackerDiagnostics={'initiated': 0, 'promotions': 0},
                    data=[dict(id='001a', source='prediction', measured=False, state='COASTING')]))
                COHORT.apply_cohort_contract(receipt['frames']['detection'])
                arm.output.write_text(json.dumps(receipt)); return receipt
            with patch.object(module, 'run', side_effect=run), \
                 patch.object(module.SCORE, 'validate_execution_parity', return_value={'frames': 1}):
                result = module.run_method_pair(args)
            self.assertEqual(result['primary_parity']['schema'], 'native-causal-continuation-parity-v1')
            self.assertTrue(result['primary_parity']['no_new_track_ids'])
            self.assertEqual(result['primary_parity']['populations'][1]['measured_endpoint_track_entities'], 1)


class CausalGpuPair(unittest.TestCase):
    def profile(self, backend='gpu-resident'):
        profile = profile_fixture()
        profile['process']['performance']['acceleration'] = backend
        profile['process']['detection']['enable'] = profile['process']['tracker']['enable'] = True
        profile['process']['bearing'] = {'enable': False}
        if backend == 'gpu':
            profile['process']['surveillance_fusion']['mode'] = 'noncoherent'
        return profile

    def binding(self):
        return {'artifacts': {role: {'sha256': letter * 64} for role, letter in
                             (('processor', 'a'), ('worker', 'b'), ('resident', 'c'), ('portable', 'e'))}}

    def replay(self, profile):
        backend = profile['process']['performance']['acceleration']
        binding = self.binding()
        device = {'id': 'fixture', 'name': 'Fixture GPU', 'vendorId': 1,
                  'deviceId': 2, 'driverId': 3, 'driverVersionRaw': 3, 'driverName': 'fixture',
                  'driverInfo': 'fixture-v1', 'mesaVersion': None, 'shaderFloat64': True}
        executed = {'known': True, 'frameBound': True, 'gpuExecuted': True, 'cpuExecuted': False}
        stages = {name: {'backend': 'vulkan-temporal', 'device': 'fixture', 'execution': dict(executed)}
                  for name in ('fusion', 'temporal', 'detector', 'tracker', 'bearing')}
        stages['tracker'] = {'backend': 'cpu', 'device': '',
                             'execution': dict(executed, gpuExecuted=False, cpuExecuted=True)}
        stages['bearing'] = {'backend': 'cpu', 'device': '',
                             'execution': dict(executed, gpuExecuted=False, cpuExecuted=False)}
        if backend == 'gpu-resident':
            stages['fusion']['backend'] = 'vulkan-resident'
            for name in ('temporal', 'detector'):
                stages[name] = copy.deepcopy(stages['tracker'])
        else:
            stages['fusion'] = copy.deepcopy(stages['tracker'])
        frame = {'resolved_product_plan': json.dumps({'integrationCpis': 8, 'stages.detection': True,
                 'stages.tracking': True}), 'product_stage_execution': stages,
                 'detector_integration': {'cpis': 8, 'available_cpis': 8}}
        return {'binary_sha256': 'a' * 64, 'recording_sha256': 'd' * 64, 'elapsed_seconds': 1,
            'resolved_config': {'process': profile['process']},
            'retention_policy': module.product_retention_policy(True),
            'session': {'artifact_binding': binding, 'artifact_acceptance': {'passed': True, 'loaded': [
                {'role': 'resident', 'module': binding['artifacts']['resident'], 'deviceRequest': 'fixture',
                 'factory': 'blah2_gpu_create_resident' if backend == 'gpu-resident' else 'blah2_gpu_create_temporal',
                 'abi': 20 if backend == 'gpu-resident' else 2,
                 'workerMode': '--resident-v5' if backend == 'gpu-resident' else '--temporal-v1',
                 'driverStatus': {'available': True, 'devices': [device]}}]}},
            'frames': {'detection': [frame], 'track': [{'data': []}], 'timing': [{'acceleration': {
                'active': 'vulkan' if backend == 'gpu' else 'vulkan-resident', 'state': 'ready',
                'device': 'Fixture GPU', 'execution': executed}}]}}

    def test_causal_gpu_profiles_preserve_fusion_bearing_and_explicit_backend(self):
        for backend in ('gpu', 'gpu-resident'):
            profile = self.profile(backend); original = copy.deepcopy(profile)
            pair = module.paired_method_profiles(profile, policy=module.SCORE.CAUSAL_TEMPORAL_POLICY)
            self.assertEqual(profile, original)
            for name, enabled in (('power', False), ('coherent', True)):
                expected = copy.deepcopy(profile)
                expected['process']['detection']['track_before_detect'].update(
                    phase_coherent=enabled, phase_coherent_policy=module.SCORE.CAUSAL_TEMPORAL_POLICY)
                self.assertEqual(pair[name], expected)
            with self.assertRaisesRegex(ValueError, 'unchanged explicit backend'):
                module.paired_method_profiles(profile, 'cpu', module.SCORE.CAUSAL_TEMPORAL_POLICY)
        profile = self.profile(); profile['configuration_complete'] = False
        with self.assertRaisesRegex(ValueError, 'complete profile'):
            module.paired_method_profiles(profile, policy=module.SCORE.CAUSAL_TEMPORAL_POLICY)
        profile = self.profile(); profile['process']['bearing']['enable'] = True
        with self.assertRaisesRegex(ValueError, 'cannot preserve enabled resident tracker bearing'):
            module.paired_method_profiles(profile, policy=module.SCORE.CAUSAL_TEMPORAL_POLICY)

    def test_gpu_pair_requires_pins_before_replay_and_keeps_exact_native_parity(self):
        for backend in ('gpu', 'gpu-resident'):
            for fault in (None, 'profile', 'binary', 'device', 'native'):
                with self.subTest(backend=backend, fault=fault), tempfile.TemporaryDirectory() as temporary:
                    root = Path(temporary); source = root/'profile.json'; output = root/'pair.json'
                    source.write_text(json.dumps(self.profile(backend)))
                    args = type('Args', (), {'profile': source, 'output': output, 'acceleration': backend,
                        'profile_sha256': None if fault == 'profile' else module.file_sha256(source),
                        'binary_sha256': None if fault == 'binary' else 'a'*64, 'binary': root/'processor',
                        'phase_coherent_policy': module.SCORE.CAUSAL_TEMPORAL_POLICY,
                        'resident_snapshot_directory': None, 'complex_cutout': None,
                        'manifold_evidence_export': None})()
                    def run(arm):
                        self.assertEqual(arm.profile_sha256, module.file_sha256(arm.profile))
                        value = self.replay(json.loads(arm.profile.read_text()))
                        if fault == 'native' and value['resolved_config']['process']['detection']['track_before_detect']['phase_coherent']:
                            frame = value['frames']['detection'][0]
                            frame['resolved_product_plan'] = json.dumps({'integrationCpis': 4,
                                'stages.detection': True, 'stages.tracking': True})
                            frame['detector_integration']['cpis'] = 4
                        arm.output.write_text(json.dumps(value)); return value
                    with patch.dict(os.environ, {'BLAH2_GPU_DEVICE': 'auto' if fault == 'device' else 'fixture'}), \
                         patch.object(module.SESSION.ARTIFACTS, 'prepare', return_value=self.binding()), \
                         patch.object(module.SESSION.ARTIFACTS, 'verify_files'), \
                         patch.object(module, 'run', side_effect=run) as launch, \
                         patch.object(module.SCORE, 'validate_causal_primary_parity', return_value={'required': True}):
                        if fault:
                            with self.assertRaises(ValueError): module.run_method_pair(args)
                            self.assertFalse(output.exists())
                            if fault != 'native': launch.assert_not_called()
                        else:
                            result = module.run_method_pair(args)
                            self.assertTrue(result['primary_parity']['required'])
                            self.assertEqual(result['execution_parity']['physical_gpu']['physical_gpu_frames_per_arm'], 1)
                            self.assertFalse(result['production_qualified'])

    def test_gpu_pair_refuses_artifact_driver_fallback_and_incomplete_evidence(self):
        changes = (
            lambda r: r['session']['artifact_binding']['artifacts']['worker'].update(sha256='f'*64),
            lambda r: r['session']['artifact_acceptance'].update(passed=False),
            lambda r: r['session']['artifact_acceptance'].update(loaded=[]),
            lambda r: r['session']['artifact_acceptance']['loaded'][0].update(deviceRequest='auto'),
            lambda r: r['session']['artifact_acceptance']['loaded'][0].update(factory='blah2_gpu_create_coherent'),
            lambda r: r['session']['artifact_acceptance']['loaded'][0]['driverStatus']['devices'][0].update(driverVersionRaw=4),
            lambda r: r['frames']['timing'].clear(),
            lambda r: r['frames']['timing'][0]['acceleration'].update(state='fallback'),
            lambda r: r['frames']['timing'][0]['acceleration']['execution'].update(frameBound=False),
            lambda r: r['frames']['detection'][0]['product_stage_execution']['temporal']['execution'].update(cpuExecuted=False),
            lambda r: r['frames']['detection'][0]['product_stage_execution']['bearing']['execution'].update(known=False),
        )
        for change in changes:
            pair = [self.replay(self.profile()) for _ in range(2)]
            change(pair[1])
            with self.subTest(change=change), self.assertRaises(ValueError):
                module.validate_causal_gpu_pair(pair, self.binding(), 'fixture')

    def add_enumeration_probe(self, replay):
        loaded = replay['session']['artifact_acceptance']['loaded']
        probe = copy.deepcopy(loaded[0])
        probe.update(role='portable', module=copy.deepcopy(self.binding()['artifacts']['portable']),
                     factory='blah2_gpu_driver_status', workerMode='--driver-status', abi=4, deviceRequest='auto')
        # Physical resident receipts omit this portable capability extension.
        loaded[0]['driverStatus']['devices'][0].pop('shaderFloat64')
        loaded.insert(0, probe)

    def test_enumeration_probe_is_not_executing_factory_or_device_drift(self):
        pair = [self.replay(self.profile()) for _ in range(2)]
        for replay in pair: self.add_enumeration_probe(replay)
        value = module.validate_causal_gpu_pair(pair, self.binding(), 'fixture')
        self.assertEqual(value['device']['id'], 'fixture')
        self.assertEqual(value['device']['driverInfo'], 'fixture-v1')
        self.assertNotIn('shaderFloat64', value['device'])

    def test_enumeration_exception_preserves_execution_artifact_and_interface_guards(self):
        changes = (
            lambda items: items[0].update(role='resident'),
            lambda items: items[0].update(workerMode='--resident-v5'),
            lambda items: items[0].update(abi=20),
            lambda items: items[0]['module'].update(sha256='f'*64),
            lambda items: items[0]['driverStatus']['devices'][0].update(driverInfo='changed'),
            lambda items: items[0]['driverStatus']['devices'][0].update(shaderFloat64=False),
            lambda items: items[1].update(deviceRequest='auto'),
            lambda items: items[1].update(deviceRequest='another-device'),
            lambda items: items[1].update(factory='blah2_gpu_create_coherent'),
            lambda items: items[1].update(factory='unknown'),
            lambda items: items[1].update(workerMode='--driver-status'),
            lambda items: items[1]['driverStatus']['devices'][0].update(driverVersionRaw=9),
            lambda items: items.pop(),
        )
        for change in changes:
            pair = [self.replay(self.profile()) for _ in range(2)]
            for replay in pair: self.add_enumeration_probe(replay)
            change(pair[1]['session']['artifact_acceptance']['loaded'])
            with self.subTest(change=change), self.assertRaises(ValueError):
                module.validate_causal_gpu_pair(pair, self.binding(), 'fixture')

    def test_spatial_gpu_pair_accepts_exact_host_owners_and_refuses_private_substitution(self):
        pair = [self.replay(self.profile()) for _ in range(2)]
        accepted = module.validate_causal_gpu_pair(pair, self.binding(), 'fixture')
        self.assertIn('products may execute on host', accepted['scope'])
        # Equal arm receipts alone cannot authorize the wrong product owner.
        for replay in pair:
            for name in ('temporal', 'detector', 'tracker'):
                stage = replay['frames']['detection'][0]['product_stage_execution'][name]
                stage.update(backend='vulkan-resident', device='fixture')
                stage['execution'].update(gpuExecuted=True, cpuExecuted=False)
        with self.assertRaisesRegex(ValueError, 'canonical host products'):
            module.validate_causal_gpu_pair(pair, self.binding(), 'fixture')


class AdaptiveObserverComparison(unittest.TestCase):
    def profile(self, backend='cpu'):
        profile = profile_fixture()
        profile['configuration_complete'] = True
        profile['process']['performance']['acceleration'] = backend
        if backend == 'cpu':
            profile['process']['surveillance_fusion']['mode'] = 'coherent_beam_bank'
        profile['process']['detection']['enable'] = True
        profile['process']['tracker']['enable'] = True
        profile['process']['detection']['track_before_detect'].update(
            phase_coherent=True, phase_coherent_policy=module.SCORE.CAUSAL_TEMPORAL_POLICY)
        return profile

    def test_profiles_change_only_observation_preserving_causal_tracker_and_backend(self):
        for backend in ('cpu', 'gpu', 'gpu-resident'):
            profile = self.profile(backend)
            before = copy.deepcopy(profile)
            pair = module.paired_method_profiles(profile, adaptive=True)
            self.assertEqual(profile, before)
            for name, enabled in (('observer_off', False), ('observer_on', True)):
                expected = copy.deepcopy(profile)
                expected['process']['detection']['track_before_detect']['dyadic_expiry_observation'] = enabled
                self.assertEqual(pair[name], expected)
                self.assertEqual(module.product_retention_policy(True)['stream_byte_limits'],
                                 {'detection': 512 << 20, 'track': 256 << 20, 'timing': 16 << 20})

    def test_incompatible_profiles_and_implicit_backend_change_are_refused(self):
        changes = (
            lambda p: p.pop('configuration_complete'),
            lambda p: p['process']['performance'].update(acceleration='auto'),
            lambda p: p['process']['detection'].update(enable=False),
            lambda p: p['process']['tracker'].update(enable=False),
            lambda p: p['process']['detection']['track_before_detect'].update(enable=False),
            lambda p: p['process']['detection']['track_before_detect'].update(max_cpis=4),
            lambda p: p['process']['detection']['track_before_detect'].update(phase_coherent=False),
            lambda p: p['process']['detection']['track_before_detect'].update(phase_coherent_policy=module.COHERENT_RESEARCH_POLICIES[0]),
            lambda p: p['process']['detection']['track_before_detect'].update(dyadic_expiry_observation=1),
        )
        for change in changes:
            profile = self.profile(); change(profile)
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, 'adaptive observer comparison requires'):
                module.paired_method_profiles(profile, adaptive=True)
        with self.assertRaisesRegex(ValueError, 'unchanged explicit backend'):
            module.paired_method_profiles(self.profile('gpu'), 'cpu', adaptive=True)
        profile = self.profile()
        profile['process']['surveillance_fusion']['mode'] = 'noise_whitened_beam_bank'
        with self.assertRaisesRegex(ValueError, 'GPU-only statistics'):
            module.paired_method_profiles(profile, adaptive=True)
        profile = self.profile()
        profile['process']['detection']['track_before_detect']['dyadic_expiry_observation'] = True
        with self.assertRaisesRegex(ValueError, '--compare-adaptive-observer'):
            module.paired_method_profiles(profile)

    def test_cli_modes_are_exclusive_and_cannot_override_causal_policy(self):
        argv = ['--binary', '/tmp/unused', '--recording', '/tmp/unused', '--metadata', '/tmp/unused',
                '--profile', '/tmp/unused', '--timeline', '/tmp/unused', '--sha256', 'a' * 64,
                '--output', '/tmp/unused', '--compare-adaptive-observer']
        self.assertTrue(module.parse_args(argv).compare_adaptive_observer)
        for extra in (['--compare-phase-coherent'], ['--phase-coherent-policy', module.SCORE.CAUSAL_TEMPORAL_POLICY]):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                module.parse_args(argv + extra)

    def replay(self, profile):
        temporal = profile['process']['detection']['track_before_detect']
        enabled = temporal['dyadic_expiry_observation']
        method = {'coherentIntegration.dyadicExpiryObservation': True,
            'dyadic_adaptive_policy': 'frozen-nc8-finite-dft-frequency16-deepest-248-v1',
            'dyadic_trials_per_cut': 48, 'dyadic_projection_work_capacity': 1 << 30,
            'dyadic_minimum_coherence': .8, 'dyadic_selection_policy': 'fixture-selection',
            'dyadic_support_policy': 'fixture-support', 'dyadic_support_deadline_ms': 20,
            'dyadic_capacity_policy': 'fixture-capacity', 'dyadic_worker_tier': 'fixture-tier',
            'dyadic_readout_deadline_ms': 80}
        native = {'integrationCpis': 8, 'stages.detection': True, 'stages.tracking': True,
            'coherentIntegration.enabled': True, 'coherentIntegration.minimumCoherence': 0,
            'temporal_statistic_policy': module.SCORE.CAUSAL_TEMPORAL_POLICY}
        if enabled:
            native.update(method)
        backend = profile['process']['performance']['acceleration']
        stages = {name: {'backend': 'cpu' if backend == 'cpu' else 'vulkan',
            'device': '' if backend == 'cpu' else 'fixture', 'execution': {'known': True, 'frameBound': True,
            'cpuExecuted': backend == 'cpu', 'gpuExecuted': backend != 'cpu'}}
            for name in ('fusion', 'temporal', 'detector', 'tracker')}
        frames = []
        for state in ('warmup', 'measured', 'refused'):
            frame = {'resolved_product_plan': json.dumps(native), 'product_stage_execution': stages,
                'primary_parity': {'schema': 'native-primary-bytes-v1', 'map': 'c'*64,
                                   'detection': 'd'*64, 'track': 'e'*64},
                'detector_integration': {'cpis': 8, 'available_cpis': 8}}
            if enabled:
                measured, selected = int(state == 'measured'), int(state != 'warmup')
                observation = {key.removeprefix('dyadic_'): value for key, value in method.items()
                               if key.startswith('dyadic_')}
                observation.update(schema='vectorwarp-canonical-dyadic-observation-v3',
                    null_calibrated=False, changes_decisions=False, selected_cuts=selected,
                    measured_cuts=measured, refused_cuts=selected-measured,
                    declared_trials=48*selected, evaluated_trials=48*measured, valid_trials=48*measured,
                    refused_trials=48*(selected-measured), unevaluated_trials=48*(selected-measured), readouts=[])
                if selected:
                    row = {'valid': bool(measured), 'score': 2 if measured else None, 'status': state}
                    if measured:
                        row.update(declared_trials=48, evaluated_trials=48, valid_trials=48,
                                   trials=[{'valid': True, 'status': 'measured', 'coherence': .9,
                                            'power': 2, 'matched_noncoherent_power': 1} for _ in range(48)])
                    observation['readouts'].append(row)
                frame['detector_integration']['coherent_qualification'] = {'dyadic_expiry': observation}
            frames.append(frame)
        return {'resolved_config': {'process': profile['process']},
            'binary_sha256': 'a'*64, 'recording_sha256': 'b'*64, 'timeline_sha256': 'f'*64,
            'metadata_sha256': '1'*64, 'admission_sha256': None, 'elapsed_seconds': 1,
            'session': {'artifact_binding': {'artifacts': {'processor': {'sha256': 'a'*64}}},
                        'artifact_acceptance': {'passed': True}},
            'retention_policy': module.product_retention_policy(True),
            'frames': {'detection': frames, 'track': [{'data': []} for _ in frames], 'timing': [{} for _ in frames]}}

    def test_full_pair_binds_method_and_retains_warmup_completed_and_refused_products(self):
        for backend in ('cpu', 'gpu-resident'):
            with self.subTest(backend=backend), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary); source = root/'profile.json'; output = root/'pair.json'
                source.write_text(json.dumps(self.profile(backend)))
                args = type('Args', (), {'profile': source, 'output': output, 'acceleration': None,
                    'compare_adaptive_observer': True, 'resident_snapshot_directory': None,
                    'complex_cutout': None, 'manifold_evidence_export': None})()
                def run(arm):
                    self.assertTrue(arm.pair_primary_parity)
                    value = self.replay(json.loads(arm.profile.read_text()))
                    arm.output.write_text(json.dumps(value))
                    return value
                with patch.object(module, 'run', side_effect=run):
                    result = module.run_method_pair(args)
                self.assertEqual(result['schema'], 'vectorwarp-adaptive-observer-pair-v1')
                self.assertFalse(result['production_qualified'])
                self.assertEqual(set(result['arms']), {'observer_off', 'observer_on'})
                method = result['adaptive_observer']
                self.assertEqual(result['adaptive_observer_method_sha256'], module.process_identity(method))
                self.assertEqual(method['native_plan_sha256'], module.process_identity(method['native_plan']))
                self.assertEqual(method['accounting']['declared_trials'], 96)
                self.assertEqual(method['accounting']['refused_cuts'], 1)
                for arm in result['arms'].values():
                    retained = json.loads(Path(arm['replay']).read_text())
                    self.assertEqual({key: len(rows) for key, rows in retained['frames'].items()},
                                     {'detection': 3, 'track': 3, 'timing': 3})
                self.assertEqual(json.loads(output.read_text()), json.loads(json.dumps(result)))

    def test_native_drift_missing_products_and_trimmed_trial_denominators_are_refused(self):
        profiles = module.paired_method_profiles(self.profile(), adaptive=True)
        def observation(replay):
            return replay['frames']['detection'][1]['detector_integration']['coherent_qualification']['dyadic_expiry']
        def native_change(replay):
            frame = replay['frames']['detection'][1]
            plan = json.loads(frame['resolved_product_plan'])
            plan['coherentIntegration.minimumCoherence'] = .9
            frame['resolved_product_plan'] = json.dumps(plan)
        changes = (
            lambda r: r['frames']['track'].pop(),
            lambda r: r['resolved_config']['process']['tracker'].update(delete=100),
            lambda r: r.update(timeline_sha256='2'*64),
            lambda r: r['session']['artifact_binding']['artifacts'].update(module={'sha256': '3'*64}),
            lambda r: observation(r)['readouts'].clear(),
            lambda r: observation(r)['readouts'][0]['trials'].pop(),
            lambda r: observation(r).update(null_calibrated=True),
            lambda r: observation(r).update(readout_deadline_ms=40),
            native_change,
        )
        for change in changes:
            pair = [self.replay(profile) for profile in profiles.values()]
            change(pair[1])
            with self.subTest(change=change), self.assertRaises(ValueError):
                module.validate_adaptive_observer_pair(pair)

    def test_missing_or_inconsistent_trial_receipts_withhold_pair_receipt(self):
        changes = (
            lambda row: row.update(trials=[None] * 48),
            lambda row: row.update(trials=[{'valid': False, 'status': 'projection_refused'}] * 48),
            lambda row: row['trials'][0].pop('valid'),
            lambda row: row['trials'][0].update(valid=1),
            lambda row: row['trials'][0].update(status='unknown'),
            lambda row: row['trials'][0].update(valid=False),
            lambda row: row['trials'][0].pop('power'),
            lambda row: row['trials'][0].update(coherence=float('nan')),
            lambda row: row['trials'][0].update(matched_noncoherent_power=True),
            lambda row: row.update(evaluated_trials=48.0),
        )
        for change in changes:
            with self.subTest(change=change), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary); source = root/'profile.json'; output = root/'pair.json'
                source.write_text(json.dumps(self.profile()))
                args = type('Args', (), {'profile': source, 'output': output, 'acceleration': None,
                    'compare_adaptive_observer': True, 'resident_snapshot_directory': None,
                    'complex_cutout': None, 'manifold_evidence_export': None})()
                def run(arm):
                    profile = json.loads(arm.profile.read_text()); value = self.replay(profile)
                    if profile['process']['detection']['track_before_detect']['dyadic_expiry_observation']:
                        observation = value['frames']['detection'][1]['detector_integration']['coherent_qualification']['dyadic_expiry']
                        change(observation['readouts'][0])
                    arm.output.write_text(json.dumps(value)); return value
                with patch.object(module, 'run', side_effect=run), self.assertRaisesRegex(ValueError, 'trial receipts|trial counts'):
                    module.run_method_pair(args)
                self.assertFalse(output.exists())

    def test_partial_trial_measurements_remain_accounted_when_batch_is_refused(self):
        profiles = module.paired_method_profiles(self.profile(), adaptive=True)
        pair = [self.replay(profile) for profile in profiles.values()]
        observation = pair[1]['frames']['detection'][1]['detector_integration']['coherent_qualification']['dyadic_expiry']
        row = observation['readouts'][0]
        row.update(valid=False, score=None, status='deadline_or_execution_refused',
                   evaluated_trials=3, valid_trials=1,
                   trials=[row['trials'][0], {'valid': False, 'status': 'source_support_refused'},
                           {'valid': False, 'status': 'projection_refused'}] +
                          [{'valid': False, 'status': 'deadline_or_execution_refused'} for _ in range(45)])
        observation.update(measured_cuts=0, refused_cuts=1, evaluated_trials=3, valid_trials=1,
                           refused_trials=47, unevaluated_trials=45)
        _, method = module.validate_adaptive_observer_pair(pair)
        self.assertEqual(method['accounting'], {'frames': 3, 'selected_cuts': 2, 'measured_cuts': 0,
            'refused_cuts': 2, 'declared_trials': 96, 'evaluated_trials': 3, 'valid_trials': 1,
            'refused_trials': 95, 'unevaluated_trials': 93})

    def test_primary_track_difference_withholds_pair_receipt(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); source = root/'profile.json'; output = root/'pair.json'
            source.write_text(json.dumps(self.profile()))
            args = type('Args', (), {'profile': source, 'output': output, 'acceleration': None,
                'compare_adaptive_observer': True, 'resident_snapshot_directory': None,
                'complex_cutout': None, 'manifold_evidence_export': None})()
            def run(arm):
                profile = json.loads(arm.profile.read_text()); value = self.replay(profile)
                if profile['process']['detection']['track_before_detect']['dyadic_expiry_observation']:
                    value['frames']['detection'][1]['primary_parity']['track'] = '9'*64
                arm.output.write_text(json.dumps(value)); return value
            with patch.object(module, 'run', side_effect=run), self.assertRaisesRegex(ValueError, 'track bytes differ'):
                module.run_method_pair(args)
            self.assertFalse(output.exists())

    def test_warmup_only_evidence_reports_no_adaptive_exposure(self):
        profiles = module.paired_method_profiles(self.profile(), adaptive=True)
        pair = [self.replay(profile) for profile in profiles.values()]
        for replay in pair:
            replay['frames'] = {name: rows[:1] for name, rows in replay['frames'].items()}
        _, method = module.validate_adaptive_observer_pair(pair)
        self.assertFalse(method['adaptive_exposure_available'])
        self.assertEqual(method['accounting']['declared_trials'], 0)
        self.assertFalse(method['production_qualified'])


class CoherentObserverContract(unittest.TestCase):
    def test_pair_arms_share_one_complete_bounded_evidence_envelope(self):
        ordinary = module.retained_product_limits(False)
        coherent = module.retained_product_limits(True)
        expected = {"detection": 512 << 20, "track": 256 << 20, "timing": 16 << 20}
        self.assertEqual(ordinary, expected)
        self.assertEqual(coherent, expected)

    def test_retention_policy_pins_actual_limits_and_overflow_refusal(self):
        policy = module.product_retention_policy(True)
        identity = policy.pop('sha256')
        self.assertEqual(identity, module.process_identity(policy))
        self.assertEqual(policy['stream_byte_limits'], module.retained_product_limits(True))
        self.assertEqual(policy['overflow_action'], 'refuse-incomplete-evidence')
        with patch.object(module, 'retained_product_limits', return_value={'track': 64 << 20}):
            changed = module.product_retention_policy(True)
        self.assertNotEqual(identity, changed['sha256'])
        self.assertEqual(changed['stream_byte_limits'], {'track': 64 << 20})

    def fixture(self):
        device = {'id': 'vulkan:fixture', 'vendorId': 1, 'deviceId': 2, 'driverVersionRaw': 3}
        plan = {'schema': 'vectorwarp-coherent-observer-gpu-v1', 'backend': 'vulkan-fp64-v1',
                'device': device['id'], 'processor_sha256': 'a' * 64, 'worker_sha256': 'b' * 64,
                'module_sha256': 'c' * 64, 'driver_sha256': module.process_identity(device),
                'search_policy': 'spatial-fixed-beam-supported-nc-motion-guide-v2', 'deadline_ms': 500}
        keys = {'backend': 'backend', 'device': 'gpuDevice', 'processor_sha256': 'gpuProcessorSha256',
                'worker_sha256': 'gpuWorkerSha256', 'module_sha256': 'gpuModuleSha256',
                'driver_sha256': 'gpuDriverSha256', 'search_policy': 'gpuSearchPolicy', 'deadline_ms': 'gpuDeadlineMs'}
        native = {'coherentIntegration.' + field: plan[key] for key, field in keys.items()}
        native['coherentIntegration.requireGpuReduction'] = True
        frame = {'resolved_product_plan': json.dumps(native), 'detector_integration': {
            'coherent_qualification': {'processing_ms': 20, 'banks': [
                {'ready': True, 'gpu_reduction': True, 'spatial_cpu': False, 'search_policy': plan['search_policy']}]}}}
        session = {'artifact_acceptance': {'passed': True, 'loaded': [
            {'factory': 'blah2_gpu_create_coherent', 'workerMode': '--coherent-v1',
             'deviceRequest': plan['device'], 'module': {'sha256': plan['module_sha256']},
             'driverStatus': {'devices': [device]}}]}}
        return plan, frame, session

    def test_exact_plan_is_shared_by_both_policies_and_stale_pins_are_refused(self):
        plan, _, _ = self.fixture()
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'plan.json'; path.write_text(json.dumps(plan))
            args = type('Args', (), {'coherent_observer_plan': path,
                'coherent_observer_plan_sha256': module.file_sha256(path)})()
            self.assertEqual(module.coherent_observer_plan(args), plan)
            path.write_text(json.dumps({**plan, 'device': 'auto'}))
            with self.assertRaisesRegex(ValueError, 'SHA-256'):
                module.coherent_observer_plan(args)
            args.coherent_observer_plan_sha256 = module.file_sha256(path)
            with self.assertRaisesRegex(ValueError, 'execution pins'):
                module.coherent_observer_plan(args)

    def test_gpu_receipt_refuses_cpu_fallback_deadline_identity_and_policy_drift(self):
        plan, frame, session = self.fixture()
        self.assertEqual(module.validate_observer_receipt(plan, [frame], session)['accepted_gpu_banks'], 1)
        for failure in ('cpu', 'deadline', 'device', 'module', 'driver', 'policy', 'native', 'warmup'):
            p, f, s = copy.deepcopy((plan, frame, session))
            bank = f['detector_integration']['coherent_qualification']['banks'][0]
            loaded = s['artifact_acceptance']['loaded'][0]
            if failure == 'cpu': bank['gpu_reduction'] = False
            elif failure == 'deadline': f['detector_integration']['coherent_qualification']['processing_ms'] = 501
            elif failure == 'device': loaded['deviceRequest'] = 'other'
            elif failure == 'module': loaded['module']['sha256'] = '0' * 64
            elif failure == 'driver': loaded['driverStatus']['devices'][0]['driverVersionRaw'] += 1
            elif failure == 'policy': bank['search_policy'] = 'other'
            elif failure == 'native': f['resolved_product_plan'] = '{}'
            else: bank['ready'] = False
            with self.subTest(failure=failure), self.assertRaises(ValueError):
                module.validate_observer_receipt(p, [f], s)


class AdmissionTruthContract(unittest.TestCase):
    def admission(self, rows=None, endpoints=None):
        return {"captures": {"valid": {"valid": True,
            "cpis": [{"timestamp_ms": value} for value in (endpoints or [10])],
            "truth_samples": rows if rows is not None else [
                {"timestamp_ms": 10, "delay_km": -0.0, "doppler_hz": 2.5}]}}}

    def test_runner_and_scorer_share_exact_admission_without_mutation(self):
        admission = self.admission()
        admission["captures"]["invalid"] = {"valid": False, "cpis": [{}]}
        admission["captures"]["valid"]["truth_samples"].extend([
            {"timestamp_ms": 20, "delay_km": 7, "doppler_hz": 8},
            {"delay_km": float("nan"), "doppler_hz": 0}])
        before = copy.deepcopy(admission)
        for accept in (module.admitted_truth, module.SCORE.admitted_truth):
            self.assertEqual(accept(admission), {10: (-0.0, 2.5)})
            self.assertEqual(admission, before)
        # Bool-as-number behavior is legacy Python behavior, not tightened here.
        admission = self.admission([{"timestamp_ms": 10, "delay_km": True, "doppler_hz": False}])
        self.assertEqual(module.admitted_truth(admission), {10: (1.0, 0.0)})

    def test_empty_messages_remain_caller_specific(self):
        for accept, message in ((module.admitted_truth,
                "map diagnostics require valid admission truth samples"),
                (module.SCORE.admitted_truth, "admission contains no valid truth samples")):
            with self.assertRaisesRegex(ValueError, "^" + message + "$"):
                accept({})

    def test_bad_endpoints_nonfinite_and_conflicting_truth_still_fail_closed(self):
        cases = [
            (self.admission(endpoints=[None]), "admitted CPI has no timestamp"),
            (self.admission(rows=[]), "admitted CPI has no exact evaluation truth sample"),
            (self.admission(rows=[{"timestamp_ms": "10", "delay_km": 1, "doppler_hz": 2}]),
             "admitted truth sample has no integer timestamp"),
        ]
        for invalid in (float("nan"), float("inf"), -float("inf")):
            cases.append((self.admission(rows=[{"timestamp_ms": 10, "delay_km": invalid,
                "doppler_hz": 2}]), "admitted CPI has no exact evaluation truth sample"))
        conflict = self.admission()
        conflict["captures"]["second"] = {"valid": True, "cpis": [{"timestamp_ms": 10}],
            "truth_samples": [{"timestamp_ms": 10, "delay_km": 9, "doppler_hz": 2.5}]}
        cases.append((conflict, "conflicting admitted truth at one CPI endpoint"))
        for admission, message in cases:
            for accept in (module.admitted_truth, module.SCORE.admitted_truth):
                with self.subTest(message=message, accept=accept.__name__), self.assertRaisesRegex(ValueError, message):
                    accept(admission)

    def test_product_timestamps_select_cpis_from_boundary_timeline(self):
        products = {name: [{'timestamp': 1503}, {'timestamp': 2003}]
                    for name in ('detection', 'track', 'timing')}
        timeline = {'frames': [
            {'timestamp_ms': 1000, 'boundary': True},
            {'timestamp_ms': 1500, 'boundary': False},
            {'timestamp_ms': 2000, 'boundary': False}]}
        self.assertEqual([row['timestamp_ms'] for row in
            module.align_product_timeline(products, timeline)], [1500, 2000])

    def test_cycle_evidence_timing_rows_are_not_publication_products(self):
        timings = [{'timestamp': 1503}, {'timestamp': 1503, 'cycleEvidenceOnly': True},
                   {'timestamp': 2003}, {'timestamp': 2003, 'cycleEvidenceOnly': True}]
        publication = [row for row in timings if row.get('cycleEvidenceOnly') is not True]
        products = {'detection': [{'timestamp': 1503}, {'timestamp': 2003}],
                    'track': [{'timestamp': 1503}, {'timestamp': 2003}],
                    'timing': publication}
        self.assertEqual(len(module.align_product_timeline(products,
            {'frames': [{'timestamp_ms': 1000}, {'timestamp_ms': 1500},
                        {'timestamp_ms': 2000}]})), 2)

    def test_product_timeline_join_fails_on_shift_or_product_disagreement(self):
        products = {name: [{'timestamp': 1500}]
                    for name in ('detection', 'track', 'timing')}
        with self.assertRaisesRegex(ValueError, 'more than one boundary'):
            module.align_product_timeline(products,
                {'frames': [
                    {'timestamp_ms': 500}, {'timestamp_ms': 1000},
                    {'timestamp_ms': 1500}]})
        products['track'].append({'timestamp': 2000})
        with self.assertRaisesRegex(ValueError, 'counts differ'):
            module.align_product_timeline(products,
                {'frames': [{'timestamp_ms': 1500}]})

    def test_product_timeline_join_refuses_reversed_endpoints(self):
        products = {name: [{'timestamp': 2000}, {'timestamp': 1500}]
                    for name in ('detection', 'track', 'timing')}
        with self.assertRaisesRegex(ValueError, 'strictly chronological'):
            module.align_product_timeline(products, {'frames': [
                {'timestamp_ms': 2000}, {'timestamp_ms': 1500}]})


class SourceReceiptContract(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.digest = 'a' * 64
        self.profile = profile_fixture()
        self.profile['process']['data'] = {'cpi': .5, 'buffer': 2}
        self.metadata = {'sampleRate': 2400000, 'samplesPerChannel': 3611264}
        self.receipt = self.root/'receipt.json'
        self.receipt.write_text(json.dumps({
            'schema': 'vectorwarp-retrospective-mchq-derivative-v1',
            'derivative': {'iq_sha256': self.digest},
            'slice': {'source_contiguous': True,
                      'header_contract_validated_every_frame': True,
                      'source_samples_per_channel': 3611264}}))

    def products(self):
        rows = {}
        for name in ('detection', 'track'):
            rows[name] = [
                {'capture_sample_position_available': True,
                 'capture_first_input_sample': first,
                 'capture_end_input_sample': first + 1199999}
                for first in (500, 1200500, 2400500)]
        rows['timing'] = [
            {'captureSamplePositionAvailable': True,
             'captureFirstEpochSample': first,
             'captureEndEpochSample': first + 1200000}
            for first in (500, 1200500, 2400500)]
        return rows

    def test_exact_complete_cpis_tail_and_product_intervals(self):
        contract = module.source_receipt_contract(
            self.receipt, self.digest, self.metadata, self.profile)
        self.assertEqual((contract['expected_complete_cpis'],
                          contract['expected_trailing_samples']), (3, 11264))
        final = {'state': 'complete', 'positionSamples': 3611264,
                 'totalSamples': 3611264, 'trailingSamples': 11264}
        result = module.validate_source_products(self.products(), final, contract)
        self.assertTrue(result['contiguous'])

    def test_missing_or_duplicated_interval_refused(self):
        contract = module.source_receipt_contract(
            self.receipt, self.digest, self.metadata, self.profile)
        final = {'state': 'complete', 'positionSamples': 3611264,
                 'totalSamples': 3611264, 'trailingSamples': 11264}
        for first in (1200501, 500):
            products = self.products()
            products['track'][1]['capture_first_input_sample'] = first
            products['track'][1]['capture_end_input_sample'] = first + 1199999
            with self.subTest(first=first), self.assertRaises(ValueError):
                module.validate_source_products(products, final, contract)

    def test_receipt_profile_hash_and_tail_mismatch_refused(self):
        with self.assertRaisesRegex(ValueError, 'authenticate'):
            module.source_receipt_contract(
                self.receipt, 'b' * 64, self.metadata, self.profile)
        bad_metadata = dict(self.metadata, sampleRate=1200000)
        with self.assertRaisesRegex(ValueError, 'sample contract differs'):
            module.source_receipt_contract(
                self.receipt, self.digest, bad_metadata, self.profile)
        contract = module.source_receipt_contract(
            self.receipt, self.digest, self.metadata, self.profile)
        final = {'state': 'complete', 'positionSamples': 3611264,
                 'totalSamples': 3611264, 'trailingSamples': 0}
        with self.assertRaisesRegex(ValueError, 'EOF sample/tail'):
            module.validate_source_products(self.products(), final, contract)

    def test_source_mode_rejects_admission(self):
        stderr = io.StringIO()
        argv = ['--binary', 'b', '--recording', 'r', '--metadata', 'm',
                '--profile', 'p', '--source-receipt', str(self.receipt),
                '--admission', 'a', '--sha256', self.digest, '--output', 'o']
        with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit):
            module.parse_args(argv)
        self.assertIn('cannot be combined with admission', stderr.getvalue())


class ResidentSnapshotConfiguration(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.directory = self.root/'snapshots'
        self.directory.mkdir()
        self.profile = profile_fixture()
        self.profile_path = self.root/'profile.json'
        self.profile_path.write_text(json.dumps(self.profile))
        self.recording = self.root/'recording.mchq'
        self.recording.write_bytes(b'unit-test bytes, not replayed')
        self.source_hash = module.file_sha256(self.recording)
        self.rf_hash = module.file_sha256(self.profile_path)
        self.metadata = self.root/'metadata.json'
        self.metadata.write_text(json.dumps({'dataSha256': self.source_hash}))
        self.snapshot = {
            'enabled': True, 'output_directory': str(self.directory),
            'max_frames': 20, 'max_bytes': 512 << 20,
            'source_sha256': self.source_hash,
            'rf_profile_file': str(self.profile_path),
            'rf_profile_sha256': self.rf_hash,
        }

    def config(self, acceleration=None, snapshot=None, profile=None):
        return module.configuration(
            self.recording, profile or self.profile, 1234, {'map': 1235},
            acceleration, resident_snapshot=snapshot)

    def args(self, overrides=None, acceleration='gpu-resident'):
        flags = {
            '--binary': str(self.root/'not-executed'),
            '--recording': str(self.recording), '--metadata': str(self.metadata),
            '--profile': str(self.profile_path), '--timeline': str(self.root/'timeline.json'),
            '--sha256': self.source_hash, '--output': str(self.root/'result.json'),
            '--acceleration': acceleration,
            '--resident-snapshot-directory': str(self.directory),
            '--resident-snapshot-max-frames': '20',
            '--resident-snapshot-max-bytes': str(512 << 20),
            '--resident-snapshot-rf-profile': str(self.profile_path),
            '--resident-snapshot-rf-profile-sha256': self.rf_hash,
        }
        flags.update(overrides or {})
        return [part for key, value in flags.items() if value is not None
                for part in (key, str(value))]

    def assert_cli_rejected(self, arguments):
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as result:
                module.parse_args(arguments)
        self.assertEqual(result.exception.code, 2)

    def test_default_cpu_and_gpu_config_unchanged_and_no_export_key(self):
        before = copy.deepcopy(self.profile)
        for acceleration in ('cpu', 'gpu'):
            config = self.config(acceleration)
            self.assertNotIn('resident_snapshot', config['capture']['replay'])
            self.assertEqual(config['capture']['replay'], {
                'state': True, 'loop': False, 'file': str(self.recording),
                'format': 'auto', 'provenance': 'legacy-unqualified',
                'channel_count': 5, 'reference_channel': 0,
                'surveillance_channels': [0, 1, 2, 3, 4]})
            expected = copy.deepcopy(self.profile['process'])
            expected['performance']['acceleration'] = acceleration
            self.assertEqual(config['process'], expected)
        self.assertEqual(self.profile, before)

    def test_relative_recording_is_resolved_before_isolated_processor_start(self):
        previous = Path.cwd()
        try:
            os.chdir(self.root)
            config = module.configuration(Path('recording.mchq'), self.profile,
                1234, {'map': 1235}, 'cpu')
        finally:
            os.chdir(previous)
        self.assertEqual(config['capture']['replay']['file'], str(self.recording))
        self.assertEqual(config['save']['path'], str(self.root))

    def test_native_replay_receives_external_geographic_trust_pins(self):
        profile = copy.deepcopy(self.profile); profile.pop('location')
        for mode in ('cpu', 'gpu', 'gpu-resident'):
            config = module.configuration(self.recording, profile, 1234, {'map': 1235},
                mode,
                resident_snapshot=self.snapshot if mode == 'gpu-resident' else None,
                recording_sha256=self.source_hash, acquisition_sha256='c' * 64)
            self.assertEqual(config['capture']['replay']['recording_sha256'], self.source_hash)
            self.assertEqual(config['capture']['replay']['acquisition_sha256'], 'c' * 64)
        self.assert_cli_rejected(self.args({'--acquisition-sha256': 'untrusted'}))

    def test_array_reference_topology_is_preserved_at_native_replay_seam(self):
        profile = copy.deepcopy(self.profile)
        profile['capture']['reference_mode'] = 'array_eigenbeam'
        profile['capture']['reference_channels'] = [0, 1, 2, 3, 4]
        config = self.config('gpu-resident', self.snapshot, profile)
        expected = {'reference_mode': 'array_eigenbeam',
                    'reference_channels': [0, 1, 2, 3, 4]}
        for key, value in expected.items():
            self.assertEqual(config['capture']['device'][key], value)
            self.assertEqual(config['capture']['replay'][key], value)
        self.assertIsNot(config['capture']['replay']['reference_channels'],
                         profile['capture']['reference_channels'])

    def test_default_replay_preserves_all_processing_without_translation(self):
        profile = copy.deepcopy(self.profile)
        profile['process']['reference_synthesis'].update(
            target_protection_enabled=False,
            target_protection_beams=24,
            target_protection_beam_index=9)
        profile['process']['performance'].update(surveillance_workers=3, lane_workers=2)
        before = copy.deepcopy(profile)
        config = self.config(profile=profile)
        self.assertEqual(config['process'], profile['process'])
        self.assertIsNot(config['process'], profile['process'])
        self.assertEqual(profile, before)
        expected = module.process_identity(profile['process'])
        module.require_process_identity(config, expected)
        config['process']['detection']['track_before_detect']['fractional_delay'] = False
        with self.assertRaisesRegex(ValueError, 'changed after admission'):
            module.require_process_identity(config, expected)

    def test_replay_math_override_flags_are_unavailable(self):
        for flag, value in (('--diagnostic-cpu-fusion', None), ('--diagnostic-delay-max', '4'),
                ('--diagnostic-doppler-min', '-1'), ('--diagnostic-doppler-max', '1'),
                ('--diagnostic-clutter-delay-max', '5'), ('--stationary-clutter', 'off'),
                ('--protection-beams', '12'), ('--protection-index', '1')):
            with self.subTest(flag=flag):
                self.assert_cli_rejected(self.args() + [flag] + ([] if value is None else [value]))

    def test_complex_cutout_is_explicit_bounded_and_replay_only(self):
        output = self.root/'target.vwcut'
        args = module.parse_args([
            '--binary', str(self.root/'unused'), '--recording', str(self.recording),
            '--metadata', str(self.metadata), '--profile', str(self.profile_path),
            '--timeline', str(self.root/'timeline.json'), '--sha256', self.source_hash,
            '--output', str(self.root/'result.json'), '--complex-cutout', str(output),
            '--complex-cutout-delay-km', '40.2', '--complex-cutout-doppler-hz', '-92'])
        options = module.complex_cutout_options(args)
        self.assertEqual(options, {'state': True, 'path': str(output),
            'delay_km': 40.2, 'doppler_hz': -92.0, 'delay_radius_bins': 8,
            'doppler_radius_bins': 8, 'max_frames': 128, 'max_mb': 64})
        config = module.configuration(self.recording, self.profile, 1234,
            {'map': 1235}, 'cpu',
            complex_cutout=options)
        self.assertEqual(config['save']['complex_cutout'], options)
        self.assertIsNot(config['save']['complex_cutout'], options)

    def test_partial_or_existing_complex_cutout_is_rejected(self):
        base = ['--binary', str(self.root/'unused'), '--recording', str(self.recording),
            '--metadata', str(self.metadata), '--profile', str(self.profile_path),
            '--timeline', str(self.root/'timeline.json'), '--sha256', self.source_hash,
            '--output', str(self.root/'result.json')]
        self.assert_cli_rejected(base + ['--complex-cutout', str(self.root/'new')])
        existing = self.root/'existing'; existing.write_text('preserve')
        self.assert_cli_rejected(base + ['--complex-cutout', str(existing),
            '--complex-cutout-delay-km', '1', '--complex-cutout-doppler-hz', '2'])
        self.assertEqual(existing.read_text(), 'preserve')

    def test_manifold_export_is_bounded_authenticated_and_enables_native_evidence(self):
        output = self.root/'manifold-evidence.jsonl'
        base = ['--binary', str(self.root/'unused'), '--recording', str(self.recording),
            '--metadata', str(self.metadata), '--profile', str(self.profile_path),
            '--timeline', str(self.root/'timeline.json'), '--sha256', self.source_hash,
            '--output', str(self.root/'result.json'), '--manifold-evidence-export', str(output)]
        self.assert_cli_rejected(base)
        self.assert_cli_rejected(base + ['--acquisition-sha256', 'c' * 64])
        args = module.parse_args(base + ['--acquisition-sha256', 'c' * 64,
                                        '--binary-sha256', 'd' * 64])
        options = module.manifold_export_options(args)
        self.assertEqual(options, {'path': output, 'max_bytes': 64 << 20})
        config = module.configuration(self.recording, self.profile, 1234,
            {'map': 1235, 'manifold': 1236}, 'cpu', recording_sha256=self.source_hash,
            acquisition_sha256='c' * 64, manifold_evidence_export=True)
        self.assertEqual(config['process']['bearing']['manifold_recorder']['enabled'], 'on')
        self.assertFalse(output.exists())

    def test_manifold_export_rejects_legacy_rounding_and_preserves_new_numbers(self):
        target = self.root/'new-manifold.jsonl'
        options = {'path': target, 'max_bytes': 4096}
        row = {'schema': 'vectorwarp-manifold-evidence-v2',
               'actual_gain_db': [7.699999809265137], 'response': [[1e-20, .12345678901234567]]}
        with self.assertRaisesRegex(ValueError, 'full-precision producer contract'):
            module.write_manifold_export([row], options)
        self.assertFalse(target.exists())
        row['precision_contract'] = 'binary64-json-roundtrip-v1'
        with self.assertRaisesRegex(ValueError, '64 MiB bound'):
            module.write_manifold_export([row], {**options, 'max_bytes': 1})
        payload = module.write_manifold_export([row], options)
        self.assertEqual(json.loads(payload), row)
        with self.assertRaises(FileExistsError):
            module.write_manifold_export([row], options)
        self.assertEqual(target.read_bytes(), payload)

    def test_ordinary_replay_preserves_inherited_manifold_recorder(self):
        profile = copy.deepcopy(self.profile)
        profile['process']['bearing'] = {'manifold_recorder': {'enabled': 'on', 'path': '/live/only'}}
        before = copy.deepcopy(profile)
        config = module.configuration(self.recording, profile, 1234, {'map': 1235},
            'cpu')
        self.assertEqual(config['process']['bearing'], profile['process']['bearing'])
        self.assertEqual(profile, before)

    def test_existing_or_relative_manifold_export_is_preserved_and_rejected(self):
        base = ['--binary', str(self.root/'unused'), '--recording', str(self.recording),
            '--metadata', str(self.metadata), '--profile', str(self.profile_path),
            '--timeline', str(self.root/'timeline.json'), '--sha256', self.source_hash,
            '--output', str(self.root/'result.json'), '--acquisition-sha256', 'c' * 64]
        self.assert_cli_rejected(base + ['--manifold-evidence-export', 'relative.jsonl'])
        existing = self.root/'existing-manifold.jsonl'; existing.write_text('preserve')
        self.assert_cli_rejected(base + ['--manifold-evidence-export', str(existing)])
        self.assertEqual(existing.read_text(), 'preserve')

    def test_resident_export_is_exact_and_does_not_disable_native_statistics(self):
        before = copy.deepcopy(self.profile)
        config = self.config('gpu-resident', self.snapshot)
        self.assertEqual(config['capture']['replay']['resident_snapshot'], self.snapshot)
        self.assertIsNot(config['capture']['replay']['resident_snapshot'], self.snapshot)
        self.assertTrue(config['capture']['replay']['state'])
        self.assertFalse(config['capture']['replay']['loop'])
        for field in ('surveillance_fusion', 'detection', 'tracker', 'reference_synthesis'):
            self.assertEqual(config['process'][field], self.profile['process'][field])
        self.assertEqual(self.profile, before)

    def test_offline_replay_does_not_silently_strip_or_disable_profile_fields(self):
        profile = copy.deepcopy(self.profile)
        profile['process']['detection']['live_temporal_shadow'] = {
            'enabled': True, 'artifact_only': True, 'max_cpis': 4,
        }
        profile['process']['tracker']['track_guided_shadow'] = {'enable': True}
        profile['process']['bearing'] = {
            'frequency_resolved_shadow': {'enabled': True},
            'manifold_automation': {'enabled': True}}
        profile['process']['surveillance_fusion']['detection_manifold_automation'] = {
            'enabled': True}
        profile['process']['evidence'] = {'causal_funnel': {
            'enabled': True, 'max_candidates': 32,
        }}
        before = copy.deepcopy(profile)
        config = self.config('gpu-resident', self.snapshot, profile=profile)
        self.assertEqual(config['process'], profile['process'])
        self.assertEqual(profile, before)

    def test_resident_replay_does_not_require_snapshot_observation(self):
        self.assertNotIn('resident_snapshot', self.config('gpu-resident')['capture']['replay'])
        for acceleration in ('cpu', 'gpu'):
            with self.subTest(acceleration=acceleration), self.assertRaises(ValueError):
                self.config(acceleration, self.snapshot)

    def run_product_fixture(self, products, *, export=True, tracker=False, exported_frames=2):
        self.profile['process']['tracker']['enable'] = tracker
        self.profile_path.write_text(json.dumps(self.profile))
        overrides = {'--resident-snapshot-rf-profile-sha256': module.file_sha256(self.profile_path)}
        if not export:
            overrides = {flag: None for flag in self.args() if flag.startswith('--resident-snapshot-')}
        args = module.parse_args(self.args(overrides))
        args.binary.write_bytes(b'fixture binary, never executed')
        args.timeline.write_text(json.dumps({
            'schema': 'vectorwarp-recording-timeline-v1',
            'sample_rate_hz': 2400000,
            'start_ms': 1000,
            'end_ms': 2000,
            'frames': [
                {'timestamp_ms': 1000}, {'timestamp_ms': 1500},
                {'timestamp_ms': 2000}],
        }))
        with patch.object(module.SESSION, 'ReplaySession') as factory, \
             patch.dict(os.environ, {'BLAH2_GPU_DEVICE': 'fixture-device'}):
            session = factory.return_value.__enter__.return_value
            session.status.port = 1234
            session.status.snapshot.return_value = [{'state': 'finished'}]
            session.sinks.ports.return_value = {'detection': 1235, 'track': 1236, 'timing': 1237}
            session.receipt = {}

            def execute(config):
                root = factory.call_args.args[1]
                (root/'config.json').write_text(json.dumps(config))
                (root/'processor.log').write_text('')
                if export:
                    for frame in range(1, exported_frames + 1):
                        self.write_snapshot_pair(frame)
                return products

            session.execute.side_effect = execute
            return module.run(args)

    def test_snapshot_export_with_disabled_tracker_retains_empty_track_stream(self):
        products = {'detection': [{}, {}], 'timing': [{}, {}], 'track': []}
        result = self.run_product_fixture(products)
        self.assertEqual(result['frames']['track'], [])
        self.assertEqual(result['resident_snapshot_export']['exported_frames'], 2)
        self.assertEqual(json.loads((self.root/'result.json').read_text()), result)

    def test_missing_tracks_still_fail_without_export_and_explicitly_disabled_tracker(self):
        for export, tracker in ((False, False), (True, True), (True, None), (True, 0)):
            with self.subTest(export=export, tracker=tracker):
                # Refusals occur after the fixture process, so give each attempt an empty export directory.
                for path in self.directory.iterdir():
                    path.unlink()
                with self.assertRaisesRegex(ValueError, 'track products are empty'):
                    self.run_product_fixture({'detection': [{}, {}], 'timing': [{}, {}], 'track': []},
                                             export=export, tracker=tracker)
                self.assertFalse((self.root/'result.json').exists())

    def test_snapshot_only_export_still_requires_other_products_and_complete_snapshots(self):
        cases = [({'detection': [], 'timing': [{}, {}], 'track': []}, 2, 'detection products are empty'),
                 ({'detection': [{}, {}], 'timing': [], 'track': []}, 2, 'timing products are empty'),
                 ({'detection': [{}, {}], 'timing': [{}], 'track': []}, 2, 'counts differ'),
                 ({'detection': [{}, {}], 'timing': [{}, {}], 'track': [{}]}, 2, 'counts differ'),
                 ({'detection': [{}, {}], 'timing': [{}, {}], 'track': None}, 2, 'track products are empty'),
                 ({'detection': [{}, {}], 'timing': [{}, {}], 'track': []}, 1, 'missing, incomplete')]
        for products, exported_frames, message in cases:
            with self.subTest(products=products, exported_frames=exported_frames):
                for path in self.directory.iterdir():
                    path.unlink()
                with self.assertRaisesRegex(ValueError, message):
                    self.run_product_fixture(products, exported_frames=exported_frames)
                self.assertFalse((self.root/'result.json').exists())

    def test_resident_rejects_incomplete_or_multi_lane_profile(self):
        for complete in (False, None):
            profile = copy.deepcopy(self.profile)
            profile['configuration_complete'] = complete
            with self.subTest(complete=complete), self.assertRaises(ValueError):
                self.config('gpu-resident', self.snapshot, profile=profile)
        profile = copy.deepcopy(self.profile)
        profile['process']['multi_illuminator'] = {'enabled': True}
        with self.assertRaises(ValueError):
            self.config('gpu-resident', self.snapshot, profile=profile)

    def test_every_export_field_required_and_disabled_not_accepted(self):
        for key in self.snapshot:
            snapshot = dict(self.snapshot)
            del snapshot[key]
            with self.subTest(key=key), self.assertRaises(ValueError):
                module.validate_resident_snapshot(snapshot)
        for updates in ({'enabled': False}, {'enabled': 1}, {'unknown': 1}):
            with self.subTest(updates=updates), self.assertRaises(ValueError):
                module.validate_resident_snapshot(dict(self.snapshot, **updates))

    def test_native_frame_and_per_frame_byte_limits(self):
        for key, values in {
            'max_frames': (None, False, 0, -1, 129, 2.0),
            'max_bytes': (None, True, 0, 2047, (512 << 20)+1, 2048.0),
        }.items():
            for value in values:
                with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                    module.validate_resident_snapshot(dict(self.snapshot, **{key: value}))
        for frames, size in ((1, 2048), (128, 512 << 20)):
            module.validate_resident_snapshot(dict(self.snapshot, max_frames=frames, max_bytes=size))

    def write_snapshot_pair(self, frame, *, version=1, size=512,
                            magic=0x4c525744, declared_size=None, channels=5):
        path = self.directory/f'resident-frame-{frame}-{frame}.vwrps'
        path.write_bytes(bytes(module.RESIDENT_SNAPSHOT_HEADER_BYTES))
        lineage = struct.pack('<4I', magic, version,
                              size if declared_size is None else declared_size, channels)
        Path(str(path)+'.vwrl').write_bytes(lineage+bytes(size-len(lineage)))
        return path

    def test_receipt_accepts_legacy_and_retained_lineage_envelopes(self):
        self.write_snapshot_pair(1)
        self.write_snapshot_pair(2, version=2, size=1024)
        receipt = module.resident_snapshot_receipt(self.snapshot, 2)
        self.assertEqual(receipt['exported_frames'], 2)
        self.assertEqual([(entry['lineage_version'], entry['lineage_bytes'])
                          for entry in receipt['files']], [(1, 512), (2, 1024)])
        self.assertEqual(receipt['maximum_total_bytes_including_lineage'],
                         self.snapshot['max_frames']*(self.snapshot['max_bytes']+1024))
        for entry in receipt['files']:
            self.assertEqual(entry['lineage_sha256'], module.file_sha256(Path(entry['lineage'])))
        self.assertIn('native snapshot decoding still required', receipt['validation'])

    def test_receipt_rejects_wrong_lineage_version_size_or_envelope(self):
        for invalid in ({'version': 2}, {'version': 1, 'size': 1024},
                        {'version': 0}, {'version': 3, 'size': 1024},
                        {'size': 511}, {'size': 1025}, {'magic': 0},
                        {'declared_size': 1024}, {'channels': 0}, {'channels': 9}):
            with self.subTest(invalid=invalid):
                self.write_snapshot_pair(1, **invalid)
                with self.assertRaisesRegex(ValueError, 'lineage'):
                    module.resident_snapshot_receipt(self.snapshot, 1)

    def test_receipt_still_requires_complete_frame_prefix_and_pairs(self):
        path = self.write_snapshot_pair(2, version=2, size=1024)
        with self.assertRaisesRegex(ValueError, 'complete declared frame prefix'):
            module.resident_snapshot_receipt(self.snapshot, 1)
        Path(str(path)+'.vwrl').unlink()
        with self.assertRaisesRegex(ValueError, 'missing, incomplete'):
            module.resident_snapshot_receipt(self.snapshot, 1)

    def test_output_directory_must_exist_be_absolute_and_empty(self):
        for directory in ('relative-snapshots', str(self.root/'missing'), str(self.profile_path)):
            with self.subTest(directory=directory), self.assertRaises(ValueError):
                module.validate_resident_snapshot(dict(self.snapshot, output_directory=directory))
        self.assertFalse((self.root/'missing').exists())
        marker = self.directory/'preserved'
        marker.write_text('existing data')
        with self.assertRaisesRegex(ValueError, 'empty'):
            module.validate_resident_snapshot(self.snapshot)
        self.assertEqual(marker.read_text(), 'existing data')

    def test_source_and_rf_hashes_fail_closed(self):
        for key in ('source_sha256', 'rf_profile_sha256'):
            for value in ('', '0'*64, 'x'*64, 'a'*63, None):
                with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                    module.validate_resident_snapshot(dict(self.snapshot, **{key: value}))
        with self.assertRaisesRegex(ValueError, 'mismatch'):
            module.validate_resident_snapshot(dict(self.snapshot, rf_profile_sha256='a'*64))

    def test_rf_profile_must_exist_and_be_absolute(self):
        for path in ('profile.json', str(self.root/'missing.json'), str(self.directory)):
            with self.subTest(path=path), self.assertRaises(ValueError):
                module.validate_resident_snapshot(dict(self.snapshot, rf_profile_file=path))

    def test_cli_default_preserves_recorded_backend_without_export(self):
        args = module.parse_args([
            '--binary', 'unused', '--recording', 'unused', '--metadata', 'unused',
            '--profile', 'unused', '--timeline', 'unused', '--sha256', 'unused',
            '--output', 'unused'])
        self.assertIsNone(args.acceleration)
        self.assertIsNone(module.resident_snapshot_options(args))

    def test_cli_complete_export_binds_exact_source_and_rf_profile(self):
        args = module.parse_args(self.args())
        self.assertEqual(module.resident_snapshot_options(args), self.snapshot)

    def test_cli_partial_export_and_wrong_acceleration_rejected(self):
        fields = ('directory', 'max-frames', 'max-bytes', 'rf-profile', 'rf-profile-sha256')
        for name in fields:
            with self.subTest(name=name):
                self.assert_cli_rejected(self.args({'--resident-snapshot-'+name: None}))
        self.assertIsNone(module.resident_snapshot_options(module.parse_args(
            self.args({'--resident-snapshot-'+name: None for name in fields}))))
        for acceleration in ('cpu', 'gpu'):
            self.assert_cli_rejected(self.args(acceleration=acceleration))
        self.assert_cli_rejected(self.args()+['--diagnostic-cpu-fusion'])
        self.assert_cli_rejected(self.args()+['--protection-beams', '12'])

    def test_cli_rf_profile_must_match_profile_actually_used(self):
        unrelated = self.root/'unrelated.json'
        unrelated.write_text('{}')
        self.assert_cli_rejected(self.args({
            '--resident-snapshot-rf-profile': str(unrelated),
            '--resident-snapshot-rf-profile-sha256': module.file_sha256(unrelated)}))
        copy_path = self.root/'byte-identical.json'
        copy_path.write_bytes(self.profile_path.read_bytes())
        args = module.parse_args(self.args({'--resident-snapshot-rf-profile': str(copy_path)}))
        self.assertEqual(module.resident_snapshot_options(args)['rf_profile_file'], str(copy_path))

    def test_cli_validation_never_launches_processor(self):
        with patch.object(module, 'run') as run:
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                module.main(self.args({'--resident-snapshot-max-frames': '129'}))
            run.assert_not_called()

    def test_changed_source_fails_before_sockets_or_process(self):
        args = module.parse_args(self.args())
        self.recording.write_bytes(b'changed')
        with patch.object(module.SESSION, 'StatusServer') as status:
            with patch.object(module.SESSION.subprocess, 'Popen') as process:
                with self.assertRaisesRegex(ValueError, 'recording bytes'):
                    module.run(args)
                status.assert_not_called()
                process.assert_not_called()

    def test_multi_illuminator_recording_is_rejected_before_sockets(self):
        profile = copy.deepcopy(self.profile)
        profile['process']['multi_illuminator'] = {'enabled': True, 'illuminators': [
            {'id': 'one', 'enabled': True}, {'id': 'two', 'enabled': True}]}
        self.profile_path.write_text(json.dumps(profile))
        args = module.parse_args(self.args({
            '--resident-snapshot-rf-profile-sha256': module.file_sha256(self.profile_path)}))
        with patch.object(module.SESSION, 'StatusServer') as status:
            with self.assertRaisesRegex(ValueError, 'single-lane protection replay'):
                module.run(args)
            status.assert_not_called()

    def test_resident_requires_explicit_device_before_sockets_or_process(self):
        args = module.parse_args(self.args())
        for device in ('', 'auto'):
            with self.subTest(device=device), patch.dict(module.os.environ, {'BLAH2_GPU_DEVICE': device}):
                with patch.object(module.SESSION, 'StatusServer') as status:
                    with self.assertRaisesRegex(ValueError, 'BLAH2_GPU_DEVICE'):
                        module.run(args)
                    status.assert_not_called()


if __name__ == '__main__':
    unittest.main()
