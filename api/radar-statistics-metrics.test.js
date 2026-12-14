'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const metrics = require('../html/js/radar_statistics_metrics');
const {EvidenceStatistics} = require('./evidence-statistics');

test('wrappedAngleErrorDeg and circular bearing bias/RMSE across 0/360 boundary', () => {
  assert.equal(metrics.wrappedAngleErrorDeg(1, 359), 2);
  assert.equal(metrics.wrappedAngleErrorDeg(359, 1), -2);
  assert.equal(metrics.wrappedAngleErrorDeg(721, 359), 2);
  assert.equal(metrics.wrappedAngleErrorDeg(0, 180), 180);

  // Array misaligned by +4 deg across North wrap boundary
  const acc = metrics.createCircularAccumulator();
  const truths = [356, 358, 0, 2, 4, 357, 359, 1, 3, 355, 358, 0, 2, 1, 359, 357];
  for (const t of truths) {
    const measured = (t + 4) % 360;
    metrics.observeCircular(acc, metrics.wrappedAngleErrorDeg(measured, t));
  }
  const summary = metrics.summarizeCircular(acc);
  assert.equal(summary.n, truths.length);
  assert.ok(Math.abs(summary.bias_deg - 4.0) < 1e-6, `Expected +4 deg bias, got ${summary.bias_deg}`);
  assert.ok(Math.abs(summary.rmse_deg - 4.0) < 1e-6, `Expected 4 deg RMSE, got ${summary.rmse_deg}`);
  assert.ok(summary.std_deg < 1e-6);

  const accSummary = metrics.summarizeAccuracy({bearingDeg: acc}, {bearingEnabled: true});
  assert.ok(accSummary.diagnostics.some(d => d.kind === 'bearing_bias'));
});

test('linear RMSE, bias, pooling across channels, and CEP50/CEP90', () => {
  const ch1 = metrics.createLinearAccumulator();
  const ch2 = metrics.createLinearAccumulator();
  // Systematic +120 m bias with +-20 m jitter
  for (let i = 0; i < 12; ++i) metrics.observeLinear(ch1, 120 + (i % 2 ? 20 : -20));
  for (let i = 0; i < 12; ++i) metrics.observeLinear(ch2, 120 + (i % 2 ? 20 : -20));
  const pooled = metrics.summarizeLinear(metrics.mergeLinear([
    metrics.summarizeLinear(ch1), metrics.summarizeLinear(ch2)
  ]));
  assert.equal(pooled.n, 24);
  assert.ok(Math.abs(pooled.bias - 120) < 1e-9);
  assert.ok(Math.abs(pooled.std - 20) < 1e-9);
  assert.ok(Math.abs(pooled.rmse - Math.hypot(120, 20)) < 1e-9);

  const cep = metrics.summarizeCep([100, 200, 300, 400, 500, 600, 700, 800, 900, 1000]);
  assert.equal(cep.n, 10);
  assert.equal(cep.cep50_m, 550);
  assert.equal(cep.cep90_m, 910);

  const agg = metrics.aggregateAccuracy([
    metrics.summarizeAccuracy({trackRangeM: ch1, geo2dSamplesM: [100, 200]}),
    metrics.summarizeAccuracy({trackRangeM: ch2, geo2dSamplesM: [300, 400]})
  ]);
  assert.equal(agg.track.range_m.n, 24);
  assert.ok(Math.abs(agg.track.range_m.bias - 120) < 1e-9);
  assert.equal(agg.geolocation_2d_m.n, 4);
  assert.equal(agg.geolocation_2d_m.cep50_m, 250);
  assert.ok(agg.diagnostics.some(d => d.kind === 'range_bias'));
});

