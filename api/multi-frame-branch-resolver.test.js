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
