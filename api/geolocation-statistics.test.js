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

test('GeolocationStatistics tracks receiver range, channel counts, coast recovery, candidate drops, and per-site ADS-B accuracy', () => {
  const baseMs = Math.floor(1797600000000 / 3600000) * 3600000 + 120000;
  const stats = new GeolocationStatistics({windowHours: 24});
  // Frame 0: candidate F0001 + candidate F0002 (F0002 will drop without confirming)
  stats.record({
    available: true, key: 'c0', timestamp: baseMs,
    tracks: [
      {id: 'F0001', track_key: '1:F0001', state: 'FUSED_CANDIDATE', support: 4},
      {id: 'F0002', track_key: '1:F0002', state: 'FUSED_CANDIDATE', support: 4},
    ],
    hypotheses: [],
  }, null, baseMs);
  // Frame 1: F0001 confirms on 5 sites at 15 km range (with 1 short-coast bridged contributor); F0002 drops!
  stats.record({
    available: true, key: 'c1', timestamp: baseMs + 1000,
    tracks: [{
      id: 'F0001', track_key: '1:F0001', state: 'FUSED_ACTIVE', support: 5,
      local_east_km: 9, local_north_km: 12, local_up_km: 10,
      contributors: [{state: 'ACTIVE'}, {state: 'ACTIVE'}, {state: 'ACTIVE'}, {state: 'ACTIVE'}, {state: 'COASTING'}],
    }],
    hypotheses: [],
  }, {
    target_kind: 'operational-fused-tracks', candidate_count: 1, matched_candidates: 1, unmatched_candidates: 0,
    matches: [{support: 5, error_km: 0.22, altitude_error_m: 60}],
  }, baseMs + 1000);
  // Frame 2: F0001 briefly coasts
  stats.record({
    available: true, key: 'c2', timestamp: baseMs + 2000,
    tracks: [{id: 'F0001', track_key: '1:F0001', state: 'FUSED_COASTING', support: 0, last_measured_support: 5}],
    hypotheses: [],
  }, null, baseMs + 2000);
  // Frame 3..6: F0001 recovers to ACTIVE for 4 more frames (total 5 active frames, 25 km max range)
  for (let i = 3; i <= 6; i += 1) {
    const r = 15 + (i - 2) * 2.5;
    stats.record({
      available: true, key: `c${i}`, timestamp: baseMs + i * 1000,
      tracks: [{
        id: 'F0001', track_key: '1:F0001', state: 'FUSED_ACTIVE', support: 4,
        local_east_km: r, local_north_km: 0, local_up_km: 10,
        contributors: [{state: 'ACTIVE'}, {state: 'ACTIVE'}, {state: 'ACTIVE'}, {state: 'ACTIVE'}],
      }],
      hypotheses: [],
    }, null, baseMs + i * 1000);
  }
  // Frame 7: F0001 completes (disappears); short-lived track F0003 appears for 1 active frame
  stats.record({
    available: true, key: 'c7', timestamp: baseMs + 7000,
    tracks: [{id: 'F0003', track_key: '1:F0003', state: 'FUSED_ACTIVE', support: 4, local_east_km: 6, local_north_km: 8}],
    hypotheses: [],
  }, null, baseMs + 7000);
  // Frame 8: F0003 disappears (short-lived drop)
  stats.record({available: true, key: 'c8', timestamp: baseMs + 8000, tracks: [], hypotheses: []}, null, baseMs + 8000);

  const s = stats.summary(baseMs + 9000);
  assert.equal(s.range.observations, 6);
  assert.equal(s.range.max_km, 25);
  assert.equal(s.range.bins_km['0-10'], 1);
  assert.equal(s.range.bins_km['10-20'], 3);
  assert.equal(s.range.bins_km['20-30'], 2);
  assert.equal(s.channels.active_observations, 6);
  assert.equal(s.channels.active_observations_by_sites['5'], 1);
  assert.equal(s.channels.active_observations_by_sites['4'], 5);
  assert.equal(s.channels.confirmed_tracks_by_sites['5'], 1);
  assert.equal(s.channels.confirmed_tracks_by_sites['4'], 1);
  assert.equal(s.channels.coasting_bridged_observations, 1);
  assert.equal(s.continuity.candidates_started, 2);
  assert.equal(s.continuity.candidates_confirmed, 1);
  assert.equal(s.continuity.candidates_dropped, 1);
  assert.equal(s.continuity.candidate_confirmation_rate, 0.5);
  assert.equal(s.continuity.active_to_coast_transitions, 1);
  assert.equal(s.continuity.coast_to_active_recoveries, 1);
  assert.equal(s.continuity.coast_recovery_rate, 1);
  assert.equal(s.continuity.completed_tracks, 2);
  assert.equal(s.continuity.sustained_tracks_ge5_frames, 1);
  assert.equal(s.continuity.short_lived_drops_le2_frames, 1);
  assert.equal(s.continuity.short_drop_rate, 0.5);
  assert.equal(s.continuity.max_duration_seconds, 5);
  assert.equal(s.adsb_validation.max_horizontal_error_km, 0.22);
  assert.equal(s.adsb_validation.max_altitude_error_m, 60);
  assert.equal(s.adsb_validation.by_sites['5'].matched, 1);
  assert.equal(s.adsb_validation.by_sites['5'].mean_horizontal_error_km, 0.22);
});