test('false track rate, MTBFT, zero-false-track lower bound, Pfa, and capability guards', () => {
  const disabledAdsb = metrics.summarizeFalseRates({adsbEnabled: false});
  assert.equal(disabledAdsb.available, false);

  const zeroFalse = metrics.summarizeFalseRates({
    adsbEnabled: true, trackerEnabled: true,
    trackerCpis: 7200, observedTrackerSeconds: 3600,
    unassociatedTracks: 0, totalTracks: 15, associatedTracks: 15,
    detectionCpis: 7200, totalDetections: 100, unassociatedDetections: 10,
    evaluatedCells: 1e7
  });
  assert.equal(zeroFalse.false_tracks_per_hour, 0);
  assert.equal(zeroFalse.mtbft_seconds, null);
  assert.equal(zeroFalse.mtbft_lower_bound_seconds, 3600);
  assert.ok(Math.abs(zeroFalse.pfa_per_cell - 1e-6) < 1e-12);

  const active = metrics.summarizeFalseRates({
    adsbEnabled: true, trackerEnabled: true,
    trackerCpis: 7200, observedTrackerSeconds: 3600,
    unassociatedTracks: 6, totalTracks: 20, associatedTracks: 14,
    aircraftLikeUnassociatedTracks: 2, hasSimilarityModel: true,
    detectionCpis: 7200, totalDetections: 200, unassociatedDetections: 50,
    evaluatedCells: 5e6
  });
  assert.equal(active.false_tracks_per_hour, 6);
  assert.equal(active.mtbft_seconds, 600);
  assert.equal(active.non_aircraft_false_tracks, 4);
  assert.equal(active.non_aircraft_false_tracks_per_hour, 4);
  assert.equal(active.non_aircraft_mtbft_seconds, 900);

  const multi = metrics.aggregateFalseRates([active, zeroFalse]);
  assert.equal(multi.unassociated_tracks, 6);
  assert.equal(multi.false_tracks_per_hour, 3); // 6 tracks / 2 channel-hours
  assert.equal(multi.fleet_false_tracks_per_hour, 6); // 6 tracks / 1 wall-hour
  assert.equal(multi.fleet_mtbft_seconds, 600);
});

test('track fragmentation excludes untracked passes and computes latency in s and CPIs', () => {
  const passes = [
    // Untracked pass must NOT drag down fragmentation denominator!
    {trackedFrames: 0, associatedTrackCount: 0, firstEligibleAt: 1000, firstTrackAt: null},
    // Ideal unbroken pass: 1 track, 2.5s TTI
    {trackedFrames: 20, associatedTrackCount: 1, firstEligibleAt: 10000, firstDetectionAt: 10500, firstTrackAt: 12500},
    // Fragmented pass: 3 tracks, 5.5s TTI
    {trackedFrames: 30, associatedTrackCount: 3, firstEligibleAt: 20000, firstDetectionAt: 21000, firstTrackAt: 25500}
  ];
  const summary = metrics.summarizeFragmentationAndLatency(passes, null, 0.5);
  assert.equal(summary.tracked_passes_measured, 2);
  assert.equal(summary.avg_tracks_per_pass, 2.0);
  assert.equal(summary.single_track_pass_fraction, 0.5);
  assert.equal(summary.max_tracks_per_pass, 3);
  assert.equal(summary.time_to_initiate_s.p50, 4.0);
  assert.equal(summary.time_to_initiate_cpis.p50, 8.0);
  assert.equal(summary.first_detection_latency_s.p50, 0.75);
  assert.equal(summary.detection_to_track_latency_s.p50, 3.25);
});

