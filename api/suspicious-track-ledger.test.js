'use strict';

const assert = require('node:assert/strict');
const fs = require('fs');
const os = require('os');
const path = require('path');
const {SuspiciousTrackLedger} = require('./suspicious-track-ledger');

const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'suspicious-ledger-'));
const filename = path.join(directory, 'ledger.json');
const definitions = [
  {id: 'a', frequency_hz: 509_000_000, output_sample_rate_hz: 1_000_000,
    transmitter: {latitude: 40, longitude: -80, altitude: 300}},
  {id: 'b', frequency_hz: 515_000_000, output_sample_rate_hz: 1_000_000,
    transmitter: {latitude: 40, longitude: -80, altitude: 300}},
  {id: 'c', frequency_hz: 527_000_000, output_sample_rate_hz: 1_000_000,
    transmitter: {latitude: 40.2, longitude: -79.8, altitude: 320}},
];
let now = 1000;
const ledger = new SuspiciousTrackLedger(definitions, {filename, now: () => now,
  persistIntervalMs: 0, minimumDurationMs: 2000, minimumMeasuredSamples: 3,
  minimumAbsoluteDopplerHz: 5, minimumDelayMotionKm: .001,
  minimumDopplerMotionHz: 1, maximumSamplesPerTrack: 20});
function frame(id, frequency, index, delayOffset = 0, dopplerScale = 1) {
  const timestamp = 1000 + index * 1000;
  return {id, frequency_hz: frequency, sample_rate_hz: 1_000_000, timestamp,
    capture_epoch: 7, capture_first_input_sample: index * 1000,
    capture_end_input_sample: (index + 1) * 1000,
    tracks: {timestamp, data: [{id: `track-${id}`, state: 'ACTIVE', n: index + 1,
      measured: true, delay: 100 + index * .02 + delayOffset,
      doppler: (-40 + index) * dopplerScale}]}};
}
for (let index = 0; index < 6; index += 1) {
  now = 1000 + index * 1000;
  ledger.accept(frame('a', 509_000_000, index));
  ledger.accept(frame('b', 515_000_000, index, .2, 515 / 509));
  ledger.accept(frame('c', 527_000_000, index, 30, .8));
}
let snapshot = ledger.snapshot({includeSamples: true});
assert.equal(snapshot.decision_effect, 'observation-only');
assert.equal(snapshot.selection_policy.includes('truth-blind'), true);
assert.equal(snapshot.retained_tracks.length, 3);
assert.ok(snapshot.events.some(event => event.channels.length === 3 &&
  event.distinct_transmitter_sites.length === 2));
const event = snapshot.events.find(item => item.channels.length === 3);
assert.equal(event.truth_used_for_selection, false);
assert.ok(event.same_site_consistency.some(value => value.consistent));
assert.equal(snapshot.retained_tracks[0].samples[0].capture_epoch, 7,
  'capture lineage must survive retention');
assert.equal(ledger.attachTruthAssessment(event.event_id,
  {coverage_complete: false, outcome: 'abstain'}), true);
ledger.close();
snapshot = JSON.parse(fs.readFileSync(filename, 'utf8'));
assert.equal(snapshot.assessments[0].role, 'post-inference-evaluation-only');
assert.equal(snapshot.assessments[0].assessment.outcome, 'abstain');

const bounded = new SuspiciousTrackLedger([definitions[0]], {maximumSamplesPerTrack: 3,
  minimumDurationMs: 0, minimumMeasuredSamples: 1, minimumAbsoluteDopplerHz: 0,
  minimumDelayMotionKm: 0, minimumDopplerMotionHz: 0});
for (let index = 0; index < 8; index += 1) bounded.accept(frame('a', 509_000_000, index));
const boundedSnapshot = bounded.snapshot({includeSamples: true});
assert.equal(boundedSnapshot.retained_tracks[0].samples.length, 3);
assert.equal(boundedSnapshot.counters.truncated_track_samples, 5,
  'sample overflow must be explicit rather than silent');

