'use strict';
// Exact arithmetic oracle for the shared API/browser aircraft-time metric.
const assert = require('node:assert/strict');
const test = require('node:test');
const coverage = require('../html/js/measured_track_coverage');
const {union, aggregate, kioskAssociationChannel} = coverage;
const {MultiIlluminatorEvidence} = require('./multi-illuminator-evidence');
const {EvidenceStatistics, measurementSupport, coverageBasis, observeMeasuredCoverage, sourceCpiInterval, boundMeasuredCoverage} = require('./evidence-statistics');
const basis = (eligible, measured, scored = eligible, hex = 'abc123') => ({version: 1,
  complete: true, aircraft: [{hex, eligible, scored, measured}]});
const full = [[0, 20000]], hits = [[0, 1000], [3000, 4000], [8000, 9000], [18000, 20000]];
assert.deepEqual(sourceCpiInterval({timestamp: 1000, eventTime: {firstSample: '9007199254741000',
  endSample: '9007199254742200', sampleRateHz: 2400}}, 1), [750, 1250],
  'Actual captured sample duration overrides the requested/configured CPI duration');
assert.equal(sourceCpiInterval({timestamp: 1000, eventTime: {firstSample: '0', endSample: '0', sampleRateHz: 2400}}, .5), null,
  'Invalid declared sample bounds must not silently fall back to a guessed interval');
assert.equal(sourceCpiInterval({timestamp: 1000}, NaN), null);
assert.equal(sourceCpiInterval({timestamp: 1000}, .5), null,
  'Configured CPI duration cannot manufacture absent captured source bounds');
assert.equal(sourceCpiInterval({timestamp: 1000, eventTime: {firstSample: '18446744073709551615',
  endSample: '18446744073709552815', sampleRateHz: 2400}}), null,
  'Captured sample bounds must fit the native uint64 identity contract');
assert.deepEqual(union([[2000, 4000], [0, 3000], [4000, 5000]]), [[0, 5000]]);
const incremental = [], inputs = Array.from({length: 300}, (_, index) => {
  const start = ((index * 7919) % 1000) / 4;
  return [start, start + index % 11 + .125];
});
for (let index = 0; index < inputs.length; ++index)
  assert.deepEqual(coverage.extendUnion(incremental, [inputs[index]]), union(inputs.slice(0,index+1)),
    'Incremental insertion equals the independent sorted-union oracle for unordered overlapping intervals');
assert.equal(coverage.extendUnion(incremental, [[NaN,1],[3,2]]),incremental);
const gaps = aggregate([basis(full, hits)]);
assert.equal(gaps.eligible_seconds, 20);
assert.equal(gaps.measured_seconds, 5);
assert.equal(gaps.fraction, .25);
assert.equal(gaps.gap_count, 3);
assert.equal(gaps.gap_p50_seconds, 4);
assert.equal(gaps.gap_p95_seconds, 9);
assert.equal(gaps.gap_max_seconds, 9);
assert.equal(aggregate([basis(full, [[1000, 19000]])]).gap_count, 0,
  'Unmeasured left/right pass edges are censored, not internal gaps');
const interrupted = aggregate([basis(full, hits, [[0, 4000], [8000, 20000]])]);
assert.equal(interrupted.unscored_seconds, 4);
assert.equal(interrupted.fraction, null, 'Unscored eligible presence must not silently shrink the denominator');
assert.equal(interrupted.gap_count, null, 'Incomplete exposure cannot claim a complete gap distribution');
assert.equal(interrupted.observed_internal_gap_count, 2, 'Unknown time cannot join the two scored runs');
const excluded = aggregate([basis([[0, 4000], [8000, 20000]], hits)]);
assert.equal(excluded.gap_count, 2, 'Eligibility breaks cannot be counted as track gaps');
assert.equal(aggregate([basis(full, [])]).fraction, 0, 'Known all-miss evidence is zero, not unavailable');
assert.equal(aggregate([]).fraction, null);
assert.equal(aggregate([basis([], [])]).fraction, null);
assert.equal(aggregate([undefined, basis(full, hits)]).fraction, null);
assert.equal(aggregate([undefined, basis(full, hits)]).measured_seconds, null);
assert.equal(aggregate([{...basis(full, hits), complete: false}]).gap_count, null);
assert.equal(aggregate([{version: 1, complete: true, aircraft: [{hex: 'abc123', eligible: 'bad'}]}]).complete, false);