test('empirical Pd vs range S-curve handles overhead dip, PAVA smoothing, R50/R90, and right-censoring', () => {
  const bands = {
    '0-10': {minimum: 0, maximum: 10, eligible_passes: 10, detected_passes: 6, tracked_passes: 5},   // overhead cone dip (60%)
    '10-20': {minimum: 10, maximum: 20, eligible_passes: 20, detected_passes: 19, tracked_passes: 18}, // peak (95%)
    '20-30': {minimum: 20, maximum: 30, eligible_passes: 20, detected_passes: 17, tracked_passes: 15}, // 85%
    '30-40': {minimum: 30, maximum: 40, eligible_passes: 20, detected_passes: 14, tracked_passes: 12}, // 70%
    '40-50': {minimum: 40, maximum: 50, eligible_passes: 20, detected_passes: 10, tracked_passes: 8},  // 50% at 45 km!
    '50-75': {minimum: 50, maximum: 75, eligible_passes: 20, detected_passes: 6, tracked_passes: 4},   // 30%
    '75-100': {minimum: 75, maximum: 100, eligible_passes: 20, detected_passes: 2, tracked_passes: 1}   // 10%
  };
  const curve = metrics.computeRangeCurve(bands);
  assert.equal(curve.points.length, 7);
  // R90 between 15 km (0.95) and 25 km (0.85) -> 20 km
  assert.ok(Math.abs(curve.r90_detection.km - 20) < 1e-6, `Expected R90=20km, got ${curve.r90_detection.km}`);
  // R50 exact at 45 km (0.50)
  assert.ok(Math.abs(curve.r50_detection.km - 45) < 1e-6, `Expected R50=45km, got ${curve.r50_detection.km}`);
  assert.equal(curve.r50_detection.censored, false);

  // Right-censored case: Pd stays above 50% at farthest bin -> must not extrapolate
  const strongBands = {
    '10-20': {minimum: 10, maximum: 20, eligible_passes: 10, detected_passes: 10, tracked_passes: 9},
    '20-30': {minimum: 20, maximum: 30, eligible_passes: 10, detected_passes: 8, tracked_passes: 7}
  };
  const strongCurve = metrics.computeRangeCurve(strongBands);
  assert.equal(strongCurve.r50_detection.km, null);
  assert.equal(strongCurve.r50_detection.censored, true);
  assert.equal(strongCurve.r50_detection.lower_bound_km, 25);
});

test('aircraft RCS classifier handles ADS-B categories and ICAO type fallback', () => {
  assert.equal(metrics.classifyAircraftClass('A5', '').id, 'heavy');
  assert.equal(metrics.classifyAircraftClass('A3', '').id, 'narrowbody');
  assert.equal(metrics.classifyAircraftClass('A2', '').id, 'regional');
  assert.equal(metrics.classifyAircraftClass('A1', '').id, 'light_ga');
  assert.equal(metrics.classifyAircraftClass('A7', '').id, 'helicopter');
  assert.equal(metrics.classifyAircraftClass('A0', 'B77W').id, 'heavy');
  assert.equal(metrics.classifyAircraftClass(null, 'A320').id, 'narrowbody');
  assert.equal(metrics.classifyAircraftClass(null, 'CRJ9').id, 'regional');
  assert.equal(metrics.classifyAircraftClass(null, 'C172').id, 'light_ga');
  assert.equal(metrics.classifyAircraftClass(null, 'R44').id, 'helicopter');
  assert.equal(metrics.classifyAircraftClass(null, '').id, 'unclassified');
});

test('extractMapRfSample computes zero-Doppler residual and direct-path peak cleanly', () => {
  const mapFrame = {
    noisePower: -42.5,
    maxPower: 18.2,
    delay: [0, 0.5, 5, 20],
    doppler: [-40, 0, 40],
    data: [
      [0.2, 0.0, -0.2, 0.1],   // -40 Hz bg mean ~0.025
      [6.0, 2.0, 1.0, 0.0],    // 0 Hz clutter zone (delay <= 15km: 6,2,1 => mean 3.0; dpPeak = 6.0)
      [-0.1, 0.1, 0.0, 0.0]    // +40 Hz bg
    ]
  };
  const sample = metrics.extractMapRfSample(mapFrame, {clutterMaxKm: 15, kmPerBin: 0.25, dopplerResolutionHz: 2});
  assert.equal(sample.noise_floor_db, -42.5);
  assert.equal(sample.max_power_db, 18.2);
  assert.equal(sample.direct_path_peak_db, 6.0);
  assert.ok(Math.abs(sample.zero_doppler_residual_db - (3.0 - 0.0125)) < 1e-6);
});

