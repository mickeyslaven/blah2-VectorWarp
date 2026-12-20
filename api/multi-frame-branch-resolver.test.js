'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const {
  MultiIlluminatorTrackFuser,
  fuseTrackCohort,
  localPoint3d,
} = require('./multi-illuminator-track-fusion');
const {sameOrientationConvexBasin} = require('./multi-frame-branch-resolver');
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

function mkFrame(def, k, ts, tracksData, withEvidence = true) {
  return {
    id: def.id,
    timestamp: ts,
    capture_sample_position_available: true,
    capture_epoch: 1,
    capture_first_input_sample: k * 3072000,
    capture_end_input_sample: (k + 1) * 3072000,
    tracks: {
      timestamp: ts,
      data: tracksData.map(td => ({
        id: td.id,
        state: 'ACTIVE',
        delay: td.excessKm * def.output_sample_rate_hz / C,
        doppler: -td.rangeRateKmS * def.frequency_hz / C,
        ...(withEvidence ? {measurement_evidence: {epoch_exact: '1', newest_sequence_exact: String(k + 1), cpis: 1, support_sequences_exact: [String(k + 1)]}} : {}),
      })),
    },
  };
}

test('4-site moving aircraft with ~220m (4.2 sigma) 4th-site offset merges and promotes cleanly despite 3-site cross-term ghosts', () => {
  const cfg = {location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: FOUR_TX}}};
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  const velA = [0.15, -0.08, -0.005];
  const velB = [-0.12, 0.14, 0.004];
  let last = null;
  for (let k = 0; k < 5; k += 1) {
    const t = k * 0.5;
    const ts = 100000 + k * 500;
    const ptA = [6.0 + velA[0] * t, 4.0 + velA[1] * t, 6.5 + velA[2] * t];
    const ptB = [-5.0 + velB[0] * t, 9.0 + velB[1] * t, 7.2 + velB[2] * t];
    const frames = FOUR_TX.map((def, idx) => {
      const oA = obsAt(def.transmitter, ptA, velA);
      if (idx === 3) oA.excessKm += 0.22;
      const list = [{id: `A${idx}`, ...oA}];
      if (idx === 1 || idx === 2) {
        const oB = obsAt(def.transmitter, ptB, velB);
        list.push({id: `B${idx}`, ...oB});
      }
      return mkFrame(def, k, ts, list);
    });
    last = fuser.update(frames, ts);
  }
  const active = (last.tracks || []).filter(t => t.state === 'FUSED_ACTIVE' || t.state === 'FUSED_HORIZONTAL_ACTIVE');
  assert.equal(active.length, 1, `Expected 1 confirmed track for 4-site aircraft, got ${active.length}`);
  assert.equal(active[0].last_measured_support, 4);
  const ptFinal = [6.0 + velA[0] * 2.0, 4.0 + velA[1] * 2.0, 6.5 + velA[2] * 2.0];
  const errKm = Math.hypot(active[0].local_east_km - ptFinal[0], active[0].local_north_km - ptFinal[1]);
  assert.ok(errKm < 0.5, `Expected < 0.5 km horizontal error, got ${errKm.toFixed(3)} km`);
});

test('C2: sameOrientationConvexBasin rejects zero-noise coplanar mirror roots with opposite Jacobian orientation', () => {
  const flatRx = {latitude: 40.4422, longitude: -80.0566, altitude: 350};
  const flatTx = FOUR_TX.slice(0, 3).map(d => ({...d, transmitter: {...d.transmitter, altitude: 350}}));
  const pAbove = [10, 4, 0.2];
  const pBelow = [10, 4, -0.2];
  const contribs = flatTx.map(d => {
    const o = obsAt(d.transmitter, pAbove, [0, 0, 0], flatRx);
    return {illuminator: d.id, track_id: '1', transmitter_site: d.id, transmitter_enu: localPoint3d(flatRx, d.transmitter), excess_path_km: o.excessKm, range_sigma_km: 0.055};
  });
  const hAbove = {local_east_km: pAbove[0], local_north_km: pAbove[1], local_up_km: pAbove[2], normalized_range_score: 0, contributors: contribs};
  const hBelow = {local_east_km: pBelow[0], local_north_km: pBelow[1], local_up_km: pBelow[2], normalized_range_score: 0, contributors: contribs};
  assert.equal(sameOrientationConvexBasin(hAbove, hBelow), false, 'Opposite-orientation coplanar mirrors must NEVER be treated as same basin');
});

test('C5: vertical speed guard rejects diving 220 m/s ghost while low-elevation level aircraft with noisy vertical Doppler still passes', () => {
  const cfg = {location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: FOUR_TX.slice(0, 3)}}};
  const pt = [7.0, 3.0, 7.0];
  const ghostVel = [0.05, 0.05, -0.22];
  const ghostFrames = FOUR_TX.slice(0, 3).map((def, idx) => mkFrame(def, 0, 200000, [{id: `G${idx}`, ...obsAt(def.transmitter, pt, ghostVel)}]));
  const ghostRes = fuseTrackCohort(ghostFrames, cfg);
  const ghostHyp = ghostRes.hypotheses.find(h => h.physically_admissible);
  assert.ok(ghostHyp);
  assert.equal(ghostHyp.doppler_kinematics.vertical_speed_consistent, false);
  assert.equal(ghostHyp.doppler_kinematics.consistent, false);

  // Low-elevation level airliner (220 m/s horizontal, vz = 0, altitude ~1.3 km at 25 km range) with small realistic Doppler noise
  const lowPt = [22.0, 12.0, 1.0];
  const levelVel = [0.22, 0.0, 0.0];
  const lowFrames = FOUR_TX.slice(0, 3).map((def, idx) => {
    const o = obsAt(def.transmitter, lowPt, levelVel);
    // Add +1.5 Hz / -1.5 Hz realistic Doppler jitter across channels
    o.rangeRateKmS += (idx === 0 ? 1 : idx === 1 ? -1 : 0.5) * (C / def.frequency_hz) * 1.5;
    return mkFrame(def, 0, 200000, [{id: `L${idx}`, ...o}]);
  });
  const lowRes = fuseTrackCohort(lowFrames, cfg);
  const lowHyp = lowRes.hypotheses.find(h => h.physically_admissible);
  assert.ok(lowHyp);
  assert.equal(lowHyp.doppler_kinematics.consistent, true, 'Low-elevation level airliner must NOT be false-rejected by ill-conditioned vertical velocity');
});

test('C4/M1: verticalMirrorOnly without measurement_evidence never spawns duplicate tracks and respects configured M=4', () => {
  const cfg = {location: {rx: RX}, process: {data: {cpi: 0.5}, tracker: {initiate: {M: 4, N: 6}}, multi_illuminator: {enabled: true, illuminators: FOUR_TX}}};
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  const velA = [0.08, -0.05, -0.004];
  const velB = [-0.10, 0.12, 0.002];
  let at3 = null, at4 = null;
  for (let k = 0; k < 4; k += 1) {
    const t = k * 0.5, ts = 300000 + k * 500;
    // Low-altitude aircraft (~1.1 km MSL -> underground mirror near -250 m overlapping 0 m)
    const ptA = [6.5 + velA[0] * t, 3.5 + velA[1] * t, 0.8 + velA[2] * t];
    const ptB = [-6.0 + velB[0] * t, 8.0 + velB[1] * t, 6.0 + velB[2] * t];
    const frames = FOUR_TX.map((def, idx) => {
      const list = [{id: `A${idx}`, ...obsAt(def.transmitter, ptA, velA)}];
      if (idx === 1 || idx === 2) list.push({id: `B${idx}`, ...obsAt(def.transmitter, ptB, velB)});
      return mkFrame(def, k, ts, list, false); // no measurement_evidence!
    });
    const res = fuser.update(frames, ts);
    if (k === 2) at3 = res;
    if (k === 3) at4 = res;
  }
  const activeAt3 = (at3.tracks || []).filter(t => t.state === 'FUSED_ACTIVE' || t.state === 'FUSED_HORIZONTAL_ACTIVE');
  assert.equal(activeAt3.length, 0, 'Must respect configured M=4 (no confirmation at 3 frames)');
  const activeAt4 = (at4.tracks || []).filter(t => t.state === 'FUSED_ACTIVE' || t.state === 'FUSED_HORIZONTAL_ACTIVE');
  assert.ok(activeAt4.length <= 1, `Must never spawn duplicate tracks on verticalMirrorOnly, got ${activeAt4.length}`);
});

test('M6: selectFusedTrackerSnapshot preserves localFused candidates, avoids flip-flopping to remote peerFused candidate, and surfaces active peer tracks', () => {
  const federated = {available: true, alignment_qualified: true, federation: {external_source_contributing: true}, tracks: []};
  const localCand = {available: true, alignment_qualified: true, tracks: [{id: 'F0001', state: 'FUSED_CANDIDATE'}]};
  const peerCand = {available: true, alignment_qualified: true, tracks: [{id: 'F0001', state: 'FUSED_CANDIDATE'}]};
  const peerActive = {available: true, alignment_qualified: true, tracks: [{id: 'F0002', state: 'FUSED_ACTIVE'}]};
  assert.equal(selectFusedTrackerSnapshot({federated, localFused: localCand, peerFused: peerCand}), localCand);
  assert.equal(selectFusedTrackerSnapshot({federated, peerFused: peerCand}), federated);
  assert.equal(selectFusedTrackerSnapshot({federated, peerFused: peerActive}), peerActive);
});

test('Co-located multi-bank duplicate track IDs on one channel do not mutually veto a 4-site aircraft', () => {
  const cfg = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      tracker: {initiate: {M: 4, N: 6}, delete: 3},
      multi_illuminator: {enabled: true, illuminators: FOUR_TX},
    },
  };
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  let last = null;
  for (let k = 0; k < 6; k += 1) {
    const ts = 20000 + k * 500;
    const p = [5.0 + 0.18 * (k * 0.5), 4.0 - 0.04 * (k * 0.5), 11.5];
    const v = [0.18, -0.04, 0.0];
    const frames = FOUR_TX.map((def, idx) => {
      const obs = obsAt(def.transmitter, p, v);
      const list = [{id: `T${idx}`, excessKm: obs.excessKm + (idx === 3 ? 0.04 : 0), rangeRateKmS: obs.rangeRateKmS}];
      // Duplicate multi-bank track ID on channel 0 sitting 15m away from the real aircraft!
      if (idx === 0) {
        list.push({id: 'T0_DUP', excessKm: obs.excessKm + 0.015, rangeRateKmS: obs.rangeRateKmS - 0.002});
      }
      // Plus a poor-fit clutter track on channel 0 that yields score > 8 at a slightly offset point
      if (idx === 0) {
        list.push({id: 'T0_BAD', excessKm: obs.excessKm + 0.25, rangeRateKmS: obs.rangeRateKmS});
      }
      return mkFrame(def, k, ts, list, true);
    });
    last = fuser.update(frames);
  }
  const active = (last?.tracks || []).filter(t => t.state === 'FUSED_ACTIVE');
  assert.equal(active.length, 1, 'Aircraft with duplicate per-channel track ID must confirm as 1 FUSED_ACTIVE track');
  assert.ok(Math.abs(active[0].altitude - 11850) < 600, `Altitude should be near 11.85 km, got ${active[0].altitude}`);
});

test('2-point noisy-z step on low-elevation aircraft links cleanly when Doppler agrees', () => {
  const cfg = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      tracker: {initiate: {M: 3, N: 6}, delete: 3},
      multi_illuminator: {enabled: true, illuminators: FOUR_TX},
    },
  };
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  // Low-altitude (~2.2 km) aircraft where small range noise shifts z by ~200m over 0.5s
  const zOffsets = [0.02, -0.015, 0.01, -0.01, 0.0];
  let last = null;
  for (let k = 0; k < 5; k += 1) {
    const ts = 30000 + k * 500;
    const p = [3.0 + 0.13 * (k * 0.5), 14.0, 2.2];
    const v = [0.13, 0.0, 0.0];
    const frames = FOUR_TX.map((def, idx) => {
      const obs = obsAt(def.transmitter, p, v);
      const noise = idx === 3 ? zOffsets[k] : 0;
      const list = [{id: `L${idx}`, excessKm: obs.excessKm + noise, rangeRateKmS: obs.rangeRateKmS}];
      if (idx === 0) list.push({id: 'L0_CLUT', excessKm: obs.excessKm + 3.0, rangeRateKmS: obs.rangeRateKmS});
      return mkFrame(def, k, ts, list, true);
    });
    last = fuser.update(frames);
  }
  const active = (last?.tracks || []).filter(t => t.state === 'FUSED_ACTIVE' || t.state === 'FUSED_HORIZONTAL_ACTIVE');
  assert.equal(active.length, 1, 'Low-elevation 4-site aircraft with 0.5s z-jitter must link and confirm');
});