const totalBounded = new SuspiciousTrackLedger([definitions[0]], {maximumSamplesPerTrack: 8,
  maximumTotalSamples: 4, minimumDurationMs: 0, minimumMeasuredSamples: 1,
  minimumAbsoluteDopplerHz: 0, minimumDelayMotionKm: 0, minimumDopplerMotionHz: 0});
for (let index = 0; index < 8; index += 1) totalBounded.accept(frame('a', 509_000_000, index));
assert.ok(totalBounded.snapshot().counters.evicted_active_tracks > 0,
  'the total sample bound must apply even when every sample is still active');

// Regression: coincidence formation must use a one-pass inverse index rather
// than scanning every retained event for every candidate pair.  Overriding
// Array.includes makes the old quadratic event scan fail deterministically
// without relying on a machine-specific wall-clock threshold.
const indexed = new SuspiciousTrackLedger(definitions.slice(0, 2), {
  minimumDurationMs: 0, minimumMeasuredSamples: 1, minimumMeasuredFraction: 0,
  minimumAbsoluteDopplerHz: 0, minimumDelayMotionKm: 0,
  minimumDopplerMotionHz: 0, coincidenceIntervalMs: Number.MAX_SAFE_INTEGER});
indexed.accept(frame('a', 509_000_000, 0));
indexed.accept(frame('b', 515_000_000, 0, .2, 515 / 509));
indexed.events = Array.from({length: 64}, (_, index) => {
  const keys = [`historical-${index}`];
  Object.defineProperty(keys, 'includes', {value: () => {
    throw new Error('quadratic event scan');
  }});
  return {event_id: `historical-event-${index}`, track_keys: keys,
    channels: ['historical'], distinct_transmitter_sites: [], same_site_consistency: []};
});
assert.doesNotThrow(() => indexed.findCoincidences());
assert.ok(indexed.events.some(item => item.channels.includes('a') && item.channels.includes('b')));