test('EvidenceStatistics end-to-end populates all 5 new metrics on liveStatus()', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-stats-metrics-'));
  const filename = path.join(dir, 'stats.json');
  const config = {
    capture: {fs: 2400000, fc: 509e6, device: {type: 'kraken', channel_count: 5}},
    location: {
      rx: {latitude: 40.0, longitude: -79.0, altitude: 300},
      tx: {latitude: 40.1, longitude: -79.1, altitude: 400}
    },
    process: {
      data: {cpi: 0.5},
      clutter: {enable: true, delayMin: -10, delayMax: 100},
      ambiguity: {delayMin: 0, delayMax: 400, dopplerMin: -300, dopplerMax: 300},
      detection: {minDelay: 4, minDoppler: 10},
      tracker: {enable: true, initiate: {M: 3, N: 6}},
      bearing: {enable: true}
    },
    truth: {adsb: {enabled: true, sources: ['http://127.0.0.1:8080']}}
  };
  const baseTs = 1700000000000;
  let currentNow = baseTs;
  const kmPerBin = 299792.458 / 2400000;
  const adsbSource = {
    get: async () => ({
      a1b2c3: {
        timestamp: currentNow / 1000,
        hex: 'a1b2c3', flight: 'UAL123', t: 'B77W',
        delay: 12.5, doppler: 85.0, frequency_hz: 509e6,
        position: {latitude: 40.25, longitude: -78.7, altitude_geom_ft: 32000, category: 'A5'},
        geometry: {bearing_deg_true: 45.0, elevation_deg: 12.0, ground_range_km: 38.0,
          slant_range_km: 39.2, transmitter_range_km: 42.0},
        provenance: {observation_time_offset_s: 0, projection_model: 'identity'}
      }
    })
  };
  const stats = new EvidenceStatistics(config, adsbSource, {
    filename, now: () => currentNow, timingPolicy: 'provisional',
    setIntervalFn: () => null, clearIntervalFn: () => {}
  });
  try {
    for (let i = 0; i < 6; ++i) {
      currentNow = baseTs + i * 500;
      stats.acceptMap({timestamp: currentNow, noisePower: -48.0 + (i % 2) * 0.1, maxPower: 22.0,
        nRows: 60, nCols: 400, delay: [0, 5], doppler: [-50, 0, 50],
        data: [[0, 0], [1.2, 0.4], [0, 0]]},
      {clutterMetrics: {ccr_db: 36.5, direct_path_isolation_db: 11.2}, clutterAcceleration: {active: 'cpu'}});
      // 1 matched active track + 1 unassociated false track on frame 3+
      const trackData = [{id: 101, state: 'ACTIVE', measured: true, n: i + 3,
        delay: 12.58 / kmPerBin, doppler: 84.0}];
      if (i >= 3) trackData.push({id: 999, state: 'ACTIVE', measured: true, n: 4, delay: 30.0 / kmPerBin, doppler: -140.0});
      stats.acceptTracker({timestamp: currentNow, data: trackData});
      // Bearing with +3.5 deg bias
      stats.acceptBearing({timestamp: currentNow, data: [{id: 101, bearing_deg_true: 48.5, uncertainty_deg: 2.0}]});
      // 1 matched detection (+0.08 km = +80 m range bias, -1.0 Hz Doppler bias) + 1 false detection
      stats.acceptDetection({timestamp: currentNow, delay: [12.58, 30.0], doppler: [84.0, -140.0], snr: [16.5, 11.0]});
      await new Promise(resolve => setImmediate(resolve));
    }
    const status = stats.liveStatus();
    assert.equal(status.false_rates.available, true);
    assert.equal(status.false_rates.observed_tracker_cpis, 6);
    assert.equal(status.false_rates.unassociated_tracks, 1);
    assert.equal(status.false_rates.unassociated_detections, 6);
    assert.ok(status.false_rates.pfa_per_cell > 0);
    assert.equal(status.accuracy.bearing_enabled, true);
    assert.equal(status.accuracy.track.range_m.n, 6);
    assert.ok(Math.abs(status.accuracy.track.range_m.bias - 80) < 1e-3);
    assert.ok(Math.abs(status.accuracy.track.doppler_hz.bias - (-1.0)) < 1e-6);
    assert.ok(Math.abs(status.accuracy.bearing_deg.bias_deg - 3.5) < 1e-6);
    assert.ok(status.accuracy.geolocation_2d_m.n > 0);
    assert.equal(status.track_fragmentation_latency.avg_tracks_per_pass, 1.0);
    assert.equal(status.track_fragmentation_latency.time_to_initiate_s.p50, 0);
    assert.ok(Math.abs(status.rf_health.ccr_db.latest - 36.5) < 1e-6);
    assert.ok(Math.abs(status.rf_health.direct_path_isolation_db.latest - 11.2) < 1e-6);
    assert.equal(status.rf_health.noise_floor_stability, 'stable');
    assert.equal(status.range_leaderboard.farthest_confirmed_track.aircraft_class, 'heavy');
    assert.equal(status.range_leaderboard.farthest_confirmed_track.slant_range_km, 39.2);
  } finally {
    stats.close();
    fs.rmSync(dir, {recursive: true, force: true});
  }
});