// Different channel/node pass starts are immaterial: identity and actual time
// form the union, with partial overlaps and different aircraft tested separately.
const a = basis([[0, 10000]], [[0, 3000], [6000, 10000]]);
const b = basis([[5000, 15000]], [[5000, 12000]], [[5000, 15000]], 'ABC123');
const combined = aggregate([a, b, a]);
assert.equal(combined.eligible_seconds, 15);
assert.equal(combined.measured_seconds, 10);
assert.equal(combined.fraction, 2 / 3);
assert.deepEqual(aggregate([b, a]), aggregate([a, b]), 'Channel and node order cannot change totals');
assert.equal(aggregate([a, basis([[0, 10000]], [], undefined, 'def456')]).eligible_seconds, 20);
assert.equal(aggregate([a, b], {from: 7000, to: 11000}).fraction, 1,
  'Window totals must clip intervals, not include whole passes crossing the cutoff');
assert.equal(aggregate([basis(full, [[-5000, 50000]])]).measured_seconds, 20,
  'Support outside eligible presence never counts');

const history = new Map();
const firstSequence = 9007199254741000n;
const eventTime = {firstSample: '0', endSample: '1200', sampleRateHz: 2400};
for (let index = 0; index < 10; ++index) history.set(index * 500, {
  timestamp: index * 500, eventTime, evidence: [{epoch_exact: '42', newest_sequence_exact: String(firstSequence + BigInt(index))}]});
const association = (endpoint, depth) => ({frame_timestamp_ms: endpoint * 500,
  tracker: {state: 'ACTIVE', measured: true, source: 'detector', measurement_evidence: {
    epoch_exact: '42', newest_sequence_exact: String(firstSequence + BigInt(endpoint)), cpis: depth,
    support_sequences_exact: Array.from({length: depth}, (_, index) => String(firstSequence + BigInt(endpoint - index)))}}});
for (const depth of [1, 2, 4, 8]) assert.deepEqual(measurementSupport(association(9, depth), history, .5),
  [[(9 - depth) * 500 + 250, 4750]], `${depth}-CPI output receives its exact midpoint-anchored source support`);
const midpointWindow = aggregate([basis(measurementSupport(association(9, 2), history, .5),
  measurementSupport(association(9, 1), history, .5))], {from: 4000, to: 4500});
assert.equal(midpointWindow.eligible_seconds, .5);
assert.equal(midpointWindow.measured_seconds, .25);
assert.equal(midpointWindow.fraction, .5, 'Window clipping must use midpoint support, not a guessed CPI endpoint');
const support1 = measurementSupport(association(7, 8), history, .5);
const support2 = measurementSupport(association(9, 8), history, .5);
assert.equal(aggregate([basis([[-250, 4750]], [...support1, ...support2])]).measured_seconds, 5,
  'Overlapping temporal lineages are credited once');
