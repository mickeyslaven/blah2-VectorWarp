"""Bounded real-snapshot CLI receipt and fail-closed search contract."""
import copy
import cmath
import hashlib
import json
import math
import os
from pathlib import Path
import subprocess
import struct
import sys
import tempfile


def sha(data):
    return hashlib.sha256(data).hexdigest()


def native_channel_maps(frames):
    """Decode the sealed fixed-anchor CAF and its source-only pilot."""
    rows, columns, samples, hop = 17, 49, 1088, 512
    maps, power_maps = [], []
    for path in frames:
        data = path.read_bytes()
        offsets = {kind: struct.unpack_from('<QQ', data, 512 + 24 * (kind - 1) + 8)[0]
                   for kind in (13, 14, 15)}
        raw = [complex(*struct.unpack_from('<dd', data, offsets[14] + 16 * n)) for n in range(samples)]
        reference = [complex(*struct.unpack_from('<dd', data, offsets[15] + 16 * n)) for n in range(samples)]
        pilot = sum(a * b.conjugate() for a, b in zip(raw, reference))
        correction = pilot.conjugate() / abs(pilot)
        native = [complex(*struct.unpack_from('<ff', data, offsets[13] +
                  8 * (column * rows + (row + rows // 2 + 1) % rows)))
                  for row in range(rows) for column in range(columns)]
        maps.append([value * correction for value in native])
        # NC consumes the immutable projection before pilot correction. FP32
        # components have exact FP64 products; preserve canonical sum order.
        power_maps.append([value.real * value.real + value.imag * value.imag for value in native])
    return maps, power_maps


def paired_peaks(output, frames, allowed_cells=None):
    """Independent sealed-CAF oracle for this zero-motion, fixed-channel fixture."""
    rows, columns, samples, hop = 17, 49, 1088, 512
    maps, power_maps = native_channel_maps(frames)
    receipts, one_ulp_cases = [], 0
    for line in output.splitlines():
        if not line.startswith('peak_result '):
            continue
        encoded = line.split(' ', 1)[1]
        envelope = json.loads(encoded)
        assert envelope['receipt_sha256'] == sha(encoded.split(',"receipt":', 1)[1][:-1].encode())
        report = envelope['receipt']; receipts.append(report)
        frame = report['frame']
        assert report['schema'] == 'vectorwarp-coherent-paired-peak-v2' and not report['null_calibrated']
        assert report['comparison'] == 'same_native_cell; independently_selected_motion_paths; uncalibrated_no_winner_claim'
        assert report['snapshot_sha256'] == sha(frames[frame - 1].read_bytes())
        assert len(report['configuration_sha256']) == 64 and report['rate_index'] == 0
        for bank in report['banks']:
            depth, peak = bank['depth'], bank['peak']
            assert bank['ready'] == (frame >= depth)
            if not bank['ready']:
                assert peak is None
                continue
            assert peak is not None and (allowed_cells is None or peak['cell'] in allowed_cells)
            row, column = divmod(peak['cell'], columns)
            assert (peak['row'], peak['column'], peak['delay_bins'], peak['doppler_hz']) == (
                row, column, column - 24, row - 8)
            assert peak['delay_motion'] == peak['doppler_motion'] == 0
            phase = [0, *range(-depth, 0), *range(1, depth)][peak['phase_trial']]
            assert peak['phase_offset_hz'] == phase * samples / (2 * depth * hop)
            values = [maps[frame - 1 - age][peak['cell']] for age in range(depth)]
            coherent_sum = sum(value * cmath.exp(2j * math.pi *
                (row - 8 + peak['phase_offset_hz']) * age * hop / samples)
                for age, value in enumerate(values))
            expected = coherent_sum / math.sqrt(depth)
            expected_coherence = abs(coherent_sum) ** 2 / (depth * sum(abs(value) ** 2 for value in values))
            assert abs(complex(*peak['complex_amplitude']) - expected) <= 2e-10 * max(1, abs(expected))
            assert math.isclose(peak['amplitude'], abs(expected), rel_tol=2e-10, abs_tol=2e-10)
            assert math.isclose(peak['power'], abs(expected) ** 2, rel_tol=4e-10, abs_tol=4e-10)
            assert abs(peak['coherence'] - expected_coherence) < 2e-10
            peer = peak['same_cell_noncoherent']
            expected_nc_power = 0.0
            for age in range(depth):
                expected_nc_power += power_maps[frame - 1 - age][peak['cell']]
            expected_nc_power /= depth
            assert peer['valid'] and peer['depth'] == depth
            assert peer['cell'] == peak['cell']
            assert peer['delay_motion'] == peer['doppler_motion'] == 0
            assert peer['power'] == expected_nc_power, 'Serialized NC power lost canonical detectorPower precision'
            reconstructed = math.sqrt(expected_nc_power) ** 2
            one_ulp_cases += abs(reconstructed - expected_nc_power) == math.ulp(expected_nc_power)
            assert math.isclose(peer['amplitude'], math.sqrt(expected_nc_power), rel_tol=2e-10, abs_tol=2e-10)
            assert abs(complex(*peer['complex_amplitude']) - math.sqrt(expected_nc_power)) <= 2e-10 * max(1, math.sqrt(expected_nc_power))
            assert peer['epoch'] == '3' and peer['newest_sequence'] == str(frame)
            assert len(peer['support']) == depth
            assert peak['epoch'] == '3' and peak['newest_sequence'] == str(frame)
            assert peak['sample_rate_hz'] == samples and len(peak['support']) == depth
            for age, source in enumerate(peak['support']):
                first = 9007199254741001 + (frame - 1 - age) * hop
                assert source == dict(sequence=str(frame - age), first_sample=str(first), end_sample=str(first + samples))
                assert peer['support'][age] == source
    assert len(receipts) == len(frames)
    assert one_ulp_cases, 'Fixture must distinguish exact detectorPower from sqrt(power) squared by one ULP'
    return receipts


def trajectory_audit(output, frames, grid):
    """Inverse native DFT then direct DTFT: independent of production weights."""
    encoded, = [line.split(' ', 1)[1] for line in output.splitlines() if line.startswith('trajectory_result ')]
    envelope = json.loads(encoded)
    assert envelope['receipt_sha256'] == sha(encoded.split(',"receipt":', 1)[1][:-1].encode())
    report = envelope['receipt']
    assert report['schema'] == 'vectorwarp-coherent-trajectory-audit-v1'
    assert not report['null_calibrated'] and not report['detector_mutation'] and not report['production_qualified']
    selection = json.loads(next(line.split(' ', 1)[1] for line in output.splitlines()
                                if line.startswith('audit_selection ')))
    expected_trials = [(cell, depth, trial) for cell in selection['cells'] for depth in (2, 4, 8)
                       for trial in grid if depth != 2 or trial[1] == 0]
    assert report['declared_trials'] == len(expected_trials) == len(report['hypotheses'])
    assert 0 < report['projection_work_bound'] <= report['maximum_projection_work'] == 1 << 29
    assert report['readout_deadline_ms'] == 5000
    assert report['input_sha256'] == selection['input_sha256']
    assert report['snapshot_sha256'] == sha(frames[-1].read_bytes())
    assert all(len(report[key]) == 64 for key in ('configuration_sha256', 'executable_sha256'))
    maps, _ = native_channel_maps(frames)
    time_cache = {}

    def dtft(age, column, frequency):
        key = age, column
        if key not in time_cache:
            time_cache[key] = [sum(maps[-1 - age][row * 49 + column] *
                                  cmath.exp(2j * math.pi * (row - 8) * n / 17) for row in range(17)) / 17
                               for n in range(17)]
        return sum(value * cmath.exp(-2j * math.pi * frequency * n / 17)
                   for n, value in enumerate(time_cache[key]))

    def sinc(value):
        return math.sin(math.pi * value) / (math.pi * value) if value else 1.

    supported = 0
    for item, (cell, depth, trial) in zip(report['hypotheses'], expected_trials):
        frequency, curvature, delay = trial
        assert (item['cell'], item['depth'], item['frequency_cycles_per_hop'],
                item['curvature_cycles_per_hop_squared'], item['delay_bins_per_hop']) == (cell, depth, *trial)
        assert item['delay_motion'] == item['doppler_motion'] == 0
        assert len(item['source_intervals']) == depth and item['epoch'] == '3'
        assert item['source_intervals'][0]['sequence'] == str(len(frames))
        if not item['supported']:
            assert item['reason'] == 'trajectory_outside_retained_source_support'
            assert 'samples' not in item
            continue
        supported += 1
        row, column = divmod(cell, 49)
        hop = 512 / 1088
        endpoint, rate = row - 8 + frequency / hop, curvature / hop**2
        expected = []
        for age, sample in enumerate(item['samples']):
            t = -age * hop
            hz, coordinate = endpoint + rate * t, column - delay * age
            if coordinate.is_integer():
                lower = upper = int(coordinate)
            else:
                lower, upper = math.floor(coordinate) - 7, math.floor(coordinate) + 8
            weights = [sinc(coordinate - at) * sinc((coordinate - at) / 8) for at in range(lower, upper + 1)]
            value = sum(weight * dtft(age, at, hz) for weight, at in zip(weights, range(lower, upper + 1))) / sum(weights)
            value *= cmath.exp(2j * math.pi * (-endpoint * t - rate * t*t/2 + rate * t * 8/17))
            expected.append(value)
            assert math.isclose(sample['row'], hz + 8, abs_tol=1e-12)
            assert math.isclose(sample['column'], coordinate, abs_tol=1e-12)
            assert (sample['first_column'], sample['last_column']) == (lower, upper)
            assert abs(complex(*sample['corrected_complex']) - value) < 2e-9 * max(1, abs(value))
        power = sum(abs(value)**2 for value in expected)
        assert abs(complex(*item['complex_amplitude']) - sum(expected) / math.sqrt(depth)) < 2e-8
        assert math.isclose(item['matched_noncoherent_power'], power / depth, rel_tol=2e-9, abs_tol=2e-9)
        assert math.isclose(item['coherence'], abs(sum(expected))**2 / (depth * power), rel_tol=2e-9, abs_tol=2e-9)
    assert report['supported_trials'] == supported > 0
    assert sum(item['projection_work_bound'] for item in report['hypotheses']) == report['projection_work_bound']
    return encoded, report


def dyadic_audit(output, frames, threshold, phase_family=False):
    prefix = 'dyadic_phase_family_result ' if phase_family else 'dyadic_result '
    lines = [line.split(' ', 1)[1] for line in output.splitlines() if line.startswith(prefix)]
    assert len(lines) == 1, 'Dyadic audit must emit only the frozen final frame/rate'
    encoded = lines[0]; envelope = json.loads(encoded)
    assert envelope['receipt_sha256'] == sha(encoded.split(',"receipt":', 1)[1][:-1].encode())
    report = envelope['receipt']
    assert report['schema'] == ('vectorwarp-coherent-dyadic-phase-family-audit-v1' if phase_family
                                else 'vectorwarp-coherent-dyadic-expiry-audit-v1')
    assert report['partition_policy'] == 'fixed-trajectory-longest-admissible-dyadic-8-v1'
    assert report['selection_policy'] == 'frozen-native-nc8-motion-fixed-projection-zero-residual-phase-v1'
    assert report['support_policy'] == 'retain-frozen-selection-exclude-unsupported-fractional-path-v1'
    assert report['minimum_coherence'] == threshold and report['depth'] == 8
    assert not report['null_calibrated'] and not report['detector_mutation'] and not report['production_qualified']
    assert report['frame'] == len(frames) and report['sequence'] == str(len(frames)) and report['rate_index'] == 0
    assert report['snapshot_sha256'] == sha(frames[-1].read_bytes())
    assert len(report['configuration_sha256']) == 64
    selection = json.loads(next(line.split(' ', 1)[1] for line in output.splitlines()
                                if line.startswith('audit_selection ')))
    assert report['input_sha256'] == selection['input_sha256']
    phases = 16 if phase_family else 1
    assert [item['cell'] for item in report['hypotheses']] == [cell for cell in selection['cells'] for _ in range(phases)]
    assert report['selected_hypotheses'] == report['supported_hypotheses'] == len(selection['cells']) * phases
    if phase_family:
        assert report['phase_policy'] == 'fixed-nc8-all-16-residual-phases-v1'
        assert report['selected_cells'] == len(selection['cells'])
        assert report['phase_trials_per_cell'] == 16
        assert report['declared_phase_trials'] == len(selection['cells']) * 16
        assert report['maximum_projected_samples'] == len(selection['cells']) * 128
        assert report['maximum_segment_checks'] == len(selection['cells']) * 240
        assert report['dyadic_partition_shapes_per_phase'] == 26
        assert report['phase_partition_combinations_per_cell'] == 416
        assert report['readout_deadline_ms'] == 5000
    maps, power_maps = native_channel_maps(frames)
    for index, actual in enumerate(report['hypotheses']):
        frozen = selection['dyadic_hypotheses'][index // phases]
        assert actual['supported']
        assert frozen['depth'] == 8 and actual['beam'] == frozen['beam'] == 0
        assert frozen['phase'] == 0 and actual['phase'] == index % phases
        assert actual['lineage']['delay_motion'] == frozen['delay_motion'] == 0
        assert actual['lineage']['doppler_motion'] == frozen['doppler_motion'] == 0
        assert actual['canonical_nc_comparable']
        canonical_sum = 0.0
        for age in range(8):
            canonical_sum += power_maps[-1 - age][actual['cell']]
        canonical_nc = canonical_sum / 8
        assert actual['canonical_noncoherent_power'] == canonical_nc
        assert actual['matched_noncoherent_power'] == canonical_nc
        assert math.isclose(actual['coherent_to_matched_noncoherent_ratio'], actual['score'] / canonical_nc,
                            rel_tol=2e-15, abs_tol=0)
        assert math.isclose(actual['coherent_gain_over_matched_noncoherent_db'],
                            10 * math.log10(actual['score'] / canonical_nc),
                            rel_tol=2e-15, abs_tol=2e-15)
        row, _ = divmod(actual['cell'], 49)
        values = [maps[-1 - age][actual['cell']] * cmath.exp(2j * math.pi * (row - 8) * age * 512 / 1088)
                  for age in range(8)]
        if phase_family:
            phase = actual['phase']
            offset = (0 if phase == 0 else phase - 9 if phase <= 8 else phase - 8) / 16
            assert actual['residual_cycles_per_hop'] == offset
            values = [value * cmath.exp(2j * math.pi * offset * age) for age, value in enumerate(values)]
            energy = sum(abs(value) ** 2 for value in values)
            coherence = min(1., abs(sum(values)) ** 2 / (8 * energy)) if energy else 0.
            assert math.isclose(actual['full_window_coherence'], coherence, rel_tol=2e-12, abs_tol=2e-14)
        expected = []

        def partition(first, length):
            segment = values[first:first + length]
            power = abs(sum(segment)) ** 2 / length
            energy = sum(abs(value) ** 2 for value in segment)
            coherence = min(1., power / energy) if energy else 0.
            if length > 1 and coherence < threshold:
                partition(first, length // 2)
                partition(first + length // 2, length // 2)
            else:
                if length == 1:
                    power = power_maps[-1 - first][actual['cell']]
                expected.append((first, length, power, coherence))

        partition(0, 8)
        assert actual['segment_count'] == len(expected)
        assert 1 <= actual['examined_segments'] <= 15
        assert math.isclose(actual['score'], sum(item[1] * item[2] for item in expected) / 8,
                            rel_tol=4e-10, abs_tol=4e-10)
        if len(expected) == 8:
            assert actual['score'] == canonical_nc
        support = [dict(sequence=str(len(frames) - age),
                        first_sample=str(9007199254741001 + (len(frames) - 1 - age) * 512),
                        end_sample=str(9007199254741001 + (len(frames) - 1 - age) * 512 + 1088))
                   for age in range(8)]
        assert actual['lineage']['epoch'] == '3' and actual['lineage']['support'] == support
        covered = []
        for segment, (first, length, power, coherence) in zip(actual['segments'], expected):
            assert (segment['first_age'], segment['length']) == (first, length)
            assert math.isclose(segment['power'], power, rel_tol=4e-10, abs_tol=4e-10)
            assert math.isclose(segment['coherence'], coherence, rel_tol=4e-10, abs_tol=4e-10)
            assert segment['lineage']['support'] == support[first:first + length]
            if length == 1:
                assert segment['power'] == power
                assert segment['native_cell'] == actual['cell']
            covered.extend(segment['lineage']['support'])
        assert covered == support
    return encoded, report


def main():
    executable, fixture = map(Path, sys.argv[1:])
    environment = {**os.environ, 'OMP_NUM_THREADS': '1', 'OPENBLAS_NUM_THREADS': '1',
                   'VECTORWARP_BENCH_RANGE_WORKERS': '0', 'VECTORWARP_FFTW_PLAN': 'estimate'}
    with tempfile.TemporaryDirectory(prefix='coherent-full-search-') as temporary:
        root = Path(temporary)
        subprocess.run([str(fixture), '--evidence-dir', str(root / 'evidence')],
                       check=True, capture_output=True, timeout=30, env=environment)
        frames = [root / 'evidence' / f'producer-0-{i}.vwrps' for i in range(1, 10)]
        union_command = [str(executable), '--channels', '0,1', '--anchor', '0', '--max-cpis', '8',
                         '--delay-motion', '0', '--doppler-motion', '0', '--refine-phase',
                         '--cfar-union', '.05,1,6,-15,0', *map(str, frames)]
        union = subprocess.run(union_command, env=environment, capture_output=True, text=True, timeout=60)
        assert union.returncode == 0, union.stderr
        union_frames = [line for line in union.stdout.splitlines() if line.startswith('frame=')]
        assert len(union_frames) == 9 and 'union_available=1' in union_frames[-1]
        assert all('union_declared_trials=28' in line for line in union_frames)
        # Direct snapshot union charges the full 49-column input, independently
        # of the later manifest's explicit 31-column search crop.
        assert f'union_declared_search_trials={17 * 49 * 28}' in union_frames[-1]
        assert 'null_calibrated=0' in union.stdout and 'detector_mutation=0' in union.stdout
        assert 'dyadic_result ' not in union.stdout
        paired = paired_peaks(union.stdout, frames)
        # The frame summary is six-digit text; the new receipt retains the
        # selected cell's full-precision power/coherence and exact raw support.
        for line, report in zip(union_frames, paired):
            fields = dict(field.split('=', 1) for field in line.split() if '=' in field)
            for bank in report['banks']:
                if bank['peak'] is not None:
                    assert math.isclose(float(fields[f"depth{bank['depth']}_peak"]),
                                        bank['peak']['amplitude'], rel_tol=6e-6)
        bad_union = list(union_command); bad_union[bad_union.index('--cfar-union') + 1] = '.05,-1,6,-15,0'
        assert subprocess.run(bad_union, env=environment, capture_output=True, timeout=10).returncode
        options = union_command[:-len(frames)]
        parallel = subprocess.run([*options, '--offline-cpu-workers', '4', *map(str, frames)],
                                  env=environment, capture_output=True, text=True, timeout=60)
        assert parallel.returncode == 0, parallel.stderr
        assert 'offline_cpu_workers=4' in parallel.stdout and 'depth8_cpu_workers=' in parallel.stdout
        for value in ('0', '17', '-1', '1.0', '4294967297'):
            bad = [*options, '--offline-cpu-workers', value, *map(str, frames)]
            assert subprocess.run(bad, env=environment, capture_output=True, timeout=10).returncode, value
        for suffix in (['--offline-cpu-workers', '2', '--offline-cpu-workers', '2'],
                       ['--coherent-reduction', 'float32'],
                       ['--coherent-reduction', 'cpu', '--coherent-reduction', 'cpu']):
            assert subprocess.run([*options, *suffix, *map(str, frames)],
                                  env=environment, capture_output=True, timeout=10).returncode
        audit_command = [*options, '--cfar-audit-native', '2', *map(str, frames)]
        audit = subprocess.run(audit_command, env=environment, capture_output=True, text=True, timeout=60)
        assert audit.returncode == 0, audit.stderr
        lines = audit.stdout.splitlines()
        assert lines[0].startswith('audit_selection '), 'Selection was not frozen before history'
        selection = json.loads(lines[0].split(' ', 1)[1])
        assert selection['scope'] == 'one_final_sealed_snapshot_window; frozen_before_audit_history; no_truth_input'
        assert selection['selection_coverage'] == 'bounded_incomplete; not_complete_efficacy_audit'
        assert selection['selection_coherent_outputs_consumed'] is False
        assert selection['strata'] == [1, 2, 4, 8]
        assert selection['snapshot_sha256'] == sha(frames[-1].read_bytes())
        assert selection['sidecar_sha256'] == sha(Path(str(frames[-1]) + '.vwrl').read_bytes())
        assert selection['sequence'] == 9 and selection['requested_cells'] == 2
        pins = selection['inputs']
        assert len(pins) == len(frames)
        for pin, path in zip(pins, frames):
            assert pin['snapshot'] == str(path) and pin['snapshot_sha256'] == sha(path.read_bytes())
            assert pin['sidecar_sha256'] == sha(Path(str(path) + '.vwrl').read_bytes())
        identity = 'native-audit-input-v1\n' + ''.join(
            f"{pin['snapshot_sha256']} {pin['sidecar_sha256']}\n" for pin in pins)
        assert selection['input_sha256'] == sha(identity.encode())
        # The paired experiment now derives both coherent and noncoherent
        # scores from the same fixed complex projection. Selection must remain
        # bounded, unique, ordered and radar-only; it is no longer the old
        # all-zero resident-current-power tie at cells 9 and 10.
        assert len(selection['cells']) == 2
        assert selection['cells'] == sorted(set(selection['cells']))
        assert all(0 <= cell < 17 * 49 for cell in selection['cells'])
        paired_peaks(audit.stdout, frames, set(selection['cells']))
        result_lines = [line[len('audit_result '):] for line in lines if line.startswith('audit_result ')]
        assert len(result_lines) == 1 and not any(line.startswith('union_candidate ') for line in lines)
        assert 'dyadic_result ' not in audit.stdout, 'Dyadic readout must remain disabled by default'
        sealed_audit = result_lines[0]
        payload = sealed_audit.split(',"receipt":', 1)[1][:-1].encode()
        envelope = json.loads(sealed_audit)
        assert envelope['receipt_sha256'] == sha(payload)
        report = envelope['receipt']
        assert report['available'] and report['complete'] and not report['production_qualified']
        # Sparse audit terminals have no qualified GPU reduction contract.
        # CPU execution and uncalibrated scores are expected diagnostics, never
        # whole-search acceptance evidence, even when the audit completes.
        completion = next(line for line in lines if line.startswith('COMPLETE '))
        assert 'gpu_execution=0' in completion and 'null_calibrated=0' in completion
        assert 'detector_mutation=0' in completion
        assert all(f'depth{depth}_gpu=0' in line for line in lines if line.startswith('frame=')
                   for depth in (2, 4, 8))
        assert report['selection_snapshot_sha256'] == selection['snapshot_sha256']
        assert report['input_sha256'] == selection['input_sha256']
        assert report['declared_trials'] == report['ready_trials'] == 28
        assert abs(report['hypothesis_pfa'] - .05 * .25 / 28) < 1e-16
        assert len(report['cells']) == 6
        assert {(cell['cell'], cell['depth']) for cell in report['cells']} == {
            (cell, depth) for cell in selection['cells'] for depth in (2, 4, 8)}
        for cell in report['cells']:
            assert cell['newest_sequence'] == 9 and len(cell['support']) == cell['depth']
            assert cell['examined'] == cell['depth'] * 2
            assert cell['maximum_ratio'] is not None and cell['maximum_power'] is not None
            assert cell['guided_winner'] is not None and cell['guided_maximum_ratio'] is not None
        dyadic_options = [*options, '--cfar-audit-native', '2', '--dyadic-minimum-coherence', '.8']
        dyadic_command = [*dyadic_options, *map(str, frames)]
        dyadic = subprocess.run(dyadic_command, env=environment, capture_output=True, text=True, timeout=60)
        assert dyadic.returncode == 0, dyadic.stderr
        encoded_dyadic, dyadic_report = dyadic_audit(dyadic.stdout, frames, .8)
        assert dyadic_report['configuration_sha256'] != report['policy_sha256']
        repeated = subprocess.run(dyadic_command, env=environment, capture_output=True, text=True, timeout=60)
        assert repeated.returncode == 0, repeated.stderr
        assert dyadic_audit(repeated.stdout, frames, .8)[0] == encoded_dyadic, 'Dyadic serialization is nondeterministic'
        assert 'dyadic_phase_family_result ' not in dyadic.stdout
        family_command = [*dyadic_options, '--dyadic-phase-family', *map(str, frames)]
        family = subprocess.run(family_command, env=environment, capture_output=True, text=True, timeout=60)
        assert family.returncode == 0, family.stderr
        encoded_family, family_report = dyadic_audit(family.stdout, frames, .8, phase_family=True)
        _, family_zero = dyadic_audit(family.stdout, frames, .8)
        assert family_report['configuration_sha256'] != dyadic_report['configuration_sha256']
        assert family_zero['hypotheses'] == dyadic_report['hypotheses'], 'Opt-in family changed zero-phase evidence'
        for index, baseline in enumerate(family_zero['hypotheses']):
            phase_zero = dict(family_report['hypotheses'][index * 16])
            del phase_zero['full_window_coherence'], phase_zero['residual_cycles_per_hop']
            assert phase_zero == baseline
        repeated_family = subprocess.run(family_command, env=environment, capture_output=True, text=True, timeout=60)
        assert repeated_family.returncode == 0, repeated_family.stderr
        assert dyadic_audit(repeated_family.stdout, frames, .8, phase_family=True)[0] == encoded_family
        trajectory_grid = [(0., 0., 0.), (.125, 0., .25), (-.125, .025, -.25)]
        grid_text = ','.join(':'.join(map(str, trial)) for trial in trajectory_grid)
        trajectory_command = [*dyadic_options, '--trajectory-audit', grid_text, *map(str, frames)]
        trajectory = subprocess.run(trajectory_command, env=environment, capture_output=True, text=True, timeout=60)
        assert trajectory.returncode == 0, trajectory.stderr
        encoded_trajectory, trajectory_report = trajectory_audit(trajectory.stdout, frames, trajectory_grid)
        assert trajectory_report['configuration_sha256'] != dyadic_report['configuration_sha256']
        assert dyadic_audit(trajectory.stdout, frames, .8)[1]['hypotheses'] == dyadic_report['hypotheses']
        repeated_trajectory = subprocess.run(trajectory_command, env=environment, capture_output=True, text=True, timeout=60)
        assert repeated_trajectory.returncode == 0, repeated_trajectory.stderr
        assert trajectory_audit(repeated_trajectory.stdout, frames, trajectory_grid)[0] == encoded_trajectory
        for bad_grid in ('', '0:0', '0:0:0,', '0:0:0,0:0:0', '0:0:0,.5:0:0',
                         '0:0:0,0:.08:0', '0:0:0,0:0:.51', '0:0:0,nan:0:0'):
            rejected = subprocess.run([*dyadic_options, '--trajectory-audit', bad_grid, *map(str, frames)],
                                      env=environment, capture_output=True, text=True, timeout=10)
            assert rejected.returncode and 'trajectory_result ' not in rejected.stdout
        no_phase = [item for item in family_command if item != '--refine-phase']
        no_threshold = [*options, '--cfar-audit-native', '2', '--dyadic-phase-family', *map(str, frames)]
        duplicate = [*dyadic_options, '--dyadic-phase-family', '--dyadic-phase-family', *map(str, frames)]
        for bad in (no_phase, no_threshold, duplicate):
            rejected = subprocess.run(bad, env=environment, capture_output=True, text=True, timeout=10)
            assert rejected.returncode and 'dyadic_phase_family_result ' not in rejected.stdout
        for value in ('', '0', '-1', '1.01', 'nan', 'inf', '.8tail', ' .8'):
            bad = list(dyadic_command); bad[bad.index('--dyadic-minimum-coherence') + 1] = value
            assert subprocess.run(bad, env=environment, capture_output=True, timeout=10).returncode, value
        for bad in ([*dyadic_options, '--dyadic-minimum-coherence', '.8', *map(str, frames)],
                    [*options, '--dyadic-minimum-coherence', '.8', *map(str, frames)]):
            assert subprocess.run(bad, env=environment, capture_output=True, timeout=10).returncode
        shallow = list(dyadic_command); shallow[shallow.index('--max-cpis') + 1] = '4'
        assert subprocess.run(shallow, env=environment, capture_output=True, timeout=10).returncode
        invalid_cells = [*options, '--cfar-audit-cells', str(17 * 49),
                         '--dyadic-minimum-coherence', '.8', *map(str, frames)]
        for bad in ([*dyadic_options, *map(str, frames[:7])],
                    [*dyadic_options, *map(str, [*frames[:-1], frames[-2]])], invalid_cells):
            rejected = subprocess.run(bad, env=environment, capture_output=True, text=True, timeout=60)
            assert rejected.returncode, 'Stale/incomplete/invalid frozen dyadic hypothesis was accepted'
            assert 'dyadic_result ' not in rejected.stdout and 'COMPLETE ' not in rejected.stdout
        # A normal (non-curvature) audit must fail closed at the same resource
        # boundary as a curvature audit, retaining its refusal receipt but not
        # advertising successful COMPLETE evidence or weakening trial charges.
        oversized_options = list(options)
        oversized_options[oversized_options.index('--delay-motion') + 1] = '2'
        oversized_options[oversized_options.index('--doppler-motion') + 1] = '4'
        oversized = subprocess.run([*oversized_options, '--offline-cpu-workers', '4',
                                    '--cfar-audit-native', '64', *map(str, frames)],
                                   env=environment, capture_output=True, text=True, timeout=60)
        assert oversized.returncode != 0, oversized.stdout
        assert 'Cell audit refused' in oversized.stderr
        assert not any(line.startswith('COMPLETE ') for line in oversized.stdout.splitlines())
        refusal = json.loads(next(line.split(' ', 1)[1] for line in oversized.stdout.splitlines()
                                  if line.startswith('audit_result ')))['receipt']
        assert not refusal['available'] and not refusal['complete'] and not refusal['production_qualified']
        assert refusal['reason'] == 'fixed_audit_work_or_memory_capacity_exceeded'
        assert refusal['work_bound'] > 1 << 27 and refusal['cells'] == []
        assert refusal['declared_trials'] == refusal['ready_trials'] == 28 * 5 * 9
        for value in ('0', '65', '-1', '1.0', '1,2', '4294967297'):
            bad = [*options, '--cfar-audit-native', value, *map(str, frames)]
            assert subprocess.run(bad, env=environment, capture_output=True, timeout=10).returncode, value
        bad = [*options, '--cfar-audit-native', '2', '--cfar-audit-native', '2', *map(str, frames)]
        assert subprocess.run(bad, env=environment, capture_output=True, timeout=10).returncode
        no_cfar = list(options); at = no_cfar.index('--cfar-union'); del no_cfar[at:at + 2]
        bad = [*no_cfar, '--cfar-audit-native', '2', *map(str, frames)]
        assert subprocess.run(bad, env=environment, capture_output=True, timeout=10).returncode
        curved_command = [*options, '--cfar-audit-native', '2', '--cfar-audit-curvature-rates',
                          '0,-0.1,0.1', *map(str, frames)]
        curved = subprocess.run(curved_command, env=environment, capture_output=True, text=True, timeout=60)
        assert curved.returncode == 0, curved.stderr
        curved_selection = json.loads(next(line.split(' ', 1)[1] for line in curved.stdout.splitlines()
                                           if line.startswith('audit_selection ')))
        assert curved_selection == selection, 'Curvature trials changed the frozen radar-only CUT selection'
        sealed_curve = next(line.split(' ', 1)[1] for line in curved.stdout.splitlines()
                            if line.startswith('audit_result '))
        curve_envelope = json.loads(sealed_curve)
        assert curve_envelope['receipt_sha256'] == sha(sealed_curve.split(',"receipt":', 1)[1][:-1].encode())
        curve_report = curve_envelope['receipt']
        assert curve_report['available'] and curve_report['complete'] and not curve_report['production_qualified']
        assert curve_report['input_sha256'] == report['input_sha256']
        assert curve_report['policy_sha256'] != report['policy_sha256']
        assert curve_report['executable_sha256'] == sha(executable.read_bytes())
        assert curve_report['source_sha256'] == selection['source_sha256']
        assert curve_report['rf_sha256'] == selection['rf_sha256']
        assert curve_report['residual_doppler_rates_hz_per_second'] == [0, -.1, .1]
        assert curve_report['zero_rate_declared_trials'] == 28
        assert curve_report['declared_trials'] == curve_report['ready_trials'] == 76
        assert abs(curve_report['hypothesis_pfa'] - .05 * .25 / 76) < 1e-16
        for original, cell in zip(report['cells'], curve_report['cells']):
            assert (cell['cell'], cell['depth'], cell['support']) == (
                original['cell'], original['depth'], original['support'])
            paired = cell['curvature']; zero, best = paired['paired_zero_rate'], paired['best_rate_projection']
            assert zero['hypothesis'] == best['hypothesis']
            assert all(zero[key] == best[key] for key in ('beam', 'phase', 'delay_motion', 'doppler_motion', 'training_cells'))
            assert len(paired['training_native_cells']) == best['training_cells']
            assert paired['training_native_cells'] == sorted(set(paired['training_native_cells']))
            assert all(training // 49 == cell['cell'] // 49 and 1 < abs(training - cell['cell']) <= 7
                       for training in paired['training_native_cells'])
            assert best['ratio'] >= zero['ratio'] and paired['best_rate_hz_per_second'] in (0, -.1, .1)
            if cell['depth'] == 2:
                assert paired['best_rate_hz_per_second'] == 0 and zero == best
            for key in ('zero_rate_coherence', 'best_rate_coherence'):
                assert paired[key] is None or 0 <= paired[key] <= 1
        assert not any(line.startswith('union_candidate ') for line in curved.stdout.splitlines())
        explicit_command = [*options, '--cfar-audit-cells', ','.join(map(str, selection['cells'])),
                            '--cfar-audit-curvature-rates', '0,-0.1,0.1', *map(str, frames)]
        explicit = subprocess.run(explicit_command, env=environment, capture_output=True, text=True, timeout=60)
        assert explicit.returncode == 0, explicit.stderr
        explicit_lines = explicit.stdout.splitlines()
        explicit_selection = json.loads(next(line.split(' ', 1)[1] for line in explicit_lines
                                             if line.startswith('audit_selection ')))
        assert explicit_selection['policy'] == 'caller-prespecified-native-cells-sorted-unique-v1'
        assert explicit_selection['scope'].endswith('never_inference_or_publication')
        assert explicit_selection['cells'] == selection['cells']
        explicit_report = json.loads(next(line.split(' ', 1)[1] for line in explicit_lines
                                          if line.startswith('audit_result ')))['receipt']
        assert explicit_report['scope'].endswith('never_inference_or_publication')
        assert explicit_report['selection_coverage'].startswith('caller_prespecified_cells')
        assert [(row['cell'], row['depth'], row['curvature']) for row in explicit_report['cells']] == [
            (row['cell'], row['depth'], row['curvature']) for row in curve_report['cells']]
        for value in ('', '1,1', '-1', '1.0', '18446744073709551616'):
            bad = list(explicit_command); bad[bad.index('--cfar-audit-cells') + 1] = value
            assert subprocess.run(bad, env=environment, capture_output=True, timeout=30).returncode, value
        bad = [*options, '--cfar-audit-native', '2', '--cfar-audit-cells', '1,2', *map(str, frames)]
        assert subprocess.run(bad, env=environment, capture_output=True, timeout=10).returncode
        for value in ('1', '0,0', '0,nan', '0,inf', '0,', '0,,.1', '0,1,2,3,4,5,6,7,8,9', '0,100'):
            bad = list(curved_command); bad[bad.index('--cfar-audit-curvature-rates') + 1] = value
            assert subprocess.run(bad, env=environment, capture_output=True, timeout=30).returncode, value
        bad = [*options, '--cfar-audit-curvature-rates', '0,.1', *map(str, frames)]
        assert subprocess.run(bad, env=environment, capture_output=True, timeout=10).returncode
        bad = [*options, '--cfar-audit-native', '2', '--cfar-audit-curvature-rates', '0,.1',
               '--cfar-audit-curvature-rates', '0,.1', *map(str, frames)]
        assert subprocess.run(bad, env=environment, capture_output=True, timeout=10).returncode
        window = {'split': 'benchmark', 'frames': [
            {'path': str(path), 'sha256': sha(path.read_bytes()),
             'sidecar_sha256': sha(Path(str(path) + '.vwrl').read_bytes())} for path in frames]}
        manifest = {
            'schema': 'vectorwarp-coherent-search-manifest-v1', 'maximum_seconds': 60,
            'contract': {
                'alpha': .05, 'sample_rate_hz': 1088, 'cpi_samples': 1088, 'hop_samples': 512,
                'delay_sample_rate_hz': 1088, 'local_dft_phase_origin_twice_samples': 1024,
                'fit_windows': 32, 'joint_windows': 32, 'evaluation_windows': 2,
                'radar_plan_sha256': '71' * 32, 'population_sha256': 'a' * 64,
                'fit_split_sha256': 'b' * 64, 'joint_split_sha256': 'c' * 64,
                'spatial_projection_count': 1, 'channels': [0, 1], 'anchor_channel': 0,
                'spatial_coefficients': [[0, 0], [1, 0]], 'maximum_cells': 65536,
                'minimum_pilot_coherence': .25, 'minimum_coherence': .6,
                'delay_drift_per_hz': 0, 'minimum_delay': -15, 'minimum_abs_doppler_hz': 0,
                'delay_axis': list(range(-15, 16)), 'doppler_axis': list(range(-8, 9)),
                'migration_rates': [0, -.0005, .0005]},
            'windows': [window]}

        def run(value, name, mode='--benchmark-search', pin=None):
            path = root / 'manifest.json'
            encoded = json.dumps(value, separators=(',', ':'), allow_nan=False).encode()
            path.write_bytes(encoded)
            result = subprocess.run([str(executable), mode, str(path), '--sha256',
                                     pin or sha(encoded), '--receipt', str(root / name)],
                                    env=environment, capture_output=True, timeout=60)
            return result, root / name

        result, receipt = run(manifest, 'receipt.json')
        assert result.returncode == 0, result.stderr
        sealed = receipt.read_bytes()
        envelope = json.loads(sealed)
        # Seal hashes the exact compact inner bytes, not a language-specific
        # JSON reserialization (float spelling and uint64 precision matter).
        payload = sealed.split(b',"receipt":', 1)[1][:-2]
        assert sha(payload) == envelope['receipt_sha256']
        report = envelope['receipt']
        assert report['performance_only'] and not report['calibration_complete']
        assert not report['production_qualified']
        assert report['search_cells'] == 17 * 31
        assert report['declared_selector_trials_per_window'] == 17 * 31 * 837
        assert report['declared_nc_trials_per_window'] == 17 * 31 * 81
        assert report['processed_frames'] == 9 and report['replay_processing_ms'] > 0
        assert report['canonical_frame_timing'] == [], 'Snapshot input invented canonical runtime timing'
        observer = report['offline_observer_pipeline']
        assert observer['maximum_pending_frames'] == 0 and observer['evidence_latency_ms'] == []
        assert all(observer[key] == 0 for key in ('decode_ms', 'deferred_work_ms', 'join_wait_ms',
                                                 'final_drain_ms', 'evidence_deadline_misses'))
        assert observer['noncoherent_ms'] > 0 and observer['coherent_inclusive_ms'] > 0
        batch = report['execution']['coherent_batch']
        assert set(batch) == {'worker_exchanges', 'gpu_submissions', 'gpu_fences', 'dispatched_banks',
                              'ipc_pack_ms', 'worker_pack_ms', 'submit_to_fence_ms',
                              'worker_readback_ms', 'ipc_readback_ms', 'ipc_input_bytes',
                              'worker_decoded_input_bytes', 'device_upload_bytes', 'device_readback_bytes',
                              'worker_encoded_output_bytes', 'ipc_output_bytes'}
        assert all(value == 0 for value in batch.values()), 'CPU search invented GPU batch execution'
        assert all(report[key] == 0 for key in ('coherent_path_admission_ms', 'coherent_path_commit_ms',
                                              'coherent_admission_path_checks', 'coherent_admission_indexed_paths'))
        assert report['windows'][0]['available_families'] == 18
        assert report['candidate_false_alarm_wilson95'] is None
        assert report['executable_sha256'] == sha(executable.read_bytes())
        result, _ = run(manifest, 'receipt.json')
        assert result.returncode and receipt.read_bytes() == sealed, 'Receipt overwrite accepted'
        for index, change in enumerate((
                lambda m: m['windows'].append(copy.deepcopy(m['windows'][0])),
                lambda m: m['contract'].update(spatial_projection_count=2),
                lambda m: m['contract'].update(maximum_cells=65537),
                lambda m: m['windows'][0]['frames'][0].update(sha256='0' * 64))):
            bad = copy.deepcopy(manifest); change(bad)
            result, output = run(bad, f'bad-{index}.json')
            assert result.returncode and not output.exists(), (index, result.stdout)
        result, output = run(manifest, 'bad-pin.json', pin='0' * 64)
        assert result.returncode and not output.exists()
        for field in ('delay_sample_rate_hz', 'local_dft_phase_origin_twice_samples'):
            for value in (None, 0, manifest['contract'][field] + 1):
                bad = copy.deepcopy(manifest)
                if value is None:
                    del bad['contract'][field]
                else:
                    bad['contract'][field] = value
                result, output = run(bad, f'bad-{field}-{value}.json')
                assert result.returncode and not output.exists(), (field, value, result.stderr)
        result, output = run(manifest, 'not-calibrated.json', mode='--search-manifest')
        assert result.returncode and not output.exists(), 'One window claimed completed calibration'
        selected = copy.deepcopy(manifest)
        selected['contract'].update(
            spatial_policy='canonical-selected-beam-integer-v1', spatial_projection_count=12,
            spatial_coefficients=[], delay_motion_bins=2, doppler_motion_bins=4, migration_rates=[0])
        result, output = run(selected, 'selected-snapshot.json')
        assert result.returncode and not output.exists()
        assert b'Selected beam requires canonical recording ingress' in result.stderr, result.stderr
        for index, change in enumerate((
                lambda m: m['contract'].update(migration_rates=[0, -1, 1]),
                lambda m: m['contract'].update(delay_drift_per_hz=.01),
                lambda m: m['contract'].update(spatial_coefficients=[[1, 0], [0, 0]]),
                lambda m: m['contract'].update(spatial_policy='undeclared-beam-policy'))):
            bad = copy.deepcopy(selected); change(bad)
            result, output = run(bad, f'selected-refusal-{index}.json')
            assert result.returncode and not output.exists(), (index, result.stdout)
    print('Full-search real CLI receipt, trial exposure, overlap and refusal contracts passed')


if __name__ == '__main__':
    main()
