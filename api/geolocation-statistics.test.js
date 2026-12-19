'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {GeolocationStatistics} = require('./geolocation-statistics');
const {validateFusionAgainstAdsb} = require('./multi-illuminator-track-fusion');

test('GeolocationStatistics integrates with real validateFusionAgainstAdsb, deduplicates frames, resists replay clock-jumps, and persists compactly', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-geostats-'));
  const file = path.join(dir, 'geolocation-statistics.json');
  try {
    const baseMs = Math.floor(1797600000000 / 3600000) * 3600000 + 60000;
    const stats = new GeolocationStatistics({stateFile: file, windowHours: 24, flushIntervalMs: 60000});

    // Hour 0: stale bucket that rolls off after 25 hours.
    stats.record({
      available: true, key: 'k0', timestamp: baseMs,
      tracks: [{id: 'F0001', track_key: '1:F0001', state: 'FUSED_ACTIVE', support: 4, latitude: 40.48, longitude: -79.98, altitude: 6000}],
      hypotheses: [{support: 4, resolved: true, diagnostic_reasons: []}],
      envelope_computation: {truncated: false}, computation: {truncated: false},
    }, null, baseMs);

    // Hour +25: real validateFusionAgainstAdsb() output (target_kind === 'operational-fused-tracks' — C1!).
    const t25 = baseMs + 25 * 3600 * 1000;
    const fusedFrame = {
      available: true, key: 'k1', timestamp: t25,
      tracks: [
        {id: 'F0010', track_key: '1:F0010', state: 'FUSED_ACTIVE', support: 4, latitude: 40.4800, longitude: -79.9800, altitude: 6000, branch_resolution: {method: 'multi-frame-overdetermined-3d-exclusivity'}},
        {id: 'F0011', track_key: '1:F0011', state: 'FUSED_HORIZONTAL_ACTIVE', support: 4, latitude: 40.5000, longitude: -80.0200, altitude: null, branch_resolution: {method: 'multi-frame-overdetermined-horizontal-exclusivity'}},
      ],
      hypotheses: [
        {support: 4, resolved: false, diagnostic_reasons: ['mutually-exclusive-contributor-branches']},
        {support: 3, resolved: false, diagnostic_reasons: ['kinematically-inconsistent-doppler']},
      ],
      envelope_computation: {truncated: true}, computation: {truncated: false},
    };
    const adsbTruth = {
      aircraft: [
        {hex: 'a11111', flight: 'TEST1', lat: 40.4810, lon: -79.9800, alt_geom: Math.round(6080 / 0.3048), alt_baro: Math.round(6080 / 0.3048)},
        {hex: 'a22222', flight: 'TEST2', lat: 40.5050, lon: -80.0200, alt_baro: 20000},
      ],
    };
    const realVal = validateFusionAgainstAdsb(fusedFrame, adsbTruth);
    assert.equal(realVal.target_kind, 'operational-fused-tracks');
    assert.equal(stats.record(fusedFrame, null, t25), true);
    assert.equal(stats.recordValidation(realVal, t25), true);

    // H5: Duplicate frame (same key+timestamp) must NOT inflate counts!
    assert.equal(stats.record(fusedFrame, null, t25 + 100), false);

    // H5: Replay frame with old 3-day-ago result.timestamp must NOT wipe live buckets!
    const replayFrame = {
      available: true, key: 'k2', timestamp: t25 - 72 * 3600 * 1000,
      tracks: [{id: 'F0010', track_key: '1:F0010', state: 'FUSED_ACTIVE', support: 4, latitude: 40.4800, longitude: -79.9800, altitude: 6000}],
      hypotheses: [], envelope_computation: {truncated: false}, computation: {truncated: false},
    };
    assert.equal(stats.record(replayFrame, null, t25 + 500), true);

    const s = stats.summary(t25 + 1000);
    assert.equal(s.schema, 'vectorwarp-multichannel-geolocation-statistics-v1');
    assert.equal(s.retained_hours, 1);
    assert.equal(s.totals.frames_evaluated, 2);
    assert.equal(s.totals.confirmed_tracks_started, 2);
    assert.equal(s.totals.confirmed_3d_tracks_started, 1);
    assert.equal(s.totals.confirmed_horizontal_tracks_started, 1);
    assert.equal(s.totals.confirmed_4plus_site_tracks_started, 2);
    assert.equal(s.totals.multi_frame_branch_promotions, 2);
    assert.equal(s.adsb_validation.validated_frames, 1);
    assert.equal(s.adsb_validation.matched_track_observations, 2);
    assert.equal(s.adsb_validation.unmatched_track_observations, 0);
    assert.equal(s.adsb_validation.match_rate, 1);
    assert.ok(s.adsb_validation.mean_horizontal_error_km > 0 && s.adsb_validation.mean_horizontal_error_km < 1);
    assert.equal(s.adsb_validation.horizontal_quantile_overflow, false);
    assert.ok(s.adsb_validation.mean_altitude_error_m >= 75 && s.adsb_validation.mean_altitude_error_m <= 85);

    // L1: Overflow quantile returns null + overflow: true instead of under-reporting.
    stats.recordValidation({
      target_kind: 'operational-fused-tracks', candidate_count: 10, matched_candidates: 10, unmatched_candidates: 0,
      matches: Array.from({length: 10}, () => ({error_km: 80, altitude_error_m: 15000})),
    }, t25 + 600);
    const sOv = stats.summary(t25 + 1000);
    assert.equal(sOv.adsb_validation.approx_p90_horizontal_error_km, null);
    assert.equal(sOv.adsb_validation.horizontal_quantile_overflow, true);
    assert.equal(sOv.adsb_validation.approx_p90_altitude_error_m, null);
    assert.equal(sOv.adsb_validation.altitude_quantile_overflow, true);

    assert.equal(stats.flush(t25 + 1000), true);
    const raw = fs.readFileSync(file, 'utf8');
    assert.ok(raw.length < 4096, `Expected lightweight JSON < 4KB, got ${raw.length} bytes`);

    const reloaded = new GeolocationStatistics({stateFile: file, windowHours: 24});
    const s2 = reloaded.summary(t25 + 1000);
    assert.equal(s2.totals.confirmed_tracks_started, 2);
    assert.equal(s2.adsb_validation.matched_track_observations, 12);
  } finally {
    fs.rmSync(dir, {recursive: true, force: true});
  }
});