const coast = association(9, 8); coast.tracker.measured = false;
assert.equal(measurementSupport(coast, history, .5), null);
const prediction = association(9, 8); prediction.tracker.source = 'prediction';
assert.equal(measurementSupport(prediction, history, .5), null);
const tentative = association(9, 8); tentative.tracker.state = 'ASSOCIATED';
assert.equal(measurementSupport(tentative, history, .5), null);
const legacy = association(9, 8); delete legacy.tracker.measurement_evidence;
assert.equal(measurementSupport(legacy, history, .5), null);
const duplicate = association(9, 2); duplicate.tracker.measurement_evidence.support_sequences_exact[1] = duplicate.tracker.measurement_evidence.newest_sequence_exact;
assert.equal(measurementSupport(duplicate, history, .5), null);
for (const support of [[9, 7], [9, 10], [9, 8, 6, 7]]) {
  const invalid = association(9, support.length);
  invalid.tracker.measurement_evidence.support_sequences_exact = support.map(index => String(firstSequence + BigInt(index)));
  assert.equal(measurementSupport(invalid, history), null,
    'Measured support must obey native newest-first consecutive CPI lineage');
}
for (const invalid of [
  {epoch: '18446744073709551616', sequence: '1'},
  {epoch: '42', sequence: '18446744073709551616'},
  {epoch: '42', sequence: '0'}]) {
  const malformed = association(9, 1);
  Object.assign(malformed.tracker.measurement_evidence, {epoch_exact: invalid.epoch,
    newest_sequence_exact: invalid.sequence, support_sequences_exact: [invalid.sequence]});
  const matching = new Map([[4500, {timestamp: 4500, eventTime,
    evidence_identity: {epoch_exact: invalid.epoch, newest_sequence_exact: invalid.sequence}}]]);
  assert.equal(measurementSupport(malformed, matching), null,
    'Matching malformed source and track identities cannot manufacture valid lineage');
}
const wrongEpoch = association(9, 8); wrongEpoch.tracker.measurement_evidence.epoch_exact = '43';
assert.equal(measurementSupport(wrongEpoch, history, .5), null);
const missing = new Map(history); missing.delete(1000);
assert.equal(measurementSupport(association(9, 8), missing, .5), null,
  'Depth and endpoint must never manufacture missing source-frame times');
missing.set(1000, {timestamp: 1000, eventTime, delay: [], doppler: [], evidence_identity: {
  epoch_exact: '42', newest_sequence_exact: String(firstSequence + 2n)}});
assert.deepEqual(measurementSupport(association(9, 8), missing, .5), [[750, 4750]],
  'Identity-known empty detection frames establish source time without claiming a detection');
const conflicting = new Map(history);
conflicting.set('duplicate-source', {...history.get(1000),
  eventTime: {firstSample: '0', endSample: '2400', sampleRateHz: 2400}});
assert.equal(measurementSupport(association(9, 8), conflicting, .5), null,
  'One source identity with conflicting support durations is not authoritative');

const pass = {hex: 'abc123', eligibleFrames: 0};
for (let index = 0; index < 10; ++index) {
  pass.eligibleFrames++;
  observeMeasuredCoverage(pass, index * 500, .5, true, index === 7 ? support1 : index === 9 ? support2 : null);
}
assert.equal(aggregate([coverageBasis([pass])]).measured_seconds, 5);
const legacyPass = {hex: 'def456', eligibleFrames: 10};
assert.equal(coverageBasis([legacyPass]).excluded_passes, 1);
assert.equal(aggregate([coverageBasis([legacyPass, pass])]).fraction, null);
for (let index = 10; index < 1040; ++index) {
  pass.eligibleFrames++;
  observeMeasuredCoverage(pass, index * 500, .5, true, index % 2 ? [[index * 500 - 250, index * 500 + 250]] : null);
}
assert.equal(pass.measuredCoverage.complete, true,
  'A normal pass with more than 512 separated measurements retains exact coverage');
assert.ok(pass.measuredCoverage.measured.length > 512);
const boundedPass = {hex: 'abc123', eligibleFrames: 8192, measuredCoverage: {complete: true,
  eligible: Array.from({length: 8192}, (_, index) => [index * 1000, index * 1000 + 500]),
  scored: Array.from({length: 8192}, (_, index) => [index * 1000, index * 1000 + 500]), measured: []}};
observeMeasuredCoverage(boundedPass, 8192250, .5, true, [[8192000, 8192500]]);
assert.equal(boundedPass.measuredCoverage.complete, false,
  'Bounded retention fails closed, never silently drops gaps');