test('circular standard deviation stays small near ±180 degree wraparound', () => {
  const acc = metrics.createCircularAccumulator();
  metrics.observeCircular(acc, 179);
  metrics.observeCircular(acc, -179);
  const summary = metrics.summarizeCircular(acc);
  assert.ok(Math.abs(Math.abs(summary.bias_deg) - 180) < 1e-6);
  assert.ok(summary.std_deg < 2.0, `expected small circular std near ±180°, got ${summary.std_deg}`);
  assert.ok(summary.std_deg > 0.5);
});

test('searchableCellsPerCpi uses native sourceRows/sourceCols on downsampled presentation maps', () => {
  const nativeMap = {nRows: 300, nCols: 400};
  const downsampled = {nRows: 100, nCols: 134, sourceRows: 300, sourceCols: 400,
    presentationStride: 3, presentation_only: true};
  const span = {detectionMinDelayKm: 0, detectionMinAbsDopplerHz: 0};
  assert.equal(metrics.searchableCellsPerCpi(span, downsampled), metrics.searchableCellsPerCpi(span, nativeMap));
  assert.equal(metrics.searchableCellsPerCpi(span, downsampled), 120000);
});

test('aggregateRfHealth weights means by sample count and preserves true CCR extrema', () => {
  const agg = metrics.aggregateRfHealth([
    {clutter_enabled: true, clutter_backend: 'vulkan-resident',
      ccr_db: {n: 100, mean: 40, median: 40, latest: 40, min: 35, max: 45},
      noise_floor_db: {n: 100, mean: -50, latest: -50, std: 0.2, span: 0.8},
      noise_floor_stability: 'stable'},
    {clutter_enabled: true, clutter_backend: 'vulkan-resident',
      ccr_db: {n: 1, mean: 10, median: 10, latest: 10, min: 8, max: 12},
      noise_floor_db: {n: 1, mean: -30, latest: -30, std: 0.1, span: 0.5},
      noise_floor_stability: 'stable'}
  ]);
  assert.ok(agg.ccr_db.mean > 39.5, `expected n-weighted mean near 39.7, got ${agg.ccr_db.mean}`);
  assert.equal(agg.ccr_db.min, 8);
  assert.equal(agg.ccr_db.max, 45);
});

test('aggregateFalseRates suppresses clutter-only FTR when an unscored channel has unassociated tracks', () => {
  const agg = metrics.aggregateFalseRates([
    {available: true, tracker_enabled: true, observed_tracker_seconds: 3600, observed_tracker_cpis: 7200,
      unassociated_tracks: 10, total_operational_tracks: 20, associated_tracks: 10,
      aircraft_like_unassociated_tracks: 4, non_aircraft_false_tracks: 6},
    {available: true, tracker_enabled: true, observed_tracker_seconds: 3600, observed_tracker_cpis: 7200,
      unassociated_tracks: 5, total_operational_tracks: 5, associated_tracks: 0,
      aircraft_like_unassociated_tracks: null, non_aircraft_false_tracks: null}
  ]);
  assert.equal(agg.non_aircraft_false_tracks, null);
  assert.equal(agg.fleet_non_aircraft_false_tracks_per_hour, null);
});

function falseRateTestConfig(overrides = {}) {
  return {
    capture: {fs: 2400000, fc: 509e6, device: {type: 'kraken', channel_count: 5}},
    location: {
      rx: {latitude: 40.0, longitude: -79.0, altitude: 300},
      tx: {latitude: 40.1, longitude: -79.1, altitude: 400}
    },
    process: {
      data: {cpi: 0.5},
      clutter: {enable: true, delayMin: -10, delayMax: 100},
      ambiguity: {delayMin: 0, delayMax: 400, dopplerMin: -300, dopplerMax: 300},
      detection: {minDelay: 4, minDoppler: 10, ...(overrides.detection || {})},
      tracker: {enable: true, initiate: {M: 3, N: 6}, ...(overrides.tracker || {})}
    },
    truth: {adsb: {enabled: true, sources: ['http://127.0.0.1:8080']}}
  };
}

