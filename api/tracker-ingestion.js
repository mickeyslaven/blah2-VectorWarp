'use strict';

const {createMultiIlluminatorCausalFrame} = require('./causal-funnel-producer.js');
const {encodeUint64} = require('./causal-funnel-contract.js');

const DEPTHS = [2, 4, 8];
const FIXED_BANK_FIELDS = ['selected_families', 'frozen_phases', 'tested_phases',
  'threshold_accepted', 'interpolated_accepted', 'accepted_families', 'no_accepted_phase',
  'ordinary_overlap', 'key_excluded', 'centroid_excluded', 'published_families',
  'unevaluated_phases', 'interpolation_excluded'];
const FATES = {consumed: 'consumed_frozen_candidates',
  ordinary_preferred: 'ordinary_measurement_preferred_candidates',
  alternate_not_selected: 'alternate_endpoint_not_selected_candidates',
  tracker_rejected: 'tracker_gate_rejected_candidates',
  track_unavailable: 'track_unavailable_candidates'};
const check = (condition, reason) => { if (!condition) throw new Error(reason); };
const count = value => Number.isSafeInteger(value) && value >= 0;
const exact = (value, key) => encodeUint64(value[`${key}_exact`] ?? value[key]);
const depthOf = value => value.depth ?? value.measurement_evidence?.cpis;
const tokenKey = value => JSON.stringify([value.cohort_id.epoch_exact,
  value.frozen_sequence_exact, value.track_id, depthOf(value), value.endpoint_model,
  encodeUint64(value.future_cell ?? value.cell)]);
const ratioSummary = () => ({count: 0, minimum: null, maximum: null, mean: 0,
  bounds: [0.1, 0.5, 1, 2, 10], counts: [0, 0, 0, 0, 0, 0]});
function observeRatio(summary, ratio) {
  if (!Number.isFinite(ratio) || ratio < 0) return;
  ++summary.count;
  summary.minimum = summary.minimum === null ? ratio : Math.min(summary.minimum, ratio);
  summary.maximum = summary.maximum === null ? ratio : Math.max(summary.maximum, ratio);
  summary.mean += (ratio - summary.mean) / summary.count;
  const bin = summary.bounds.findIndex(bound => ratio <= bound);
  ++summary.counts[bin < 0 ? 5 : bin];
}
function depthCounters(depth) {
  return {depth, issued: 0, due: 0, tested: 0, accepted: 0, consumed: 0,
    ordinary_preferred: 0, alternate_not_selected: 0, tracker_rejected: 0,
    track_unavailable: 0, fate_unavailable: 0, below_threshold: 0,
    refused: 0, evaluation_unavailable: 0, left_censored: 0, right_censored: 0,
    prior_refusals: {}, frozen_test_ratio: ratioSummary(), full_audit_ratio: ratioSummary(),
    local_peak_center_threshold_ratio: ratioSummary()};
}
function fixedDepthCounters(depth) {
  return {depth, trials: 0, ...Object.fromEntries(FIXED_BANK_FIELDS.map(key => [key, 0]))};
}

