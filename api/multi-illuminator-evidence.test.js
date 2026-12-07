'use strict';

const assert = require('node:assert/strict');
const path = require('path');
const {laneConfig, statisticsFilename, associationStatistics, MultiIlluminatorEvidence} =
  require('./multi-illuminator-evidence');

const policyIdentity = {evaluation_contract_hash: 'a'.repeat(64),
  evaluation_policy_hash: '5'.repeat(64), evaluation_contract_started_at: 1000,
  sensitivity_epoch: {id: 'c'.repeat(64), started_at: 1000, capture_epoch: 0}};
const associationSummary = associationStatistics({...policyIdentity, current_setup_lifetime: {
  eligible_passes: 2, association_eligible_passes: 1,
  detected_passes: 1, tracked_passes: 1}});
assert.equal(associationSummary.eligible_adsb_passes, 1,
  'association yields must exclude unresolved presence-only passes');
assert.equal(associationSummary.detection.yield, 1);
assert.equal(associationSummary.tracking.tracked_of_eligible_yield, 1);
for (const [field, value] of Object.entries(policyIdentity))
  assert.equal(associationSummary[field], value,
    'Every association summary must retain its scoring-cohort identity');
assert.equal(associationStatistics({}).evaluation_policy_hash, null,
  'Unknown scoring policy must not be assigned the current policy');
assert.equal(associationStatistics({}).sensitivity_epoch, null,
  'Unknown detector-run provenance must not be assigned a current run');

const config = {capture: {fc: 100000000, fs: 2400000}, location: {
  rx: {latitude: 40, longitude: -80, altitude: 300},
  tx: {latitude: 41, longitude: -81, altitude: 200}},
process: {multi_illuminator: {enabled: true, illuminators: [
  {id: 'fm-a', enabled: true, standard: 'FM', frequency_hz: 90100000,
    output_sample_rate_hz: 300000,
    transmitter: {latitude: 40.1, longitude: -79.9, altitude: 250}},
  {id: 'fm-b', enabled: true, standard: 'FM', frequency_hz: 90500000,
    output_sample_rate_hz: 250000,
    transmitter: {latitude: 40.2, longitude: -79.8, altitude: 260}}]}}};

const first = laneConfig(config, config.process.multi_illuminator.illuminators[0]);
assert.equal(first.capture.fc, 90100000);
assert.equal(first.capture.fs, 300000);
assert.equal(first.location.tx.longitude, -79.9);
assert.equal(config.capture.fs, 2400000, 'lane projection must not mutate the global config');
assert.match(statisticsFilename('/tmp/evidence.json', 'fm/a', 'exact'),
  /evidence-fm_a-exact\.json$/);

const created = [];
const suspiciousAccepted = [];
const fakeSuspiciousLedger = {accept(value) { suspiciousAccepted.push(value); },
  snapshot() { return {schema: 'vectorwarp-suspicious-track-ledger-v1', events: []}; },
  attachTruthAssessment() { return false; }, close() { this.closed = true; }};
function fakeStatistics(lane, timing) {
  return {key: `${lane.capture.fc}-${timing}`, configEpoch: `config-${lane.capture.fc}`,
    receiverEpoch: `receiver-${lane.capture.fs}`, accepted: [], state: {error: null},
    acceptDetection(value) { this.accepted.push(['detection', value]); },
    acceptTracker(value) { this.accepted.push(['tracker', value]); },
    acceptTiming(value) { this.accepted.push(['timing', value]); },
    activeAssociations() { return [{hex: 'abc123', flight: 'TEST1',
      detected_cpis: 2, tracked_cpis: 1, last_at: 2000}]; },
    liveStatus() { return {schema: 'score', accepted: this.accepted.length, ...policyIdentity}; },
    measuredTrackBasis() { return {version: 1, complete: true, aircraft: []}; },
    radarCoverage() {
      const isA = lane.capture.fc === 90100000;
      return {schema: 'vectorwarp-radar-confirmed-coverage-v1', hours: 24, bins: 72,
        altitude_band: 'all', associated_samples: isA ? 10 : 15,
        supporting_passes: isA ? 3 : 4, supporting_aircraft: isA ? 2 : 3,
        points: isA ? [
          {bin: 0, ground_range_km: 30, latitude: 40.2, longitude: -80},
          {bin: 10, ground_range_km: 20, latitude: 40.1, longitude: -79.8}
        ] : [
          {bin: 0, ground_range_km: 45, latitude: 40.35, longitude: -80},
          {bin: 20, ground_range_km: 50, latitude: 39.9, longitude: -79.5}
        ]};
    },
    status() { return {schema: 'statistics'}; }, close() { this.closed = true; }};
}
const evidence = new MultiIlluminatorEvidence(config, {get() {}}, {
  createSuspiciousLedger() { return fakeSuspiciousLedger; },
  createLanes(lane) {
    const value = {exact: fakeStatistics(lane, 'exact'),
      operational: fakeStatistics(lane, 'provisional')};
    created.push(value); return value;
  }});