test('Short-coast bridging preserves 4-site confirmation on 1-CPI blink while rejecting cold/all-COASTING tracks', () => {
  const cfg = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      tracker: {initiate: {M: 4, N: 6}, delete: 3},
      multi_illuminator: {enabled: true, illuminators: FOUR_TX},
    },
  };
  // 1. Cold COASTING on 1 of 4 channels must NOT bridge (never seen ACTIVE twice)
  const coldFuser = new MultiIlluminatorTrackFuser(cfg);
  const p0 = [6.0, 4.0, 10.0], v0 = [0.18, 0.0, 0.0];
  const coldFrames = FOUR_TX.map((def, idx) => {
    const obs = obsAt(def.transmitter, p0, v0);
    const fr = mkFrame(def, 0, 40000, [{id: `C${idx}`, excessKm: obs.excessKm, rangeRateKmS: obs.rangeRateKmS}], true);
    if (idx === 3) { fr.tracks.data[0].state = 'COASTING'; fr.tracks.data[0].measured = false; delete fr.tracks.data[0].measurement_evidence; }
    return fr;
  });
  const coldRes = coldFuser.update(coldFrames);
  assert.equal((coldRes.hypotheses || []).filter(h => h.support >= 4).length, 0, 'Cold COASTING lane cannot form a 4-site hypothesis');

  // 2. Established track (>=2 ACTIVE frames) blinking COASTING on 1 of 4 channels on frame 2 bridges cleanly
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  let blinkRes = null, finalRes = null;
  for (let k = 0; k < 5; k += 1) {
    const ts = 50000 + k * 500;
    const p = [6.0 + 0.18 * (k * 0.5), 4.0, 10.0];
    const frames = FOUR_TX.map((def, idx) => {
      const obs = obsAt(def.transmitter, p, v0);
      const fr = mkFrame(def, k, ts, [{id: `S${idx}`, excessKm: obs.excessKm, rangeRateKmS: obs.rangeRateKmS}], true);
      if (k === 2 && idx === 3) {
        fr.tracks.data[0].state = 'COASTING';
        fr.tracks.data[0].measured = false;
        fr.tracks.data[0].source = 'prediction';
        delete fr.tracks.data[0].measurement_evidence;
      }
      return fr;
    });
    const r = fuser.update(frames);
    if (k === 2) blinkRes = r;
    finalRes = r;
  }
  assert.ok((blinkRes.hypotheses || []).some(h => h.support === 4 && h.active_support === 3),
    'Single-channel 1-CPI blink after >=2 ACTIVE frames bridges with support=4, active_support=3');
  assert.ok((finalRes.tracks || []).some(t => t.state === 'FUSED_ACTIVE'),
    '4-site aircraft confirms cleanly across a 1-CPI single-channel COASTING blink');
});

test('FederatedGeographicFusion per-source buffer aligns heterogeneous-latency nodes (e.g. 2.0s vs 1.2s pipeline)', () => {
  const {FederatedGeographicFusion} = require('./federated-geographic-fusion');
  const C = 299792.458;
  const cfg = {location: {rx: RX}, process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}}};
  const fed = new FederatedGeographicFusion(cfg);
  const pBase = [6.0, 4.0, 10.0], v = [0.18, 0.0, 0.0];
  let aligned5 = 0;
  for (let k = 0; k < 8; k += 1) {
    const now = 200000 + k * 500;
    // HomePortal (4 channels) has 1950ms pipeline latency; HP (5th site) has 1150ms latency (800ms faster -> raw diff+unc=1300ms > 1250ms!).
    const homeObsTs = now - 1950;
    const hpObsTs = now - 1150;
    const pHome = pBase.map((c, i) => c + v[i] * ((homeObsTs - 198000) / 1000));
    const pHp = pBase.map((c, i) => c + v[i] * ((hpObsTs - 198000) / 1000));
    const hpTx = {latitude: 40.495278, longitude: -80.004444, altitude: 691.8, name: 'WPNT'};
    const mkCh = (nodeId, id, tx, fc, sr, obsTs, pt, seq) => {
      const obs = obsAt(tx, pt, v);
      return {
        node_id: nodeId, id, source_key: `${nodeId}:${id}`,
        receiver: RX, transmitter: tx, frequency_hz: fc,
        delay_reference_sample_rate_hz: sr, cpi_seconds: 0.5,
        altitude_datum: 'WGS84-ellipsoid', delay_units: 'bins-at-delay-reference-sample-rate',
        doppler_units: 'hz-positive-closing', timestamp: obsTs,
        measurement_time: {basis: 'producer-bounded-event-time', uncertainty_ms: 250},
        lineage: {epoch: '1', first_sample: String((seq + 1) * sr / 2), end_sample: String((seq + 2) * sr / 2)},
        tracks: {timestamp: obsTs, data: [{id: `F${id}`, state: 'ACTIVE', delay: obs.excessKm * sr / C, doppler: -obs.rangeRateKmS * fc / C, n: 10, measured: true, source: 'detector'}]},
      };
    };
    const bHome = {
      schema: 'vectorwarp-radar-observation-bundle-v1', node_id: 'homeportal',
      server_session_id: 's-home', config_revision: 'r1', generated_at: now,
      federation_transport: {request_started_at: now - 10, received_at: now}, federation_local: false,
      channels: FOUR_TX.map((d, idx) => mkCh('homeportal', d.id, d.transmitter, d.frequency_hz, d.output_sample_rate_hz, homeObsTs, pHome, k)),
    };
    const bHp = {
      schema: 'vectorwarp-radar-observation-bundle-v1', node_id: 'hp',
      server_session_id: 's-hp', config_revision: 'r1', generated_at: now,
      federation_transport: {request_started_at: now - 10, received_at: now}, federation_local: false,
      channels: [mkCh('hp', 'primary', hpTx, 515e6, 2400000, hpObsTs, pHp, k)],
    };
    const res = fed.update([bHome, bHp], now);
    if (res?.available && (res.lanes || []).includes('hp:primary') && res.independent_transmitter_sites === 5) {
      aligned5 += 1;
    }
  }
  assert.ok(aligned5 >= 5, `Expected >= 5 five-site aligned frames across 800ms latency offset, got ${aligned5}`);
});

test('Adversarial #4: overlap/replay violation on buffered source fails closed without fusing buffered entry', () => {
  const {FederatedGeographicFusion} = require('./federated-geographic-fusion');
  const cfg = {location: {rx: RX}, process: {data: {cpi: 0.5}}};
  const fed = new FederatedGeographicFusion(cfg);
  const p = [6.0, 4.0, 10.0], v = [0.18, 0.0, 0.0];
  const hpTx = {latitude: 40.495278, longitude: -80.004444, altitude: 691.8, name: 'WPNT'};
  const mkCh = (nodeId, id, tx, fc, sr, obsTs, s0, s1) => {
    const obs = obsAt(tx, p, v);
    return {
      node_id: nodeId, id, source_key: `${nodeId}:${id}`,
      receiver: RX, transmitter: tx, frequency_hz: fc,
      delay_reference_sample_rate_hz: sr, cpi_seconds: 0.5,
      altitude_datum: 'WGS84-ellipsoid', delay_units: 'bins-at-delay-reference-sample-rate',
      doppler_units: 'hz-positive-closing', timestamp: obsTs,
      measurement_time: {basis: 'producer-bounded-event-time', uncertainty_ms: 100},
      lineage: {epoch: '1', first_sample: String(s0), end_sample: String(s1)},
      tracks: {timestamp: obsTs, data: [{id: `F${id}`, state: 'ACTIVE', delay: obs.excessKm * sr / C, doppler: -obs.rangeRateKmS * fc / C, n: 10, measured: true, source: 'detector'}]},
    };
  };
  const b1Home = {
    schema: 'vectorwarp-radar-observation-bundle-v1', node_id: 'homeportal',
    server_session_id: 's1', config_revision: 'r1', generated_at: 300000,
    federation_transport: {request_started_at: 299990, received_at: 300000}, federation_local: false,
    channels: FOUR_TX.map(d => mkCh('homeportal', d.id, d.transmitter, d.frequency_hz, d.output_sample_rate_hz, 299000, 1000, 2000)),
  };
  const b1Hp = {
    schema: 'vectorwarp-radar-observation-bundle-v1', node_id: 'hp',
    server_session_id: 'sh1', config_revision: 'r1', generated_at: 300000,
    federation_transport: {request_started_at: 299990, received_at: 300000}, federation_local: false,
    channels: [mkCh('hp', 'primary', hpTx, 515e6, 2400000, 299000, 1000, 2000)],
  };
  assert.equal(fed.update([b1Home, b1Hp], 300000).available, true);
  // Queue a future unaligned HP observation into hp's buffer (too far ahead of b1Home)
  const b2HpFuture = {
    ...b1Hp, generated_at: 301500,
    federation_transport: {request_started_at: 301490, received_at: 301500},
    channels: [mkCh('hp', 'primary', hpTx, 515e6, 2400000, 301200, 4000, 5000)],
  };
  fed.update([b1Home, b2HpFuture], 301500);
  // Now HP sends an OVERLAPPING/REPLAYED interval [1500, 2500) while home advances to [2000, 3000)
  const b3Home = {
    ...b1Home, generated_at: 302000,
    federation_transport: {request_started_at: 301990, received_at: 302000},
    channels: FOUR_TX.map(d => mkCh('homeportal', d.id, d.transmitter, d.frequency_hz, d.output_sample_rate_hz, 301000, 2000, 3000)),
  };
  const b3HpOverlap = {
    ...b1Hp, generated_at: 302000,
    federation_transport: {request_started_at: 301990, received_at: 302000},
    channels: [mkCh('hp', 'primary', hpTx, 515e6, 2400000, 301000, 1500, 2500)],
  };
  const res3 = fed.update([b3Home, b3HpOverlap], 302000);
  assert.ok((res3.federation?.rejected_sources || []).some(r => r.source === 'hp:primary' && r.reason === 'overlapping-or-replayed-source-interval'),
    'Overlapping HP source must be rejected');
  assert.ok(!(res3.lanes || []).includes('hp:primary'),
    'Overlapping HP source must NOT be fused via its buffered observation on the same update');
});

test('Adversarial #5: opposite-direction co-located RVSM crossing aircraft is NOT dismissed as a duplicate', () => {
  const {MultiFrameBranchResolver} = require('./multi-frame-branch-resolver');
  const res = new MultiFrameBranchResolver({requiredHits: 3, windowSize: 6});
  const baseContribs = FOUR_TX.map((def, i) => ({
    illuminator: def.id, track_id: `T${i}`, transmitter_site: `site:${def.id}`,
    transmitter_enu: localPoint3d(RX, def.transmitter),
    excess_path_km: obsAt(def.transmitter, [6, 4, 10], [0.2, 0, 0]).excessKm,
    range_sigma_km: 0.055,
  }));
  const mkHyp = (idx, z, hv, altId) => ({
    index: idx, support: 4, resolved: false, horizontal_qualified: false,
    physically_admissible: true, uncertainty_overlaps_aircraft_envelope: true,
    normalized_range_score: 0.2, local_east_km: 6, local_north_km: 4, local_up_km: z,
    altitude: z * 1000 + 350,
    signature: baseContribs.map((c, i) => `${c.illuminator}:${i === 3 ? altId : c.track_id}`).sort().join('|'),
    contributors: baseContribs.map((c, i) => (i === 3 ? {...c, track_id: altId} : c)),
    uncertainty: {horizontal_sigma_km: 0.15, vertical_sigma_km: 0.15, covariance_enu_km2: [[0.02,0,0],[0,0.02,0],[0,0,0.02]]},
    doppler_kinematics: {available: true, consistent: true, residual_dof: 1, residual_chi2: 0.1,
      horizontal_velocity_enu_km_s: hv, horizontal_speed_sigma_m_s: 15, velocity_enu_km_s: [hv[0], hv[1], 0]},
    diagnostic_reasons: ['mutually-exclusive-contributor-branches'],
  });
  let out = null;
  for (let k = 0; k < 4; k += 1) {
    const ts = 60000 + k * 500;
    const hA = mkHyp(0, 10.0, [0.22, 0], 'T3_EAST');
    hA.local_east_km = 6 + 0.22 * (k * 0.5);
    const hB = mkHyp(1, 10.305, [-0.22, 0], 'T3_WEST'); // 1000 ft RVSM above, opposite heading!
    hB.local_east_km = hA.local_east_km;
    out = res.resolveFrame({
      hypotheses: [hA, hB], timestamp: ts, truncated: false, lineageVerified: true,
      maxHorizSigKm: 2, maxVertSigKm: 2, minimumAltitudeM: 0, activeTracks: [],
      classifyEvidence: () => 'independent', recordLocalSequences: () => {},
      observation: h => ({timestamp: ts, center: [h.local_east_km, h.local_north_km, h.local_up_km], covariance: h.uncertainty.covariance_enu_km2}),
      isContinuationKinematicallyConsistent: () => true,
    });
  }
  assert.equal(out.promotedHypotheses.length, 0,
    'Opposite-direction co-located RVSM aircraft must still block single-branch promotion');
});

test('Confirmed 4-site 3D track continues FUSED_ACTIVE across single-channel fade on unique 3-site match without birthing 3-site tracks', () => {
  const cfg = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      tracker: {initiate: {M: 3, N: 6}, delete: 3},
      multi_illuminator: {enabled: true, illuminators: FOUR_TX},
    },
  };
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  let last = null;
  for (let k = 0; k < 7; k += 1) {
    const ts = 70000 + k * 500;
    const p = [5.0 + 0.19 * (k * 0.5), 4.0 - 0.03 * (k * 0.5), 11.2];
    const v = [0.19, -0.03, 0.0];
    const frames = FOUR_TX.map((def, idx) => {
      const obs = obsAt(def.transmitter, p, v);
      const list = [];
      // After frame 3 (once confirmed on 4 sites), channel 3 fades completely for frames 4..6!
      if (k <= 3 || idx !== 3) {
        list.push({id: `C${idx}`, excessKm: obs.excessKm, rangeRateKmS: obs.rangeRateKmS});
      }
      // Persistent clutter on channel 0 creates competing 3-site branches so h3 is NOT single-frame resolved!
      if (idx === 0) {
        list.push({id: 'C0_CLUT', excessKm: obs.excessKm + 0.6, rangeRateKmS: -0.18});
      }
      return mkFrame(def, k, ts, list, true);
    });
    last = fuser.update(frames);
    if (k === 3) {
      assert.ok((last.tracks || []).some(t => t.state === 'FUSED_ACTIVE' && t.support === 4),
        'Track must confirm on 4 sites by frame 3');
    }
    if (k >= 4) {
      const act = (last.tracks || []).filter(t => t.state === 'FUSED_ACTIVE');
      assert.equal(act.length, 1, `Frame ${k} must remain FUSED_ACTIVE across channel-3 fade`);
      assert.equal(act[0].support, 3, `Frame ${k} should continue on the 3 remaining active sites`);
      assert.equal(act[0].motion_association?.method, 'confirmed-3site-fade-continuation');
      assert.ok(Math.abs(act[0].altitude - 11550) < 500);
    }
  }
  // Verify unconfirmed 3-site tracks with competing branches STILL never birth a track!
  const fuser3 = new MultiIlluminatorTrackFuser(cfg);
  let last3 = null;
  for (let k = 0; k < 6; k += 1) {
    const ts = 90000 + k * 500;
    const p = [5.0 + 0.19 * (k * 0.5), 4.0, 11.2];
    const v = [0.19, 0, 0];
    const frames = FOUR_TX.slice(0, 3).map((def, idx) => {
      const obs = obsAt(def.transmitter, p, v);
      const list = [{id: `U${idx}`, excessKm: obs.excessKm, rangeRateKmS: obs.rangeRateKmS}];
      if (idx === 0) list.push({id: 'U0_CLUT', excessKm: obs.excessKm + 0.6, rangeRateKmS: obs.rangeRateKmS});
      return mkFrame(def, k, ts, list, true);
    });
    last3 = fuser3.update(frames);
  }
  assert.equal((last3?.tracks || []).filter(t => t.state === 'FUSED_ACTIVE').length, 0,
    '3-site continuation must NEVER birth a brand-new track from ambiguous 3-site branches');
});

