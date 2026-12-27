'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const {HorizontalClutterQuarantine} = require('./horizontal-clutter-quarantine');
const {MultiIlluminatorTrackFuser, localPoint3d} = require('./multi-illuminator-track-fusion');
const {selectFusedTrackerSnapshot} = require('./node-federation');

const C = 299792.458;
const RX = {latitude: 40.4422, longitude: -80.0566, altitude: 349.65};
const FOUR_TX = [
  {id: 'TX1', enabled: true, frequency_hz: 551e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: 40.2797, longitude: -79.8141, altitude: 580}},
  {id: 'TX2', enabled: true, frequency_hz: 539e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: 40.4958, longitude: -80.0022, altitude: 580}},
  {id: 'TX3', enabled: true, frequency_hz: 557e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: 40.3917, longitude: -79.7706, altitude: 530}},
  {id: 'TX4', enabled: true, frequency_hz: 545e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: 40.4461, longitude: -79.9614, altitude: 460}},
];

function obsAt(tx, pt, vel = [0, 0, 0], rx = RX) {
  const txLocal = localPoint3d(rx, tx);
  const rxR = Math.hypot(...pt);
  const dTx = pt.map((v, i) => v - txLocal[i]);
  const txR = Math.hypot(...dTx);
  const bl = Math.hypot(...txLocal);
  const excessKm = rxR + txR - bl;
  const grad = pt.map((v, i) => v / rxR + dTx[i] / txR);
  const rangeRateKmS = grad[0] * vel[0] + grad[1] * vel[1] + grad[2] * vel[2];
  return {excessKm, rangeRateKmS};
}

function mkFrame(def, k, ts, tracksData, epoch = 1) {
  return {
    id: def.id,
    timestamp: ts,
    capture_sample_position_available: true,
    capture_epoch: epoch,
    capture_first_input_sample: k * 3072000,
    capture_end_input_sample: (k + 1) * 3072000,
    tracks: {
      timestamp: ts,
      data: tracksData.map(td => ({
        id: td.id,
        state: 'ACTIVE',
        delay: td.excessKm * def.output_sample_rate_hz / C,
        doppler: -td.rangeRateKmS * def.frequency_hz / C,
        measurement_evidence: {
          epoch_exact: String(epoch),
          newest_sequence_exact: String(k + 1),
          cpis: 1,
          support_sequences_exact: [String(k + 1)],
        },
      })),
    },
  };
}

function makeHorizTrack(q, {
  origin,
  end,
  t0,
  t1,
  confirmed = true,
  qualified = true,
  resolved3d = false,
  velocity = [0.02, 0, 0],
  velocityKnown = true,
  dopplerKinematics = null,
  brMeta = null,
}) {
  const hyp = resolved3d
    ? {resolved: true, horizontal_qualified: false, ...(dopplerKinematics ? {doppler_kinematics: dopplerKinematics} : {})}
    : {resolved: false, horizontal_qualified: true, ...(dopplerKinematics ? {doppler_kinematics: dopplerKinematics} : {})};
  const track = {
    id: 'F0001',
    point: [origin[0], origin[1], 0.3],
    velocity,
    confirmed,
    velocityKnown,
    hypothesis: hyp,
    motionHistory: [{timestamp: t0, point: [origin[0], origin[1], 0.3]}],
  };
  q.initTrackState(track, track.point, t0, brMeta);
  track.point = [end[0], end[1], 0.3];
  q.updateTrackMeasurement(track, track.point, hyp, t1);
  if (qualified) q.observePublicationQualification(track, true);
  return track;
}