assert.equal(evidence.health().status, 'healthy');
created[0].operational.state.error = 'EACCES: evidence ledger is not writable';
assert.equal(evidence.health().status, 'degraded');
assert.deepEqual(evidence.health().channels[0].errors,
  ['EACCES: evidence ledger is not writable']);
created[0].operational.state.error = null;
evidence.accept({id: 'fm-a', timestamp: 1000, first_input_sample: 0,
  end_input_sample: 149999, detections: {timestamp: 1000}, tracks: {timestamp: 1000}});
assert.equal(created[0].exact.accepted.length, 3);
assert.equal(suspiciousAccepted.length, 1, 'truth-blind retention receives the raw lane frame');
assert.equal(created[1].exact.accepted.length, 0, 'products cannot leak between lanes');
evidence.accept({id: 'fm-a', timestamp: 2000, first_input_sample: 150000,
  end_input_sample: 299999,
  detections: {timestamp: 2000, eventTime: {source: 'usrp_uhd_device_time', exact: false,
    estimateAvailable: false, uncertaintyBounded: false}}, tracks: {timestamp: 2000}});
const exactTiming = created[0].exact.accepted.at(-1)[1];
const operationalTiming = created[0].operational.accepted.at(-1)[1];
assert.equal(exactTiming.eventTime.source, 'usrp_uhd_device_time',
  'exact evidence must retain and reject the original non-UTC provenance');
assert.equal(exactTiming.eventTime.estimateAvailable, false);
assert.equal(operationalTiming.eventTime.source,
  'multi_illuminator_host_arrival_estimate');
assert.equal(operationalTiming.eventTime.exact, false);
assert.equal(operationalTiming.eventTime.estimateAvailable, true,
  'operational evidence must use the frame host-arrival timestamp as provisional time');
const lane = evidence.response('scorecard', {illuminator: 'fm-a'});
assert.equal(lane.scope, 'single-illuminator');
assert.equal(lane.identity.sample_rate_hz, 300000);
assert.equal(lane.identity.transmitter.longitude, -79.9);
const aggregate = evidence.response('coverage');
assert.equal(aggregate.scope, 'all-illuminators-non-merged');
assert.equal(aggregate.illuminators.length, 2);
assert.equal(aggregate.supported_bins, 3, 'aggregate coverage exposes top-level unioned bearing bins across lanes');
assert.equal(aggregate.supporting_passes, 7);
assert.equal(aggregate.associated_samples, 25);
assert.deepEqual(aggregate.points.map(point => [point.bin, point.ground_range_km, point.illuminator]), [
  [0, 45, 'fm-b'],
  [10, 20, 'fm-a'],
  [20, 50, 'fm-b']
], 'aggregate coverage unions each bin by farthest confirmed ground range while keeping per-lane rows intact');
assert.equal(aggregate.illuminators[0].points.length, 2);
assert.equal(aggregate.illuminators[1].points.length, 2);
assert.equal(evidence.response('scorecard', {illuminator: 'missing'}), null);
assert.ok(evidence.associationBasis().channels.every(channel =>
  Object.entries(policyIdentity).every(([field, value]) => channel.association_statistics[field] === value)),
  'Federated association bases preserve the evaluator identity for each illuminator');