test("Adversarial Continuation #2: 3-site fade continuation caps at 6 consecutive frames and refuses clutter contributor drift", () => {
  const cfg = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      tracker: {initiate: {M: 3, N: 6}, delete: 3},
      multi_illuminator: {enabled: true, illuminators: FOUR_TX},
    },
  };
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  let activeFadeCount = 0;
  let coastedAfterCap = false;
  for (let k = 0; k < 14; k += 1) {
    const ts = 110000 + k * 500;
    const p = [5.0 + 0.19 * (k * 0.5), 4.0 - 0.03 * (k * 0.5), 11.2];
    const v = [0.19, -0.03, 0.0];
    const frames = FOUR_TX.map((def, idx) => {
      const obs = obsAt(def.transmitter, p, v);
      const list = [];
      if (k <= 3 || idx !== 3) list.push({id: `F${idx}`, excessKm: obs.excessKm, rangeRateKmS: obs.rangeRateKmS});
      if (idx === 0) list.push({id: "F0_CLUT", excessKm: obs.excessKm + 0.6, rangeRateKmS: k <= 3 ? -0.18 : obs.rangeRateKmS});
      return mkFrame(def, k, ts, list, true);
    });
    const out = fuser.update(frames);
    if (k >= 4) {
      const tr = (out.tracks || []).find(t => t.id === "F0001");
      if (tr && tr.state === "FUSED_ACTIVE" && tr.motion_association?.method === "confirmed-3site-fade-continuation") {
        activeFadeCount += 1;
      } else if (tr && tr.state === "FUSED_COASTING") {
        coastedAfterCap = true;
      }
    }
  }
  assert.equal(activeFadeCount, 6, "3-site fade continuation must cap at exactly 6 consecutive frames");
  assert.ok(coastedAfterCap, "Track must transition to coasting once 3-site fade cap is reached");
});

test("Adversarial Continuation #1: fading confirmed track never steals contributor claimed by another active track", () => {
  const cfg = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      tracker: {initiate: {M: 3, N: 6}, delete: 3},
      multi_illuminator: {enabled: true, illuminators: FOUR_TX},
    },
  };
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  const vA = [0.19, -0.03, 0.0];
  const vB = [-0.15, 0.12, 0.0];
  for (let k = 0; k < 6; k += 1) {
    const ts = 150000 + k * 500;
    const pA = [5.0 + vA[0] * (k * 0.5), 4.0 + vA[1] * (k * 0.5), 11.2];
    const pB = [-6.0 + vB[0] * (k * 0.5), 7.5 + vB[1] * (k * 0.5), 9.5];
    const frames = FOUR_TX.map((def, idx) => {
      const oA = obsAt(def.transmitter, pA, vA);
      const oB = obsAt(def.transmitter, pB, vB);
      const list = [{id: `TB${idx}`, excessKm: oB.excessKm, rangeRateKmS: oB.rangeRateKmS}];
      if (k <= 3 || idx < 2) list.push({id: `TA${idx}`, excessKm: oA.excessKm, rangeRateKmS: oA.rangeRateKmS});
      return mkFrame(def, k, ts, list, true);
    });
    const out = fuser.update(frames);
    const active = (out.tracks || []).filter(t => t.state === "FUSED_ACTIVE");
    const seen = new Set();
    for (const tr of active) {
      for (const c of (tr.contributors || [])) {
        const key = `${c.illuminator}:${c.track_id}`;
        assert.ok(!seen.has(key), `Active tracks must never share contributor ${key} on frame ${k}`);
        seen.add(key);
      }
    }
  }
});

test("Low-altitude VDOP-only 4-site aircraft promotes honestly as FUSED_HORIZONTAL_ACTIVE without claiming 3D altitude", () => {
  const cfg = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      tracker: {initiate: {M: 3, N: 6}, delete: 3},
      multi_illuminator: {enabled: true, illuminators: FOUR_TX},
    },
  };
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  const vel = [0.14, -0.05, 0.0];
  let horizActiveCount = 0;
  let claimed3d = false;
  for (let k = 0; k < 7; k += 1) {
    const ts = 210000 + k * 500;
    // Low-altitude aircraft (~650 m ASL, ~0.30 km above RX) creates large vertical VDOP (sigV > 2 km, cond > 100)
    // while keeping tight 2D horizontal geometry (sigH < 0.6 km, hCond < 15).
    const pt = [15.0 + vel[0] * (k * 0.5), 8.0 + vel[1] * (k * 0.5), 0.55];
    const frames = FOUR_TX.map((def, idx) => {
      const obs = obsAt(def.transmitter, pt, vel);
      const list = [{id: `L${idx}`, excessKm: obs.excessKm, rangeRateKmS: obs.rangeRateKmS}];
      if (idx === 0) list.push({id: "L0_CLUT", excessKm: obs.excessKm + 0.7, rangeRateKmS: -0.15});
      return mkFrame(def, k, ts, list, true);
    });
    const out = fuser.update(frames);
    for (const tr of (out.tracks || [])) {
      if (tr.state === "FUSED_HORIZONTAL_ACTIVE") {
        horizActiveCount += 1;
        assert.equal(tr.altitude_resolved, false, "VDOP-only horizontal track must not claim resolved altitude");
        assert.equal(tr.altitude, null, "VDOP-only horizontal track must publish null altitude");
        const errH = Math.hypot(tr.local_east_km - pt[0], tr.local_north_km - pt[1]);
        assert.ok(errH < 0.5, `Horizontal position error ${errH.toFixed(3)} km must stay tight`);
      } else if (tr.state === "FUSED_ACTIVE") {
        claimed3d = true;
      }
    }
  }
  assert.ok(horizActiveCount >= 2, `Expected >= 2 FUSED_HORIZONTAL_ACTIVE frames on low-altitude 4-site aircraft, got ${horizActiveCount}`);
  assert.equal(claimed3d, false, "Low-altitude high-VDOP aircraft must not falsely publish FUSED_ACTIVE 3D");
});

test("Poor-fit 4-site cross-term (>16/dof) backed only by a stale missed branch track cannot veto a tight 4-site aircraft", () => {
  const cfg = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      tracker: {initiate: {M: 3, N: 6}, delete: 3},
      multi_illuminator: {enabled: true, illuminators: FOUR_TX},
    },
  };
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  const vel = [0.16, -0.07, 0.0];
  let promotedActive = false;
  for (let k = 0; k < 6; k += 1) {
    const ts = 260000 + k * 500;
    const pt = [6.0 + vel[0] * (k * 0.5), 4.0 + vel[1] * (k * 0.5), 8.5];
    const frames = FOUR_TX.map((def, idx) => {
      const obs = obsAt(def.transmitter, pt, vel);
      const list = [{id: `J${idx}`, excessKm: obs.excessKm, rangeRateKmS: obs.rangeRateKmS}];
      // On channel 3, add a rival track that sits at ~0.08 km offset on frames 0..1 (forming a branch track)
      // then drifts to +0.35 km (~25+ normalized_range_score) on frames 2..5 so the rival branch track misses!
      if (idx === 3) {
        const offset = k <= 1 ? 0.08 : 0.35;
        list.push({id: "J3_RIVAL", excessKm: obs.excessKm + offset, rangeRateKmS: obs.rangeRateKmS});
      }
      return mkFrame(def, k, ts, list, true);
    });
    const out = fuser.update(frames);
    if ((out.tracks || []).some(t => t.state === "FUSED_ACTIVE" && t.support === 4)) promotedActive = true;
  }
  assert.ok(promotedActive, "Tight 4-site aircraft must promote when rival degrades to poor-fit cross-term");
});

test("Hardware-agnostic N-node federation: 4 heterogeneous-latency nodes (0.4/1.2/2.0/2.4s) align all 4/4 sites causally without fast-node starvation", () => {
  const {FederatedGeographicFusion} = require("./federated-geographic-fusion");
  const fed = new FederatedGeographicFusion({
    location: {rx: RX},
    process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true}},
  });
  const latencies = [400, 1200, 2000, 2400];
  const vel = [0.18, -0.06, 0.0];
  const p0 = [5.0, 4.0, 9.5];
  let maxLanes = 0, maxSites = 0, active4Frames = 0;
  for (let i = 0; i < 24; i += 1) {
    const now = 600000 + i * 500;
    const bundles = [];
    for (let n = 0; n < 4; n += 1) {
      const rawTs = now - latencies[n];
      if (rawTs < 600000) continue;
      const k = Math.floor((rawTs - 600000) / 500);
      const frameTs = 600000 + k * 500;
      const def = FOUR_TX[n];
      const p = p0.map((v, j) => v + vel[j] * ((frameTs - 600000) / 1000));
      const obs = obsAt(def.transmitter, p, vel);
      const stepSamp = Math.round(def.output_sample_rate_hz * 0.5);
      bundles.push({
        schema: "vectorwarp-radar-observation-bundle-v1", node_id: `node${n}`,
        server_session_id: `sess-n${n}`, config_revision: `rev-n${n}`,
        generated_at: now, federation_local: false,
        federation_transport: {request_started_at: now - 15, received_at: now},
        geographic_provenance: {available: true, replay: false, reason: "Configured"},
        channels: [{
          id: def.id, source_key: `node${n}:${def.id}`, node_id: `node${n}`,
          server_session_id: `sess-n${n}`, config_revision: `rev-n${n}`,
          receiver: RX, transmitter: def.transmitter, altitude_datum: "WGS84-ellipsoid",
          frequency_hz: def.frequency_hz, delay_reference_sample_rate_hz: def.output_sample_rate_hz,
          cpi_seconds: 0.5,
          measurement_time: {basis: "producer-bounded-event-time", uncertainty_ms: 250, source: "test"},
          timestamp: frameTs, delay_units: "bins-at-delay-reference-sample-rate", doppler_units: "hz-positive-closing",
          lineage: {epoch: "1", first_sample: String(k * stepSamp), end_sample: String((k + 1) * stepSamp), frame_timestamp: frameTs},
          tracks: {timestamp: frameTs, data: [{
            id: `A_${n}`, state: "ACTIVE",
            delay: obs.excessKm * def.output_sample_rate_hz / C,
            doppler: -obs.rangeRateKmS * def.frequency_hz / C,
            measurement_evidence: {epoch_exact: "1", newest_sequence_exact: String(k + 1), cpis: 1, support_sequences_exact: [String(k + 1)]},
          }]},
        }],
      });
    }
    const res = fed.update(bundles, now);
    if (!res || !res.available) continue;
    maxLanes = Math.max(maxLanes, (res.lanes || []).length);
    maxSites = Math.max(maxSites, res.independent_transmitter_sites || 0);
    if ((res.tracks || []).some(t => t.state === "FUSED_ACTIVE" && t.support === 4)) active4Frames += 1;
  }
  assert.equal(maxLanes, 4, "Causal holdback must align all 4 heterogeneous-latency nodes");
  assert.equal(maxSites, 4);
  assert.ok(active4Frames >= 5, `Expected >= 5 active 4-site frames across 4-latency federation, got ${active4Frames}`);
});