test('HorizontalClutterQuarantine learns only from confirmed, qualified, lingering, confined horizontal-only tracks', () => {
  const q = new HorizontalClutterQuarantine();
  const base = 1_700_000_000_000;

  // Reject unconfirmed, publication-unqualified, 3D, too-short (<6s), wide-excursion (>350m), fast (>120kt), and expired (>24h) tracks.
  assert.equal(q.recordRetiredTrack(makeHorizTrack(q, {origin: [-3.1, 3.2], end: [-3.15, 3.22], t0: base, t1: base + 8000, confirmed: false}), base + 10000), false);
  assert.equal(q.recordRetiredTrack(makeHorizTrack(q, {origin: [-3.1, 3.2], end: [-3.15, 3.22], t0: base, t1: base + 8000, qualified: false}), base + 10000), false);
  assert.equal(q.recordRetiredTrack(makeHorizTrack(q, {origin: [-3.1, 3.2], end: [-3.15, 3.22], t0: base, t1: base + 8000, resolved3d: true}), base + 10000), false);
  assert.equal(q.recordRetiredTrack(makeHorizTrack(q, {origin: [-3.1, 3.2], end: [-3.15, 3.22], t0: base, t1: base + 4500}), base + 6000), false);
  assert.equal(q.recordRetiredTrack(makeHorizTrack(q, {origin: [-3.1, 3.2], end: [-3.50, 3.20], t0: base, t1: base + 8000}), base + 10000), false);
  assert.equal(q.recordRetiredTrack(makeHorizTrack(q, {origin: [-3.1, 3.2], end: [-3.15, 3.22], t0: base, t1: base + 8000, velocity: [0.08, 0, 0]}), base + 10000), false);
  assert.equal(q.recordRetiredTrack(makeHorizTrack(q, {origin: [-3.1, 3.2], end: [-3.15, 3.22], t0: base, t1: base + 8000}), base + 25 * 3600 * 1000), false);
  assert.equal(q.episodes.length, 0, 'Non-qualifying tracks must not create clutter episodes');

  // Delayed branch promotion preserving pre-truncation origin/excursion (>350m) must not learn clutter.
  const delayedTrack = makeHorizTrack(q, {
    origin: [-3.1, 3.2], end: [-3.15, 3.22], t0: base + 5000, t1: base + 12000,
    brMeta: {origin_enu: [-3.6, 3.2], birth_timestamp: base, max_excursion_km: 0.48},
  });
  assert.equal(q.recordRetiredTrack(delayedTrack, base + 14000), false, 'Pre-truncation branch excursion >350m must prevent learning');
  assert.equal(q.episodes.length, 0);
});

test('Continuous hovering/intermittent burst without >=60s quiet gap merges into 1 episode (Carbon #2)', () => {
  const q = new HorizontalClutterQuarantine();
  const base = 1_700_000_000_000;

  // Continuous presence fading every 20 s over 140 s (no >=60 s quiet gap!)
  for (let s = 0; s <= 120; s += 20) {
    const t0 = base + s * 1000;
    const t1 = t0 + 7000;
    const tr = makeHorizTrack(q, {origin: [-3.1, 3.2], end: [-3.12, 3.21], t0, t1});
    q.recordRetiredTrack(tr, t1 + 2000);
  }
  assert.equal(q.episodes.length, 1, 'Continuous 2-minute burst with 20s tracklets must merge into 1 episode');
  assert.equal(q.countEpisodesNear(-3.1, 3.2, base + 135_000), 1);

  // Genuine >=60 s quiet gap after burst end (127s + 70s = 197s) -> Episode 2
  const t2 = base + 200_000;
  assert.equal(q.recordRetiredTrack(makeHorizTrack(q, {origin: [-3.11, 3.21], end: [-3.09, 3.19], t0: t2, t1: t2 + 7000}), t2 + 9000), true);
  assert.equal(q.episodes.length, 2);

  // Another >=60 s quiet gap -> Episode 3 arms hotspot
  const t3 = base + 280_000;
  assert.equal(q.recordRetiredTrack(makeHorizTrack(q, {origin: [-3.09, 3.20], end: [-3.12, 3.19], t0: t3, t1: t3 + 7000}), t3 + 9000), true);
  assert.equal(q.countEpisodesNear(-3.1, 3.2, t3 + 15_000), 3);
});

