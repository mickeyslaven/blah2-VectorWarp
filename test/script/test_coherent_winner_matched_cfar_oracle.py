#!/usr/bin/env python3
"""Offline algebra/mechanism oracle; does not implement or qualify a detector.

The hypotheses are fixed complex projections. CUT selection may choose among
them, but the selected projection must also be applied to every training cell.
All depth/phase/beam hypotheses remain charged. No external truth is used.
Run with the standard library only; fixture storage is below 1 MiB.
"""

import cmath
import math
import random
import unittest


DEPTHS = (2, 4, 8)
TRAINING = 12
FAMILY_PFA = 0.05


def alpha(probability, training=TRAINING):
    return training * math.expm1(-math.log(probability) / training)


def block_survival(coefficient, blocks, training=TRAINING):
    """Exact independent equal-variance complex-block CA-CFAR tail.

    CUT/training-mean has an F(2*blocks, 2*blocks*training) law.
    This finite integer-beta expression is an independent algebra oracle,
    not a substitute for the canonical IntegratedCfar implementation.
    """
    x = training / (training + coefficient)
    order = blocks * (training + 1) - 1
    return sum(math.comb(order, k) * (1 - x) ** k * x ** (order - k)
               for k in range(blocks))


def block_alpha(probability, blocks, training=TRAINING):
    low, high = 0., 1.
    while block_survival(high, blocks, training) > probability:
        high *= 2
    for _ in range(96):
        middle = (low + high) / 2
        if block_survival(middle, blocks, training) > probability:
            low = middle
        else:
            high = middle
    return high


def segmented_power(samples, block_depth):
    """Fixed partition after one shared motion/phase projection; no fitting."""
    assert samples and len(samples) % block_depth == 0
    blocks = len(samples) // block_depth
    return sum(abs(sum(samples[first:first + block_depth])) ** 2 / block_depth
               for first in range(0, len(samples), block_depth)) / blocks


def hypotheses(beams=1):
    for depth in DEPTHS:
        for beam in range(beams):
            for phase in range(2 * depth):
                weights = tuple(cmath.exp(2j * math.pi * phase * age / (2 * depth))
                                for age in range(depth))
                yield depth, beam, phase, weights


def project(samples, hypothesis):
    depth, beam, _, weights = hypothesis
    return [abs(sum(weights[age] * samples[beam][age][cell]
                    for age in range(depth))) ** 2 / depth
            for cell in range(TRAINING + 1)]


def ratio(cut, training):
    return cut / training if training > 0 else math.inf if cut > 0 else 0


def decisions(samples, family_pfa=FAMILY_PFA):
    """Reference exhaustive bank; bounded test fixtures only, never runtime."""
    bank = list(hypotheses(len(samples)))
    threshold = alpha(family_pfa / (4 * len(bank)))
    result = {name: False for name in ("winner_matched", "per_hypothesis_union",
                                      "aperture_envelope", "phase_maximum")}
    for depth in DEPTHS:
        powers = [project(samples, h) for h in bank if h[0] == depth]
        winner = max(range(len(powers)), key=lambda index: powers[index][0])
        selected = powers[winner]
        matched = sum(selected[1:]) / TRAINING
        envelope = sum(max(sum(abs(samples[beam][age][cell]) ** 2
                               for age in range(depth)) / depth
                           for beam in range(len(samples)))
                       for cell in range(1, TRAINING + 1)) / TRAINING
        phase_maximum = sum(max(power[cell] for power in powers)
                            for cell in range(1, TRAINING + 1)) / TRAINING
        result["winner_matched"] |= ratio(selected[0], matched) > threshold
        result["aperture_envelope"] |= ratio(selected[0], envelope) > threshold
        result["phase_maximum"] |= ratio(selected[0], phase_maximum) > threshold
        result["per_hypothesis_union"] |= any(
            ratio(power[0], sum(power[1:]) / TRAINING) > threshold
            for power in powers)
    return result