// Regression: findCoincidences must not rebuild Set(event.track_keys) on every
// O(N^2) candidate pair, event.track_keys must stay bounded with explicit
// eviction accounting (including on reload), and live/candidate tracks must be
// protected from eviction even if their started_at is older than historical keys.
const bloatedDir = fs.mkdtempSync(path.join(os.tmpdir(), 'suspicious-ledger-bloated-'));
try {
  const bloatedFile = path.join(bloatedDir, 'ledger.json');
  const hugeKeys = Array.from({length: 4500}, (_, index) => `a:old-${index}:${1000 + index * 10}`);
  // Include a legacy duplicate and an unparseable suffix to verify dedup & -Infinity handling.
  const persistedKeys = ['legacy-no-ts', ...hugeKeys, hugeKeys.at(-1)];
  fs.writeFileSync(bloatedFile, JSON.stringify({
    schema: 'vectorwarp-suspicious-track-ledger-v1',
    retained_tracks: [],
    events: [{
      event_id: 'suspicious-bloated',
      created_at: 1000,
      updated_at: 46000,
      status: 'radar-only-candidate',
      truth_used_for_selection: false,
      track_keys: persistedKeys,
      channels: ['a', 'b', 'c'],
      distinct_transmitter_sites: ['40.000000:-80.000000:300.000000', '40.200000:-79.800000:320.000000'],
      same_site_consistency: [],
      evidence_class: 'multiple-distinct-bistatic-geometries',
    }],
    assessments: [],
    counters: {evicted_event_track_keys: 7},
  }));
  let clock = 50000;
  const boundedOnLoad = new SuspiciousTrackLedger(definitions, {
    filename: bloatedFile,
    now: () => clock,
    minimumDurationMs: 0,
    minimumMeasuredSamples: 1,
    minimumMeasuredFraction: 0,
    minimumAbsoluteDopplerHz: 0,
    minimumDelayMotionKm: 0,
    minimumDopplerMotionHz: 0,
    maximumTrackKeysPerEvent: 512,
    coincidenceIntervalMs: Number.MAX_SAFE_INTEGER,
  });
  assert.equal(boundedOnLoad.events[0].track_keys.length, 512,
    'loading a bloated event must enforce maximumTrackKeysPerEvent immediately');
  assert.equal(boundedOnLoad.events[0].track_keys[0], hugeKeys[4500 - 512],
    'recency-ordered eviction must preserve order from the 512th newest key');
  assert.equal(boundedOnLoad.events[0].track_keys.at(-1), hugeKeys.at(-1),
    'recency-ordered eviction must retain the newest track keys');
  assert.equal(boundedOnLoad.counters.evicted_event_track_keys, 7 + (4501 - 512),
    'evicted_event_track_keys must accumulate onto persisted counter after deduplication');

  // Populate all 128 overlapping candidate tracks (8,128 pairs), including two
  // long-lived tracks whose started_at (500, 501) is older than every historical
  // key in the event while their last_at is current.
  const makeTrack = (ch, trackId, startedAt, lastAt) => ({
    track_key: `${ch.id}:${trackId}:${startedAt}`,
    channel: ch.id,
    track_id: trackId,
    frequency_hz: ch.frequency_hz,
    transmitter_site: ch.id === 'c' ? '40.200000:-79.800000:320.000000' : '40.000000:-80.000000:300.000000',
    started_at: startedAt,
    last_at: lastAt,
    duration_ms: lastAt - startedAt,
    observations: 10,
    measured_observations: 10,
    measured_fraction: 1,
    delay_motion_km: 1,
    doppler_motion_hz: 10,
    median_delay_km: 10,
    median_doppler_hz: -40 * (ch.frequency_hz / 509_000_000),
    samples: [],
  });
  boundedOnLoad.retained.push(makeTrack(definitions[0], 'long-a', 500, 50000));
  boundedOnLoad.retained.push(makeTrack(definitions[1], 'long-b', 501, 50000));
  for (let i = 0; i < 126; i += 1) {
    const ch = definitions[i % 3];
    const baseTs = 46000 + i;
    boundedOnLoad.retained.push(makeTrack(ch, `live-${i}`, baseTs, 50000));
  }
  // Link one retained track directly to the existing event so all 128 merge in.
  boundedOnLoad.events[0].track_keys.push(boundedOnLoad.retained[2].track_key);
  boundedOnLoad.findCoincidences();
  assert.equal(boundedOnLoad.events.length, 1);
  assert.equal(boundedOnLoad.events[0].event_id, 'suspicious-bloated',
    'long-lived tracks must merge into the existing event without replacing its event_id');
  assert.equal(boundedOnLoad.events[0].track_keys.length, 512);
  assert.ok(boundedOnLoad.events[0].track_keys.includes('a:long-a:500'),
    'active/candidate long-lived track must stay protected from started_at eviction');
  assert.ok(boundedOnLoad.events[0].track_keys.includes('b:long-b:501'),
    'second long-lived track must stay protected from started_at eviction');
  assert.equal(boundedOnLoad.events[0].same_site_consistency.length, 1,
    'same_site_consistency must deduplicate channel pairs across 128 candidates');

  // Deterministic guard: a subsequent pass with no new tracks must neither
  // iterate/copy event.track_keys (even on same-site pairs!) nor churn
  // evicted_event_track_keys, updated_at, or _dirty.
  const evictedAfterFirstPass = boundedOnLoad.counters.evicted_event_track_keys;
  const updatedBefore = boundedOnLoad.events[0].updated_at;
  boundedOnLoad._dirty = false;
  clock = 55000;
  let trackKeyIterations = 0;
  const keysRef = boundedOnLoad.events[0].track_keys;
  const origIterator = Array.prototype[Symbol.iterator];
  Object.defineProperty(keysRef, Symbol.iterator, {
    configurable: true,
    value() {
      trackKeyIterations += 1;
      return origIterator.call(this);
    },
  });
  boundedOnLoad.findCoincidences();
  delete keysRef[Symbol.iterator];
  // Exactly 1 iteration is allowed to build eventByTrackKey at start of pass;
  // zero extra iterations may occur inside the 8,128-pair loop.
  assert.equal(trackKeyIterations, 1,
    'steady-state fast path must never rebuild Set(event.track_keys) inside pair loop');
  assert.equal(boundedOnLoad.counters.evicted_event_track_keys, evictedAfterFirstPass,
    'protected long-lived tracks must not churn evicted_event_track_keys');
  assert.equal(boundedOnLoad.events[0].updated_at, updatedBefore,
    'unchanged fast-path pass must not churn updated_at');
  assert.equal(boundedOnLoad._dirty, false,
    'unchanged fast-path pass must not dirty the ledger');
} finally {
  fs.rmSync(bloatedDir, {recursive: true, force: true});
}