test('Latched speed bypass (including doppler_kinematics) prevents 120kt oscillation flicker (Carbon #4)', () => {
  const q = new HorizontalClutterQuarantine();
  const base = 1_700_000_000_000;
  for (let ep = 0; ep < 3; ep += 1) {
    const t0 = base + ep * 90_000;
    q.recordRetiredTrack(makeHorizTrack(q, {origin: [-3.1, 3.2], end: [-3.12, 3.21], t0, t1: t0 + 7000}), t0 + 9000);
  }
  const now = base + 300_000;

  // Aircraft jittering 63 m/s -> 58 m/s stays permanently released once >61.73 m/s is observed.
  const jitter = makeHorizTrack(q, {origin: [-3.1, 3.2], end: [-3.12, 3.21], t0: now, t1: now + 500, velocity: [0.063, 0, 0]});
  assert.equal(q.shouldQuarantine(jitter, jitter.point, 0.063, now + 500).quarantined, false);
  jitter.velocity = [0.058, 0, 0];
  q.updateTrackMeasurement(jitter, [-3.13, 3.21, 0.3], jitter.hypothesis, now + 1000);
  assert.equal(q.shouldQuarantine(jitter, jitter.point, 0.058, now + 1000).quarantined, false, 'Latched everFast must prevent re-quarantine on speed dip');

  // Slow witness velocity but high-confidence fast Doppler kinematics (>120 kt minus 3*sigma) immediately bypasses quarantine.
  const fastDop = makeHorizTrack(q, {
    origin: [-3.1, 3.2], end: [-3.11, 3.20], t0: now + 2000, t1: now + 2500,
    velocity: [0.04, 0, 0],
    dopplerKinematics: {consistent: true, horizontal_velocity_enu_km_s: [0.095, 0], horizontal_speed_sigma_m_s: 5},
  });
  assert.equal(q.shouldQuarantine(fastDop, fastDop.point, 0.04, now + 2500).quarantined, false, 'Fast Doppler kinematics must bypass quarantine');

  // Precomputed minimum_plausible_horizontal_speed_m_s > 61.73 m/s also bypasses quarantine.
  const fastMinPlaus = makeHorizTrack(q, {
    origin: [-3.1, 3.2], end: [-3.11, 3.20], t0: now + 3000, t1: now + 3500,
    velocity: [0.04, 0, 0],
    dopplerKinematics: {consistent: true, minimum_plausible_horizontal_speed_m_s: 72},
  });
  assert.equal(q.shouldQuarantine(fastMinPlaus, fastMinPlaus.point, 0.04, now + 3500).quarantined, false);

  // Noisy low-confidence Doppler (65 m/s +/- 25 m/s) or missing sigma MUST NOT latch everFast (Carbon R2 #1).
  const noisyDop = makeHorizTrack(q, {
    origin: [-3.1, 3.2], end: [-3.11, 3.20], t0: now + 4000, t1: now + 4500,
    velocity: [0.02, 0, 0],
    dopplerKinematics: {consistent: true, horizontal_velocity_enu_km_s: [0.065, 0], horizontal_speed_sigma_m_s: 25},
  });
  assert.equal(noisyDop.clutterState.everFast, false, 'Noisy 65 +/- 25 m/s Doppler must not latch everFast');
  assert.equal(q.shouldQuarantine(noisyDop, noisyDop.point, 0.02, now + 4500).quarantined, true, 'Noisy low-confidence Doppler clutter must remain quarantined');

  const missingSigmaDop = makeHorizTrack(q, {
    origin: [-3.1, 3.2], end: [-3.11, 3.20], t0: now + 5000, t1: now + 5500,
    velocity: [0.02, 0, 0],
    dopplerKinematics: {consistent: true, horizontal_velocity_enu_km_s: [0.095, 0]},
  });
  assert.equal(missingSigmaDop.clutterState.everFast, false, 'Missing Doppler sigma must not default to 0 and latch everFast');
  assert.equal(q.shouldQuarantine(missingSigmaDop, missingSigmaDop.point, 0.02, now + 5500).quarantined, true);

  // Disabled mode never attaches state or quarantines.
  const disabled = new HorizontalClutterQuarantine(false);
  const tr = makeHorizTrack(disabled, {origin: [-3.1, 3.2], end: [-3.11, 3.20], t0: now, t1: now + 7000});
  assert.equal(tr.clutterState, undefined);
  assert.equal(disabled.recordRetiredTrack(tr, now + 9000), false);
});

