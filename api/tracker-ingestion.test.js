'use strict';

const assert = require('node:assert/strict');
const {ingestTrackerFrame, CoherentFateLedger} = require('./tracker-ingestion');

const legacy = {timestamp: 1000, n: 2, nTentative: 1, nAssociated: 0,
  nActive: 1, nConfirmed: 0, nCoasting: 0, data: []};
const calls = [];
const health = {accept(frame, options) { calls.push(['health', frame, options]); return true; }};
const exact = {acceptTracker(frame) { calls.push(['exact', frame]); }};
const provisional = {acceptTracker(frame) { calls.push(['provisional', frame]); }};
const oprs = {acceptTracker(frame) { calls.push(['oprs', frame]); }};

// Legacy primary products still feed health and the three ordinary evidence
// consumers, but cannot fabricate causal diagnostics from absent metadata.
const legacyResult = ingestTrackerFrame({tracker: legacy, radarPerformanceHealth: health,
  evidenceConsumers: [exact, provisional, oprs], resetOnTimestampRegression: true});
assert.deepEqual(legacyResult, {healthAccepted: true, causalAccepted: false});
assert.deepEqual(calls, [
  ['health', legacy, {channel: 'primary', diagnostics: null, resetOnTimestampRegression: true}],
  ['exact', legacy], ['provisional', legacy], ['oprs', legacy]
]);

// A canonical single-lane product may carry the same diagnostics contract as
// an illuminator envelope. Admission forwards that producer evidence exactly;
// it never derives or fills counters in the API.
calls.length = 0;
const primaryDiagnostics = {detections: 2, birth_candidates: 1,
  birth_snr_rejected: 0, birth_ridge_rejected: 0, initiated: 1,
  associations: 1, promotions: 1, misses: 0, tentative_expired: 0,
  inactivity_deleted: 0, birth_exclusive_rejected: 1};
ingestTrackerFrame({tracker: legacy, diagnostics: primaryDiagnostics,
  radarPerformanceHealth: health});
assert.deepEqual(calls, [['health', legacy,
  {channel: 'primary', diagnostics: primaryDiagnostics,
    resetOnTimestampRegression: false}]]);

calls.length = 0;
const envelope = {id: 'fm-90.5', timestamp: 2000, frequency_hz: 90500000,
  sample_rate_hz: 300000, first_input_sample: 100, end_input_sample: 200,
  detections: {delay: [], doppler: [], snr: []}, tracks: {...legacy, timestamp: 2000},
  trackerDiagnostics: {detections: 0, tracks_before: 1, tracks_after: 2,
    candidate_track_pairs: 0, pair_already_claimed: 0, pair_delay_rejected: 0,
    pair_doppler_rejected: 0, pair_in_gate: 0, associations: 1, misses: 0,
    promotions: 0, tentative_expired: 0, inactivity_deleted: 0,
    birth_candidates: 1, birth_snr_rejected: 1, birth_ridge_rejected: 0, initiated: 0}};
const recorder = {status() { return {api_ingest_enabled: true}; }, accept(frame) {
  calls.push(['causal', frame]); return true;
}};
const multiEvidence = {accept(frame) { calls.push(['multi', frame]); }};
const multiResult = ingestTrackerFrame({tracker: envelope.tracks, channel: envelope.id,
  diagnostics: envelope.trackerDiagnostics, radarPerformanceHealth: health,
  multiIlluminatorEvidence: multiEvidence, causalFunnelRecorder: recorder,
  causalFrame: envelope});
assert.deepEqual(multiResult, {healthAccepted: true, causalAccepted: true});
assert.equal(calls[0][0], 'causal');
assert.equal(calls[0][1].channel, 'fm-90.5');
assert.deepEqual(calls[1], ['health', envelope.tracks,
  {channel: 'fm-90.5', diagnostics: envelope.trackerDiagnostics, resetOnTimestampRegression: false}]);
assert.deepEqual(calls[2], ['multi', envelope]);

console.log('Unified legacy and multi-illuminator tracker ingestion passed.');

// Native primary and illuminator transports retain the same immutable plan in
// their tracker product. Reporting must not invent a route-specific horizon.
const {RadarPerformanceHealth} = require('./radar-performance-health');
const nativeHealth = new RadarPerformanceHealth();
for (let index = 1; index <= 25; ++index) {
  const native = {...legacy, timestamp: index * 500,
    resolved_product_plan: JSON.stringify({schema: 'vectorwarp-resolved-products-v1', trackerN: 25})};
  ingestTrackerFrame({tracker: JSON.stringify(native), radarPerformanceHealth: nativeHealth});
  ingestTrackerFrame({tracker: native, channel: 'native-lane', radarPerformanceHealth: nativeHealth,
    causalFrame: {...envelope, tracks: native}});
}
const nativeChannels = nativeHealth.snapshot().channels;
assert.deepEqual(nativeChannels.map(channel => channel.samples), [25, 25]);
assert.deepEqual(nativeChannels[0].observationWindow, nativeChannels[1].observationWindow);