test("GeolocationStatistics handles same-epoch track-key recycling and ignores 0-active-frame coast remnants", () => {
  const stats = new GeolocationStatistics();
  const t0 = Date.UTC(2026, 7, 1, 14, 0, 0);
  // Track F0001 runs active for 3 frames then fuser resets within same epoch and reuses F0001 as candidate
  for (let i = 0; i < 3; i += 1) {
    stats.record({
      available: true, key: `r-${i}`, timestamp: t0 + i * 500,
      tracks: [{id: "F0001", track_key: "e1:F0001", state: "FUSED_ACTIVE", support: 4, local_east_km: 3, local_north_km: 4, contributors: []}],
    }, null, t0 + i * 500);
  }
  // Same track_key reappears as FUSED_CANDIDATE after fuser reset + a coast-only remnant F0099 appears
  stats.record({
    available: true, key: "r-reset", timestamp: t0 + 5000,
    tracks: [
      {id: "F0001", track_key: "e1:F0001", state: "FUSED_CANDIDATE", support: 4, contributors: []},
      {id: "F0099", track_key: "e1:F0099", state: "FUSED_COASTING", support: 4, contributors: []},
    ],
  }, null, t0 + 5000);
  // Both disappear next frame
  stats.record({available: true, key: "r-end", timestamp: t0 + 5500, tracks: []}, null, t0 + 5500);
  const s = stats.summary(t0 + 5500);
  assert.equal(s.continuity.completed_tracks, 1, "Only the original active F0001 should count as completed (not 0-active-frame coast remnant F0099)");
  assert.equal(s.continuity.candidates_started, 1);
  assert.equal(s.continuity.candidates_dropped, 1);
  assert.equal(s.continuity.max_duration_seconds, 1);
});

test("H16/M6/M7/M8: GeolocationStatistics skips replay frames, clamps coast recovery rate, retires finalized keys, and guards flush generation", () => {
  const os = require("os");
  const path = require("path");
  const fs = require("fs");
  const tmpFile = path.join(os.tmpdir(), `geo-stats-h16-${process.pid}-${Date.now()}.json`);
  try {
    const stats = new GeolocationStatistics({stateFile: tmpFile, flushIntervalMs: 1});
    const t0 = Date.UTC(2026, 7, 1, 15, 0, 0);
    // M8: Replay frames must be ignored completely
    stats.record({available: true, replay: true, key: "rep-1", timestamp: t0,
      tracks: [{id: "R1", track_key: "r:1", state: "FUSED_ACTIVE", support: 4, contributors: []}]}, null, t0);
    assert.equal(stats.summary(t0).totals.frames_evaluated, 0, "M8: replay frames must not pollute live geolocation statistics");
    // M7: Multiple coast-recoveries on a single track must keep coast_recovery_rate <= 1.0
    stats.record({available: true, key: "l-0", timestamp: t0 + 500,
      tracks: [{id: "T1", track_key: "e1:T1", state: "FUSED_ACTIVE", support: 4, contributors: []}]}, null, t0 + 500);
    stats.record({available: true, key: "l-1", timestamp: t0 + 1000,
      tracks: [{id: "T1", track_key: "e1:T1", state: "FUSED_COASTING", support: 4, contributors: []}]}, null, t0 + 1000);
    stats.record({available: true, key: "l-2", timestamp: t0 + 1500,
      tracks: [{id: "T1", track_key: "e1:T1", state: "FUSED_ACTIVE", support: 4, contributors: []}]}, null, t0 + 1500);
    stats.record({available: true, key: "l-3", timestamp: t0 + 2000,
      tracks: [{id: "T1", track_key: "e1:T1", state: "FUSED_COASTING", support: 4, contributors: []}]}, null, t0 + 2000);
    stats.record({available: true, key: "l-4", timestamp: t0 + 2500,
      tracks: [{id: "T1", track_key: "e1:T1", state: "FUSED_ACTIVE", support: 4, contributors: []}]}, null, t0 + 2500);
    const s = stats.summary(t0 + 2500);
    assert.ok(s.continuity.coast_recovery_rate <= 1.0, `M7: coast_recovery_rate must be <= 1.0 (got ${s.continuity.coast_recovery_rate})`);
    // H16: Synchronous flush must advance persistGeneration and persist latest state cleanly
    const genBefore = stats.persistGeneration;
    stats.flush();
    assert.ok(stats.persistGeneration > genBefore, "H16: flush must advance monotonic persistGeneration");
    assert.ok(fs.existsSync(tmpFile), "H16: flush must persist storage file");
    // M6: Finalizing track retires its key from seenConfirmedTrackKeys
    stats.record({available: true, key: "l-5", timestamp: t0 + 3000, tracks: []}, null, t0 + 3000);
    assert.equal(stats.seenConfirmedTrackKeys.has("e1:T1"), false, "M6: finalized track key must be retired from seenConfirmedTrackKeys");
  } finally {
    try { fs.unlinkSync(tmpFile); } catch {}
    try { fs.unlinkSync(`${tmpFile}.tmp`); } catch {}
  }
});