assert.equal(boundedPass.measuredCoverage.eligible.length, 8192);
observeMeasuredCoverage(boundedPass, 8193250, .5, true, [[8193000, 8193500]]);
assert.equal(boundedPass.measuredCoverage.complete, false,
  'New observations cannot certify a previously discarded prefix');
assert.deepEqual(boundedPass.measuredCoverage.eligible.at(-1), [8193000, 8193500]);
assert.deepEqual(boundedPass.measuredCoverage.measured.at(-1), [8193000, 8193500],
  'Hitting the bound must not permanently freeze subsequent measurements');
assert.equal(boundedPass.measuredCoverage.eligible.length, 8192);
const older = {hex:'abc123', eligibleFrames:10, lastAt:10000,
  measuredCoverage:{complete:true, ...basis(full,hits).aircraft[0]}};
const newer = {...structuredClone(older), hex:'def456', lastAt:20000};
const newCoverage = structuredClone(newer.measuredCoverage);
assert.equal(boundMeasuredCoverage([newer, older], 8), true);
const retainedIntervals = [newer, older].reduce((total, item) => total +
  ['eligible','scored','measured'].reduce((sum, field) => sum + item.measuredCoverage[field].length, 0), 0);
assert.ok(retainedIntervals <= 8, 'The ledger-wide interval budget remains bounded');
assert.deepEqual(newer.measuredCoverage, newCoverage, 'Recent passes retain their exact evidence');
assert.equal(older.measuredCoverage.complete, false);
assert.equal(aggregate([coverageBasis([older,newer])]).fraction, null,
  'Budget pressure cannot turn partial evidence into a certified percentage');
assert.equal(boundMeasuredCoverage([newer,older],8),false, 'A bounded ledger does not repeatedly discard data');
console.log('PASS measured track coverage: source intervals, coast exclusion, overlap, gaps, missing data and aircraft/node union');

// Exercise the actual join, persistence and API summary rather than only the
// interval helpers. Empty, coasted and absent radar frames are distinct cases.
(async () => {
  const fs = require('node:fs'), os = require('node:os'), path = require('node:path');
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'measured-track-coverage-'));
  let now = 1800000000000;
  const config = {capture: {fs: 2400000, fc: 563000000},
    location: {rx: {latitude: 1, longitude: 2}, tx: {latitude: 3, longitude: 4}},
    truth: {adsb: {enabled: true}}, process: {
      ambiguity: {delayMin: 0, delayMax: 500, dopplerMin: -600, dopplerMax: 600},
      detection: {minDelay: 5}}};
  const options = {filename: path.join(directory, 'evidence.json'), now: () => now,
    setIntervalFn() { return {unref() {}}; }, clearIntervalFn() {}};
  const source = {async get() { return {abc123: {delay: 10, doppler: 100,
    timestamp: now / 1000, provenance: {observation_time_offset_s: 0, projection_model: 'identity'}}}; }};
  const statistics = new EvidenceStatistics(config, source, options);
  try {
    for (let index = 0; index < 12; ++index) {
      const depth = [1, 0, 0, 0, 1, 2, 4, 8, 1, 4, 2, 0][index];
      const record = association(index, depth || 1).tracker;
      const evidence = record.measurement_evidence, count = depth ? index === 8 ? 2 : 1 : 0;
      const detection = {timestamp: now, eventTime, delay: Array(count).fill(10),
        doppler: Array(count).fill(100), evidence_identity: {epoch_exact: evidence.epoch_exact,
          newest_sequence_exact: evidence.newest_sequence_exact},
        evidence: count === 2 ? [evidence, association(index, 8).tracker.measurement_evidence] :
          depth ? [evidence] : []};
      // Store directly to control the asynchronous join order deterministically.
      statistics.detectionHistory.set(now, detection);
      if (index !== 3) statistics.acceptTracker({timestamp: now, eventTime, data: index === 1 ? [] : [{...record,
        id: 'T1', n: 5, delay: 10 / statistics.limits.kmPerBin, doppler: 100,
        ...([2, 11].includes(index) ? {state: 'COASTING', measured: false, source: 'prediction'} : {}),
        ...(index === 4 ? {measurement_evidence: null} : {})}]});
      await statistics.sample(now);
      await statistics.sample(now); // Duplicate arrival cannot earn another CPI.
      assert.equal(statistics.state.error, null);
      const pass = statistics.state.active.abc123;
      const hits = index < 4 ? 1 : Math.min(index - 2, 8);
      assert.equal(pass.eligibleFrames, index + 1);
      assert.equal(pass.associationEligibleFrames, index + 1);
      assert.equal(pass.detectedFrames, hits, 'Temporal depth and duplicate candidates cannot backfill detection CPIs');
      assert.equal(pass.trackedFrames, hits, 'Only current ACTIVE associations count in the legacy tracked counter');
      now += 500;
    }
    const result = statistics.summarize(Infinity, now).measured_track_coverage;
    assert.equal(result.eligible_seconds, 6);
    assert.equal(result.measured_seconds, 4.5,
      'Exact 1/2/4/8-CPI source intervals are unioned once; the final coast earns no support');
    assert.equal(result.scored_seconds, 5, 'Empty and coasted frames remain scored');
    assert.equal(result.unscored_seconds, 1, 'Absent frames and absent lineage remain unknown');
    assert.equal(result.fraction, null);
    assert.equal(statistics.state.active.abc123.trackedFrames, 8, 'Legacy ACTIVE counts still include the association lacking lineage');
    statistics.close();
    const restored = new EvidenceStatistics(config, source, options);
    assert.deepEqual(restored.measuredTrackBasis(), statistics.measuredTrackBasis());
    restored.close();
    console.log('PASS measured coverage ingestion, missing-frame semantics, retained pass counters and restart persistence');
  } finally {
    statistics.close(); fs.rmSync(directory, {recursive: true, force: true});
  }
})().catch(error => { console.error(error); process.exitCode = 1; });

