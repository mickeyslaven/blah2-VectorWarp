'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('fs');
const os = require('os');
const path = require('path');
const measuredCoverage = require('../html/js/measured_track_coverage');
const passJournal = require('./evidence-pass-journal');
const {EvidenceStatistics} = require('./evidence-statistics');
const {TrackPopulationStatistics, features} = require('./track-population-statistics');
const {SuspiciousTrackLedger} = require('./suspicious-track-ledger');

const DAY = 86400000;
const config = {capture: {fs: 2400000, fc: 563000000},
  location: {rx: {latitude: 1, longitude: 2}, tx: {latitude: 3, longitude: 4}},
  truth: {adsb: {enabled: false}}, process: {data: {cpi: .5},
    ambiguity: {delayMin: 0, delayMax: 500, dopplerMin: -600, dopplerMax: 600},
    detection: {minDelay: 5}, tracker: {initiate: {M: 3, N: 6}}}};

function makePass(stats, index, at, {eligible = true, intervals = 40} = {}) {
  const hex = (index % 0xffffff).toString(16).padStart(6, '0');
  const elig = [];
  for (let i = 0; i < intervals; ++i)
    elig.push([at - (intervals - i) * 1000, at - (intervals - i) * 1000 + 500]);
  const meas = elig.filter((_, i) => i % 2 === 0);
  stats.state.active[hex] = {id: `pass-${index}`, hex, siteKey: stats.key,
    evaluationContractHash: stats.scoreContractHash,
    startedAt: at - intervals * 1000, lastAt: at, frames: 6,
    physicalEligibleFrames: eligible ? 6 : 0, detectorEligibleFrames: eligible ? 6 : 0,
    eligibleFrames: eligible ? 6 : 0, associationEligibleFrames: eligible ? 6 : 0,
    detectedFrames: eligible ? 3 : 0, trackedFrames: eligible ? 3 : 0,
    missingTimingFrames: 0, sensitivityEpochId: 'run-1',
    measuredCoverage: {complete: true, eligible: elig,
      scored: elig.map(x => [x[0], x[1]]), measured: meas},
    qualityCpi: {observed: 6, continuity: {
      base: {lastTimestamp: at - 2000, currentDetectedRun: 1, longestDetectedRun: 1,
        currentMissRun: 0, longestMissRun: 0, currentTrackedRun: 1, longestTrackedRun: 1,
        currentUntrackedRun: 0, longestUntrackedRun: 0, detectionReacquisitions: 0,
        trackReacquisitions: 0, priorDetected: true, priorTracked: true},
      tail: [{timestamp: at - 1500, scored: true, detected: true, tracked: true},
        {timestamp: at - 1000, scored: true, detected: true, tracked: true}]}},
    slantRangeBands: {'0-10': {minimum: 0, maximum: 10,
      eligibleFrames: eligible ? 6 : 0, detectedFrames: eligible ? 3 : 0, trackedFrames: eligible ? 3 : 0}}};
  stats.finish(hex);
}

test('compactPassCoverage lossless delta round-trip shrinks JSON and deduplicates scored', () => {
  const base = 1796777238816.25;
  const eligible = Array.from({length: 120}, (_, i) => [base + i * 1000, base + i * 1000 + 500]);
  const scored = eligible.map(x => [x[0], x[1]]);
  const measured = eligible.filter((_, i) => i % 3 === 0);
  const original = {complete: true, eligible, scored, measured};
  const compact = measuredCoverage.compactPassCoverage(original);
  assert.equal(compact.v, 2);
  assert.equal(compact.s, 'e');
  assert.ok(JSON.stringify(compact).length < JSON.stringify(original).length / 4);
  const expanded = measuredCoverage.expandPassCoverage(compact);
  assert.deepEqual(expanded, original);
  assert.notEqual(expanded.eligible, expanded.scored, 'expanded scored must be independent array');
  // Distinct scored preserves exact differences.
  const distinct = {complete: false, eligible, scored: eligible.slice(0, 60), measured};
  const compactDistinct = measuredCoverage.compactPassCoverage(distinct);
  assert.notEqual(compactDistinct.s, 'e');
  assert.deepEqual(measuredCoverage.expandPassCoverage(compactDistinct), distinct);
});