// Regression: merging two pre-existing events preserves the older (or assessed)
// event identity, transfers/cleans up assessments with zero orphans, and
// deduplicates reversed-order same_site_consistency channel pairs.
const mergeLedger = new SuspiciousTrackLedger(definitions, {
  now: () => 20000,
  minimumDurationMs: 0,
  minimumMeasuredSamples: 1,
  minimumMeasuredFraction: 0,
  minimumAbsoluteDopplerHz: 0,
  minimumDelayMotionKm: 0,
  minimumDopplerMotionHz: 0,
  coincidenceIntervalMs: Number.MAX_SAFE_INTEGER,
});
mergeLedger.events = [
  {
    event_id: 'suspicious-older-event',
    created_at: 1000,
    updated_at: 6000,
    status: 'radar-only-candidate',
    truth_used_for_selection: false,
    track_keys: ['a:1:1000', 'b:1:1000'],
    channels: ['a', 'b'],
    distinct_transmitter_sites: ['40.000000:-80.000000:300.000000'],
    same_site_consistency: [{channels: ['b', 'a'], consistent: true,
      delay_residual_km: 0.1, frequency_normalized_doppler_residual_hz: 0}],
    evidence_class: 'co-sited-frequency-corroboration',
  },
  {
    event_id: 'suspicious-newer-event',
    created_at: 11000,
    updated_at: 16000,
    status: 'radar-only-candidate',
    truth_used_for_selection: false,
    track_keys: ['a:2:11000', 'b:2:11000'],
    channels: ['a', 'b'],
    distinct_transmitter_sites: ['40.000000:-80.000000:300.000000'],
    same_site_consistency: [{channels: ['a', 'b'], consistent: true,
      delay_residual_km: 0.05, frequency_normalized_doppler_residual_hz: 0}],
    evidence_class: 'co-sited-frequency-corroboration',
  },
];
assert.equal(mergeLedger.attachTruthAssessment('suspicious-newer-event',
  {coverage_complete: true, outcome: 'radar-only'}), true);