test('false_rates persists scope-matched numerator and denominator across same-siteKey restart including archived tracks', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-false-rates-restart-'));
  const filename = path.join(dir, 'stats.json');
  const config = falseRateTestConfig();
  const kmPerBin = 299792.458 / 2400000;
  let currentNow = 1700000000000;
  const adsbSource = {
    get: async () => ({
      a1b2c3: {
        timestamp: currentNow / 1000, hex: 'a1b2c3', flight: 'UAL123', t: 'B77W',
        delay: 12.5, doppler: 85.0, frequency_hz: 509e6,
        position: {latitude: 40.25, longitude: -78.7, altitude_geom_ft: 32000, category: 'A5'},
        geometry: {bearing_deg_true: 45.0, elevation_deg: 12.0, ground_range_km: 38.0,
          slant_range_km: 39.2, transmitter_range_km: 42.0},
        provenance: {observation_time_offset_s: 0, projection_model: 'identity'}
      }
    })
  };
  const makeStats = () => new EvidenceStatistics(config, adsbSource, {
    filename, now: () => currentNow, timingPolicy: 'provisional',
    setIntervalFn: () => null, clearIntervalFn: () => {}
  });
  let stats = makeStats();
  try {
    for (let i = 0; i < 20; ++i) {
      currentNow += 500;
      const trackData = [{id: 101, state: 'ACTIVE', measured: true, n: i + 3,
        delay: 12.5 / kmPerBin, doppler: 85.0}];
      if (i >= 5 && i < 10) {
        trackData.push({id: 999, state: 'ACTIVE', measured: true, n: 4,
          delay: 30.0 / kmPerBin, doppler: -140.0});
      }
      stats.acceptTracker({timestamp: currentNow, data: trackData});
      stats.acceptDetection({timestamp: currentNow, delay: [12.5], doppler: [85.0], snr: [16.5]});
      await new Promise(resolve => setImmediate(resolve));
    }
    // Exercise eviction into archived (> MAX_FINALIZED_TRACKS = 1000) on the same siteKey
    for (let i = 0; i < 1005; ++i) {
      currentNow += 4000;
      stats.acceptTracker({timestamp: currentNow, data: [
        {id: 2000 + i, state: 'ACTIVE', measured: true, n: 3, delay: 28.0 / kmPerBin, doppler: -120.0}
      ]});
    }
    const beforeStatus = stats.status().false_rates;
    const beforeLive = stats.liveStatus().false_rates;
    assert.equal(stats.state.trackPopulation.siteKey, stats.key);
    assert.ok(stats.state.trackPopulation.archived.unassociated > 0, 'evicted tracks must archive');
    assert.equal(beforeStatus.observed_tracker_cpis, 1025);
    assert.equal(beforeStatus.unassociated_tracks, 1006);
    assert.deepEqual(beforeLive, beforeStatus, 'liveStatus and status must report identical archived-inclusive false_rates');
    stats.close();

    // Restart on identical config/siteKey after a gap
    currentNow += 60000;
    stats = makeStats();
    const afterStatus = stats.status().false_rates;
    const afterLive = stats.liveStatus().false_rates;
    assert.equal(afterStatus.observed_tracker_cpis, beforeStatus.observed_tracker_cpis);
    assert.equal(afterStatus.unassociated_tracks, beforeStatus.unassociated_tracks);
    assert.equal(afterStatus.false_tracks_per_100_cpis, beforeStatus.false_tracks_per_100_cpis);
    assert.equal(afterStatus.false_tracks_per_hour, beforeStatus.false_tracks_per_hour);
    assert.equal(afterStatus.mtbft_seconds, beforeStatus.mtbft_seconds);
    assert.deepEqual(afterLive, afterStatus);

    // 25 quiet CPIs after restart smoothly reduce rate without spiking
    for (let i = 0; i < 25; ++i) {
      currentNow += 500;
      stats.acceptTracker({timestamp: currentNow, data: []});
    }
    const steady = stats.liveStatus().false_rates;
    assert.equal(steady.observed_tracker_cpis, 1050);
    assert.equal(steady.unassociated_tracks, 1006);
    assert.ok(Math.abs(steady.false_tracks_per_100_cpis - (1006 / 1050) * 100) < 1e-9);
    assert.ok(Math.abs(steady.mtbft_seconds - (525 / 1006)) < 1e-9);
  } finally {
    stats.close();
    fs.rmSync(dir, {recursive: true, force: true});
  }
});