test('append-only pass journal migrates legacy state, skips hot rewrites, and recovers crashes without double-counting', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-pass-journal-'));
  try {
    let clock = 1800000000000;
    const filename = path.join(dir, 'evidence-statistics-provisional.json');
    const journalFile = passJournal.passJournalPath(filename);
    const make = () => new EvidenceStatistics(config, {}, {
      filename, now: () => clock, timingPolicy: 'provisional', journalThreshold: 10,
      setIntervalFn: () => ({unref() {}}), clearIntervalFn() {}});

    const stats = make();
    for (let i = 0; i < 600; ++i) {
      clock += 1000;
      makePass(stats, i, clock, {eligible: i % 2 === 0, intervals: 20});
    }
    assert.equal(stats.state.passes.length, 500);
    assert.equal(stats.state.passHistory.length, 100);
    assert.equal(stats.state.passes[0].qualityCpi.continuity.tail.length, 0,
      'finalized pass folds continuity tail into base');
    stats.persist();
    assert.ok(fs.existsSync(journalFile), 'journal sidecar created past activation threshold');
    const hotOnDisk = JSON.parse(fs.readFileSync(filename, 'utf8'));
    assert.equal(hotOnDisk.passes.length, 0, 'hot snapshot excludes cold passes');
    assert.equal(hotOnDisk.passHistory.length, 0, 'hot snapshot excludes cold passHistory');
    assert.equal(hotOnDisk.passStore.schema, passJournal.JOURNAL_SCHEMA);
    const hotSize = fs.statSync(filename).size;
    assert.ok(hotSize < 64 * 1024, `hot snapshot must stay compact, got ${hotSize}`);
    const beforeHotMtime = fs.statSync(filename).mtimeMs;

    // Appending 5 more passes in background within hot snapshot interval must
    // only append to the journal and NOT rewrite the hot snapshot.
    for (let i = 600; i < 605; ++i) {
      clock += 1000;
      makePass(stats, i, clock, {eligible: true, intervals: 10});
    }
    await stats.persistBackground();
    const afterHot = JSON.parse(fs.readFileSync(filename, 'utf8'));
    assert.equal(afterHot.passStore.checkpointLastPassId, 'pass-599',
      'hot snapshot was NOT rewritten before BACKGROUND_HOT_PERSIST_MS');
    assert.equal(fs.statSync(filename).mtimeMs, beforeHotMtime);

    // Simulate ungraceful crash with a truncated/corrupt trailing journal line!
    fs.appendFileSync(journalFile, '{"t":"p","v":{"id":"corrupt-partial');

    const recovered = make();
    assert.equal(recovered.state.passes.length, 500);
    assert.equal(recovered.state.passes.at(-1).id, 'pass-604', 'post-checkpoint appended passes recovered');
    assert.equal(recovered.state.passHistory.length, 105);
    assert.equal(recovered.summarize(Infinity, clock).passes, 605,
      'crash recovery must preserve exact lifetime pass count without rollup double-counting');
    assert.equal(recovered.summarize(Infinity, clock).eligible_passes, 305);
    assert.equal(recovered.summarize(DAY, clock).eligible_passes, 305);

    // Verify clean restart after close() preserves exact equivalence.
    recovered.close();
    const cleanRestart = make();
    assert.equal(cleanRestart.state.passes.length, 500);
    assert.equal(cleanRestart.state.passHistory.length, 105);
    assert.equal(cleanRestart.summarize(Infinity, clock).passes, 605);
    assert.equal(cleanRestart.summarize(Infinity, clock).eligible_passes, 305);
    cleanRestart.close();
  } finally {
    fs.rmSync(dir, {recursive: true, force: true});
  }
});

test('archived site radar_coverage >8 days and excessive site history are bounded on persist', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-site-prune-'));
  try {
    const clock = 1800000000000;
    const filename = path.join(dir, 'stats.json');
    const stats = new EvidenceStatistics(config, {}, {
      filename, now: () => clock, timingPolicy: 'provisional',
      setIntervalFn: () => ({unref() {}}), clearIntervalFn() {}});
    for (let i = 0; i < 45; ++i) {
      stats.state.sites[`old-site-${i}`] = {
        frequency_hz: 500000000 + i,
        radar_coverage: {schema: 'vectorwarp-radar-coverage-accumulator-v1', buckets: {
          [clock - 10 * DAY]: {at: clock - 10 * DAY, samples: 5, pass_ids: ['a'], aircraft: ['abc001'], bands: {}},
          [clock - 2 * DAY]: {at: clock - 2 * DAY, samples: 2, pass_ids: ['b'], aircraft: ['abc002'], bands: {}}
        }}
      };
    }
    stats.persist();
    const keys = Object.keys(stats.state.sites);
    assert.ok(keys.includes(stats.key), 'current site key always retained');
    assert.ok(keys.length <= 32, `archived sites bounded <= 32, got ${keys.length}`);
    for (const site of Object.values(stats.state.sites)) {
      if (!site.radar_coverage) continue;
      for (const bucket of Object.values(site.radar_coverage.buckets || {}))
        assert.ok(bucket.at >= clock - 8 * DAY, 'expired archived radar_coverage bucket pruned');
    }
    stats.close();
  } finally {
    fs.rmSync(dir, {recursive: true, force: true});
  }
});

