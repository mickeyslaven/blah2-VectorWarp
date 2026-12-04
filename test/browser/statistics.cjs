'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const http = require('node:http');
const path = require('node:path');
const {chromium} = require('playwright');

const root = path.resolve(__dirname, '../../html');
const period = (eligible, detected, tracked) => ({
  out_of_config_passes: 1, eligible_passes: eligible,
  eligible_no_radar_return: eligible - detected, detected_not_tracked: detected - tracked,
  detected_passes: detected, tracked_passes: tracked,
  detection_yield: detected / eligible, tracking_yield: tracked / eligible,
  out_of_span: {below_detection_floor: 1, above_delay_ceiling: 0,
    outside_doppler_span: 2, stale_truth: 1, missing_exact_timing: 3,
    beyond_clutter_cancellation: 2}
});
const bands = {
  '0–30': {eligible_passes: 4, detected_passes: 3, tracked_passes: 2, tracking_yield: .5},
  '30–60': {eligible_passes: 5, detected_passes: 4, tracked_passes: 3, tracking_yield: .6}
};
const scorecard = {
  decision_grade: false, updated_at: 1700000000000, warning: 'receiver timing unavailable',
  association_lag_cpis: 2, association_lag_ms: 400, evaluation_contract_hash: 'abc123def456789',
  limits: {delayMinKm: 1, delayMaxKm: 100, dopplerMinHz: -800, dopplerMaxHz: 800,
    clutterMaxKm: 5, matchDelayKm: .5, matchDopplerHz: 5},
  data_quality: {exact_timed_cpi_frames: 0, unique_cpi_frames: 100,
    nuisance_accounting: 'excluded_from_denominator'},
  windows: {hour: period(10, 8, 6),
    day: {...period(20, 15, 12), delay_strata: {bands},
      receiver_slant_range_strata: {bands}, elevation_strata: {bands}, azimuth_strata: {bands},
      azimuth_elevation_strata: {bands: {'0–30|30–60': {azimuth_band: '0–30',
        elevation_band: '30–60', eligible_passes: 4, detection_yield: .75, tracking_yield: .5}}}},
    week: period(30, 23, 18), lifetime: period(40, 32, 24)},
  mix_adjusted_previous_hour_comparison: {current: {detection_yield: .8, tracking_yield: .6},
    baseline: {detection_yield: .7, tracking_yield: .5}, common_support_coverage: .9,
    common_strata: ['a', 'b'], decision_grade: false},
  active_passes: [{flight: 'TEST1', status: 'eligible', eligible_cpis: 5, detected_cpis: 4,
    tracked_cpis: 3, last_truth: {delay_km: 12.3, doppler_hz: 45}}],
  recent_finalized_passes: [{flight: 'TEST2', outcome: 'tracked', eligible_cpis: 8,
    detected_cpis: 7, tracked_cpis: 6, finalized_at: 1700000000000}],
  false_rates: {
    available: true, adsb_enabled: true, tracker_enabled: true,
    observed_tracker_cpis: 7200, observed_tracker_seconds: 3600, observed_tracker_hours: 1.0,
    total_operational_tracks: 42, associated_tracks: 40, unassociated_tracks: 2,
    false_tracks_per_hour: 2.0, false_tracks_per_100_cpis: 0.03, mtbft_seconds: 1800,
    observed_detection_cpis: 7200, total_detections: 1200, unassociated_detections: 240,
    evaluated_cells: 2e7, pfa_per_cell: 1.2e-5, false_detections_per_cpi: 0.03, false_detections_per_100_cpis: 3.3
  },
  accuracy: {
    bearing_enabled: true, geo_source: 'bearing_surface',
    detection: {range_m: {n: 50, bias: 90, rmse: 180}, doppler_hz: {n: 50, bias: -0.3, rmse: 2.1}},
    track: {range_m: {n: 40, bias: 85, rmse: 140}, doppler_hz: {n: 40, bias: -0.2, rmse: 1.3}},
    bearing_deg: {n: 30, bias_deg: 4.1, rmse_deg: 4.9},
    geolocation_2d_m: {n: 30, cep50_m: 1250, cep90_m: 3400},
    geolocation_3d_m: {n: 0, cep50_m: null, cep90_m: null},
    diagnostics: [{kind: 'bearing_bias', severity: 'warning',
      message: 'Systematic +4.1° bearing bias — check physical array north alignment.'}]
  },
  track_fragmentation_latency: {
    cpi_seconds: 0.5, tracked_passes_measured: 24, track_count_sum: 30, single_track_passes: 19,
    avg_tracks_per_pass: 1.25, single_track_pass_fraction: 19 / 24, max_tracks_per_pass: 3,
    time_to_initiate_s: {n: 24, p50: 2.5, mean: 3.0, p90: 6.0},
    time_to_initiate_cpis: {p50: 5.0, mean: 6.0, p90: 12.0},
    first_detection_latency_s: {n: 24, p50: 1.0}, detection_to_track_latency_s: {n: 24, p50: 1.5}
  },
  rf_health: {
    clutter_enabled: true, clutter_backend: 'cpu',
    ccr_db: {n: 7200, latest: 38.0, median: 38.0, min: 34.0, max: 41.0},
    direct_path_isolation_db: {n: 7200, latest: 11.0, mean: 11.0},
    noise_floor_db: {n: 7200, latest: -48.0, mean: -48.0, std: 0.2, span: 0.8},
    noise_floor_stability: 'stable', dynamic_range_db: {mean: 24.0},
    zero_doppler_residual_db: {mean: 0.8}
  },
  range_leaderboard: {
    farthest_confirmed_track: {aircraft_class: 'heavy', slant_range_km: 98.5, delay_km: 62.0, altitude_ft: 36000, flight: 'UAL1', icao_type: 'B77W'},
    classes: [{id: 'heavy', label: 'Heavy / Widebody', eligible_passes: 10, detected_passes: 9, tracked_passes: 8, detection_yield: 0.9, tracking_yield: 0.8,
      max_confirmed_track: {aircraft_class: 'heavy', slant_range_km: 98.5, delay_km: 62.0, altitude_ft: 36000, flight: 'UAL1', icao_type: 'B77W'}}],
    top_overall: [{aircraft_class: 'heavy', slant_range_km: 98.5, delay_km: 62.0, altitude_ft: 36000, flight: 'UAL1', icao_type: 'B77W'}]
  }
};
const fixtures = {
  '/api/live-scorecard': {data_quality: {exact_timed_cpi_frames: 0, event_time_rejections: 100}},
  '/api/live-scorecard/provisional': scorecard,
  '/api/system/status': {serverId: 'statistics-test', radar: 'receiving', adsbEnabled: true},
  '/api/runtime/config': {process: {data: {cpi: 60}}},
  '/capture/status': {supported: false, available: false, recording: false}
};