def fixed_projection_samples(cut_powers, training_powers):
    """Each beam has prescribed depth-eight DC power, with exact DFT noise.

    Training has an orthogonal component, so its aperture energy is not
    artificially zero. This is a deterministic weak-positive mechanism test,
    not a physical noise model or a Pd estimate.
    """
    result = []
    for cut, training in zip(cut_powers, training_powers):
        result.append([[complex(math.sqrt(cut / 8))] + [
            math.sqrt(training / 8) + math.sqrt(7 * training / 8) *
            cmath.exp(2j * math.pi * age / 8)
            for _ in range(TRAINING)] for age in range(8)])
    return result


class CoherentWinnerMatchedCfarOracle(unittest.TestCase):
    def test_fixed_segments_preserve_short_coherence_without_fitting_phase(self):
        for depth in (4, 8):
            samples = tuple(complex(1 + age / 10, (-1) ** age)
                            for age in range(depth))
            self.assertAlmostEqual(segmented_power(samples, 1),
                                   sum(abs(value) ** 2 for value in samples) / depth)
            self.assertAlmostEqual(segmented_power(samples, depth),
                                   abs(sum(samples)) ** 2 / depth)
            rotations = tuple(cmath.exp(1j * angle)
                              for angle in (0., .73, -2.4, 1.1))
            rotated = tuple(value * rotations[age // 2]
                            for age, value in enumerate(samples))
            self.assertAlmostEqual(segmented_power(rotated, 2),
                                   segmented_power(samples, 2))
        # A deterministic mechanism fixture, not a Pd or full phase-bank win:
        # phase is stable within each pair but cancels across the eight CPIs.
        fluctuating = (1, 1, 1j, 1j, -1, -1, -1j, -1j)
        self.assertEqual(segmented_power(fluctuating, 1), 1)
        self.assertEqual(segmented_power(fluctuating, 2), 2)
        self.assertEqual(segmented_power(fluctuating, 8), 0)
        self.assertEqual(segmented_power((1,) * 8, 8), 8)

    def test_independent_block_gamma_tail_and_exact_full_trial_charge(self):
        # Keep the current 4+8+16 coherent phase trials. Two new dwell sizes
        # (4/8) each use the SAME four fixed residual phases for every pair.
        # Independently maximizing phase per pair would be a different test.
        trials = sum(2 * depth for depth in DEPTHS) + 2 * 4
        probability = 1e-5 / (4 * trials)
        for blocks in (1, 2, 4):
            coefficient = block_alpha(probability, blocks)
            self.assertAlmostEqual(block_survival(coefficient, blocks),
                                   probability, delta=probability * 1e-12)
            if blocks == 1:
                self.assertAlmostEqual(coefficient, alpha(probability), places=12)
        self.assertEqual(trials, 36)

    def test_correlated_blocks_do_not_inherit_gamma_null_from_matched_training(self):
        # All CPIs at each range cell equal the same complex Gaussian value.
        # Every two-CPI block sum is sqrt(2)*z, so matched segmented CUT and
        # training both scale by two. Their ratio remains ONE-look exponential,
        # despite having 2 or 4 blocks and matching every projection exactly.
        probability = 1e-5 / (4 * 36)
        for blocks in (2, 4):
            coefficient = block_alpha(probability, blocks)
            actual_tail = (1 + coefficient / TRAINING) ** -TRAINING
            self.assertGreater(actual_tail, 100 * probability)
            self.assertAlmostEqual(block_survival(alpha(probability), 1),
                                   probability, delta=probability * 1e-12)

    def test_four_cpi_segments_preserve_only_within_block_phase(self):
        samples = tuple(complex(1 + age / 7, (-1) ** age)
                        for age in range(8))
        for block_depth in (2, 4):
            rotations = tuple(cmath.exp(1j * angle)
                              for angle in (.3, -1.2, 2.1, -.7))
            rotated = tuple(value * rotations[age // block_depth]
                            for age, value in enumerate(samples))
            self.assertAlmostEqual(segmented_power(rotated, block_depth),
                                   segmented_power(samples, block_depth))
        # Equal signals cancel between four-CPI blocks. The segmented value
        # equals an individual four-CPI block: combining adds no coherent
        # gain beyond four. Reduced null variance needs separate calibration.
        fluctuating = (1,) * 4 + (-1,) * 4
        self.assertEqual(segmented_power(fluctuating, 2), 2)
        self.assertEqual(segmented_power(fluctuating, 4), 4)
        self.assertEqual(segmented_power(fluctuating, 8), 0)
        self.assertEqual(segmented_power(fluctuating, 4),
                         segmented_power(fluctuating[-4:], 4))

    def test_correlated_safe_segment_ratio_is_contained_in_short_block_union(self):
        # Fixed beam/motion/phase and identical deterministic training support
        # at each block. No block independence assumption is needed for this
        # pointwise identity, or for the union bound below. Each block still
        # requires homogeneous independent proper-Gaussian CUT/range training.
        generator = random.Random(281128)
        for blocks in (2, 4):
            for rank in (1, blocks):
                for _ in range(12):
                    sources = [[complex(generator.gauss(0, 1),
                                        generator.gauss(0, 1))
                                for _ in range(TRAINING + 1)]
                               for _ in range(rank)]
                    projected = [[sum((1 + block + source * .3j +
                                       (block == source)) *
                                      sources[source][cell]
                                      for source in range(rank))
                                  for cell in range(TRAINING + 1)]
                                 for block in range(blocks)]
                    cuts = [abs(values[0]) ** 2 for values in projected]
                    means = [sum(abs(value) ** 2 for value in values[1:]) /
                             TRAINING for values in projected]
                    combined = sum(cuts) / sum(means)
                    ratios = [cut / mean for cut, mean in zip(cuts, means)]
                    self.assertAlmostEqual(combined, sum(
                        mean / sum(means) * value
                        for mean, value in zip(means, ratios)))
                    self.assertLessEqual(combined, max(ratios) * (1 + 1e-14))
                    for coefficient in (combined * .9, combined * 1.1):
                        self.assertFalse(combined > coefficient and
                                         not any(value > coefficient
                                                 for value in ratios))
            probability = 1e-5 / (4 * 44)
            coefficient = alpha(probability / blocks)
            # Each marginal event has probability p/B, so their union is
            # at most p for arbitrary cross-block covariance. For identical
            # blocks the true combined tail is p/B, explicitly conservative.
            marginal_tail = (1 + coefficient / TRAINING) ** -TRAINING
            self.assertAlmostEqual(blocks * marginal_tail, probability,
                                   delta=probability * 1e-12)
            self.assertLess(coefficient, math.inf)

    def test_independent_segment_combination_can_add_a_distinct_rejection_region(self):
        # Illustrative unrefined phase family only: current 4+8+16; two new
        # pair-coherent dwells use four shared phases each; four-CPI blocks in
        # an eight-CPI dwell use eight shared phases. Real replay must bind
        # its declared/refined family instead of copying this count.
        trials = sum(2 * depth for depth in DEPTHS) + 2 * 4 + 8
        probability = 1e-5 / (4 * trials)
        self.assertEqual(trials, 44)
        for blocks in (2, 4):
            independent_threshold = block_alpha(probability, blocks)
            short_threshold = alpha(probability)
            dependence_safe_threshold = alpha(probability / blocks)
            self.assertLess(independent_threshold, short_threshold)
            self.assertLess(short_threshold, dependence_safe_threshold)
            # All short blocks are subthreshold; their average passes the
            # Gamma-calibrated combination. This proves a possible decision
            # region, not Pd improvement or that real block noise is iid.
            value = (independent_threshold + short_threshold) / 2
            self.assertGreater(value, independent_threshold)
            self.assertLess(value, short_threshold)
            self.assertLess(value, dependence_safe_threshold)
            self.assertAlmostEqual(block_survival(independent_threshold, blocks),
                                   probability, delta=probability * 1e-12)

    def test_prior_only_selection_requires_independence_from_fresh_noise(self):
        probability = .001
        coefficient = alpha(probability)
        # If a prior chooses a cell independently of fresh CUT/training noise,
        # any mixture over those frozen choices retains the fixed-test tail.
        fixed_tail = (1 + coefficient / TRAINING) ** -TRAINING
        prior_choice_probabilities = (.01, .09, .2, .7)
        self.assertAlmostEqual(sum(weight * fixed_tail
                                   for weight in prior_choice_probabilities),
                               probability, delta=1e-15)
        # Counterexample: four candidate cells have persistent complex Gaussian
        # noise in strictly disjoint old/new sample intervals. A prior selects
        # max_i |z_i|²; the fresh CUT repeats that maximum. Independent matched
        # range training still cannot remove this prior selection. Integrating
        # the maximum's exponential survival over Gamma(TRAINING) training is
        # exact, with no simulation or target coordinates.
        choices = len(prior_choice_probabilities)
        selected_tail = sum((-1) ** (k + 1) * math.comb(choices, k) *
                            (1 + k * coefficient / TRAINING) ** -TRAINING
                            for k in range(1, choices + 1))
        self.assertGreater(selected_tail, 3 * probability)
        self.assertLess(selected_tail, choices * probability)

    def test_matched_training_has_exact_fixed_hypothesis_tail(self):
        # For any temporal covariance R, a fixed linear projection is complex
        # Gaussian with variance w*R*w. Independent homogeneous range cells
        # share that variance, which cancels between CUT and training.
        for pfa in (0.05, 1e-5, 1e-10):
            for training in (1, 4, 12, 32):
                coefficient = alpha(pfa, training)
                self.assertAlmostEqual((1 + coefficient / training) ** -training,
                                       pfa, delta=pfa * 1e-12)

    def test_spatial_provenance_restores_exactly_one_full_union_budget(self):
        # Power arrives as p0/E; fixed coherent readout already enumerates B
        # beams. Restore recorded E, not inferred B (E may be fractional),
        # before allocating half to all B*M*sum(phase_depth) hypotheses.
        nominal = 1e-5
        for beams, upstream in ((1, 1), (4, 1), (4, 2.5), (12, 12)):
            for motion in (1, 9, 45):
                for phases in (3, 12, 28):
                    trials = beams * motion * phases
                    detector_pfa = nominal / upstream
                    probability = detector_pfa * upstream / (2 * trials)
                    tail = (1 + alpha(probability) / TRAINING) ** -TRAINING
                    self.assertAlmostEqual(trials * tail, nominal / 2,
                                           delta=nominal * 1e-12)
                    old_probability = detector_pfa / (2 * trials)
                    self.assertAlmostEqual(probability / old_probability, upstream)
                    # Inferring B instead of restoring E exceeds the reserved
                    # budget whenever the configured power correction is <B.
                    if upstream < beams:
                        self.assertGreater(trials * detector_pfa * beams / (2 * trials), nominal / 2)

    def test_power_and_coherent_family_shares_do_not_recycle_or_double_motion(self):
        nominal = 1e-5
        for maximum in (4, 8):
            depths = tuple(depth for depth in DEPTHS if depth <= maximum)
            for beams in (1, 12):
                for paths in (1, 9, 45):
                    detector_pfa = nominal / beams
                    # Current half, baseline2 quarter and all motion banks
                    # quarter inside the half reserved for canonical power.
                    current = beams * detector_pfa / (2 * 2)
                    baseline = beams * detector_pfa / (2 * 4)
                    motion = beams * paths * len(depths) * detector_pfa / (2 * 4 * paths * len(depths))
                    coherent_trials = beams * paths * sum(2 * depth for depth in depths)
                    coherent = coherent_trials * nominal / (2 * coherent_trials)
                    self.assertAlmostEqual(current + baseline + motion + coherent, nominal)
                    # Declared, not ready/selected, exposure owns the divisor.
                    for ready in (0, 1, coherent_trials // 2, coherent_trials):
                        self.assertLessEqual(ready * nominal / (2 * coherent_trials), nominal / 2)

    def test_rank_one_temporal_null_breaks_aperture_training(self):
        # Legitimate no-motion, single-beam configuration: z_age,cell=z_cell.
        # Depth-eight DC CUT = 8|z_0|²; aperture training = mean_j |z_j|².
        # This is an exact tail, not a finite Monte Carlo observation.
        family_pfa = 1e-5
        declared = sum(2 * depth for depth in DEPTHS)
        coefficient = alpha(family_pfa / (4 * declared))
        aperture_tail = (1 + coefficient / (8 * TRAINING)) ** -TRAINING
        matched_tail = (1 + coefficient / TRAINING) ** -TRAINING
        self.assertAlmostEqual(aperture_tail, 0.025322395362481636, places=14)
        self.assertGreater(aperture_tail, 2500 * family_pfa)
        self.assertAlmostEqual(matched_tail, family_pfa / (4 * declared),
                               delta=1e-19)

    def test_independent_unequal_age_variances_do_not_refute_old_bound(self):
        # Distinguish temporal correlation from merely changing noise power.
        pfa = FAMILY_PFA / (4 * 28)
        coefficient = alpha(pfa)
        for variances in ((1,) * 8, (1,) + (100,) * 7,
                          (100,) + (1,) * 7, (1,) + (0,) * 7):
            total = sum(variances)
            tail = math.prod((1 + coefficient * variance / (TRAINING * total))
                             ** -TRAINING for variance in variances)
            self.assertLessEqual(tail, pfa * (1 + 1e-12))

    def test_full_declared_union_bounds_selected_hypothesis(self):
        # Pointwise event containment is the selection argument. Correlations
        # among hypotheses do not require another multiplicity penalty.
        generator = random.Random(275698)
        for correlated in (False, True):
            for _ in range(24):
                samples = [[[complex(generator.gauss(0, 1), generator.gauss(0, 1))
                             for _ in range(TRAINING + 1)] for _ in range(8)]
                           for _ in range(2)]
                if correlated:
                    for beam in samples:
                        beam[:] = [list(beam[0]) for _ in range(8)]
                result = decisions(samples)
                self.assertFalse(result["winner_matched"] and
                                 not result["per_hypothesis_union"])
        self.assertEqual(len(list(hypotheses(2))), 56)

    def test_weak_positive_survives_unrelated_beam_training_envelope(self):
        # The CUT selects beam zero, while a louder unrelated beam controls
        # the envelope at the training cells. Same-h training removes that
        # particular penalty without reducing the declared trial count.
        coefficient = alpha(FAMILY_PFA / (4 * 56))
        samples = fixed_projection_samples((1.05 * coefficient, 1), (1, 4))
        result = decisions(samples)
        self.assertTrue(result["winner_matched"])
        self.assertTrue(result["per_hypothesis_union"])
        self.assertFalse(result["aperture_envelope"])
        self.assertFalse(result["phase_maximum"])
        current_threshold = alpha(FAMILY_PFA / 2)
        self.assertLess(1.05 * coefficient / 8, current_threshold)

    def test_full_union_can_recover_a_nonwinning_numerator(self):
        coefficient = alpha(FAMILY_PFA / (4 * 56))
        samples = fixed_projection_samples((0.8 * coefficient, 0.105 * coefficient),
                                           (1, 0.1))
        result = decisions(samples)
        self.assertFalse(result["winner_matched"])
        self.assertTrue(result["per_hypothesis_union"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