// Diagnostic owner for both ingress routes. It counts native facts only; it
// never reruns a detector, tracker gate or truth association. RecordingTimeline
// consumes the same bounded receipts, so a recording can reconstruct its window.
class CoherentFateLedger {
  constructor({maxChannels = 16, maxEpochs = 4, maxPending = 8192,
    maxFrames = 128, maxBytes = 8 * 1024 * 1024, maxFrameBytes = 512 * 1024,
    maxEpochFrames = 1000000, onReceipt = () => {}} = {}) {
    for (const value of [maxChannels, maxEpochs, maxPending, maxFrames, maxBytes,
      maxFrameBytes, maxEpochFrames]) check(count(value) && value > 0, 'Invalid coherent retention');
    this.limits = {maxChannels, maxEpochs, maxPending, maxFrames, maxBytes, maxFrameBytes, maxEpochFrames};
    this.onReceipt = onReceipt; this.channels = new Map(); this.frames = [];
    this.bytes = 0; this.evictedFrames = 0; this.evictedEpochs = 0;
    this.rejected = 0; this.lastError = null; this.serial = 0;
  }
  receipt(tracker, channel) {
    if (typeof tracker === 'string') tracker = JSON.parse(tracker);
    const integration = tracker?.detector_integration;
    const qualification = integration?.coherent_qualification;
    const causal = qualification?.causal_continuation;
    if (!causal) return null;
    check(/^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$/.test(channel) &&
      count(tracker.timestamp), 'Invalid coherent frame identity');
    const lineage = Object.fromEntries(['capture_epoch', 'history_epoch', 'sequence',
      'first_input_sample', 'end_input_sample'].map(key => [`${key}_exact`, exact(integration, key)]));
    check(BigInt(lineage.end_input_sample_exact) > BigInt(lineage.first_input_sample_exact),
      'Invalid coherent sample interval');
    const arrays = {issued_hypotheses: 192, observations: 192,
      accepted_continuations: 192, consumed_continuations: 192, prior_refusals: 96};
    for (const [key, maximum] of Object.entries(arrays))
      check(Array.isArray(causal[key]) && causal[key].length <= maximum, `Invalid coherent ${key}`);
    for (const key of ['evaluated_frozen_candidates', 'accepted_frozen_candidates',
      'refused_frozen_candidates', ...Object.values(FATES)])
      check(count(causal[key]), `Invalid coherent ${key}`);
    check(causal.accepted_frozen_candidates === causal.accepted_continuations.length &&
      causal.consumed_frozen_candidates === causal.consumed_continuations.length &&
      Object.values(FATES).reduce((sum, key) => sum + causal[key], 0) <= causal.accepted_frozen_candidates,
    'Inconsistent coherent fate counters');
    check(causal.evaluated_frozen_candidates === 0 ? causal.observations.length === 0 :
      causal.evaluated_frozen_candidates === causal.observations.length + causal.refused_frozen_candidates,
    'Incomplete coherent attempted-test accounting');
    for (const name of Object.keys(arrays)) {
      const keys = new Set();
      for (const item of causal[name]) {
        check(DEPTHS.includes(depthOf(item)), 'Invalid coherent depth');
        if (name === 'prior_refusals') {
          check(typeof item.reason === 'string' && /^[a-z0-9_]{1,96}$/.test(item.reason) &&
            !Object.hasOwn(Object.prototype, item.reason),
            'Invalid coherent refusal');
          continue;
        }
        check(typeof item.track_id === 'string' && /^[A-Za-z0-9._-]{1,64}$/.test(item.track_id) &&
          [0, 1].includes(item.endpoint_model), 'Invalid coherent token');
        encodeUint64(item.cohort_id?.epoch_exact); encodeUint64(item.frozen_sequence_exact);
        check(item.cohort_id.epoch_exact === lineage.history_epoch_exact &&
          item.cohort_id.frozen_sequence_exact === item.frozen_sequence_exact,
        'Inconsistent coherent cohort');
        const key = tokenKey(item);
        check(!keys.has(key), 'Duplicate coherent token'); keys.add(key);
        if (name === 'issued_hypotheses') {
          encodeUint64(item.due_sequence_exact);
          check(item.frozen_sequence_exact === lineage.sequence_exact &&
            BigInt(item.due_sequence_exact) > BigInt(lineage.sequence_exact), 'Invalid coherent due sequence');
        }
        if (name === 'issued_hypotheses' || name === 'observations') {
          const prefix = name === 'issued_hypotheses' ? 'prior_' : '';
          for (const field of ['sequences', 'first_samples', 'end_samples']) {
            const values = item[`${prefix}support_${field}_exact`];
            check(Array.isArray(values) && values.length === item.depth, 'Missing exact coherent support');
            values.forEach(encodeUint64);
          }
        }
        if (name === 'observations') {
          check(item.newest_sequence_exact === lineage.sequence_exact &&
            typeof item.cfar_passed === 'boolean' && Number.isFinite(item.frozen_test_ratio) &&
            item.frozen_test_ratio >= 0 && Number.isFinite(item.full_audit_ratio) &&
            item.full_audit_ratio >= 0, 'Invalid coherent threshold observation');
        }
        if (name === 'accepted_continuations' && item.fate !== undefined)
          check(Object.hasOwn(FATES, item.fate) || item.fate === 'tracker_outcome_unavailable',
            'Invalid coherent terminal fate');
      }
    }
    const observations = new Map(causal.observations.map(item => [tokenKey(item), item]));
    const accepted = new Map(causal.accepted_continuations.map(item => [tokenKey(item), item]));
    const consumedKeys = new Set(causal.consumed_continuations.map(tokenKey));
    check([...accepted].every(([key]) => observations.get(key)?.cfar_passed === true) &&
      [...accepted].every(([key, item]) => item.fate !== 'consumed' || consumedKeys.has(key)) &&
      [...observations].every(([key, item]) => item.cfar_passed === accepted.has(key)) &&
      causal.consumed_continuations.every(item => accepted.has(tokenKey(item)) &&
        [undefined, 'consumed'].includes(accepted.get(tokenKey(item)).fate)), 'Incomplete coherent outcome join');
    for (const [fate, counter] of Object.entries(FATES))
      check(causal.accepted_continuations.filter(item => item.fate === fate).length <= causal[counter],
        'Coherent labels exceed canonical counter');
    const receipt = {schema: 'vectorwarp-coherent-fate-frame-v1', channel,
      timestamp_ms: tracker.timestamp, lineage, execution_scope: qualification.execution_scope,
      available: typeof qualification.available === 'boolean' ? qualification.available : null,
      reason: qualification.reason, production_qualified: qualification.production_qualified === true,
      causal_continuation: causal};
    const text = JSON.stringify(receipt), bytes = Buffer.byteLength(text);
    check(bytes <= this.limits.maxFrameBytes, 'Coherent receipt byte capacity');
    // Detach from publication objects and bound retained data before admission.
    return {value: JSON.parse(text), text, bytes};
  }
  detectionReceipt(detection, channel, fallbackTimestamp) {
    if (typeof detection === 'string') detection = JSON.parse(detection);
    const fp = detection?.fixed_publication;
    if (!fp || typeof fp !== 'object' || Array.isArray(fp)) return null;
    const timestamp = detection.timestamp ?? fallbackTimestamp;
    check(/^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$/.test(channel) && count(timestamp),
      'Invalid coherent frame identity');
    check(fp.schema === 'resident-fixed-publication-v1', 'Invalid fixed publication schema');
    const lineage = {
      capture_epoch_exact: encodeUint64(fp.source_frontend?.epoch ??
        detection.input_lineage?.captureEpochExact ?? fp.source_plan ?? 0),
      history_epoch_exact: encodeUint64(fp.source_generation),
      sequence_exact: encodeUint64(fp.consumed_sequence),
      first_input_sample_exact: encodeUint64(fp.first_sample),
      end_input_sample_exact: encodeUint64(fp.end_sample)
    };
    check(BigInt(lineage.end_input_sample_exact) > BigInt(lineage.first_input_sample_exact),
      'Invalid coherent sample interval');
    for (const key of ['available_cpis', 'eligible_depth_mask', 'ranked_depth_mask',
      'excluded_depth_mask', 'selection_capacity', 'ordinary_published'])
      check(count(fp[key]), `Invalid fixed publication ${key}`);
    check(typeof fp.refined_phase_trials === 'boolean' &&
      typeof fp.exclusion_reason === 'string' && /^[a-z0-9_]{1,96}$/.test(fp.exclusion_reason) &&
      !Object.hasOwn(Object.prototype, fp.exclusion_reason),
    'Invalid fixed publication status');
    check(Array.isArray(fp.banks) && fp.banks.length === DEPTHS.length, 'Invalid fixed publication banks');
    const seenDepths = new Set();
    const banks = fp.banks.map(bank => {
      check(bank && typeof bank === 'object' && DEPTHS.includes(bank.depth) && !seenDepths.has(bank.depth),
        'Invalid fixed publication depth');
      seenDepths.add(bank.depth);
      const row = {depth: bank.depth};
      for (const field of FIXED_BANK_FIELDS) {
        check(count(bank[field]), `Invalid fixed publication ${field}`);
        row[field] = bank[field];
      }
      row.trials = bank.tested_phases;
      return row;
    });
    const births = Array.isArray(fp.births) ? fp.births.length : 0;
    const receipt = {schema: 'vectorwarp-coherent-fate-frame-v1', kind: 'phase_coherent', channel,
      timestamp_ms: timestamp, lineage, execution_scope: 'vulkan_resident_fixed_publication',
      available: fp.eligible_depth_mask > 0, reason: fp.exclusion_reason,
      production_qualified: false,
      fixed_publication: {schema: fp.schema, available_cpis: fp.available_cpis,
        eligible_depth_mask: fp.eligible_depth_mask, ranked_depth_mask: fp.ranked_depth_mask,
        excluded_depth_mask: fp.excluded_depth_mask, selection_capacity: fp.selection_capacity,
        refined_phase_trials: fp.refined_phase_trials, exclusion_reason: fp.exclusion_reason,
        ordinary_published: fp.ordinary_published, births, banks}};
    const text = JSON.stringify(receipt), bytes = Buffer.byteLength(text);
    check(bytes <= this.limits.maxFrameBytes, 'Coherent receipt byte capacity');
    return {value: JSON.parse(text), text, bytes};
  }
  close(epoch, reason) {
    if (epoch.closed_reason) return;
    epoch.closed_reason = reason;
    delete epoch.lastText;
    for (const item of epoch.pending.values()) ++epoch.depths[DEPTHS.indexOf(item.depth)].right_censored;
    epoch.pending.clear();
  }
  reset(reason = 'processor_session_reset') {
    for (const channel of this.channels.values()) this.close(channel.epochs.at(-1), reason);
  }
  accept(tracker, {channel = 'primary'} = {}) {
    try {
      const frame = this.receipt(tracker, channel);
      if (!frame) return false;
      const {lineage, causal_continuation: causal} = frame.value;
      let lane = this.channels.get(channel);
      check(lane || this.channels.size < this.limits.maxChannels, 'Coherent channel capacity');
      if (!lane) { lane = {epochs: []}; this.channels.set(channel, lane); }
      let epoch = lane.epochs.at(-1);
      const identity = `${lineage.capture_epoch_exact}:${lineage.history_epoch_exact}`;
      const sequence = BigInt(lineage.sequence_exact);
      if (epoch && !epoch.closed_reason && epoch.identity === identity &&
          sequence === BigInt(epoch.last_sequence_exact)) {
        check(epoch.lastText === frame.text, 'Changed duplicate coherent frame');
        return false;
      }
      if (epoch && !epoch.closed_reason && (epoch.identity !== identity ||
          sequence < BigInt(epoch.last_sequence_exact) || epoch.frames === this.limits.maxEpochFrames))
        this.close(epoch, epoch.identity !== identity ? 'native_epoch_reset' :
          sequence < BigInt(epoch.last_sequence_exact) ? 'sequence_regression' : 'counter_retention_boundary');
      if (!epoch || epoch.closed_reason) {
        epoch = {ledger_epoch: ++this.serial, identity, first_sequence_exact: lineage.sequence_exact,
          last_sequence_exact: lineage.sequence_exact, frames: 0, missing_frames_exact: '0',
          closed_reason: null, depths: DEPTHS.map(depthCounters), pending: new Map(),
          native_evaluated: 0, native_refused: 0, refusals_depth_unassigned: 0,
          native_unavailable_frames: 0, availability_unreported_frames: 0, reason_counts: {},
          native_fates: Object.fromEntries(Object.keys(FATES).map(key => [key, 0]))};
        lane.epochs.push(epoch);
        while (lane.epochs.length > this.limits.maxEpochs) { lane.epochs.shift(); ++this.evictedEpochs; }
      }
      if (epoch.frames && sequence > BigInt(epoch.last_sequence_exact) + 1n)
        epoch.missing_frames_exact = String(BigInt(epoch.missing_frames_exact) +
          sequence - BigInt(epoch.last_sequence_exact) - 1n);
      const depth = item => epoch.depths[DEPTHS.indexOf(depthOf(item))];
      const observed = new Set(causal.observations.map(tokenKey));
      const due = new Map();
      for (const [key, item] of epoch.pending) if (BigInt(item.due_sequence_exact) <= sequence) {
        epoch.pending.delete(key); ++depth(item).due;
        if (BigInt(item.due_sequence_exact) === sequence) due.set(key, item);
        else ++depth(item).evaluation_unavailable;
      }
      const untested = [...due].filter(([key]) => !observed.has(key));
      if (untested.length !== causal.refused_frozen_candidates)
        epoch.refusals_depth_unassigned += causal.refused_frozen_candidates;
      for (const [, item] of untested)
        ++depth(item)[untested.length === causal.refused_frozen_candidates ? 'refused' : 'evaluation_unavailable'];
      for (const item of causal.observations) {
        const counters = depth(item);
        if (!due.has(tokenKey(item))) { ++counters.left_censored; ++counters.due; }
        ++counters.tested;
        if (!item.cfar_passed) ++counters.below_threshold;
        observeRatio(counters.frozen_test_ratio, item.frozen_test_ratio);
        observeRatio(counters.full_audit_ratio, item.full_audit_ratio);
        observeRatio(counters.local_peak_center_threshold_ratio,
          item.neighbor_diagnostics?.local_peak?.center_threshold_ratio);
      }
      const consumed = new Set(causal.consumed_continuations.map(tokenKey));
      const remaining = Object.fromEntries(Object.entries(FATES).map(([fate, key]) => [fate, causal[key]]));
      const labels = causal.accepted_continuations.map(item => {
        const label = Object.hasOwn(FATES, item.fate) ? item.fate :
          consumed.has(tokenKey(item)) ? 'consumed' : null;
        if (label) --remaining[label];
        return label;
      });
      const unresolved = labels.filter(label => label === null).length;
      const unanimous = Object.entries(remaining).filter(([, total]) => total > 0);
      const determined = unanimous.length === 1 && unanimous[0][1] === unresolved ? unanimous[0][0] : null;
      let index = 0;
      for (const item of causal.accepted_continuations) {
        ++depth(item).accepted;
        // Older receipts can uniquely assign an aggregate only when every
        // remaining candidate has the same native fate. Mixed outcomes stay
        // unavailable by depth; no track/gate classification is repeated here.
        const fate = labels[index++] ?? determined ?? 'fate_unavailable';
        ++depth(item)[fate];
      }
      for (const [fate, key] of Object.entries(FATES)) epoch.native_fates[fate] += causal[key];
      epoch.native_evaluated += causal.evaluated_frozen_candidates;
      epoch.native_refused += causal.refused_frozen_candidates;
      epoch.native_unavailable_frames += frame.value.available === false;
      epoch.availability_unreported_frames += frame.value.available === null;
      const nativeReason = frame.value.reason;
      const reason = typeof nativeReason === 'string' && /^[a-z0-9_]{1,96}$/.test(nativeReason) &&
        !Object.hasOwn(Object.prototype, nativeReason) && (Object.hasOwn(epoch.reason_counts, nativeReason) ||
        Object.keys(epoch.reason_counts).length < 64) ? nativeReason : 'other_or_unreported';
      epoch.reason_counts[reason] = (epoch.reason_counts[reason] || 0) + 1;
      for (const item of causal.prior_refusals) {
        const reasons = depth(item).prior_refusals;
        const reason = Object.hasOwn(reasons, item.reason) || Object.keys(reasons).length < 64 ? item.reason : 'other';
        reasons[reason] = (reasons[reason] || 0) + 1;
      }
      for (const item of causal.issued_hypotheses) {
        ++depth(item).issued;
        if (epoch.pending.size >= this.limits.maxPending) ++depth(item).right_censored;
        else epoch.pending.set(tokenKey(item), {depth: item.depth, due_sequence_exact: item.due_sequence_exact});
      }
      ++epoch.frames; epoch.last_sequence_exact = lineage.sequence_exact; epoch.lastText = frame.text;
      this.frames.push(frame); this.bytes += frame.bytes;
      while (this.frames.length > this.limits.maxFrames || this.bytes > this.limits.maxBytes) {
        this.bytes -= this.frames.shift().bytes; ++this.evictedFrames;
      }
      try { this.onReceipt(frame.value); }
      catch (error) { this.lastError = `Recording receipt: ${error.message}`; }
      return true;
    } catch (error) { ++this.rejected; this.lastError = error.message; return false; }
  }
  acceptDetection(detection, {channel = 'primary', timestamp} = {}) {
    try {
      const frame = this.detectionReceipt(detection, channel, timestamp);
      if (!frame) return false;
      const {lineage, fixed_publication: fp} = frame.value;
      let lane = this.channels.get(channel);
      check(lane || this.channels.size < this.limits.maxChannels, 'Coherent channel capacity');
      if (!lane) { lane = {epochs: []}; this.channels.set(channel, lane); }
      let epoch = lane.epochs.at(-1);
      const identity = `fixed:${lineage.capture_epoch_exact}:${lineage.history_epoch_exact}`;
      const sequence = BigInt(lineage.sequence_exact);
      if (epoch && !epoch.closed_reason && epoch.identity === identity &&
          sequence === BigInt(epoch.last_sequence_exact)) {
        check(epoch.lastText === frame.text, 'Changed duplicate coherent frame');
        return false;
      }
      if (epoch && !epoch.closed_reason && (epoch.identity !== identity ||
          sequence < BigInt(epoch.last_sequence_exact) || epoch.frames === this.limits.maxEpochFrames))
        this.close(epoch, epoch.identity !== identity ? 'native_epoch_reset' :
          sequence < BigInt(epoch.last_sequence_exact) ? 'sequence_regression' : 'counter_retention_boundary');
      if (!epoch || epoch.closed_reason) {
        epoch = {ledger_epoch: ++this.serial, kind: 'phase_coherent',
          execution_scope: 'vulkan_resident_fixed_publication', identity,
          first_sequence_exact: lineage.sequence_exact, last_sequence_exact: lineage.sequence_exact,
          frames: 0, missing_frames_exact: '0', closed_reason: null,
          available: false, available_cpis: 0, eligible_depth_mask: 0, ranked_depth_mask: 0,
          excluded_depth_mask: 0, selection_capacity: 0, refined_phase_trials: false,
          exclusion_reason: 'none', ordinary_published: 0, births: 0, native_evaluated: 0,
          native_unavailable_frames: 0, availability_unreported_frames: 0, reason_counts: {},
          depths: DEPTHS.map(fixedDepthCounters), pending: new Map()};
        lane.epochs.push(epoch);
        while (lane.epochs.length > this.limits.maxEpochs) { lane.epochs.shift(); ++this.evictedEpochs; }
      }
      if (epoch.frames && sequence > BigInt(epoch.last_sequence_exact) + 1n)
        epoch.missing_frames_exact = String(BigInt(epoch.missing_frames_exact) +
          sequence - BigInt(epoch.last_sequence_exact) - 1n);
      for (const bank of fp.banks) {
        const counters = epoch.depths[DEPTHS.indexOf(bank.depth)];
        counters.trials += bank.tested_phases;
        for (const field of FIXED_BANK_FIELDS) counters[field] += bank[field];
        epoch.native_evaluated += bank.tested_phases;
      }
      Object.assign(epoch, {available: frame.value.available, available_cpis: fp.available_cpis,
        eligible_depth_mask: fp.eligible_depth_mask, ranked_depth_mask: fp.ranked_depth_mask,
        excluded_depth_mask: fp.excluded_depth_mask, selection_capacity: fp.selection_capacity,
        refined_phase_trials: fp.refined_phase_trials, exclusion_reason: fp.exclusion_reason});
      epoch.ordinary_published += fp.ordinary_published;
      epoch.births += fp.births;
      epoch.native_unavailable_frames += frame.value.available === false;
      const reason = fp.exclusion_reason;
      epoch.reason_counts[reason] = (epoch.reason_counts[reason] || 0) + 1;
      ++epoch.frames; epoch.last_sequence_exact = lineage.sequence_exact; epoch.lastText = frame.text;
      this.frames.push(frame); this.bytes += frame.bytes;
      while (this.frames.length > this.limits.maxFrames || this.bytes > this.limits.maxBytes) {
        this.bytes -= this.frames.shift().bytes; ++this.evictedFrames;
      }
      try { this.onReceipt(frame.value); }
      catch (error) { this.lastError = `Recording receipt: ${error.message}`; }
      return true;
    } catch (error) { ++this.rejected; this.lastError = error.message; return false; }
  }
  snapshot({channel, includeFrames = false} = {}) {
    const epochs = [...this.channels.values()].flatMap(lane => lane.epochs);
    return {schema: 'vectorwarp-coherent-fate-ledger-v1', scope: 'api-observed-native-frames',
      evaluation_scope: 'instrumentation_only_not_incremental_benefit_or_false_track_qualification',
      fate_attribution: 'native_labels_exact_consumed_join_or_unanimous_native_counts',
      censoring: 'unresolved_at_query_reset_or_retention_boundary_not_radar_failure',
      truth_used_for_inference: false, retention: {...this.limits, retained_frames: this.frames.length,
        retained_bytes: this.bytes, byte_accounting: 'serialized_receipts_not_heap_size',
        retained_epochs: epochs.length, pending_tokens: epochs.reduce((sum, epoch) => sum + epoch.pending.size, 0),
        last_frame_json_bytes: epochs.reduce((sum, epoch) => sum + Buffer.byteLength(epoch.lastText || ''), 0),
        evicted_frames: this.evictedFrames, evicted_epochs: this.evictedEpochs},
      rejected_frames: this.rejected, last_error: this.lastError,
      channels: [...this.channels].filter(([id]) => channel === undefined || channel === id)
        .map(([id, lane]) => ({channel: id, epochs: lane.epochs.map(epoch => {
          const {pending, lastText, ...summary} = epoch;
          return {...summary, depths: epoch.kind === 'phase_coherent' ?
            epoch.depths.map(row => ({...row})) :
            epoch.depths.map(row => ({...row,
              pending: [...pending.values()].filter(item => item.depth === row.depth).length,
              right_censored: row.right_censored + [...pending.values()].filter(item => item.depth === row.depth).length}))};
        })})),
      ...(includeFrames ? {frames: this.frames.filter(frame => channel === undefined ||
        frame.value.channel === channel).map(frame => frame.value)} : {})};
  }
}