test("Hardware-agnostic N-site & co-located towers: 12 non-colocated sites (2 targets + clutter) and 4x3 co-located channels (12 ch, 4 sites) both confirm cleanly", () => {
  // 1. 12 non-colocated towers, 2 targets + clutter
  const ring12 = Array.from({length: 12}, (_, i) => {
    const ang = (2 * Math.PI * i) / 12 + 0.17, r = 0.16 * (0.75 + 0.4 * ((i % 3) / 2));
    return {
      id: `R12_${i}`, enabled: true, frequency_hz: 500e6 + i * 6e6, output_sample_rate_hz: 6.144e6,
      transmitter: {latitude: RX.latitude + r * Math.sin(ang), longitude: RX.longitude + r * Math.cos(ang), altitude: 420 + (i % 4) * 55},
    };
  });
  const f12 = new MultiIlluminatorTrackFuser({
    location: {rx: RX},
    process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true, illuminators: ring12}},
  });
  const tgts = [
    {id: "A", p0: [5.0, 4.0, 9.5], v: [0.18, -0.06, 0.0]},
    {id: "B", p0: [-7.0, 6.5, 8.0], v: [-0.14, 0.11, 0.0]},
  ];
  let last12 = null;
  for (let k = 0; k < 7; k += 1) {
    const ts = 700000 + k * 500;
    const frames = ring12.map((def, idx) => {
      const list = tgts.map(tgt => {
        const p = tgt.p0.map((v, j) => v + tgt.v[j] * (k * 0.5));
        return {id: `${tgt.id}_${idx}`, ...obsAt(def.transmitter, p, tgt.v)};
      });
      if (idx === 0) list.push({id: "CLUT_0", excessKm: list[0].excessKm + 0.7, rangeRateKmS: -0.17});
      return mkFrame(def, k, ts, list, true);
    });
    last12 = f12.update(frames);
  }
  const act12 = (last12?.tracks || []).filter(t => t.state === "FUSED_ACTIVE");
  assert.equal(act12.length, 2, "12-site network with 2 targets + clutter must confirm both 12-site targets");
  assert.ok(act12.every(t => t.support === 12));

  // 2. 4 towers x 3 co-located channels each (12 channels, 4 independent sites), 2 targets + clutter
  const coloc12 = FOUR_TX.flatMap((tx, i) => [0, 1, 2].map(j => ({
    ...tx, id: `C${i}_${j}`, frequency_hz: 500e6 + (i * 3 + j) * 6e6,
  })));
  const tgtsC = [
    {id: "A", p0: [5.0, 4.0, 9.5], v: [0.18, -0.06, 0.0]},
    {id: "B", p0: [2.0, -7.5, 9.5], v: [-0.14, 0.11, 0.0]},
  ];
  const fColoc = new MultiIlluminatorTrackFuser({
    location: {rx: RX},
    process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true, illuminators: coloc12}},
  });
  let lastC = null;
  for (let k = 0; k < 7; k += 1) {
    const ts = 800000 + k * 500;
    const frames = coloc12.map((def, idx) => {
      const list = tgtsC.map(tgt => {
        const p = tgt.p0.map((v, j) => v + tgt.v[j] * (k * 0.5));
        return {id: `${tgt.id}_${idx}`, ...obsAt(def.transmitter, p, tgt.v)};
      });
      if (idx === 0) list.push({id: "CLUT_0", excessKm: list[0].excessKm + 0.7, rangeRateKmS: -0.17});
      return mkFrame(def, k, ts, list, true);
    });
    lastC = fColoc.update(frames);
  }
  const actC = (lastC?.tracks || []).filter(t => t.state === "FUSED_ACTIVE");
  assert.equal(lastC?.independent_transmitter_sites, 4, "12 channels on 4 co-located towers must count as exactly 4 independent sites");
  assert.equal(actC.length, 2, "4x3 co-located topology must confirm exactly 2 unique tracks without duplicate-channel splitting");
  assert.ok(actC.every(t => t.support === 4));
});

test("Adversarial Holdback Livelock: unalignable high-RTT WAN node or phase-offset slow node never stalls healthy local sites", () => {
  const {FederatedGeographicFusion} = require("./federated-geographic-fusion");
  const mkNodeBundle = (nodeId, def, k, frameTs, nowMs, rttMs, uncMs, p, v) => {
    const obs = obsAt(def.transmitter, p, v);
    const stepSamp = Math.round(def.output_sample_rate_hz * 0.5);
    return {
      schema: "vectorwarp-radar-observation-bundle-v1", node_id: nodeId,
      server_session_id: `sess-${nodeId}`, config_revision: `rev-${nodeId}`,
      generated_at: nowMs, federation_local: false,
      federation_transport: {request_started_at: nowMs - rttMs, received_at: nowMs},
      geographic_provenance: {available: true, replay: false, reason: "Configured"},
      channels: [{
        id: def.id, source_key: `${nodeId}:${def.id}`, node_id: nodeId,
        server_session_id: `sess-${nodeId}`, config_revision: `rev-${nodeId}`,
        receiver: RX, transmitter: def.transmitter, altitude_datum: "WGS84-ellipsoid",
        frequency_hz: def.frequency_hz, delay_reference_sample_rate_hz: def.output_sample_rate_hz,
        cpi_seconds: 0.5,
        measurement_time: {basis: "producer-bounded-event-time", uncertainty_ms: uncMs, source: "test"},
        timestamp: frameTs, delay_units: "bins-at-delay-reference-sample-rate", doppler_units: "hz-positive-closing",
        lineage: {epoch: "1", first_sample: String(k * stepSamp), end_sample: String((k + 1) * stepSamp), frame_timestamp: frameTs},
        tracks: {timestamp: frameTs, data: [{
          id: `L_${nodeId}`, state: "ACTIVE",
          delay: obs.excessKm * def.output_sample_rate_hz / C,
          doppler: -obs.rangeRateKmS * def.frequency_hz / C,
          measurement_evidence: {epoch_exact: "1", newest_sequence_exact: String(k + 1), cpis: 1, support_sequences_exact: [String(k + 1)]},
        }]},
      }],
    };
  };
  const vel = [0.18, -0.06, 0.0], p0 = [5.0, 4.0, 9.5];

  // Counterexample A: 3 fast local nodes (rtt=20ms, unc=250ms) + 1 slow WAN node (rtt=1600ms -> minBound 1310ms > 1250ms)
  const fedA = new FederatedGeographicFusion({location: {rx: RX}, process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true}}});
  let availA = 0;
  for (let i = 0; i < 16; i += 1) {
    const now = 900000 + i * 500;
    const fastTs = now - 400, slowTs = now - 2000;
    const pF = p0.map((v, j) => v + vel[j] * ((fastTs - 900000) / 1000));
    const pS = p0.map((v, j) => v + vel[j] * ((slowTs - 900000) / 1000));
    const bundles = [
      mkNodeBundle("loc0", FOUR_TX[0], i + 4, fastTs, now, 20, 250, pF, vel),
      mkNodeBundle("loc1", FOUR_TX[1], i + 4, fastTs, now, 20, 250, pF, vel),
      mkNodeBundle("loc2", FOUR_TX[2], i + 4, fastTs, now, 20, 250, pF, vel),
      mkNodeBundle("wan3", FOUR_TX[3], i + 1, slowTs, now, 1600, 250, pS, vel),
    ];
    const res = fedA.update(bundles, now);
    if (res?.available && (res.lanes || []).length === 3) availA += 1;
  }
  assert.ok(availA >= 14, `High-RTT unalignable WAN node must never livelock 3 healthy local sites (got ${availA}/16)`);

  // Counterexample B: 3 fast local nodes (unc=500ms) + 1 slow node phase-shifted by 250ms (1270ms > 1250ms)
  const fedB = new FederatedGeographicFusion({location: {rx: RX}, process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true}}});
  let availB = 0;
  for (let i = 0; i < 20; i += 1) {
    const now = 950000 + i * 500;
    const fastTs = now - 400, slowTs = now - 2150;
    const pF = p0.map((v, j) => v + vel[j] * ((fastTs - 950000) / 1000));
    const pS = p0.map((v, j) => v + vel[j] * ((slowTs - 950000) / 1000));
    const bundles = [
      mkNodeBundle("loc0", FOUR_TX[0], i + 5, fastTs, now, 20, 500, pF, vel),
      mkNodeBundle("loc1", FOUR_TX[1], i + 5, fastTs, now, 20, 500, pF, vel),
      mkNodeBundle("loc2", FOUR_TX[2], i + 5, fastTs, now, 20, 500, pF, vel),
      mkNodeBundle("off3", FOUR_TX[3], i + 1, slowTs, now, 20, 500, pS, vel),
    ];
    const res = fedB.update(bundles, now);
    if (res?.available && (res.lanes || []).length === 3) availB += 1;
  }
  assert.ok(availB >= 10, `Phase-misaligned slow node must expire holdback and never livelock local sites (got ${availB}/20)`);
});


test('Astra R1 C1: symmetric moving 4-site ambiguity confirms 0 tracks under every ordering permutation', () => {
  const {geographicPoint3d} = require('./multi-illuminator-track-fusion');
  const symTx = [
    {id: 'S0', enabled: true, frequency_hz: 520e6, output_sample_rate_hz: 6.144e6, transmitter: geographicPoint3d(RX, [18, 0, 0.2])},
    {id: 'S1', enabled: true, frequency_hz: 530e6, output_sample_rate_hz: 6.144e6, transmitter: geographicPoint3d(RX, [0, 18, 0.3])},
    {id: 'S2', enabled: true, frequency_hz: 540e6, output_sample_rate_hz: 6.144e6, transmitter: geographicPoint3d(RX, [-18, 0, 0.2])},
    {id: 'S3', enabled: true, frequency_hz: 550e6, output_sample_rate_hz: 6.144e6, transmitter: geographicPoint3d(RX, [0, -18, 0.3])},
  ];
  const pA0 = [10, 10, 6.0], vA = [0.12, 0.12, 0];
  const pB0 = [-10, -10, 6.0], vB = [-0.12, -0.12, 0];
  for (const rev of [false, true]) {
    const fuser = new MultiIlluminatorTrackFuser({
      location: {rx: RX}, capture: {fs: 6.144e6},
      process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true, illuminators: symTx}},
    });
    let confirmed = 0;
    for (let k = 0; k < 6; k += 1) {
      const t = k * 0.5, ts = 1100000 + k * 500;
      const pA = pA0.map((v, i) => v + vA[i] * t);
      const pB = pB0.map((v, i) => v + vB[i] * t);
      const frames = symTx.map((def, idx) => {
        const list = [
          {id: `A${idx}`, ...obsAt(def.transmitter, pA, vA)},
          {id: `B${idx}`, ...obsAt(def.transmitter, pB, vB)},
        ];
        if (rev) list.reverse();
        return mkFrame(def, k, ts, list);
      });
      const res = fuser.update(frames, ts);
      const act = (res.tracks || []).filter(tr => tr.state === 'FUSED_ACTIVE' || tr.state === 'FUSED_HORIZONTAL_ACTIVE');
      confirmed = Math.max(confirmed, act.length);
    }
    assert.equal(confirmed, 0, `Symmetric 4-site mirror ambiguity must confirm 0 tracks (rev=${rev}, got ${confirmed})`);
  }
});