test('false_rates resets numerator and denominator together on siteKey/config change without spiking', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-false-rates-sitekey-'));
  const filename = path.join(dir, 'stats.json');
  const kmPerBin = 299792.458 / 2400000;
  let currentNow = 1700000000000;
  const adsbSource = {get: async () => ({})};
  const open = cfg => new EvidenceStatistics(cfg, adsbSource, {
    filename, now: () => currentNow, timingPolicy: 'provisional',
    setIntervalFn: () => null, clearIntervalFn: () => {}
  });
  let stats = open(falseRateTestConfig({tracker: {enable: true, initiate: {M: 3, N: 6}}}));
  try {
    // Accumulate 25 unassociated tracks over 100 CPIs under siteKey A
    for (let i = 0; i < 25; ++i) {
      currentNow += 4000;
      stats.acceptTracker({timestamp: currentNow, data: [
        {id: 500 + i, state: 'ACTIVE', measured: true, n: 3, delay: 25.0 / kmPerBin, doppler: -90.0}
      ]});
      for (let j = 0; j < 3; ++j) {
        currentNow += 500;
        stats.acceptTracker({timestamp: currentNow, data: []});
      }
    }
    const keyA = stats.key;
    assert.equal(stats.status().false_rates.unassociated_tracks, 25);
    assert.equal(stats.status().false_rates.observed_tracker_cpis, 100);
    stats.close();

    // Change tracker M (changes siteKey while keeping scoreContractHash unchanged)
    currentNow += 10000;
    stats = open(falseRateTestConfig({tracker: {enable: true, initiate: {M: 4, N: 6}}}));
    assert.notEqual(stats.key, keyA);
    assert.equal(stats.state.trackPopulation.siteKey, stats.key);
    assert.equal(stats.status().false_rates.observed_tracker_cpis, 0);
    assert.equal(stats.status().false_rates.unassociated_tracks, 0);
    assert.equal(stats.status().false_rates.false_tracks_per_100_cpis, null);
    assert.equal(stats.liveStatus().false_rates.false_tracks_per_100_cpis, null);

    // Feed 10 CPIs with 1 unassociated track under siteKey B -> exact 10/100 CPIs, never 260/100 CPIs
    for (let i = 0; i < 10; ++i) {
      currentNow += 500;
      stats.acceptTracker({timestamp: currentNow, data: i === 0 ? [
        {id: 900, state: 'ACTIVE', measured: true, n: 4, delay: 20.0 / kmPerBin, doppler: 110.0}
      ] : []});
    }
    for (const view of [stats.status().false_rates, stats.liveStatus().false_rates]) {
      assert.equal(view.observed_tracker_cpis, 10);
      assert.equal(view.unassociated_tracks, 1);
      assert.equal(view.false_tracks_per_100_cpis, 10);
      assert.equal(view.false_tracks_per_hour, 720);
      assert.equal(view.mtbft_seconds, 5);
    }
  } finally {
    stats.close();
    fs.rmSync(dir, {recursive: true, force: true});
  }
});