const compactBasis = evidence.associationBasis({timing: 'provisional', compact: true});
assert.ok(compactBasis.channels.every(channel =>
  channel.measured_track_basis === undefined && channel.track_population === undefined &&
  channel.passes === undefined),
  'Federation transports one node-wide interval union, not repeated channel bases');
assert.equal(compactBasis.measured_track_basis.version, 2);
assert.ok(compactBasis.channels.every(channel =>
  Object.entries(policyIdentity).every(([field, value]) =>
    channel.association_statistics[field] === value)),
  'Compact federation basis preserves association counters and evaluator identity');
const activeAssociations = evidence.activeAssociations({timing: 'provisional'});
assert.deepEqual(activeAssociations.map(channel => channel.selected_channel), ['fm-a', 'fm-b']);
assert.ok(activeAssociations.every(channel => channel.active_passes.length === 1),
  'Live map associations use bounded active-pass counters for every lane');
for (const lane of created) lane.exact.measuredTrackBasis = () => ({version: 1, complete: true,
  aircraft: [{hex: 'abc123', eligible: [[0, 8192000]], scored: [[0, 8192000]],
    measured: Array.from({length: 8192}, (_, index) => [index * 1000, index * 1000 + 250])}]});
const publicStatistics = evidence.response('statistics');
assert.equal(publicStatistics.overall_association_statistics.measured_track_coverage.fraction, .25);
assert.ok(publicStatistics.illuminators.every(channel => channel.measured_track_basis === undefined));
assert.ok(Buffer.byteLength(JSON.stringify(publicStatistics)) < 64 * 1024,
  'Summary size must not scale with retained per-CPI interval evidence');
assert.equal(evidence.response('statistics', {illuminator: 'fm-a'}).measured_track_basis, undefined);
assert.equal(evidence.response('scorecard', {illuminator: 'fm-a'}).measured_track_basis, undefined);
assert.equal(evidence.associationBasis().channels[0].measured_track_basis.aircraft[0].measured.length, 8192,
  'The explicit federation evidence contract retains its full interval basis');
const kioskBasis = evidence.associationBasis({timing: 'exact', kiosk: true});
assert.ok(Buffer.byteLength(JSON.stringify(kioskBasis)) < 64 * 1024,
  'Kiosk basis preaggregates retained intervals into bounded coverage metrics');
assert.ok(kioskBasis.channels.every(channel => channel.measured_track_basis === undefined &&
  channel.passes === undefined), 'Kiosk polling does not rescan retained evidence');
assert.strictEqual(evidence.associationBasis({timing: 'exact', kiosk: true}), kioskBasis,
  'Kiosk polling reuses the bounded display aggregate');
evidence.close();
assert.ok(created.every(value => value.exact.closed && value.operational.closed));
assert.equal(fakeSuspiciousLedger.closed, true);

const previousMacState = process.env.VECTORWARP_MACOS_STATE;
const macState = path.join(path.sep, 'Users', 'operator', 'Library',
  'Application Support', 'VectorWarp');
const macFilenames = [];
process.env.VECTORWARP_MACOS_STATE = macState;
try {
  const macEvidence = new MultiIlluminatorEvidence(config, {get() {}}, {
    suspiciousFilename: null,
    createLanes(lane, _source, options) {
      macFilenames.push(options.exact.filename, options.operational.filename);
      return {exact: fakeStatistics(lane, 'exact'),
        operational: fakeStatistics(lane, 'provisional')};
    }});
  macEvidence.close();
} finally {
  if (previousMacState === undefined) delete process.env.VECTORWARP_MACOS_STATE;
  else process.env.VECTORWARP_MACOS_STATE = previousMacState;
}
assert.ok(macFilenames.length > 0);
assert.ok(macFilenames.every(filename => path.dirname(filename) === macState),
  'macOS lane evidence must stay in the configured per-user state directory');

console.log('Per-illuminator evidence identities, isolation and non-merged aggregate passed.');