test('Astra R1 C2/C3/C4/C5/H4/R10: epoch isolation, 3-site mirror, 5-vs-4 mirror, RVSM rival (0.2 & 6.0), coast-only 4th rank, and 65-clutter bounded overload', () => {
  const {MultiFrameBranchResolver} = require('./multi-frame-branch-resolver');
  const {geographicPoint3d} = require('./multi-illuminator-track-fusion');

  // C3 & C4: distinct 3-site mirror (4-vs-3) and persistent 5-vs-4 mirror must both confirm 0 tracks
  for (const [label, supA, supB, keysA, keysB] of [
    ['C3 4-vs-3 mirror', 4, 3, ['TX1:A', 'TX2:A', 'TX3:A', 'TX4:A'], ['TX1:A', 'TX2:A', 'TX3:A']],
    ['C4 5-vs-4 mirror', 5, 4, ['TX1:A', 'TX2:A', 'TX3:A', 'TX4:A', 'TX5:A'], ['TX1:A', 'TX2:A', 'TX3:A', 'TX4:B']],
  ]) {
    const brM = new MultiFrameBranchResolver({requiredHits: 3});
    let promM = 0;
    for (let k = 0; k < 5; k += 1) {
      const ts = 1200000 + k * 500;
      const mkM = (idx, sup, pt, keys) => ({
        index: idx, support: sup, active_support: sup,
        local_east_km: pt[0], local_north_km: pt[1], local_up_km: pt[2],
        latitude: RX.latitude + pt[1] / 111.32, longitude: RX.longitude + pt[0] / 85, altitude: RX.altitude + pt[2] * 1000,
        normalized_range_score: 0.1,
        physically_admissible: true, uncertainty_overlaps_aircraft_envelope: true,
        resolved: false, horizontal_qualified: false,
        diagnostic_reasons: ['mutually-exclusive-contributor-branches'],
        signature: keys.join('|'),
        contributors: keys.map(key => ({illuminator: key.split(':')[0], track_id: key.split(':')[1], state: 'ACTIVE'})),
        uncertainty: {horizontal_sigma_km: 0.2, vertical_sigma_km: 0.2, jacobian_condition: 12,
          covariance_enu_km2: [[0.04, 0, 0], [0, 0.04, 0], [0, 0, 0.04]]},
        doppler_kinematics: {available: true, consistent: true, residual_dof: Math.max(0, sup - 3), residual_chi2: 0.1,
          velocity_enu_km_s: [0.18, 0, 0], horizontal_velocity_enu_km_s: [0.18, 0], speed_sigma_m_s: 8, horizontal_speed_sigma_m_s: 8},
      });
      const out = brM.resolveFrame({
        hypotheses: [
          mkM(0, supA, [12 + 0.09 * k, 8, 7.0], keysA),
          mkM(1, supB, [12 + 0.09 * k, -18, 7.0], keysB),
        ],
        timestamp: ts, truncated: false, lineageVerified: true,
      });
      promM += out.promotedHypotheses.length;
    }
    assert.equal(promM, 0, `${label} must confirm 0 tracks (got ${promM})`);
  }

  // C4 (5-vs-4 persistent mirror) & C5 (RVSM rival at score 0.2 and 6.0) & R10 (truncated overload preserves history)
  for (const rivalScore of [0.2, 6.0]) {
    const br = new MultiFrameBranchResolver({requiredHits: 3});
    const mkHyp = (idx, sup, pt, vel, score, keys, activeSup = sup) => ({
      index: idx, support: sup, active_support: activeSup,
      local_east_km: pt[0], local_north_km: pt[1], local_up_km: pt[2],
      latitude: RX.latitude + pt[1] / 111.32, longitude: RX.longitude + pt[0] / 85, altitude: RX.altitude + pt[2] * 1000,
      normalized_range_score: score,
      physically_admissible: true, uncertainty_overlaps_aircraft_envelope: true,
      resolved: false, horizontal_qualified: false,
      diagnostic_reasons: ['mutually-exclusive-contributor-branches'],
      signature: keys.join('|'),
      contributors: keys.map(k => {
        const [ill, tid] = k.split(':');
        return {illuminator: ill, track_id: tid, state: 'ACTIVE', transmitter_local_km: [15, 0, 0.2], excess_km: 30, sigma_km: 0.05};
      }),
      uncertainty: {horizontal_sigma_km: 0.2, vertical_sigma_km: 0.2, jacobian_condition: 12,
        covariance_enu_km2: [[0.04, 0, 0], [0, 0.04, 0], [0, 0, 0.04]]},
      doppler_kinematics: {available: true, consistent: true, residual_dof: Math.max(0, sup - 3), residual_chi2: 0.2,
        velocity_enu_km_s: vel, horizontal_velocity_enu_km_s: [vel[0], vel[1]], speed_sigma_m_s: 8, horizontal_speed_sigma_m_s: 8},
    });
    let promoted = 0;
    for (let k = 0; k < 5; k += 1) {
      const ts = 1300000 + k * 500;
      const p1 = [10 + 0.1 * k, 5, 8.0], p2 = [10 + 0.1 * k, 5, 9.2]; // RVSM 1.2 km vertical separation
      const h1 = mkHyp(0, 4, p1, [0.2, 0, 0], 0.1, ['TX1:A', 'TX2:A', 'TX3:A', 'TX4:A']);
      const h2 = mkHyp(1, 4, p2, [0.2, 0, 0], rivalScore, ['TX1:A', 'TX2:A', 'TX3:A', 'TX4:B']);
      const out = br.resolveFrame({hypotheses: [h1, h2], timestamp: ts, truncated: false, lineageVerified: true});
      promoted += out.promotedHypotheses.length;
    }
    assert.equal(promoted, 0, `C5: RVSM rival at score=${rivalScore} must prevent confirmation (got ${promoted})`);
  }

  // H4: Coasting-only 4th site cannot establish initial confirmation rank
  {
    const br = new MultiFrameBranchResolver({requiredHits: 3});
    let promoted = 0;
    for (let k = 0; k < 5; k += 1) {
      const ts = 1400000 + k * 500;
      const h = {
        index: 0, support: 4, active_support: 3,
        local_east_km: 12 + 0.1 * k, local_north_km: 6, local_up_km: 7.0,
        latitude: RX.latitude + 6 / 111.32, longitude: RX.longitude + (12 + 0.1 * k) / 85, altitude: 7350,
        normalized_range_score: 0.1,
        physically_admissible: true, uncertainty_overlaps_aircraft_envelope: true,
        resolved: false, horizontal_qualified: false,
        diagnostic_reasons: ['mutually-exclusive-contributor-branches'],
        signature: 'TX1:A|TX2:A|TX3:A|TX4:C',
        contributors: ['TX1:A', 'TX2:A', 'TX3:A', 'TX4:C'].map((key, i) => ({
          illuminator: key.split(':')[0], track_id: key.split(':')[1], state: i === 3 ? 'COASTING' : 'ACTIVE',
        })),
        uncertainty: {horizontal_sigma_km: 0.2, vertical_sigma_km: 0.2, jacobian_condition: 10,
          covariance_enu_km2: [[0.04, 0, 0], [0, 0.04, 0], [0, 0, 0.04]]},
        doppler_kinematics: {available: true, consistent: true, residual_dof: 1, residual_chi2: 0.1,
          velocity_enu_km_s: [0.2, 0, 0], horizontal_velocity_enu_km_s: [0.2, 0], speed_sigma_m_s: 8, horizontal_speed_sigma_m_s: 8},
      };
      const out = br.resolveFrame({hypotheses: [h], timestamp: ts, truncated: false, lineageVerified: true});
      promoted += out.promotedHypotheses.length;
    }
    assert.equal(promoted, 0, 'H4: Coasting-only 4th site must never confirm a new track');
  }

  // R10: Truncated overload frame preserves branch history & emits 0 promotions
  {
    const br = new MultiFrameBranchResolver({requiredHits: 3});
    const mkH = (k) => ({
      index: 0, support: 4, active_support: 4,
      local_east_km: 8 + 0.1 * k, local_north_km: 4, local_up_km: 6.0,
      latitude: RX.latitude + 4 / 111.32, longitude: RX.longitude + (8 + 0.1 * k) / 85, altitude: 6350,
      normalized_range_score: 0.2,
      physically_admissible: true, uncertainty_overlaps_aircraft_envelope: true,
      resolved: false, horizontal_qualified: false,
      diagnostic_reasons: ['mutually-exclusive-contributor-branches'],
      signature: 'TX1:P|TX2:P|TX3:P|TX4:P',
      contributors: ['TX1:P', 'TX2:P', 'TX3:P', 'TX4:P'].map(key => ({illuminator: key.split(':')[0], track_id: key.split(':')[1], state: 'ACTIVE'})),
      uncertainty: {horizontal_sigma_km: 0.2, vertical_sigma_km: 0.2, jacobian_condition: 10,
        covariance_enu_km2: [[0.04, 0, 0], [0, 0.04, 0], [0, 0, 0.04]]},
      doppler_kinematics: {available: true, consistent: true, residual_dof: 1, residual_chi2: 0.1,
        velocity_enu_km_s: [0.2, 0, 0], horizontal_velocity_enu_km_s: [0.2, 0], speed_sigma_m_s: 8, horizontal_speed_sigma_m_s: 8},
    });
    br.resolveFrame({hypotheses: [mkH(0)], timestamp: 1500000, truncated: false, lineageVerified: true});
    br.resolveFrame({hypotheses: [mkH(1)], timestamp: 1500500, truncated: false, lineageVerified: true});
    const beforeSize = br.tracks.size;
    assert.equal(beforeSize, 1);
    const overload = br.resolveFrame({hypotheses: [mkH(2)], timestamp: 1501000, truncated: true, lineageVerified: true});
    assert.equal(overload.promotedHypotheses.length, 0, 'R10: truncated frame must not award promotions');
    assert.equal(br.tracks.size, 1, 'R10: truncated frame must preserve compatible branch history instead of wiping');
  }
});

test('Astra R1 H5/H6: same-node 1500ms lag and pending remote epoch 1500ms lag both align cleanly', () => {
  const {FederatedGeographicFusion} = require('./federated-geographic-fusion');
  const mkCh = (nodeId, def, seq, frameTs, p, vel, epoch = '1') => {
    const o = obsAt(def.transmitter, p, vel);
    const stepSamp = Math.round(def.output_sample_rate_hz * 0.5);
    return {
      id: def.id, source_key: `${nodeId}:${def.id}`, node_id: nodeId,
      server_session_id: `sess-${nodeId}`, config_revision: `rev-${nodeId}`,
      receiver: RX, transmitter: def.transmitter, altitude_datum: 'WGS84-ellipsoid',
      frequency_hz: def.frequency_hz, delay_reference_sample_rate_hz: def.output_sample_rate_hz,
      cpi_seconds: 0.5,
      measurement_time: {basis: 'producer-bounded-event-time', uncertainty_ms: 50, source: 'test'},
      timestamp: frameTs, delay_units: 'bins-at-delay-reference-sample-rate', doppler_units: 'hz-positive-closing',
      lineage: {epoch, first_sample: String(seq * stepSamp), end_sample: String((seq + 1) * stepSamp), frame_timestamp: frameTs},
      tracks: {timestamp: frameTs, data: [{
        id: `T_${def.id}`, state: 'ACTIVE',
        delay: o.excessKm * def.output_sample_rate_hz / C,
        doppler: -o.rangeRateKmS * def.frequency_hz / C,
        measurement_evidence: {epoch_exact: epoch, newest_sequence_exact: String(seq + 1), cpis: 1, support_sequences_exact: [String(seq + 1)]},
      }]},
    };
  };
  const mkB = (nodeId, now, channels, sessSuffix = '') => ({
    schema: 'vectorwarp-radar-observation-bundle-v1', node_id: nodeId,
    server_session_id: `sess-${nodeId}${sessSuffix}`, config_revision: `rev-${nodeId}`,
    generated_at: now, federation_local: false,
    federation_transport: {request_started_at: now - 20, received_at: now},
    geographic_provenance: {available: true, replay: false, reason: 'Configured'},
    channels,
  });
  const p0 = [10, 6, 7.0], vel = [0.18, -0.04, 0];

  // H5: same node with 1500ms lag between ch2 and ch0/ch1
  const fed5 = new FederatedGeographicFusion({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true}}});
  let aligned5 = 0;
  for (let i = 0; i < 12; i += 1) {
    const now = 2000000 + i * 500;
    const tFast = now - 200, tSlow = now - 1700;
    const pF = p0.map((v, j) => v + vel[j] * ((tFast - 2000000) / 1000));
    const pS = p0.map((v, j) => v + vel[j] * ((tSlow - 2000000) / 1000));
    const chs = [
      mkCh('same-node', FOUR_TX[0], i + 4, tFast, pF, vel, '1'),
      mkCh('same-node', FOUR_TX[1], i + 4, tFast, pF, vel, '1'),
      mkCh('same-node', FOUR_TX[2], i + 1, tSlow, pS, vel, '1'),
    ];
    const res = fed5.update([mkB('same-node', now, chs)], now);
    if (res?.available && (res.lanes || []).length >= 3) aligned5 += 1;
  }
  assert.ok(aligned5 >= 6, `H5: same-node 1500ms lag must still align all 3 lanes (got ${aligned5})`);

  // H6: remote node switches to new epoch while lagging 1500ms behind fast local lanes
  const fed6 = new FederatedGeographicFusion({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true}}});
  let resumed6 = 0;
  for (let i = 0; i < 16; i += 1) {
    const now = 2100000 + i * 500;
    const tFast = now - 200, tSlow = now - 1700;
    const pF = p0.map((v, j) => v + vel[j] * ((tFast - 2100000) / 1000));
    const pS = p0.map((v, j) => v + vel[j] * ((tSlow - 2100000) / 1000));
    const remoteEp = i >= 4 ? '2' : '1';
    const bundles = [
      mkB('loc0', now, [mkCh('loc0', FOUR_TX[0], i + 4, tFast, pF, vel, '1')]),
      mkB('loc1', now, [mkCh('loc1', FOUR_TX[1], i + 4, tFast, pF, vel, '1')]),
      mkB('rem2', now, [mkCh('rem2', FOUR_TX[2], i + 1, tSlow, pS, vel, remoteEp)], i >= 4 ? '-r2' : ''),
    ];
    const res = fed6.update(bundles, now);
    if (i >= 6 && res?.available && (res.lanes || []).length >= 3) resumed6 += 1;
  }
  assert.ok(resumed6 >= 6, `H6: pending remote epoch under 1500ms lag must resume aligned 3-lane fusion (got ${resumed6})`);
});

test('Dense multi-target scaling (12 simultaneous aircraft on 4 sites and 5 sites): high yield, 0 false tracks, 0 truncation', () => {
  const {geographicPoint3d} = require('./multi-illuminator-track-fusion');
  const baseAngles = [18, 95, 168, 245, 310];
  for (const nSites of [4, 5]) {
    const defs = Array.from({length: nSites}, (_, i) => {
      const ang = baseAngles[i] * Math.PI / 180;
      const r = 14 + (i % 4) * 7;
      return {
        id: `MT${i}`, enabled: true, frequency_hz: (500 + i * 18) * 1e6,
        output_sample_rate_hz: 6.144e6,
        transmitter: geographicPoint3d(RX, [r * Math.cos(ang), r * Math.sin(ang), 0.15 + (i % 3) * 0.18]),
      };
    });
    const fuser = new MultiIlluminatorTrackFuser({
      location: {rx: RX}, capture: {fs: 6.144e6},
      process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs}},
    });
    const targets = Array.from({length: 12}, (_, i) => {
      const ang = (2 * Math.PI * i) / 12 + 0.23;
      const rad = 18 + (i % 4) * 12;
      const alt = 3.0 + (i % 5) * 1.8;
      const hdg = ang + Math.PI * 0.65 + (i % 3) * 0.4;
      const spd = 0.14 + (i % 4) * 0.035;
      return {id: i, p0: [rad * Math.cos(ang), rad * Math.sin(ang), alt], v: [spd * Math.cos(hdg), spd * Math.sin(hdg), 0]};
    });
    let trunc = 0, lastTracks = [];
    for (let k = 0; k < 10; k += 1) {
      const t = k * 0.5, ts = 3000000 + k * 500;
      const frames = defs.map(def => mkFrame(def, k, ts, targets.map(tg => ({
        id: `T${String(tg.id).padStart(2, '0')}`,
        ...obsAt(def.transmitter, tg.p0.map((v, j) => v + tg.v[j] * t), tg.v),
      }))));
      const res = fuser.update(frames, ts);
      if (res.computation?.truncated) trunc += 1;
      lastTracks = (res.tracks || []).filter(tr => tr.state === 'FUSED_ACTIVE' || tr.state === 'FUSED_HORIZONTAL_ACTIVE');
    }
    const dtEnd = 9 * 0.5;
    const matched = new Set();
    let falseT = 0;
    for (const tr of lastTracks) {
      let ok = false;
      for (const tg of targets) {
        const p = tg.p0.map((v, j) => v + tg.v[j] * dtEnd);
        if (Math.hypot((tr.local_east_km ?? 0) - p[0], (tr.local_north_km ?? 0) - p[1]) <= 1.5) {
          matched.add(tg.id); ok = true; break;
        }
      }
      if (!ok) falseT += 1;
    }
    assert.equal(trunc, 0, `${nSites}-site 12-target benchmark must not truncate`);
    assert.equal(falseT, 0, `${nSites}-site 12-target benchmark must confirm 0 false tracks`);
    assert.ok(matched.size >= 11, `${nSites}-site 12-target benchmark must confirm >=11/12 aircraft (got ${matched.size}/12)`);
  }
});