test('kiosk projection preaggregates pass exposure and measured coverage', () => {
  const channel = {selected_channel:'lane', updated_at:123, association_statistics:{evaluation_policy_hash:'a'.repeat(64)},
    measured_track_basis:{version:1,complete:true,aircraft:[{hex:'abc123',
      eligible:[[0,10.25]],scored:[[0,10.25]],measured:[[.25,5.75],[7,10.25]]}]},
    passes:Array.from({length:4000}, (_,index) => ({hex:`${index}`,started_at:index,
      finalized_at:index+1,eligible:true,detected:index%2===0,tracked:index%3===0,
      cpi_exposure:{eligible_cpis:10,association_eligible_cpis:8,detected_cpis:4},
      cpi_audit:Array(100).fill({large:'diagnostic'}), azimuth_bands:{unused:1}})),
    track_population:{diagnostic:'not used on distance display'}};
  const result = kioskAssociationChannel(channel);
  assert.equal(result.passes, undefined);
  assert.deepEqual(result.cpi_exposure, {eligible_cpis:40000,
    association_eligible_cpis:32000, detected_cpis:16000,
    operationally_tracked_cpis:0, eligible_seconds:0,
    association_eligible_seconds:0});
  assert.deepEqual(result.measured_track_coverage, coverage.aggregate([channel.measured_track_basis]));
  assert.equal(result.measured_track_basis, undefined);
  assert.equal(result.association_statistics, channel.association_statistics);
  assert.ok(Buffer.byteLength(JSON.stringify(result)) < 64 * 1024,
    'Pass volume cannot grow the long-lived kiosk response');
  assert.ok(JSON.stringify(result).length < JSON.stringify(channel).length / 5);
  assert.ok(!('track_population' in result));
});