mergeLedger.retained = [
  // Put newer event's track first (higher last_at) so leftEvent is newer and
  // rightEvent is older; assessment on newer must survive without orphaning.
  {track_key: 'a:2:11000', channel: 'a', track_id: '2', frequency_hz: 509_000_000,
    transmitter_site: '40.000000:-80.000000:300.000000', started_at: 11000, last_at: 16000,
    median_delay_km: 12, median_doppler_hz: -50, samples: []},
  {track_key: 'b:2:11000', channel: 'b', track_id: '2', frequency_hz: 515_000_000,
    transmitter_site: '40.000000:-80.000000:300.000000', started_at: 11000, last_at: 16000,
    median_delay_km: 12.05, median_doppler_hz: -50 * (515 / 509), samples: []},
  {track_key: 'c:1:5000', channel: 'c', track_id: '1', frequency_hz: 527_000_000,
    transmitter_site: '40.200000:-79.800000:320.000000', started_at: 5000, last_at: 12000,
    median_delay_km: 30, median_doppler_hz: -30, samples: []},
  {track_key: 'a:1:1000', channel: 'a', track_id: '1', frequency_hz: 509_000_000,
    transmitter_site: '40.000000:-80.000000:300.000000', started_at: 1000, last_at: 6000,
    median_delay_km: 10, median_doppler_hz: -40, samples: []},
  {track_key: 'b:1:1000', channel: 'b', track_id: '1', frequency_hz: 515_000_000,
    transmitter_site: '40.000000:-80.000000:300.000000', started_at: 1000, last_at: 6000,
    median_delay_km: 10.1, median_doppler_hz: -40 * (515 / 509), samples: []},
];
mergeLedger.findCoincidences();
assert.equal(mergeLedger.events.length, 1);
assert.equal(mergeLedger.events[0].event_id, 'suspicious-newer-event',
  'when one merged event carries a truth assessment, its identity is preserved');
assert.equal(mergeLedger.assessments.size, 1, 'no orphaned assessments after merge');
assert.equal(mergeLedger.events[0].track_keys.length, 5);
assert.equal(mergeLedger.events[0].channels.length, 3);
assert.equal(mergeLedger.events[0].distinct_transmitter_sites.length, 2);
assert.equal(mergeLedger.events[0].same_site_consistency.length, 1,
  'reversed-order [b,a] and [a,b] same_site_consistency pairs must deduplicate');

// When neither merged event is assessed, preserve the older created_at event
// even when the newer event appears first in tracks (higher last_at).
const olderWins = new SuspiciousTrackLedger(definitions, {
  now: () => 20000,
  minimumDurationMs: 0,
  minimumMeasuredSamples: 1,
  minimumMeasuredFraction: 0,
  minimumAbsoluteDopplerHz: 0,
  minimumDelayMotionKm: 0,
  minimumDopplerMotionHz: 0,
  coincidenceIntervalMs: Number.MAX_SAFE_INTEGER,
});
olderWins.events = [
  {event_id: 'older-id', created_at: 1000, updated_at: 6000, status: 'radar-only-candidate',
    truth_used_for_selection: false, track_keys: ['a:1:1000'], channels: ['a'],
    distinct_transmitter_sites: ['40.000000:-80.000000:300.000000'], same_site_consistency: []},
  {event_id: 'newer-id', created_at: 11000, updated_at: 16000, status: 'radar-only-candidate',
    truth_used_for_selection: false, track_keys: ['c:2:11000'], channels: ['c'],
    distinct_transmitter_sites: ['40.200000:-79.800000:320.000000'], same_site_consistency: []},
];
olderWins.retained = [
  {track_key: 'c:2:11000', channel: 'c', track_id: '2', frequency_hz: 527_000_000,
    transmitter_site: '40.200000:-79.800000:320.000000', started_at: 11000, last_at: 16000,
    median_delay_km: 30, median_doppler_hz: -30, samples: []},
  {track_key: 'a:1:1000', channel: 'a', track_id: '1', frequency_hz: 509_000_000,
    transmitter_site: '40.000000:-80.000000:300.000000', started_at: 1000, last_at: 12000,
    median_delay_km: 10, median_doppler_hz: -40, samples: []},
];
olderWins.findCoincidences();
assert.equal(olderWins.events.length, 1);
assert.equal(olderWins.events[0].event_id, 'older-id',
  'unassessed merge must keep the older created_at event identity');