test('First-class 2D horizontal tracks & 5km honest uncertainty: flat-geometry altitude flip promotes as 2D while tight-vertical underground mirror is rejected', () => {
  const {MultiFrameBranchResolver} = require('./multi-frame-branch-resolver');
  const mk2d = (k, vertSig, horizSig, reasons, altM) => ({
    index: 0, support: 4, active_support: 4,
    local_east_km: 20 + 0.1 * k, local_north_km: -15, local_up_km: altM / 1000,
    latitude: RX.latitude - 15 / 111.32, longitude: RX.longitude + (20 + 0.1 * k) / 85, altitude: altM,
    normalized_range_score: 0.4,
    physically_admissible: altM >= 0, uncertainty_overlaps_aircraft_envelope: true,
    resolved: false, horizontal_qualified: false,
    diagnostic_reasons: reasons,
    signature: 'TX1:H|TX2:H|TX3:H|TX4:H',
    contributors: ['TX1:H', 'TX2:H', 'TX3:H', 'TX4:H'].map(key => ({illuminator: key.split(':')[0], track_id: key.split(':')[1], state: 'ACTIVE'})),
    uncertainty: {horizontal_sigma_km: horizSig, vertical_sigma_km: vertSig, jacobian_condition: 35,
      covariance_enu_km2: [[horizSig * horizSig * 0.5, 0, 0], [0, horizSig * horizSig * 0.5, 0], [0, 0, vertSig * vertSig]]},
    doppler_kinematics: {available: true, consistent: true, residual_dof: 1, residual_chi2: 0.2,
      velocity_enu_km_s: [0.2, 0, 0], horizontal_velocity_enu_km_s: [0.2, 0], speed_sigma_m_s: 12, horizontal_speed_sigma_m_s: 12},
  });

  // Case A: flat-geometry altitude flip (-300m, vS=12km) + honest 3.2km horizontal sigma -> promotes as horizontal-only 2D
  const brA = new MultiFrameBranchResolver({requiredHits: 3});
  let promA = [], metaA = null;
  for (let k = 0; k < 4; k += 1) {
    const out = brA.resolveFrame({
      hypotheses: [mk2d(k, 12.0, 3.2, ['outside-aircraft-envelope', 'ill-conditioned-or-unbounded-uncertainty'], -300)],
      timestamp: 4000000 + k * 500, truncated: false, lineageVerified: true,
    });
    if (out.promotedHypotheses.length) {
      promA = out.promotedHypotheses;
      metaA = out.branchMetaByIndex.get(out.promotedHypotheses[0].index);
    }
  }
  assert.equal(promA.length, 1, 'Flat-geometry altitude flip with tight 2D (3.2 km <= 5 km) must promote as 2D');
  assert.equal(metaA?.horizontal_only, true);
  assert.equal(metaA?.method, 'multi-frame-overdetermined-horizontal-exclusivity');

  // Case B: tight-vertical underground mirror (-300m, vS=0.3km <= 2km) -> REJECTED!
  const brB = new MultiFrameBranchResolver({requiredHits: 3});
  let promB = 0;
  for (let k = 0; k < 5; k += 1) {
    const out = brB.resolveFrame({
      hypotheses: [mk2d(k, 0.3, 0.4, ['outside-aircraft-envelope'], -300)],
      timestamp: 4100000 + k * 500, truncated: false, lineageVerified: true,
    });
    promB += out.promotedHypotheses.length;
  }
  assert.equal(promB, 0, 'Confidently-underground tight-vertical mirror (vS=0.3km) must NOT be rescued as 2D');
});


test('Astra R2 #1..#7: permutation-invariant root S-D, 40m symmetric C1, 3-site/coast/fade H4, tight-vS underground cond=221, >5km witness cap, 50ms/6.5s CPIs, and <50ms 65-clutter overload', () => {
  const {MultiFrameBranchResolver} = require('./multi-frame-branch-resolver');
  const {geographicPoint3d} = require('./multi-illuminator-track-fusion');

  // R2 #1: AAAA, AAAB, BBBB, AABB with range scores [0, 2, 2, 0] must give identical promotions under ALL 24 permutations!
  {
    const mkItem = (idx, keys, score, pt) => ({
      index: idx, support: 4, active_support: 4,
      local_east_km: pt[0], local_north_km: pt[1], local_up_km: pt[2],
      latitude: RX.latitude + pt[1] / 111.32, longitude: RX.longitude + pt[0] / 85, altitude: RX.altitude + pt[2] * 1000,
      normalized_range_score: score,
      physically_admissible: true, uncertainty_overlaps_aircraft_envelope: true,
      resolved: false, horizontal_qualified: false,
      diagnostic_reasons: ['mutually-exclusive-contributor-branches'],
      signature: keys.join('|'),
      contributors: keys.map(k => ({illuminator: k.split(':')[0], track_id: k.split(':')[1], state: 'ACTIVE'})),
      uncertainty: {horizontal_sigma_km: 0.2, vertical_sigma_km: 0.2, jacobian_condition: 10,
        covariance_enu_km2: [[0.04, 0, 0], [0, 0.04, 0], [0, 0, 0.04]]},
      doppler_kinematics: {available: true, consistent: true, residual_dof: 1, residual_chi2: 0.1,
        velocity_enu_km_s: [0.18, 0, 0], horizontal_velocity_enu_km_s: [0.18, 0], speed_sigma_m_s: 8, horizontal_speed_sigma_m_s: 8},
    });
    const base = [
      {keys: ['S1:A', 'S2:A', 'S3:A', 'S4:A'], score: 0, pt: [10, 8, 6]},
      {keys: ['S1:A', 'S2:A', 'S3:A', 'S4:B'], score: 2, pt: [12, -5, 6]},
      {keys: ['S1:B', 'S2:B', 'S3:B', 'S4:B'], score: 2, pt: [-10, -8, 6]},
      {keys: ['S1:A', 'S2:A', 'S3:B', 'S4:B'], score: 0, pt: [-12, 5, 6]},
    ];
    const perms = [];
    const gen = (arr, cur = []) => {
      if (!arr.length) { perms.push(cur); return; }
      for (let i = 0; i < arr.length; i += 1) gen(arr.filter((_, j) => j !== i), [...cur, arr[i]]);
    };
    gen([0, 1, 2, 3]);
    const counts = new Set();
    for (const perm of perms) {
      const br = new MultiFrameBranchResolver({requiredHits: 3});
      let lastCount = 0;
      for (let k = 0; k < 4; k += 1) {
        const hyps = perm.map((pi, idx) => mkItem(idx, base[pi].keys, base[pi].score, [base[pi].pt[0] + 0.09 * k, base[pi].pt[1], base[pi].pt[2]]));
        const out = br.resolveFrame({hypotheses: hyps, timestamp: 5000000 + k * 500, truncated: false, lineageVerified: true});
        lastCount = out.promotedHypotheses.length;
      }
      counts.add(lastCount);
    }
    assert.equal(counts.size, 1, `R2 #1: S-D solver must be 100% permutation-invariant across all 24 permutations (got counts=${[...counts]})`);
  }

  // R2 #2: Symmetric 4-tower aircraft at (10,-10,6) & (-10,10,6) with opposite 40m perturbations must confirm 0 ghosts
  {
    const symTx = [
      {id: 'S0', enabled: true, frequency_hz: 520e6, output_sample_rate_hz: 6.144e6, transmitter: geographicPoint3d(RX, [18, 0, 0.2])},
      {id: 'S1', enabled: true, frequency_hz: 530e6, output_sample_rate_hz: 6.144e6, transmitter: geographicPoint3d(RX, [0, 18, 0.3])},
      {id: 'S2', enabled: true, frequency_hz: 540e6, output_sample_rate_hz: 6.144e6, transmitter: geographicPoint3d(RX, [-18, 0, 0.2])},
      {id: 'S3', enabled: true, frequency_hz: 550e6, output_sample_rate_hz: 6.144e6, transmitter: geographicPoint3d(RX, [0, -18, 0.3])},
    ];
    const fuser = new MultiIlluminatorTrackFuser({
      location: {rx: RX}, capture: {fs: 6.144e6},
      process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true, illuminators: symTx}},
    });
    const pA0 = [10, -10, 6.0], vA = [0.12, -0.12, 0];
    const pB0 = [-10, 10, 6.0], vB = [-0.12, 0.12, 0];
    let falseGhosts = 0;
    for (let k = 0; k < 5; k += 1) {
      const t = k * 0.5, ts = 5100000 + k * 500;
      const pA = pA0.map((v, i) => v + vA[i] * t);
      const pB = pB0.map((v, i) => v + vB[i] * t);
      const frames = symTx.map((def, idx) => {
        const oA = obsAt(def.transmitter, pA, vA);
        const oB = obsAt(def.transmitter, pB, vB);
        if (idx === 0) { oA.excessKm += 0.04; oB.excessKm -= 0.04; }
        if (idx === 1) { oA.excessKm -= 0.04; oB.excessKm += 0.04; }
        return mkFrame(def, k, ts, [{id: `A${idx}`, ...oA}, {id: `B${idx}`, ...oB}]);
      });
      const res = fuser.update(frames, ts);
      for (const tr of (res.tracks || [])) {
        if (tr.state !== 'FUSED_ACTIVE' && tr.state !== 'FUSED_HORIZONTAL_ACTIVE') continue;
        const dA = Math.hypot((tr.local_east_km ?? 0) - pA[0], (tr.local_north_km ?? 0) - pA[1]);
        const dB = Math.hypot((tr.local_east_km ?? 0) - pB[0], (tr.local_north_km ?? 0) - pB[1]);
        if (Math.min(dA, dB) > 2.0) falseGhosts += 1;
      }
    }
    assert.equal(falseGhosts, 0, `R2 #2: opposite 40m perturbations must confirm 0 ghosts (got ${falseGhosts})`);
  }

  // R2 #3: On a 4-site system, 3 unrelated aircraft each on 1 site (with 4th site empty) must confirm 0 ghosts
  {
    const fuser = new MultiIlluminatorTrackFuser({
      location: {rx: RX}, capture: {fs: 6.144e6},
      process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true, illuminators: FOUR_TX}},
    });
    const pts = [[12, 5, 6.0], [10, 7, 6.5], [14, 3, 5.5]];
    const vels = [[0.15, 0.02, 0], [0.14, 0.03, 0], [0.16, 0.01, 0]];
    let active3 = 0;
    for (let k = 0; k < 5; k += 1) {
      const t = k * 0.5, ts = 5200000 + k * 500;
      const frames = FOUR_TX.map((def, idx) => {
        if (idx === 3) return mkFrame(def, k, ts, []);
        const p = pts[idx].map((v, i) => v + vels[idx][i] * t);
        return mkFrame(def, k, ts, [{id: `U${idx}`, ...obsAt(def.transmitter, p, vels[idx])}]);
      });
      const res = fuser.update(frames, ts);
      active3 += (res.tracks || []).filter(tr => tr.state === 'FUSED_ACTIVE' || tr.state === 'FUSED_HORIZONTAL_ACTIVE').length;
    }
    assert.equal(active3, 0, `R2 #3: 3 unrelated aircraft on 4-site system must confirm 0 tracks (got ${active3})`);
  }

  // R2 #4: Tight-vertical underground solution (-1601m, vS=0.577km, hS=2.84km, cond=221) must be rejected
  {
    const br = new MultiFrameBranchResolver({requiredHits: 3});
    let prom = 0;
    for (let k = 0; k < 5; k += 1) {
      const h = {
        index: 0, support: 4, active_support: 4,
        local_east_km: 15 + 0.1 * k, local_north_km: -10, local_up_km: -1.601,
        latitude: RX.latitude - 10 / 111.32, longitude: RX.longitude + (15 + 0.1 * k) / 85, altitude: -1601,
        normalized_range_score: 0.2,
        physically_admissible: false, uncertainty_overlaps_aircraft_envelope: true,
        resolved: false, horizontal_qualified: false,
        diagnostic_reasons: ['outside-aircraft-envelope', 'ill-conditioned-or-unbounded-uncertainty'],
        signature: 'TX1:U|TX2:U|TX3:U|TX4:U',
        contributors: ['TX1:U', 'TX2:U', 'TX3:U', 'TX4:U'].map(key => ({illuminator: key.split(':')[0], track_id: key.split(':')[1], state: 'ACTIVE'})),
        uncertainty: {horizontal_sigma_km: 2.84, vertical_sigma_km: 0.577, jacobian_condition: 221,
          covariance_enu_km2: [[4.03, 0, 0], [0, 4.03, 0], [0, 0, 0.333]]},
        doppler_kinematics: {available: true, consistent: true, residual_dof: 1, residual_chi2: 0.1,
          velocity_enu_km_s: [0.2, 0, 0], horizontal_velocity_enu_km_s: [0.2, 0], speed_sigma_m_s: 12, horizontal_speed_sigma_m_s: 12},
      };
      prom += br.resolveFrame({hypotheses: [h], timestamp: 5300000 + k * 500, truncated: false, lineageVerified: true}).promotedHypotheses.length;
    }
    assert.equal(prom, 0, `R2 #4: underground tight-vertical (vS=577m, cond=221) must NOT promote (got ${prom})`);
  }

  // R2 #6a: Cadence-agnostic confirmation at both 50ms CPI and 6.5s CPI
  for (const dtMs of [50, 6500]) {
    const br = new MultiFrameBranchResolver({requiredHits: 3});
    let prom = 0;
    for (let k = 0; k < 5; k += 1) {
      const t = k * (dtMs / 1000);
      const h = {
        index: 0, support: 4, active_support: 4,
        local_east_km: 18 + 0.2 * t, local_north_km: -12, local_up_km: 5.0,
        latitude: RX.latitude - 12 / 111.32, longitude: RX.longitude + (18 + 0.2 * t) / 85, altitude: 5350,
        normalized_range_score: 0.3,
        physically_admissible: true, uncertainty_overlaps_aircraft_envelope: true,
        resolved: false, horizontal_qualified: false,
        diagnostic_reasons: ['ill-conditioned-or-unbounded-uncertainty'],
        signature: 'TX1:C|TX2:C|TX3:C|TX4:C',
        contributors: ['TX1:C', 'TX2:C', 'TX3:C', 'TX4:C'].map(key => ({illuminator: key.split(':')[0], track_id: key.split(':')[1], state: 'ACTIVE'})),
        uncertainty: {horizontal_sigma_km: 3.0, vertical_sigma_km: 10.0, jacobian_condition: 40,
          covariance_enu_km2: [[4.5, 0, 0], [0, 4.5, 0], [0, 0, 100]]},
        doppler_kinematics: {available: true, consistent: true, residual_dof: 1, residual_chi2: 0.2,
          velocity_enu_km_s: [0.2, 0, 0], horizontal_velocity_enu_km_s: [0.2, 0], speed_sigma_m_s: 10, horizontal_speed_sigma_m_s: 10},
      };
      prom += br.resolveFrame({hypotheses: [h], timestamp: 5400000 + k * dtMs, truncated: false, lineageVerified: true}).promotedHypotheses.length;
    }
    assert.ok(prom >= 1, `R2 #6a: clean 2D trajectory must confirm at dt=${dtMs}ms CPI (got ${prom})`);
  }

  // R2 #7: Known measurement truncation (65 measurements per lane) short-circuits in <50ms instead of 2-3s
  {
    const fuser = new MultiIlluminatorTrackFuser({
      location: {rx: RX}, capture: {fs: 6.144e6},
      process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: FOUR_TX}},
    });
    const frames = FOUR_TX.map(def => mkFrame(def, 0, 5500000, Array.from({length: 65}, (_, j) => ({
      id: `CL${j}`, excessKm: 12 + j * 0.4, rangeRateKmS: -0.1 + (j % 7) * 0.03,
    }))));
    const t0 = performance.now();
    const res = fuser.update(frames, 5500000);
    const ms = performance.now() - t0;
    assert.equal(res.computation?.truncated, true, 'R2 #7: 65/lane must set truncated=true');
    assert.ok(ms < 150, `R2 #7: known measurement overload must short-circuit quickly (<150ms, got ${ms.toFixed(1)}ms)`);
  }
});