test('HorizontalClutterQuarantine enforces sliding window expiry and oldest-timestamp eviction', () => {
  const q = new HorizontalClutterQuarantine({windowSec: 600, maxEpisodes: 10, episodeGapSec: 10});
  const base = 1_700_000_000_000;
  for (let i = 0; i < 25; i += 1) {
    const t = base + i * 20_000;
    const tr = makeHorizTrack(q, {origin: [i * 2.0, 0], end: [i * 2.0 + 0.05, 0], t0: t, t1: t + 7000});
    q.recordRetiredTrack(tr, t + 8000);
  }
  assert.equal(q.episodes.length, 10);
  const minRetained = Math.min(...q.episodes.map(e => e.lastTimestamp));
  assert.ok(minRetained >= base + 15 * 20_000, 'Eviction must drop oldest lastTimestamp episodes first');
  q.prune(base + 25 * 20_000 + 700_000);
  assert.equal(q.episodes.length, 0);
});

test('selectFusedTrackerSnapshot does not let quarantined-only localFused outrank qualified federated (Carbon #8)', () => {
  const localQuarantined = {
    available: true, capture_epoch_verified: true, operational_localization: false, horizontal_localization: false,
    tracks: [{id: 'F0001', state: 'FUSED_CANDIDATE', clutter_quarantined: true}],
  };
  const federated = {
    available: true, alignment_qualified: true, operational_localization: false, horizontal_localization: false,
    federation: {external_source_contributing: true},
    tracks: [],
  };
  const picked = selectFusedTrackerSnapshot({federated, localFused: localQuarantined});
  assert.equal(picked, federated, 'Quarantined-only localFused must not outrank qualified federated snapshot');
});