// Fast path must still record a newly discovered same-site pair on an already
// grouped event without copying event.track_keys.
const fastPathSameSite = new SuspiciousTrackLedger(definitions, {
  now: () => 25000,
  minimumDurationMs: 0,
  minimumMeasuredSamples: 1,
  minimumMeasuredFraction: 0,
  minimumAbsoluteDopplerHz: 0,
  minimumDelayMotionKm: 0,
  minimumDopplerMotionHz: 0,
  coincidenceIntervalMs: Number.MAX_SAFE_INTEGER,
});
fastPathSameSite.events = [{
  event_id: 'grouped-ab',
  created_at: 1000,
  updated_at: 5000,
  status: 'radar-only-candidate',
  truth_used_for_selection: false,
  track_keys: ['a:1:1000', 'b:1:1000'],
  channels: ['a', 'b'],
  distinct_transmitter_sites: ['40.000000:-80.000000:300.000000'],
  same_site_consistency: [],
}];
fastPathSameSite.retained = [
  {track_key: 'a:1:1000', channel: 'a', track_id: '1', frequency_hz: 509_000_000,
    transmitter_site: '40.000000:-80.000000:300.000000', started_at: 1000, last_at: 6000,
    median_delay_km: 10, median_doppler_hz: -40, samples: []},
  {track_key: 'b:1:1000', channel: 'b', track_id: '1', frequency_hz: 515_000_000,
    transmitter_site: '40.000000:-80.000000:300.000000', started_at: 1000, last_at: 6000,
    median_delay_km: 10.1, median_doppler_hz: -40 * (515 / 509), samples: []},
];
fastPathSameSite.findCoincidences();
assert.equal(fastPathSameSite.events[0].same_site_consistency.length, 1,
  'fast path must still record a newly discovered consistent same-site pair');
assert.equal(fastPathSameSite.events[0].updated_at, 25000);

// Invalid maximumTrackKeysPerEvent falls back to default (512), and backward
// prior scan in accept() skips interleaved measured:false samples accurately.
for (const invalidCap of [0, 1, Number.NaN, -5]) {
  const fallbackLedger = new SuspiciousTrackLedger([definitions[0]], {
    maximumTrackKeysPerEvent: invalidCap,
  });
  fallbackLedger.events = [{
    event_id: 'cap-test',
    created_at: 1,
    updated_at: 2,
    track_keys: Array.from({length: 600}, (_, i) => `a:t${i}:${1000 + i}`),
    channels: ['a'],
    distinct_transmitter_sites: [],
    same_site_consistency: [],
  }];
  fallbackLedger.enforceBounds();
  assert.equal(fallbackLedger.events[0].track_keys.length, 512,
    `invalid maximumTrackKeysPerEvent=${invalidCap} must fall back to default 512`);
}

const priorScanLedger = new SuspiciousTrackLedger([definitions[0]], {
  minimumDurationMs: 0, minimumMeasuredSamples: 1, minimumMeasuredFraction: 0,
  minimumAbsoluteDopplerHz: 0, minimumDelayMotionKm: 0, minimumDopplerMotionHz: 0,
  coincidenceIntervalMs: Number.MAX_SAFE_INTEGER,
});
priorScanLedger.accept({id: 'a', timestamp: 1000, tracks: {data: [
  {id: 'm1', state: 'ACTIVE', n: 1, measured: true, delay: 100, doppler: -40}]}});
priorScanLedger.accept({id: 'a', timestamp: 1500, tracks: {data: [
  {id: 'm1', state: 'COASTING', n: 1, measured: false, delay: 999, doppler: 999}]}});
priorScanLedger.accept({id: 'a', timestamp: 2000, tracks: {data: [
  {id: 'm1', state: 'ACTIVE', n: 2, measured: true, delay: 101, doppler: -35}]}});
const trackedM1 = priorScanLedger.active.get('a:m1');
const expectedKm = 299792.458 / 1_000_000;
assert.ok(Math.abs(trackedM1.delay_motion_km - expectedKm) < 1e-6,
  'backward prior scan must compare against last measured sample, ignoring unmeasured coast');
assert.equal(trackedM1.doppler_motion_hz, 5);

console.log('Suspicious-track bounded truth-blind retention tests passed.');
