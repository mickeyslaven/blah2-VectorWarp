"""Data-only cohort receipt construction; never physical qualification evidence."""

import copy
import math


def apply_cohort_contract(frames, identities=32):
    cohorts = {}
    for frame in frames:
        receipt = frame.get('detector_integration', {}).get('coherent_qualification', {}).get('causal_continuation')
        if receipt is None:
            continue
        epoch, sequence = (frame['evidence_identity'][field] for field in ('epoch_exact', 'newest_sequence_exact'))
        issued = receipt['issued_hypotheses']
        count = identities.get((epoch, sequence), 0) if isinstance(identities, dict) else identities if issued else 0
        seeds = list(dict.fromkeys(token['track_id'] for token in issued))
        if count > len(seeds) and 'cancelled' not in seeds:
            seeds.append('cancelled')
        seeds += [f'reserved-{index}' for index in range(count - len(seeds))]
        span = int(issued[0]['prior_support_end_samples_exact'][0]) - int(issued[0]['prior_support_first_samples_exact'][0]) if issued else 10
        hop = int(issued[0]['prior_support_first_samples_exact'][0]) - int(issued[0]['prior_support_first_samples_exact'][1]) if issued else 10
        charge = 6 * count
        family = receipt['continuation_family_pfa']
        cohort = dict(cohort_id=dict(epoch_exact=epoch, frozen_sequence_exact=sequence),
            planned_track_ids=seeds, planned_identity_count=count, reserved_depths=[2, 4, 8],
            reserved_endpoint_models=[0, 1], reserved_trials=charge, continuation_family_pfa=family,
            frozen_test_pfa=family / charge if charge else 0,
            span_samples_exact=str(span), hop_samples_exact=str(hop),
            due_sequences_exact=[str(int(sequence) + (span + hop - 1) // hop + depth - 1) for depth in (2, 4, 8)])
        receipt.update(frozen_cohort=cohort, charged_trials_authoritative=False,
            charge_policy='frozen_all_depth_cohort_capacity_v1',
            charge_reason='frozen_cohort_seed_depth_model_reservation_no_refunds_uncalibrated')
        cohorts[epoch, sequence] = cohort
        for token in issued:
            token.update(cohort_id=copy.deepcopy(cohort['cohort_id']), frozen_trial_charge=charge,
                         frozen_test_pfa=cohort['frozen_test_pfa'])
    for frame in frames:
        receipt = frame.get('detector_integration', {}).get('coherent_qualification', {}).get('causal_continuation')
        if receipt is None:
            continue
        for section in ('observations', 'accepted_continuations', 'consumed_continuations'):
            for entry in receipt[section]:
                epoch = entry.get('epoch_exact', entry.get('measurement_evidence', {}).get('epoch_exact'))
                cohort = cohorts[epoch, entry['frozen_sequence_exact']]
                if section == 'observations':
                    ratio = entry['cut_power'] / entry['frozen_test_threshold']
                    threshold = math.expm1(-math.log(cohort['frozen_test_pfa']) / entry['training_count']) * entry['training_sum']
                    entry.update(frozen_test_threshold=threshold, cut_power=ratio * threshold)
                entry.update(cohort_id=copy.deepcopy(cohort['cohort_id']), frozen_trial_charge=cohort['reserved_trials'],
                             frozen_test_pfa=cohort['frozen_test_pfa'])
    return frames