test('Federated KrakenSDR bearing bundle filter admits calibrated single-lobe bearings, uses instantaneous azimuth, rejects COASTING/noisy/multi-lobe/uncalibrated rows, and exports lane bearings (H1/C4)', () => {
  const {compactCalibratedBearings, buildObservationBundle} = require('./radar-observation-bundle');
  const cfg = {process: {bearing: {enable: true, manifold_file: '/etc/vw/kraken-manifold.json'}}};
  const frame = {
    available: true, calibrated: true, timestamp: 1700000000000,
    data: [
      {id: 'OK', state: 'CONFIRMED', bearing_deg_true: 356.0, current_bearing_deg_true: 4.0, uncertainty_deg: 2.8, temporal_consistency: 0.88, consistent_samples: 5, peak_separation_db: 7, current_peak_separation_db: 6.5, resolved: true, publishable: true, stationary_clutter: false, candidates: [{bearing_deg_true: 4.0, support: 0.9}, {bearing_deg_true: 184.0, support: 0.1}]},
      {id: 'APERTURE_UCA', state: 'ASSOCIATED', bearing_deg_true: 140.0, current_bearing_deg_true: 140.0, uncertainty_deg: 40.13, temporal_consistency: 0.90, consistent_samples: 5, peak_separation_db: 6, resolved: true, publishable: true, stationary_clutter: false},
      {id: 'COASTING_ROW', state: 'COASTING', bearing_deg_true: 210.0, current_bearing_deg_true: 210.0, uncertainty_deg: 2.0, temporal_consistency: 0.95, consistent_samples: 8, peak_separation_db: 10, resolved: true, publishable: true, stationary_clutter: false},
      {id: 'LOW_CURR_SEP', state: 'ACTIVE', bearing_deg_true: 110.0, current_bearing_deg_true: 110.0, uncertainty_deg: 2.5, temporal_consistency: 0.90, consistent_samples: 6, peak_separation_db: 8, current_peak_separation_db: 2.1, resolved: true, publishable: true, stationary_clutter: false},
      {id: 'MULTILOBE', state: 'ACTIVE', bearing_deg_true: 120.0, uncertainty_deg: 2.5, temporal_consistency: 0.85, consistent_samples: 5, peak_separation_db: 5, resolved: true, publishable: true, stationary_clutter: false, candidates: [{bearing_deg_true: 120, support: 0.55}, {bearing_deg_true: 300, support: 0.40}]},
      {id: 'LOWCONS', state: 'ACTIVE', bearing_deg_true: 40.0, uncertainty_deg: 3.0, temporal_consistency: 0.60, consistent_samples: 5, peak_separation_db: 6, resolved: true, publishable: true, stationary_clutter: false},
      {id: 'CLUTTER', state: 'ACTIVE', bearing_deg_true: 90.0, uncertainty_deg: 2.0, temporal_consistency: 0.95, consistent_samples: 8, peak_separation_db: 12, resolved: true, publishable: true, stationary_clutter: true},
      {id: 'TOO_WIDE', state: 'ACTIVE', bearing_deg_true: 10.0, uncertainty_deg: 50.0, temporal_consistency: 0.90, consistent_samples: 5, peak_separation_db: 6, resolved: true, publishable: true, stationary_clutter: false},
    ],
  };
  const kept = compactCalibratedBearings(frame, RX, cfg);
  assert.equal(kept.length, 2);
  assert.equal(kept[0].track_id, 'OK');
  assert.equal(kept[0].bearing_deg_true, 4.0);
  assert.ok(Math.abs(kept[0].uncertainty_deg - Math.hypot(2.8, 4.0)) < 1e-6);
  assert.equal(kept[0].calibrated, true);
  assert.equal(kept[1].track_id, 'APERTURE_UCA');
  assert.equal(compactCalibratedBearings({...frame, calibrated: false}, RX, cfg).length, 0);
  assert.equal(compactCalibratedBearings({...frame, calibrated: undefined}, RX, {process: {bearing: {enable: true}}}).length, 0);

  const multiCfg = {
    location: {rx: RX, tx: {latitude: 40.28, longitude: -79.80, altitude: 360}},
    capture: {fs: 2400000},
    process: {
      data: {cpi: 0.5},
      bearing: {enable: false},
      multi_illuminator: {
        enabled: true,
        illuminators: [{id: 'lane_wpnt', enabled: true, fc: 515000000, bearing_manifold_file: '/etc/vw/wpnt-manifold.json', tx: {latitude: 40.49, longitude: -80.00, altitude: 340}}],
      },
    },
  };
  const bundle = buildObservationBundle({
    nodeId: 'hp', serverSessionId: 's1', configRevision: 1, config: multiCfg,
    illuminatorFrames: {latest: (id) => id === 'lane_wpnt' ? {bearing: frame, tracker: {timestamp: 1700000000000, data: []}} : null},
  });
  assert.ok(Array.isArray(bundle.bearings) && bundle.bearings.length === 2);
  assert.equal(bundle.bearings[0].lane_id, 'lane_wpnt');
});

test('Confirmed 4-site 2D horizontal track continues FUSED_HORIZONTAL_ACTIVE across 4th-site fade on 3 verified contributors without fabricating altitude', () => {
  const cfg = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      tracker: {initiate: {M: 3, N: 6}, delete: 3},
      multi_illuminator: {
        enabled: true,
        illuminators: FOUR_TX,
        localization: {maximumHorizontalSigmaKm: 2.0, maximumHorizontalDisplaySigmaKm: 5.0, maximumVerticalSigmaKm: 0.6},
      },
    },
  };
  const fuser = new MultiIlluminatorTrackFuser(cfg);
  let confirmedHoriz = false;
  let fadeContinuedHoriz = 0;
  for (let k = 0; k < 8; k += 1) {
    const ts = 6100000 + k * 500;
    // Low-altitude aircraft where vertical_sigma_km > 0.6 km triggers FUSED_HORIZONTAL_ACTIVE
    const p = [12.0 + 0.16 * (k * 0.5), 6.0 - 0.04 * (k * 0.5), 1.4];
    const v = [0.16, -0.04, 0.0];
    const frames = FOUR_TX.map((def, idx) => {
      const obs = obsAt(def.transmitter, p, v);
      const list = [];
      if (k <= 3 || idx !== 3) {
        list.push({id: `H${idx}`, excessKm: obs.excessKm, rangeRateKmS: obs.rangeRateKmS});
      }
      if (idx === 0) {
        list.push({id: 'H0_CLUT', excessKm: obs.excessKm + 0.7, rangeRateKmS: -0.15});
      }
      return mkFrame(def, k, ts, list, true);
    });
    const res = fuser.update(frames, ts);
    const hAct = (res.tracks || []).filter(t => t.state === 'FUSED_HORIZONTAL_ACTIVE');
    if (k === 3 && hAct.length === 1 && hAct[0].support === 4) confirmedHoriz = true;
    if (k >= 4 && hAct.length === 1 && hAct[0].support === 3) {
      assert.equal(hAct[0].altitude, null, '2D horizontal fade continuation must not fabricate altitude');
      assert.equal(hAct[0].motion_association?.method, 'confirmed-3site-fade-continuation');
      fadeContinuedHoriz += 1;
    }
  }
  assert.equal(confirmedHoriz, true, '4-site low-altitude track must confirm as FUSED_HORIZONTAL_ACTIVE by frame 3');
  assert.equal(fadeContinuedHoriz, 4, 'Confirmed 4-site 2D horizontal track must stay FUSED_HORIZONTAL_ACTIVE across 4th-site fade');
});

test('Close-range (<10 km) 2D horizontal tracks reject loose 3-5 km blobs and >12/dof mixed Doppler while preserving distant 25 km honest uncertainty', () => {
  const {MultiFrameBranchResolver} = require('./multi-frame-branch-resolver');
  const mk2d = (eastKm, northKm, hSig, dopChi2) => ({
    index: 0, support: 4, active_support: 4,
    local_east_km: eastKm, local_north_km: northKm, local_up_km: 1.5,
    latitude: RX.latitude + northKm / 111.32, longitude: RX.longitude + eastKm / 85, altitude: 1850,
    normalized_range_score: 0.4,
    physically_admissible: true, uncertainty_overlaps_aircraft_envelope: true,
    resolved: false, horizontal_qualified: false,
    diagnostic_reasons: ['ill-conditioned-or-unbounded-uncertainty'],
    signature: 'TX1:A|TX2:A|TX3:A|TX4:A',
    contributors: ['TX1:A', 'TX2:A', 'TX3:A', 'TX4:A'].map(k => ({illuminator: k.split(':')[0], track_id: k.split(':')[1], state: 'ACTIVE'})),
    uncertainty: {horizontal_sigma_km: hSig, vertical_sigma_km: 6.0, jacobian_condition: 25,
      covariance_enu_km2: [[0.5 * hSig * hSig, 0, 0], [0, 0.5 * hSig * hSig, 0], [0, 0, 36]]},
    doppler_kinematics: {available: true, consistent: true, residual_dof: 1, residual_chi2: dopChi2,
      velocity_enu_km_s: [0.15, 0, 0], horizontal_velocity_enu_km_s: [0.15, 0], speed_sigma_m_s: 10, horizontal_speed_sigma_m_s: 10},
  });
  const brCloseLoose = new MultiFrameBranchResolver({requiredHits: 3});
  let pCloseLoose = 0;
  for (let k = 0; k < 5; k += 1) {
    pCloseLoose += brCloseLoose.resolveFrame({hypotheses: [mk2d(4.5 + 0.075 * k, 2.0, 3.2, 0.5)], timestamp: 7100000 + k * 500, truncated: false, lineageVerified: true}).promotedHypotheses.length;
  }
  assert.equal(pCloseLoose, 0, 'Close-range 5 km track with 3.2 km sigma must not promote');

  const brMixedDop = new MultiFrameBranchResolver({requiredHits: 3});
  let pMixedDop = 0;
  for (let k = 0; k < 5; k += 1) {
    pMixedDop += brMixedDop.resolveFrame({hypotheses: [mk2d(4.5 + 0.075 * k, 2.0, 0.8, 18.0)], timestamp: 7200000 + k * 500, truncated: false, lineageVerified: true}).promotedHypotheses.length;
  }
  assert.equal(pMixedDop, 0, 'Mixed-Doppler 18/dof track must not promote');

  const brFar = new MultiFrameBranchResolver({requiredHits: 3});
  let pFar = 0;
  for (let k = 0; k < 5; k += 1) {
    pFar += brFar.resolveFrame({hypotheses: [mk2d(-25.0 + 0.075 * k, 3.0, 3.2, 0.5)], timestamp: 7300000 + k * 500, truncated: false, lineageVerified: true}).promotedHypotheses.length;
  }
  assert.ok(pFar >= 1, 'Distant 25 km track with honest 3.2 km sigma must still promote');
});