test('compact interval transport retains sparse breaks, fractional times and incomplete evidence', () => {
  const original = {version:1,complete:false,excluded_passes:2,aircraft:[{hex:'ABC123',
    eligible:[[1795359350682,1795359352682],[1795359354682.25,1795359356682.75]],
    scored:[[1795359350682,1795359352682],[1795359354682.25,1795359356682.75]],
    measured:[[1795359350682.5,1795359350684.25]]}]};
  const compact = coverage.compactBasis(original);
  assert.equal(compact.aircraft[0].scored, 'eligible');
  assert.deepEqual(coverage.expandBasis(compact), original);
  assert.deepEqual(coverage.aggregate([compact,original]), coverage.aggregate([original,original]));
  const invalid = structuredClone(compact); invalid.aircraft[0].measured=[0,-1];
  assert.equal(coverage.aggregate([invalid]).complete,false, 'Corrupt compact data never becomes known zero');
  assert.equal(coverage.compactBasis({version:1,aircraft:[{eligible:null}]}).version,1,
    'Invalid legacy evidence retains its existing unavailable semantics');
  const sparse = {version:2,encoding:'delta-duration-ms-v1',complete:true,aircraft:[{hex:'abc123',
    origin:0,eligible:Array.from({length:300000},()=>1),scored:'eligible',measured:[]}]};
  assert.ok(Buffer.byteLength(JSON.stringify(sparse)) < 1024*1024);
  assert.equal(coverage.aggregate([sparse]).eligible_seconds,150,
    'Valid bounded transport must not exceed the engine argument-stack limit');
});

test('multi-channel route projects kiosk scalars and transports exact compact coverage without pass details', () => {
  const basis = {version:1,complete:true,aircraft:[]};
  const statistics = {liveStatus:()=>({updated_at:1,current_setup_lifetime:{eligible_passes:3,
      measured_track_coverage: coverage.aggregate([basis]), cpi_exposure:{eligible_cpis:0,
        association_eligible_cpis:0, detected_cpis:0, operationally_tracked_cpis:0,
        eligible_seconds:0, association_eligible_seconds:0}}}),
    measuredTrackBasis:()=>basis,
    associationPasses:()=>[{hex:'abc',started_at:0,finalized_at:1,cpi_audit:['large']}]};
  const multi = Object.create(MultiIlluminatorEvidence.prototype);
  multi.lanes = new Map([['a',{illuminator:{id:'a'},exact:statistics,operational:statistics}]]);
  const full = multi.associationBasis();
  const kiosk = multi.associationBasis({kiosk:true});
  assert.deepEqual(kiosk.channels, full.channels.map(kioskAssociationChannel));
  assert.ok(full.channels[0].passes[0].cpi_audit);
  const compact = multi.associationBasis({compact:true});
  assert.equal(compact.channels[0].passes, undefined);
  assert.equal(compact.channels[0].measured_track_basis, undefined);
  assert.deepEqual(coverage.expandBasis(compact.measured_track_basis), coverage.unionBasis([basis]));
  assert.deepEqual(compact.channels[0].cpi_exposure, kiosk.channels[0].cpi_exposure);
  const source = require('node:fs').readFileSync(require.resolve('./server'),'utf8');
  assert.match(source,/if \(compact \|\| kiosk\) return await sendDisplayResponse[\s\S]*?kioskAssociationChannel/,
    'Single-channel receivers use the bounded projection before materializing detail');
});

test('node-wide interval union preserves overlap, disjoint, duplicate, empty and incomplete evidence', () => {
  const basis = (aircraft, complete = true) => ({version: 1, complete, excluded_passes: 2, aircraft});
  const row = (hex, eligible, measured = eligible) => ({hex, eligible, scored: eligible, measured});
  const a = basis([row('abc123', [[0, 10.25], [20, 30]], [[1.5, 3], [5, 8], [21, 22]])]);
  const b = basis([row('ABC123', [[5, 15.5]], [[7, 14.5]]), row('def456', [[40, 50]])]);
  const c = basis([row('abc123', [[60, 70]])], false);
  for (const sources of [[a, b, c], [c, b, a], [a, a, b], [a, basis([])],
    [basis([])], [], [a, null], [a, basis([{hex: 'broken', eligible: []}])]]) {
    const union = coverage.unionBasis(sources);
    const wire = coverage.compactBasis(union);
    assert.deepEqual(coverage.aggregate([wire]), coverage.aggregate(sources));
    if (sources.length) assert.deepEqual(coverage.aggregate([wire, b]), coverage.aggregate([...sources, b]));
  }
  const merged = coverage.unionBasis([a, b]);
  assert.deepEqual(merged.aircraft[0].eligible, [[0, 15.5], [20, 30]]);
  assert.deepEqual(a.aircraft[0].eligible, [[0, 10.25], [20, 30]], 'Never mutate full local evidence');
  assert.equal(coverage.aggregate([coverage.unionBasis([a, null])]).available, false);
});