// Tracker publication arrives either as a legacy product or inside a complete
// illuminator envelope.  Keep the common operational consumers here so their
// admission semantics cannot drift.  The envelope is optional: legacy tracker
// JSON deliberately has no invented lane/capture/diagnostic metadata.
function ingestTrackerFrame({tracker, healthTracker = tracker, detections = null, channel = 'primary', diagnostics = null,
  resetOnTimestampRegression = false, radarPerformanceHealth,
  evidenceConsumers = [], multiIlluminatorEvidence = null,
  causalFunnelRecorder = null, causalFrame = null, causalMaximum = 32,
  coherentFateLedger = null} = {}) {
  coherentFateLedger?.accept(healthTracker, {channel});
  if (detections) coherentFateLedger?.acceptDetection?.(detections, {channel, timestamp: causalFrame?.timestamp});
  let causalAccepted = false;
  if (causalFrame && causalFunnelRecorder?.status?.().api_ingest_enabled) {
    try {
      causalAccepted = causalFunnelRecorder.accept(
        createMultiIlluminatorCausalFrame(causalFrame, causalMaximum));
    } catch (_) {
      // Optional diagnostics must never interrupt radar publication.
    }
  }
  const healthAccepted = radarPerformanceHealth ? radarPerformanceHealth.accept(healthTracker,
    {channel, diagnostics, resetOnTimestampRegression}) : false;
  for (const consumer of evidenceConsumers) consumer.acceptTracker(tracker);
  if (multiIlluminatorEvidence && causalFrame)
    multiIlluminatorEvidence.accept(causalFrame);
  return {healthAccepted, causalAccepted};
}

module.exports = {ingestTrackerFrame, CoherentFateLedger};