test('MultiIlluminatorTrackFuser quarantines recurring clutter without coast resurrection, releases on escape, and passes 3D aircraft', () => {
  const cfg = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      tracker: {initiate: {M: 3, N: 6}, delete: 2},
      multi_illuminator: {enabled: true, illuminators: FOUR_TX},
    },
  };
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  const spot = [15.0, 8.0, 0.55];
  let k = 0;
  let ts = 1_000_000;

  function stepBurst(prefix, framesCount, ptFn, velFn, epoch = 1) {
    let sawHorizActive = false;
    let sawHorizCoasting = false;
    let sawQuarantined = false;
    let saw3dActive = false;
    let lastOut = null;
    for (let i = 0; i < framesCount; i += 1) {
      k += 1;
      ts += 500;
      const pt = ptFn(i);
      const vel = velFn(i);
      const frames = FOUR_TX.map((def, idx) => {
        const obs = obsAt(def.transmitter, pt, vel);
        return mkFrame(def, k, ts, [{id: `${prefix}_${idx}`, excessKm: obs.excessKm, rangeRateKmS: obs.rangeRateKmS}], epoch);
      });
      lastOut = fuser.update(frames);
      for (const tr of (lastOut.tracks || [])) {
        if (tr.state === 'FUSED_HORIZONTAL_ACTIVE') sawHorizActive = true;
        if (tr.state === 'FUSED_HORIZONTAL_COASTING') sawHorizCoasting = true;
        if (tr.state === 'FUSED_ACTIVE') saw3dActive = true;
        if (tr.clutter_quarantined === true) sawQuarantined = true;
      }
    }
    return {sawHorizActive, sawHorizCoasting, sawQuarantined, saw3dActive, lastOut};
  }

  function stepEmpty(count, gapMs = 500, epoch = 1) {
    let sawHorizCoasting = false;
    let sawQuarantinedCoast = false;
    let lastOut = null;
    for (let i = 0; i < count; i += 1) {
      k += 1;
      ts += gapMs;
      const frames = FOUR_TX.map(def => mkFrame(def, k, ts, [], epoch));
      lastOut = fuser.update(frames);
      for (const tr of (lastOut.tracks || [])) {
        if (tr.state === 'FUSED_HORIZONTAL_COASTING') sawHorizCoasting = true;
        if (tr.clutter_quarantined === true && tr.misses > 0) sawQuarantinedCoast = true;
      }
    }
    return {sawHorizCoasting, sawQuarantinedCoast, lastOut};
  }

  // 3 distinct confined lingering horizontal-only clutter bursts (>=6s active, >=60s quiet gap).
  for (let ep = 1; ep <= 3; ep += 1) {
    const burst = stepBurst(
      `CLUT${ep}`,
      16,
      i => [spot[0] + 0.01 * Math.sin(i * 0.5), spot[1] + 0.01 * Math.cos(i * 0.5), spot[2]],
      i => [0.005 * Math.cos(i * 0.5), -0.005 * Math.sin(i * 0.5), 0],
    );
    assert.equal(burst.sawHorizActive, true, `Warmup burst ${ep} should confirm as FUSED_HORIZONTAL_ACTIVE`);
    assert.equal(burst.sawQuarantined, false);
    stepEmpty(4);
    ts += 70_000;
  }

  // 4th confined burst moves to 0.30 km with 55 m/s velocity then misses -> MUST stay quarantined on coast (Carbon #1)!
  const burst4 = stepBurst(
    'CLUT4',
    12,
    i => [spot[0] + 0.025 * i, spot[1], spot[2]], // 0 -> 0.275 km at 50 m/s (<61.73 m/s, <=0.35 km)
    () => [0.05, 0, 0],
  );
  assert.equal(burst4.sawQuarantined, true, '4th confined burst inside learned hotspot must be quarantined');
  assert.equal(burst4.sawHorizActive, false);
  assert.equal(burst4.lastOut.horizontal_localization, false);
  assert.equal(burst4.lastOut.horizontal_clutter_quarantine.suppressed_tracks, 1);

  // Two missed frames with 2.0 s gap -> dead-reckoned coast moves 0.10-0.20 km past 0.35 km, yet MUST NOT resurrect!
  const coastRes = stepEmpty(2, 2000);
  assert.equal(coastRes.sawHorizCoasting, false, 'Quarantined clutter must never resurrect as FUSED_HORIZONTAL_COASTING during coast (Carbon #1)');
  assert.equal(coastRes.sawQuarantinedCoast, true, 'Coasting quarantined track must remain clutter_quarantined');
  stepEmpty(2);
  ts += 5_000;

  // Real moving low-altitude aircraft starting INSIDE hotspot (<120 kt): quarantined while <=350m, then releases >350m!
  const moverInside = stepBurst(
    'MOV',
    10,
    i => [spot[0] + 0.045 * (i * 0.5), spot[1] - 0.020 * (i * 0.5), spot[2]], // ~49 m/s, reaches ~220 m
    () => [0.045, -0.020, 0],
  );
  assert.equal(moverInside.sawQuarantined, true, 'Slow low-altitude mover starts quarantined while still <=350m inside hotspot');
  const moverEscaped = stepBurst(
    'MOV',
    10,
    i => [spot[0] + 0.045 * ((10 + i) * 0.5), spot[1] - 0.020 * ((10 + i) * 0.5), spot[2]], // passes 350 m -> 470 m
    () => [0.045, -0.020, 0],
  );
  assert.equal(moverEscaped.sawHorizActive, true, 'Real low-altitude aircraft must release to FUSED_HORIZONTAL_ACTIVE once escaping >350 m');
  stepEmpty(4);
  ts += 5_000;

  // Real 3D aircraft overhead at the exact same (east, north) -> NEVER quarantined!
  const overhead = stepBurst(
    'AIR3D',
    7,
    i => [spot[0] + 0.12 * (i * 0.5), spot[1] - 0.06 * (i * 0.5), 6.5],
    () => [0.12, -0.06, 0],
  );
  assert.equal(overhead.saw3dActive, true);
  assert.equal(overhead.sawQuarantined, false);

  // Epoch change resets learned episodes cleanly (Carbon #6).
  stepEmpty(1, 500, 2);
  assert.equal(fuser.horizontalClutterQuarantine.episodes.length, 0, 'Capture epoch transition must clear learned episodes');

  // unavailable() clears stale suppressed_tracks without wall-clock pruning issues (Carbon #9).
  const unavail = fuser.unavailable('test-stop');
  assert.equal(unavail.horizontal_clutter_quarantine.suppressed_tracks, 0);
});