const server = http.createServer((request, response) => {
  const pathname = new URL(request.url, 'http://127.0.0.1').pathname;
  if (Object.hasOwn(fixtures, pathname)) {
    response.setHeader('Content-Type', 'application/json');
    response.end(JSON.stringify(fixtures[pathname]));
    return;
  }
  const filename = path.resolve(root, '.' + (pathname.endsWith('/') ? pathname + 'index.html' : pathname));
  if (!filename.startsWith(root + path.sep) || !fs.existsSync(filename) || !fs.statSync(filename).isFile()) {
    response.writeHead(404); response.end(); return;
  }
  response.setHeader('Content-Type', {'.js': 'application/javascript', '.css': 'text/css',
    '.html': 'text/html', '.svg': 'image/svg+xml'}[path.extname(filename)] || 'application/octet-stream');
  fs.createReadStream(filename).pipe(response);
});

(async () => {
  let browser;
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  try {
    browser = await chromium.launch({headless: true,
      ...(process.env.VECTORWARP_CHROME_EXECUTABLE ?
        {executablePath: process.env.VECTORWARP_CHROME_EXECUTABLE} : {})});
    const page = await browser.newPage({viewport: {width: 1280, height: 900}});
    const errors = [];
    page.on('pageerror', error => errors.push(error.message));
    await page.goto(`http://127.0.0.1:${server.address().port}/display/statistics/?scope=local`,
      {waitUntil: 'domcontentloaded'});
    await page.waitForSelector('#view-root[data-ready="true"]');
    assert.deepEqual(errors, []);
    assert.deepEqual(await page.locator('.statistics-section > header > h2').allTextContents(),
      ['Past 24 hours']);
    assert.equal(await page.getByText('Provisional timing', {exact: false}).count(), 0);
    assert.equal(await page.getByText('Exact-timed CPI frames', {exact: false}).count(), 0);
    assert.equal(await page.locator('.metric-card').count(), 8);
    assert.deepEqual(await page.locator('.statistics-details').evaluateAll(items =>
      items.map(item => item.hasAttribute('open'))), [false, false, false]);
    assert.equal(await page.locator('.statistics-details.statistics-wide > summary').innerText(),
      'Detailed pass and CPI windows');
    assert.equal(await page.locator('.radar-metrics-card').count(), 5);
    assert.match(await page.locator('.radar-metrics-grid').innerText(), /2\.0 \/ hr/);
    assert.match(await page.locator('.radar-metrics-grid').innerText(), /38\.0 dB/);
    assert.match(await page.locator('.radar-metrics-grid').innerText(), /4\.1° bearing bias/);
    assert.match(await page.locator('.radar-metrics-grid').innerText(), /98\.5 km/);
    assert.equal(await page.evaluate(() => /\bNaN\b|\bundefined\b|\bInfinity\b/.test(document.body.innerText)), false);
    await page.getByText('Directional values', {exact: true}).click();
    assert.match(await page.getByRole('heading', {name: 'Angle bands'}).locator('..').innerText(),
      /Elevation deg/);

    await page.setViewportSize({width: 390, height: 844});
    const layout = await page.evaluate(() => ({
      viewport: document.documentElement.clientWidth,
      bodyWidth: document.body.scrollWidth,
      columns: getComputedStyle(document.querySelector('.insight-stats')).gridTemplateColumns,
      sectionWidth: document.querySelector('.statistics-section').getBoundingClientRect().width
    }));
    assert.equal(layout.bodyWidth, layout.viewport, 'The statistics page must not overflow the mobile viewport');
    assert.equal(layout.columns.trim().split(/\s+/).length, 2, 'Summary cards should remain a compact 2 × 2 grid');
    assert.ok(layout.sectionWidth <= layout.viewport);
    await page.getByText('Eligibility and scoring details', {exact: true}).click();
    assert.match(await page.getByRole('heading', {name: 'Scoring method'}).locator('..').innerText(),
      /Operational receiver-event alignment/);
    console.log('Statistics DOM: hierarchy, timing de-emphasis, scientific detail and mobile layout passed.');
  } finally {
    if (browser) await browser.close();
    await new Promise(resolve => server.close(resolve));
  }
})().catch(error => { console.error(error); process.exitCode = 1; });