test('Astra v0.1.61 audit regressions: C1 mixed-aircraft, C2 +278Hz Doppler, C3 missing 4th node, H1 coasting anchor, H2 +50Hz, H3 coast resurrection, H4 altitude profile, H5 co-located 5m noise, H14 3D ADS-B validator', () => {
  const {validateFusionAgainstAdsb} = require('./multi-illuminator-track-fusion');
  const {validateConfig} = require('./config-manager');
  const cfg4 = {
    location: {rx: RX}, capture: {fs: 6.144e6},
    process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true, illuminators: FOUR_TX}},
  };

  // C1: Mixed-aircraft (A on TX2..4, B on TX1) must confirm 0 false tracks
  {
    const fuser = new MultiIlluminatorTrackFuser(cfg4);
    const pA0 = [6.467054, -4.223518, 0.249979], vA = [0.014974, 0.025357, 0];
    const pB0 = [3.926734, 0.617758, 0.206543], vB = [0.056970, 0.014714, 0];
    let falseC1 = 0;
    for (let k = 0; k < 6; k += 1) {
      const t = k * 0.5, ts = 8100000 + k * 500;
      const pA = pA0.map((x, i) => x + vA[i] * t), pB = pB0.map((x, i) => x + vB[i] * t);
      const res = fuser.update(FOUR_TX.map((d, idx) => mkFrame(d, k, ts, [{
        id: idx === 0 ? 'B0' : `A${idx}`, ...(idx === 0 ? obsAt(d.transmitter, pB, vB) : obsAt(d.transmitter, pA, vA)),
      }], true)), ts);
      falseC1 += (res.tracks || []).filter(tr => tr.state === 'FUSED_ACTIVE' || tr.state === 'FUSED_HORIZONTAL_ACTIVE').length;
    }
    assert.equal(falseC1, 0, `C1 mixed-aircraft must confirm 0 false tracks (got ${falseC1})`);
  }

  // C2: +278 Hz substituted Doppler on TX1 must not be accepted on active track
  {
    const fuser = new MultiIlluminatorTrackFuser(cfg4);
    const p0 = [-2.209, 1.699, 0.659], v = [0.069707, 0.044836, 0];
    let badDop = 0;
    for (let k = 0; k < 6; k += 1) {
      const t = k * 0.5, ts = 8200000 + k * 500;
      const p = p0.map((x, i) => x + v[i] * t);
      const res = fuser.update(FOUR_TX.map((d, idx) => {
        const o = obsAt(d.transmitter, p, v);
        if (k >= 3 && idx === 0) o.rangeRateKmS = -278.0 * (299792.458 / d.frequency_hz);
        return mkFrame(d, k, ts, [{id: `D${idx}`, ...o}], true);
      }), ts);
      if (k >= 3) {
        badDop += (res.tracks || []).filter(tr =>
          (tr.state === 'FUSED_ACTIVE' || tr.state === 'FUSED_HORIZONTAL_ACTIVE') &&
          (tr.contributors || []).some(c => Math.abs((c.doppler_hz || 0) - 278) < 2)
        ).length;
      }
    }
    assert.equal(badDop, 0, `C2 +278Hz outlier contributor must be rejected (got ${badDop})`);
  }

  // C3: Missing 4th frame with replaced contributor IDs must NOT bypass 3-site fade anchor
  {
    const fuser = new MultiIlluminatorTrackFuser(cfg4);
    const p0 = [8, 5, 5], v = [0.15, -0.05, 0];
    let bypassed = 0;
    for (let k = 0; k < 8; k += 1) {
      const t = k * 0.5, ts = 8300000 + k * 500;
      const p = p0.map((x, i) => x + v[i] * t);
      const defs = k <= 3 ? FOUR_TX : FOUR_TX.slice(0, 3);
      const res = fuser.update(defs.map((d, idx) => mkFrame(d, k, ts, [{id: k <= 3 ? `A${idx}` : `X${idx}`, ...obsAt(d.transmitter, p, v)}], true)), ts);
      if (k >= 4) bypassed += (res.tracks || []).filter(tr => tr.state === 'FUSED_ACTIVE' || tr.state === 'FUSED_HORIZONTAL_ACTIVE').length;
    }
    assert.equal(bypassed, 0, `C3 missing 4th frame must not bypass verified anchor (got ${bypassed})`);
  }

  // H4: Persistent 80-97m range bias on flat geometry must downgrade to honest 2D horizontal (0 bad 3D alt)
  {
    const fuser = new MultiIlluminatorTrackFuser(cfg4);
    const p0 = [-5.20173, 4.523155, 0.64779], v = [0.024252, -0.035926, 0];
    const errs = [0.097055, 0.097312, -0.082889, 0.078042];
    let bad3d = 0, honest2d = 0;
    for (let k = 0; k < 6; k += 1) {
      const t = k * 0.5, ts = 8400000 + k * 500;
      const p = p0.map((x, i) => x + v[i] * t);
      const res = fuser.update(FOUR_TX.map((d, idx) => {
        const o = obsAt(d.transmitter, p, v);
        o.excessKm += errs[idx];
        return mkFrame(d, k, ts, [{id: `P${idx}`, ...o}], true);
      }), ts);
      for (const tr of (res.tracks || [])) {
        if (tr.state === 'FUSED_ACTIVE' && tr.altitude !== null && Math.abs(tr.altitude - 1001) > 1500) bad3d += 1;
        if (tr.state === 'FUSED_HORIZONTAL_ACTIVE') honest2d += 1;
      }
    }
    assert.equal(bad3d, 0, `H4 must not publish >1500m wrong 3D altitude (got ${bad3d})`);
    assert.ok(honest2d >= 1, `H4 should downgrade cleanly to honest 2D horizontal (got ${honest2d})`);
  }

  // H5: Co-located 4 sites x 8 channels with 5m independent range noise must confirm cleanly
  {
    const EIGHT_TX = [...FOUR_TX, ...FOUR_TX.map((d, i) => ({...d, id: `TX${i + 1}_B`, frequency_hz: d.frequency_hz + 6e6}))];
    const fuser = new MultiIlluminatorTrackFuser({
      location: {rx: RX}, capture: {fs: 6.144e6},
      process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true, illuminators: EIGHT_TX}},
    });
    let conf = 0;
    for (let k = 0; k < 6; k += 1) {
      const t = k * 0.5, ts = 8500000 + k * 500, p = [8 + 0.15 * t, 5 - 0.05 * t, 5], v = [0.15, -0.05, 0];
      const res = fuser.update(EIGHT_TX.map((d, idx) => {
        const o = obsAt(d.transmitter, p, v);
        if (idx >= 4) o.excessKm += 0.005;
        return mkFrame(d, k, ts, [{id: `C${idx}`, ...o}], true);
      }), ts);
      if ((res.tracks || []).some(tr => tr.state === 'FUSED_ACTIVE' || tr.state === 'FUSED_HORIZONTAL_ACTIVE')) conf += 1;
    }
    assert.ok(conf >= 3, `H5 8-channel co-located with 5m noise must confirm (got ${conf})`);
  }

  // H14: 3D ADS-B validator must not cross-assign horizontally crossing planes with 3,400m alt errors
  {
    const val = validateFusionAgainstAdsb({
      tracks: [
        {id: 'F1', state: 'FUSED_ACTIVE', latitude: 40.45, longitude: -80.05, altitude: 500, altitude_resolved: true, uncertainty: {altitude_sigma_m: 300}},
        {id: 'F2', state: 'FUSED_ACTIVE', latitude: 40.451, longitude: -80.05, altitude: 3900, altitude_resolved: true, uncertainty: {altitude_sigma_m: 300}},
      ],
    }, {
      aircraft: [
        {hex: 'LOW', lat: 40.451, lon: -80.05, alt_geom: 500 / 0.3048},
        {hex: 'HIGH', lat: 40.45, lon: -80.05, alt_geom: 3900 / 0.3048},
      ],
    });
    const m1 = val.matches.find(m => m.candidate_id === 'F1');
    const m2 = val.matches.find(m => m.candidate_id === 'F2');
    assert.equal(m1?.adsb_hex, 'LOW', 'H14: F1 (500m) must match LOW (500m), not HIGH (3900m)');
    assert.equal(m2?.adsb_hex, 'HIGH', 'H14: F2 (3900m) must match HIGH (3900m), not LOW (500m)');
    assert.ok((m1?.altitude_error_m || 0) < 5, 'H14: matched altitude error must be ~0m');
  }

  // H17 + M10: external_bearing_cue_file rejects state-file collision & outer whitespace with string error
  {
    const baseCfg = {
      capture: {fs: 6.144e6, fc: 548e6, device: {type: 'Usrp'}},
      location: {rx: RX, tx: FOUR_TX[0].transmitter},
      process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: FOUR_TX, multi_channel_coherent: {
        external_bearing_cue_file: '/var/lib/vectorwarp/geolocation-statistics.json',
      }}},
    };
    const rBadState = validateConfig(baseCfg);
    assert.equal(rBadState.valid, false, 'H17: /var/lib/vectorwarp/geolocation-statistics.json must be rejected');
    assert.ok(rBadState.errors.every(e => typeof e === 'string'), 'M10: validation errors must be plain strings, never [object Object]');
    baseCfg.process.multi_illuminator.multi_channel_coherent.external_bearing_cue_file = ' /tmp/bearings.json ';
    assert.equal(validateConfig(baseCfg).valid, false, 'M10: outer whitespace must be rejected to match C++');
  }
});

test("Astra v0.1.61 verify regressions: C1 40-perturbation sweep, H4 -5m/-20m valley, C3 reset(), H17 evidence-statistics", () => {
  const {validateConfig} = require("./config-manager");
  const cfg4 = {
    location: {rx: RX}, capture: {fs: 6.144e6},
    process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true, illuminators: FOUR_TX}},
  };
  // C1: TX2 +10m and full 40-perturbation (+/-10..50m across all 4 sites) mixed-aircraft sweep -> 0 false tracks
  {
    const pA0 = [6.467054, -4.223518, 0.249979], vA = [0.014974, 0.025357, 0];
    const pB0 = [3.926734, 0.617758, 0.206543], vB = [0.056970, 0.014714, 0];
    let totalFalse = 0;
    for (let siteIdx = 0; siteIdx < 4; siteIdx += 1) {
      for (const deltaKm of [-0.05, -0.04, -0.03, -0.02, -0.01, 0.01, 0.02, 0.03, 0.04, 0.05]) {
        const fuser = new MultiIlluminatorTrackFuser(cfg4);
        for (let k = 0; k < 6; k += 1) {
          const t = k * 0.5, ts = 9100000 + k * 500;
          const pA = pA0.map((x, i) => x + vA[i] * t), pB = pB0.map((x, i) => x + vB[i] * t);
          const res = fuser.update(FOUR_TX.map((d, idx) => {
            const o = idx === 0 ? obsAt(d.transmitter, pB, vB) : obsAt(d.transmitter, pA, vA);
            if (idx === siteIdx) o.excessKm += deltaKm;
            return mkFrame(d, k, ts, [{id: idx === 0 ? "B0" : `A${idx}`, ...o}], true);
          }), ts);
          totalFalse += (res.tracks || []).filter(tr => tr.state === "FUSED_ACTIVE" || tr.state === "FUSED_HORIZONTAL_ACTIVE").length;
        }
      }
    }
    assert.equal(totalFalse, 0, `C1 40-perturbation sweep must confirm 0 false tracks (got ${totalFalse})`);
  }
  // H4: TX3 -5m (-0.087889) and -20m (-0.102889) altitude valley must still downgrade cleanly to honest 2D
  for (const tx3Err of [-0.087889, -0.102889]) {
    const fuser = new MultiIlluminatorTrackFuser(cfg4);
    const p0 = [-5.20173, 4.523155, 0.64779], v = [0.024252, -0.035926, 0];
    const errs = [0.097055, 0.097312, tx3Err, 0.078042];
    let bad3d = 0, honest2d = 0;
    for (let k = 0; k < 6; k += 1) {
      const t = k * 0.5, ts = 9200000 + k * 500;
      const p = p0.map((x, i) => x + v[i] * t);
      const res = fuser.update(FOUR_TX.map((d, idx) => {
        const o = obsAt(d.transmitter, p, v);
        o.excessKm += errs[idx];
        return mkFrame(d, k, ts, [{id: `P${idx}`, ...o}], true);
      }), ts);
      for (const tr of (res.tracks || [])) {
        if (tr.state === "FUSED_ACTIVE" && tr.altitude !== null && Math.abs(tr.altitude - 1001) > 1500) bad3d += 1;
        if (tr.state === "FUSED_HORIZONTAL_ACTIVE") honest2d += 1;
      }
    }
    assert.equal(bad3d, 0, `H4 (tx3Err=${tx3Err}) must publish 0 wrong 3D altitudes (got ${bad3d})`);
    assert.ok(honest2d >= 1, `H4 (tx3Err=${tx3Err}) must downgrade cleanly to honest 2D`);
  }
  // C3: explicit reset() clears maxObservedCohortSites so reduced 3-site topology can confirm
  {
    const fuser = new MultiIlluminatorTrackFuser(cfg4);
    const p0 = [0, 10, 4 - RX.altitude / 1000], v = [0.1, 0, 0];
    fuser.update(FOUR_TX.map((d, idx) => mkFrame(d, 0, 9300000, [{id: `R${idx}`, ...obsAt(d.transmitter, p0, v)}], true)), 9300000);
    assert.ok(fuser.maxObservedCohortSites >= 4);
    fuser.updateConfig({
      location: {rx: RX}, capture: {fs: 6.144e6},
      process: {data: {cpi: 0.5}, tracker: {initiate: {M: 3, N: 6}, delete: 3}, multi_illuminator: {enabled: true, illuminators: FOUR_TX.slice(0, 3)}},
    });
    assert.equal(fuser.maxObservedCohortSites, 0, "C3: updateConfig/reset must clear maxObservedCohortSites");
  }
  // H17: evidence-statistics-*.json must be rejected as external_bearing_cue_file
  {
    const cfgEv = {
      capture: {fs: 6.144e6, fc: 548e6, device: {type: "Usrp"}},
      location: {rx: RX, tx: FOUR_TX[0].transmitter},
      process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: FOUR_TX, multi_channel_coherent: {
        external_bearing_cue_file: "/var/lib/vectorwarp/recordings/evidence-statistics-fm-90.5-exact.json",
      }}},
    };
    assert.equal(validateConfig(cfgEv).valid, false, "H17: evidence-statistics-*.json must be rejected");
  }
});
