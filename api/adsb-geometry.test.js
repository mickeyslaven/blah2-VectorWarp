'use strict';
const assert = require('assert');
const {ecef, distance, DelayDopplerHistory} = require('./adsb-geometry');
const C = 299792458;
const config = {capture: {fc: 100000000}, truth: {adsb: {smoothing_window: 3, max_position_age: 10}},
  location: {rx: {latitude: 0, longitude: 0, altitude: 0}, tx: {latitude: 0, longitude: 1, altitude: 0}}};
assert.ok(Math.abs(ecef(0, 0, 0)[0] - 6378137) < 1e-6, 'WGS84 equatorial radius');
assert.ok(Math.abs(distance(ecef(0, 0, 0), ecef(0, 1, 0)) - 111318.0779) < .2, 'WGS84 one-degree chord');
const history = new DelayDopplerHistory(config);
const point = (now, lon, seen = 0, extra = {}) => ({now, aircraft: [{hex: 'abc', flight: 'TEST',
  r: 'N123AB', t: 'C172', desc: 'Cessna 172', ownOp: 'Example operator', year: '2001',
  lat: 0, lon, alt_geom: 10000, seen_pos: seen, ...extra}]});
assert.deepEqual(history.update(point(100, .5)).data, {}, 'First position warms up');
const first = history.update(point(101, .6)).data.abc;
assert.ok(Number.isFinite(first.delay) && Number.isFinite(first.doppler));
assert.equal(first.doppler_method, 'position-fit-fallback');
assert.equal(first.position.longitude, .6);
assert.equal(first.position.altitude_geom_ft, 10000);
assert.equal(first.hex, 'abc');
assert.equal(first.r, 'N123AB');
assert.equal(first.t, 'C172');
assert.equal(first.desc, 'Cessna 172');
assert.ok(Number.isFinite(first.geometry.bearing_deg_true));
assert.ok(Number.isFinite(first.geometry.elevation_deg));
assert.ok(Number.isFinite(first.geometry.ground_range_km));
assert.ok(first.doppler < 0, 'Increasing bistatic range has negative Doppler');
const delayed = history.update(point(103, .7, 1)).data.abc;
const rate = -(delayed.doppler) * (C / config.capture.fc);
assert.ok(Number.isFinite(rate) && rate > 0, 'Doppler is numeric Hz derived from metres/second');
assert.ok(Number.isFinite(delayed.delay_rate_km_s));
assert.ok(Number.isFinite(delayed.doppler_rate_hz_s));
assert.equal(delayed.frequency_hz, 100000000);
assert.equal(delayed.delay_definition, 'excess_bistatic_path_km');
assert.deepEqual(history.update(point(104, .7)).data.abc, delayed,
  'PR #5 duplicate coordinates retain the last computed overlay');
assert.equal(history.update(point(103, .7, 1)), history.update(point(103, .7, 1)),
  'An exact aligned timestamp reuses its immutable snapshot');
const older = history.update(point(102, .8));
assert.equal(older.aligned_unavailable, undefined);
assert.ok(Number.isFinite(older.data.abc.delay) && Number.isFinite(older.data.abc.doppler),
  'Out-of-order exact presentation is rebuilt from bounded chronological history');
assert.equal(history.update(point(102, .8)), older,
  'The rebuilt historical geometry becomes an immutable exact snapshot');
assert.deepEqual(history.update(point(120, .9, 11)).data, {}, 'Stale positions and retained output are evicted');
const invalid = new DelayDopplerHistory(config);
for (const extra of [{lat: 91}, {lon: 181}, {alt_geom: undefined}, {alt_geom: Number.MAX_VALUE}, {seen_pos: NaN}])
  assert.deepEqual(invalid.update(point(100, .5, 0, extra)).data, {}, 'Invalid metadata is ignored');
const unusableSite = new DelayDopplerHistory({...config, location: {rx: {latitude: 0, longitude: 0, altitude: Number.MAX_VALUE}, tx: config.location.tx}});
assert.deepEqual(unusableSite.update(point(100, .5)).data, {}, 'Nonfinite intermediate site geometry is never emitted');
const bounded = new DelayDopplerHistory(config);
for (let i = 0; i < 20; i++) bounded.update(point(100 + i, .1 + i / 100));
assert.ok(bounded.history.get('abc').length <= 4, 'History is bounded by smoothing window');
bounded.configure({...config, capture: {fc: 200000000}});
assert.equal(bounded.history.size, 0, 'Configuration change resets geometry history');
const doubledCarrier = new DelayDopplerHistory({...config, capture: {fc: 200000000}});
doubledCarrier.update(point(100, .5));
const doubled = doubledCarrier.update(point(101, .6)).data.abc;
assert.ok(Math.abs(doubled.doppler / first.doppler - 2) < 1e-9,
  'Bistatic Doppler must scale with the configured live carrier frequency');
assert.ok(Math.abs(doubled.delay - first.delay) < 1e-9,
  'Excess-path delay must remain independent of carrier frequency');
const replayConfig = {...config, capture: {fc: 100e6, fs: 2.4e6,
  replay: {state: true, frequency_hz: 200e6, sample_rate_hz: 2e6}}};