// Full-GPU fixed_publication detections feed CoherentFateLedger cleanly across
// both single-lane and multi-lane paths while preserving host-side causal_continuation.
const fixedBank = (depth, tested, accepted, published) => ({
  depth, selected_families: published ? 2 : 0, frozen_phases: tested, tested_phases: tested,
  threshold_accepted: accepted, interpolated_accepted: 0, accepted_families: published,
  no_accepted_phase: published ? 1 : 0, ordinary_overlap: 0, key_excluded: 0,
  centroid_excluded: 0, published_families: published, unevaluated_phases: 0, interpolation_excluded: 0
});
const makeFixedDetection = (seq, availableCpis, mask, reason, published) => ({
  timestamp: 5000 + seq * 500, delay: [10], doppler: [25], snr: [12],
  fixed_publication: {
    schema: 'resident-fixed-publication-v1', source_plan: 7, source_lane: 0,
    source_generation: 3, consumed_sequence: seq, resident_stage_mask: 510,
    first_sample: seq * 1000, end_sample: (seq + 1) * 1000,
    available_cpis: availableCpis, eligible_depth_mask: mask, ranked_depth_mask: mask,
    excluded_depth_mask: 7 ^ mask, selection_capacity: 64, refined_phase_trials: true,
    exclusion_reason: reason, ordinary_published: 1, births: [{track_id: 4, candidate_index: 0}],
    source_frontend: {epoch: 2},
    banks: [fixedBank(2, 12, 3, published), fixedBank(4, 24, 5, published), fixedBank(8, 0, 0, 0)]
  }
});
const ledgerReceipts = [];
const ledger = new CoherentFateLedger({onReceipt: r => ledgerReceipts.push(r)});
assert.equal(ledger.acceptDetection({timestamp: 1000, delay: [], doppler: [], snr: []}), false);
assert.equal(ledger.snapshot().rejected_frames, 0, 'Ordinary detections without fixed_publication are ignored');
const fp1 = makeFixedDetection(1, 2, 1, 'warmup', 1);
assert.equal(ledger.acceptDetection(fp1, {channel: 'primary'}), true);
assert.equal(ledger.acceptDetection(fp1, {channel: 'primary'}), false, 'Identical sequence is idempotent');
assert.equal(ledger.acceptDetection(makeFixedDetection(2, 4, 3, 'none', 2), {channel: 'primary'}), true);
const laneEnvelope = {...envelope, id: 'fm-90.5', detections: makeFixedDetection(3, 8, 7, 'none', 1)};
ingestTrackerFrame({tracker: laneEnvelope.tracks, detections: laneEnvelope.detections,
  channel: laneEnvelope.id, coherentFateLedger: ledger, causalFrame: laneEnvelope});
const snap = ledger.snapshot({includeFrames: true});
assert.equal(snap.retention.retained_frames, 3);
assert.equal(snap.rejected_frames, 0);
assert.equal(ledgerReceipts.length, 3);
assert.equal(snap.channels.length, 2);
const primaryEpoch = snap.channels.find(c => c.channel === 'primary').epochs[0];
assert.equal(primaryEpoch.kind, 'phase_coherent');
assert.equal(primaryEpoch.frames, 2);
assert.equal(primaryEpoch.available, true);
assert.equal(primaryEpoch.available_cpis, 4);
assert.equal(primaryEpoch.eligible_depth_mask, 3);
assert.equal(primaryEpoch.selection_capacity, 64);
assert.equal(primaryEpoch.refined_phase_trials, true);
assert.equal(primaryEpoch.exclusion_reason, 'none');
assert.equal(primaryEpoch.births, 2);
assert.equal(primaryEpoch.depths[0].trials, 24);
assert.equal(primaryEpoch.depths[0].threshold_accepted, 6);
assert.equal(primaryEpoch.depths[0].published_families, 3);
assert.equal(snap.channels.find(c => c.channel === 'fm-90.5').epochs[0].frames, 1);
assert.equal(ledger.acceptDetection({timestamp: 9000, fixed_publication: {schema: 'bad'}}), false);
assert.equal(ledger.snapshot().rejected_frames, 1);