test('provisional detection arriving before tracker coalesces cleanly with zero unscored_seconds', async () => {
  const fs = require('node:fs'), os = require('node:os'), path = require('node:path');
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-coalesce-'));
  let now = 2000000;
  const config = {
    capture: {fc: 509e6, fs: 2.4e6, device: {type: 'Kraken'}},
    location: {rx: {latitude: 40.44, longitude: -80.0, altitude: 300},
      tx: {latitude: 40.495, longitude: -80.004, altitude: 691}},
    process: {data: {cpi: .5}, ambiguity: {delayMin: 0, delayMax: 500, dopplerMin: -600, dopplerMax: 600},
      detection: {enable: true, minDelay: 2, minDoppler: 15, pfa: 1e-5, nGuard: 2, nTrain: 12},
      tracker: {enable: true}},
    truth: {adsb: {enabled: true, delay_tolerance: 2, doppler_tolerance: 5, max_position_age: 5}}
  };
  const source = {get: async () => ({abc123: {flight: 'COALESCE1', delay: 10, doppler: 100,
    timestamp: now / 1000, lat: 40.46, lon: -79.96, alt: 10000,
    provenance: {observation_time_offset_s: 0, projection_model: 'identity'}}})};
  const flushAsync = async () => { for (let i = 0; i < 4; ++i) await new Promise(resolve => setImmediate(resolve)); };
  const eventTime = {exact: false, estimateAvailable: true, firstSample: '0', endSample: '1200000', sampleRateHz: 2400000};
  const scheduled = [];
  let nextTimerId = 1;
  const setTimeoutFn = (fn, delay) => { const item = {id: nextTimerId++, fn, delay, cleared: false}; scheduled.push(item); return item; };
  const clearTimeoutFn = item => { if (item) item.cleared = true; };
  const statistics = new EvidenceStatistics(config, source, {
    filename: path.join(directory, 'stats.json'), now: () => now,
    setIntervalFn: () => 0, clearIntervalFn: () => {},
    setTimeoutFn, clearTimeoutFn, frameCoalesceMs: 50, timingPolicy: 'provisional'
  });
  try {
    // 1. Detection arrives first on TCP port 3002; tracker arrives 5 ms later on TCP port 3003.
    const record = association(0, 1).tracker;
    const evidence = record.measurement_evidence;
    statistics.acceptDetection({timestamp: now, eventTime, delay: [10], doppler: [100],
      evidence_identity: {epoch_exact: evidence.epoch_exact, newest_sequence_exact: evidence.newest_sequence_exact},
      evidence: [evidence]});
    assert.equal(scheduled.length, 1, 'Missing tracker frame must defer sampling briefly instead of dropping trackerFrame');
    assert.equal(scheduled[0].delay, 50);
    assert.equal(statistics.state.active.abc123, undefined);
    statistics.acceptTracker({timestamp: now, eventTime, data: [{...record, id: 'T1', n: 5,
      delay: 10 / statistics.limits.kmPerBin, doppler: 100}]});
    assert.equal(scheduled[0].cleared, true, 'Arrival of matching tracker frame must cancel coalesce timer and sample immediately');
    await flushAsync();
    assert.equal(statistics.state.error, null);
    const afterPair = statistics.summarize(Infinity, now + 500).measured_track_coverage;
    assert.equal(afterPair.unscored_seconds, 0, 'Coalesced detection+tracker frame must have zero unscored_seconds');
    assert.equal(afterPair.complete, true);
    assert.equal(afterPair.fraction, 1);
    assert.equal(statistics.state.active.abc123.trackedFrames, 1);

    // 2. If tracker never arrives for a subsequent CPI, fallback timer fires cleanly.
    now += 500;
    const evidence2 = association(1, 1).tracker.measurement_evidence;
    statistics.acceptDetection({timestamp: now, eventTime, delay: [10], doppler: [100],
      evidence_identity: {epoch_exact: evidence2.epoch_exact, newest_sequence_exact: evidence2.newest_sequence_exact},
      evidence: [evidence2]});
    assert.equal(scheduled.length, 2);
    assert.equal(scheduled[1].cleared, false);
    scheduled[1].fn();
    await flushAsync();
    const afterFallback = statistics.summarize(Infinity, now + 500).measured_track_coverage;
    assert.equal(afterFallback.eligible_seconds, 1);
    assert.equal(afterFallback.scored_seconds, 0.5, 'Fallback sample preserves truthful missing-tracker unscored semantics');
    assert.equal(afterFallback.unscored_seconds, 0.5);

    // 3. close() clears any pending deferred timers cleanly.
    now += 500;
    statistics.acceptDetection({timestamp: now, eventTime, delay: [], doppler: []});
    assert.equal(scheduled.length, 3);
    assert.equal(scheduled[2].cleared, false);
    statistics.close();
    assert.equal(scheduled[2].cleared, true);
    assert.equal(statistics.deferredSamples.size, 0);
  } finally {
    statistics.close(); fs.rmSync(directory, {recursive: true, force: true});
  }
});