assert.equal(new DelayDopplerHistory(replayConfig).update(point(100, .5)).aligned_unavailable, true);
require('../test/helpers/trusted-replay-sites')(replayConfig);
const replayGeometry = new DelayDopplerHistory(replayConfig);
const nativeCoordinates = {sample_rate_hz: 6144000, frequency_hz: 539e6};
replayGeometry.update(point(100, .5), nativeCoordinates);
const nativeReplay = replayGeometry.update(point(101, .6), nativeCoordinates).data.abc;
assert.equal(nativeReplay.frequency_hz, 539e6);
assert.ok(Math.abs(nativeReplay.doppler / first.doppler - 5.39) < 1e-9);
assert.equal(nativeReplay.delay, first.delay);
replayGeometry.update(point(103, .8), nativeCoordinates);
const outOfOrderReplay = replayGeometry.update(point(102, .7), nativeCoordinates).data.abc;
assert.equal(outOfOrderReplay.frequency_hz, 539e6);
assert.ok(Number.isFinite(outOfOrderReplay.doppler));
for (const bad of [null, false, 0, -1, NaN, Infinity, '539000000']) {
  assert.deepEqual(replayGeometry.update(point(104, .9),
    {...nativeCoordinates, frequency_hz: bad}).data, {});
  assert.equal(replayGeometry.output.size, 0, 'Invalid metadata cannot resurrect old truth');
}
assert.deepEqual(replayGeometry.update(point(104, .9), [nativeCoordinates,
  {...nativeCoordinates, sample_rate_hz: 2.4e6}]).data, {});
const undeclaredReplay = new DelayDopplerHistory({...config,
  capture: {...config.capture, replay: {state: true, file: replayConfig.capture.replay.file,
    recording_sha256: replayConfig.capture.replay.recording_sha256}}});
assert.deepEqual(undeclaredReplay.update(point(101, .6)).data, {},
  'Replay may never silently use the selected live carrier');
assert.equal(undeclaredReplay.update(point(100, .5), nativeCoordinates).warming.length, 1);
assert.equal(undeclaredReplay.update(point(101, .6), nativeCoordinates).data.abc.frequency_hz, 539e6);
const mlatHistory = new DelayDopplerHistory(config);
const mlatPoint = (now, lon) => ({now, aircraft: [{hex: 'def456', type: 'mlat',
  position_source: 'MLAT', source_fields: ['lat', 'lon'], lat: 0, lon,
  alt_baro: 9000, seen_pos: 0, vectorwarp: {position_source: 'MLAT'}}]});
assert.deepEqual(mlatHistory.update(mlatPoint(100, .4)).data, {});
const mlatResult = mlatHistory.update(mlatPoint(101, .5)).data.def456;
assert.ok(Number.isFinite(mlatResult.delay) && Number.isFinite(mlatResult.doppler),
  'MLAT with barometric altitude remains displayable on delay-Doppler');
assert.equal(mlatResult.position_source, 'MLAT');
assert.equal(mlatResult.position.altitude_source, 'BAROMETRIC_FALLBACK');
const stableMotion = new DelayDopplerHistory(config);
stableMotion.update(point(100, 1.5, 0, {gs: .1, track: 0}));
const jittered = stableMotion.update(point(101, 1.5001, 0, {gs: .1, track: 0})).data.abc;
assert.equal(jittered.doppler_method, 'reported-kinematic',
  'Valid reported motion must prevent position jitter from defining Doppler');
assert.ok(Math.abs(jittered.doppler) < 1,
  'Near-stationary reported motion must remain near zero Doppler');
assert.ok(Math.abs(jittered.doppler_position_fit_hz) > 5,
  'The diagnostic position fit must retain the rejected jitter-sensitive estimate');
assert.ok(Math.abs(jittered.doppler_estimator_difference_hz) > 5);
console.log('ADS-B WGS84 geometry, units, PR #5 timing/duplicates, ordering, eviction and reset tests passed.');
require('./truth-uncertainty.test');

{
  const gHist = new DelayDopplerHistory({
    rx: {latitude: 40.44, longitude: -80.0, altitude: 300},
    tx: {latitude: 40.49, longitude: -80.02, altitude: 400},
    frequencyHz: 509e6, maxAge: 10
  });
  gHist.processChronological({now: 1000, aircraft: [
    {hex: 'gnd1', lat: 40.49, lon: -80.23, alt_baro: 'ground', alt_geom: 1175, gs: 25, track: 280, seen_pos: 0},
    {hex: 'trk1', lat: 40.49, lon: -80.23, alt_baro: 1200, alt_geom: 1175, category: 'C2', gs: 15, track: 90, seen_pos: 0}
  ]});
  const res = gHist.processChronological({now: 1002, aircraft: [
    {hex: 'gnd1', lat: 40.4901, lon: -80.2305, alt_baro: 'ground', alt_geom: 1175, gs: 25, track: 280, seen_pos: 0},
    {hex: 'trk1', lat: 40.4901, lon: -80.2295, alt_baro: 1200, alt_geom: 1175, category: 'C2', gs: 15, track: 90, seen_pos: 0}
  ]});
  assert.deepEqual(Object.keys(res.data), [],
    'grounded aircraft with numeric alt_geom excluded from delay-Doppler radar scoring');
}