test('false_rates fails safe without spiking on legacy persisted files missing trackPopulation.siteKey or falseAlarmLedger', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-false-rates-legacy-'));
  const filename = path.join(dir, 'stats.json');
  const config = falseRateTestConfig();
  const kmPerBin = 299792.458 / 2400000;
  let currentNow = 1700000000000;
  const adsbSource = {get: async () => ({})};
  const open = () => new EvidenceStatistics(config, adsbSource, {
    filename, now: () => currentNow, timingPolicy: 'provisional',
    setIntervalFn: () => null, clearIntervalFn: () => {}
  });
  let stats = open();
  try {
    for (let i = 0; i < 10; ++i) {
      currentNow += 4000;
      stats.acceptTracker({timestamp: currentNow, data: [
        {id: 100 + i, state: 'ACTIVE', measured: true, n: 3, delay: 22.0 / kmPerBin, doppler: 75.0}
      ]});
    }
    stats.close();

    // Case 1: v0.1.55-style persisted JSON — matching falseAlarmLedger.siteKey with small post-restart CPIs,
    // but legacy trackPopulation missing siteKey and carrying multi-day archived tracks.
    const v0155Disk = JSON.parse(fs.readFileSync(filename, 'utf8'));
    delete v0155Disk.trackPopulation.siteKey;
    v0155Disk.trackPopulation.archived = {total: 500, associated: 200, unassociated: 300};
    v0155Disk.falseAlarmLedger.trackerCpis = 20;
    v0155Disk.falseAlarmLedger.observedTrackerSeconds = 10;
    fs.writeFileSync(filename, JSON.stringify(v0155Disk));

    stats = open();
    assert.equal(stats.state.error, null);
    assert.equal(stats.state.trackPopulation.siteKey, stats.key);
    assert.equal(stats.status().false_rates.observed_tracker_cpis, 0);
    assert.equal(stats.status().false_rates.unassociated_tracks, 0);
    assert.equal(stats.status().false_rates.false_tracks_per_100_cpis, null);
    for (let i = 0; i < 10; ++i) {
      currentNow += 500;
      stats.acceptTracker({timestamp: currentNow, data: i === 0 ? [
        {id: 777, state: 'ACTIVE', measured: true, n: 3, delay: 18.0 / kmPerBin, doppler: -60.0}
      ] : []});
    }
    assert.equal(stats.status().false_rates.false_tracks_per_100_cpis, 10);
    assert.equal(stats.liveStatus().false_rates.false_tracks_per_100_cpis, 10);
    assert.equal(stats.status().false_rates.mtbft_seconds, 5);
    stats.close();

    // After migrating and persisting, the next restart preserves continuity
    stats = open();
    assert.equal(stats.status().false_rates.observed_tracker_cpis, 10);
    assert.equal(stats.status().false_rates.unassociated_tracks, 1);
    assert.equal(stats.status().false_rates.false_tracks_per_100_cpis, 10);
    stats.close();

    // Case 2: Pre-falseAlarmLedger legacy JSON (missing falseAlarmLedger, legacy trackPopulation)
    const preLedgerDisk = JSON.parse(fs.readFileSync(filename, 'utf8'));
    delete preLedgerDisk.falseAlarmLedger;
    delete preLedgerDisk.trackPopulation.siteKey;
    preLedgerDisk.trackPopulation.archived = {total: 400, associated: 150, unassociated: 250};
    fs.writeFileSync(filename, JSON.stringify(preLedgerDisk));

    stats = open();
    assert.equal(stats.state.error, null);
    assert.equal(stats.status().false_rates.observed_tracker_cpis, 0);
    assert.equal(stats.status().false_rates.unassociated_tracks, 0);
    assert.equal(stats.status().false_rates.false_tracks_per_100_cpis, null);
    stats.close();

    // Case 3: Missing falseAlarmLedger while trackPopulation has matching siteKey -> still resets both together
    const missingLedgerDisk = JSON.parse(fs.readFileSync(filename, 'utf8'));
    delete missingLedgerDisk.falseAlarmLedger;
    missingLedgerDisk.trackPopulation.archived = {total: 100, associated: 20, unassociated: 80};
    fs.writeFileSync(filename, JSON.stringify(missingLedgerDisk));

    stats = open();
    assert.equal(stats.state.error, null);
    assert.equal(stats.status().false_rates.observed_tracker_cpis, 0);
    assert.equal(stats.status().false_rates.unassociated_tracks, 0);
  } finally {
    stats.close();
    fs.rmSync(dir, {recursive: true, force: true});
  }
});