test('late tracker frame arriving during async truth lookup re-validates native coordinates', async () => {
  const fs = require('node:fs'), os = require('node:os'), path = require('node:path');
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-late-span-'));
  const now = 2100000;
  const config = {
    capture: {fc: 509e6, fs: 2.4e6, device: {type: 'Kraken'}},
    location: {rx: {latitude: 40.44, longitude: -80.0, altitude: 300},
      tx: {latitude: 40.495, longitude: -80.004, altitude: 691}},
    process: {data: {cpi: .5}, ambiguity: {delayMin: 0, delayMax: 500, dopplerMin: -600, dopplerMax: 600},
      detection: {enable: true, minDelay: 2, minDoppler: 15, pfa: 1e-5, nGuard: 2, nTrain: 12},
      tracker: {enable: true}},
    truth: {adsb: {enabled: true, delay_tolerance: 2, doppler_tolerance: 5, max_position_age: 5}}
  };
  let releaseTruth;
  const source = {get: () => new Promise(resolve => { releaseTruth = resolve; })};
  const statistics = new EvidenceStatistics(config, source, {
    filename: path.join(directory, 'stats.json'), now: () => now,
    setIntervalFn: () => 0, clearIntervalFn: () => {}, frameCoalesceMs: 0, timingPolicy: 'provisional'
  });
  try {
    statistics.acceptDetection({timestamp: now, sample_rate_hz: 2.4e6, frequency_hz: 509e6, delay: [10], doppler: [100]});
    // Tracker arrives while adsbSource.get() is in flight with contradictory carrier frequency.
    statistics.acceptTracker({timestamp: now, sample_rate_hz: 2.4e6, frequency_hz: 551e6, data: []});
    releaseTruth({abc123: {flight: 'LATE1', delay: 10, doppler: 100, timestamp: now / 1000,
      provenance: {observation_time_offset_s: 0, projection_model: 'identity'}}});
    for (let i = 0; i < 4; ++i) await new Promise(resolve => setImmediate(resolve));
    assert.match(statistics.state.error || '', /Invalid or contradictory radar observation coordinates/);
    assert.equal(statistics.state.active.abc123, undefined);
  } finally {
    statistics.close(); fs.rmSync(directory, {recursive: true, force: true});
  }
});