test('finalized TrackPopulationStatistics tracks drop raw samples while preserving exact features', () => {
  const pop = new TrackPopulationStatistics();
  for (let i = 0; i < 10; ++i) {
    pop.accept({timestamp: 1000 + i * 500, data: [{id: 't1', state: 'ACTIVE', delay: 10 + i * 0.2, doppler: -150 + i}]});
  }
  const activeFeatures = features(pop.state.active.t1);
  pop.finalize('t1');
  assert.equal(pop.state.finalized.length, 1);
  assert.equal(pop.state.finalized[0].samples.length, 0, 'finalized track clears raw samples');
  assert.deepEqual(features(pop.state.finalized[0]), activeFeatures, 'cached features match active features exactly');
  // Reload from serialized state preserves features.
  const reloaded = new TrackPopulationStatistics(JSON.parse(JSON.stringify(pop.state)));
  assert.deepEqual(features(reloaded.state.finalized[0]), activeFeatures);
});

test('SuspiciousTrackLedger persists compact tuple-v1 samples and reloads losslessly', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-suspicious-tuple-'));
  try {
    const filename = path.join(dir, 'suspicious.json');
    const defs = [{id: 'ch1', frequency_hz: 509e6, output_sample_rate_hz: 1e6,
      transmitter: {latitude: 40, longitude: -80, altitude: 300}}];
    let now = 1000;
    const ledger = new SuspiciousTrackLedger(defs, {filename, now: () => now,
      minimumDurationMs: 1000, minimumMeasuredSamples: 3, minimumAbsoluteDopplerHz: 5,
      minimumDelayMotionKm: 0.001, minimumDopplerMotionHz: 0.1});
    for (let i = 0; i < 6; ++i) {
      now = 1000 + i * 500;
      ledger.accept({id: 'ch1', timestamp: now, capture_epoch: 3,
        capture_first_input_sample: i * 1000, capture_end_input_sample: (i + 1) * 1000,
        tracks: {timestamp: now, data: [{id: 'trk1', state: 'ACTIVE', n: i + 1,
          measured: true, delay: 50 + i * 0.1, doppler: -80 + i}]}});
    }
    ledger.close();
    const raw = JSON.parse(fs.readFileSync(filename, 'utf8'));
    assert.equal(raw.sample_format, 'tuple-v1');
    assert.ok(Array.isArray(raw.retained_tracks[0].samples[0]), 'samples persisted as compact tuples');
    const reloaded = new SuspiciousTrackLedger(defs, {filename, now: () => now});
    const snap = reloaded.snapshot({includeSamples: true});
    assert.equal(snap.retained_tracks.length, 1);
    assert.equal(snap.retained_tracks[0].samples.length, 6);
    assert.equal(snap.retained_tracks[0].samples[0].capture_epoch, 3);
    assert.equal(snap.retained_tracks[0].samples[0].measured, true);
    assert.equal(snap.retained_tracks[0].samples[0].doppler_hz, -80);
  } finally {
    fs.rmSync(dir, {recursive: true, force: true});
  }
});

test('shouldCompactJournal never loops when already-compacted journal exceeds 24 MiB', () => {
  const now = 1800000000000;
  const mb = 1024 * 1024;
  // Already compacted at 32 MiB with 3600 retained lines: must NOT re-compact.
  assert.equal(passJournal.shouldCompactJournal({
    lines: 3600, bytes: 32 * mb, compactedBytes: 32 * mb,
    retainedCount: 3600, lastCompactedAt: now - 30000, now, forceRewrite: false
  }), false);
  // 20 new appends (+100 KB) on top of 32 MiB compacted baseline: must NOT re-compact.
  assert.equal(passJournal.shouldCompactJournal({
    lines: 3620, bytes: 32 * mb + 100 * 1024, compactedBytes: 32 * mb,
    retainedCount: 3600, lastCompactedAt: now - 60000, now, forceRewrite: false
  }), false);
  // After 2x byte growth (> 64 MiB) with dead lines: MUST compact.
  assert.equal(passJournal.shouldCompactJournal({
    lines: 4200, bytes: 65 * mb, compactedBytes: 32 * mb,
    retainedCount: 3600, lastCompactedAt: now - 600000, now, forceRewrite: false
  }), true);
  // After 6 hours with dead lines: MUST compact.
  assert.equal(passJournal.shouldCompactJournal({
    lines: 3620, bytes: 32 * mb + 100 * 1024, compactedBytes: 32 * mb,
    retainedCount: 3600, lastCompactedAt: now - 6 * 3600000, now, forceRewrite: false
  }), true);
});

