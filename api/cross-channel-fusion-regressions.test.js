"use strict";

const test = require("node:test");
const assert = require("node:assert/strict");
const {
  localPoint3d, geographicPoint3d, excessPath3d, tripleRoots,
  cohortIdentity, fuseTrackCohort, validateFusionAgainstAdsb,
  MultiIlluminatorTrackFuser
} = require("./multi-illuminator-track-fusion");
const {boundedMotionTrajectory, continuousReachable} = require("./bounded-motion-feasibility");
const {FederatedGeographicFusion} = require("./federated-geographic-fusion");
const {selectFusedTrackerSnapshot} = require("./node-federation");
const {channelObservation} = require("./radar-observation-bundle");
const {IlluminatorFrameHistory} = require("./presentation-history");
const {
  independentCfarSumThreshold, independentCfarSumSurvival, sidakCalibratedPfa, CoherentMultisiteFuser
} = require("./coherent-multisite-fuser");
const {
  compatibleGeometry, CooperativeDetectionTracker
} = require("./cooperative-detection-tracker");
const fusionAircraft = require("../html/js/fusion_aircraft.js");

const C = 299792.458;
const RX = {latitude: 40.4422, longitude: -80.0566, altitude: 349.65};
const MULTI_TX = [
  {id: "TX1", enabled: true, frequency_hz: 551e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: 40.2797, longitude: -79.8141, altitude: 580}},
  {id: "TX2", enabled: true, frequency_hz: 539e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: 40.4958, longitude: -80.0022, altitude: 580}},
  {id: "TX3", enabled: true, frequency_hz: 557e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: 40.3917, longitude: -79.7706, altitude: 530}},
  {id: "TX4", enabled: true, frequency_hz: 545e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: 40.4461, longitude: -79.9614, altitude: 460}},
  {id: "TX5", enabled: true, frequency_hz: 515e6, output_sample_rate_hz: 2.4e6, transmitter: {latitude: 40.4461, longitude: -80.0114, altitude: 520}},
  {id: "TX6", enabled: true, frequency_hz: 563e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: 40.6100, longitude: -80.2200, altitude: 500}},
  {id: "TX7", enabled: true, frequency_hz: 575e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: 40.2100, longitude: -80.2500, altitude: 490}},
  {id: "TX8", enabled: true, frequency_hz: 587e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: 40.5500, longitude: -79.8200, altitude: 540}}
];

function makeCohort(defs, targets, index = 0, rx = RX, epoch = 1, cpiSec = 0.5) {
  return defs.map(d => {
    const txPt = localPoint3d(rx, d.transmitter);
    const data = targets.map((tgt, ti) => {
      const p = localPoint3d(rx, tgt.point);
      const v = tgt.vel || [0, 0, 0];
      const rRx = Math.hypot(...p);
      const dTx = p.map((x, k) => x - txPt[k]);
      const rTx = Math.hypot(...dTx);
      const rr = (p[0] / rRx + dTx[0] / rTx) * v[0] +
        (p[1] / rRx + dTx[1] / rTx) * v[1] + (p[2] / rRx + dTx[2] / rTx) * v[2];
      const doppler = tgt.dopplerOverride !== undefined ? tgt.dopplerOverride : -rr * d.frequency_hz / C;
      const delayKm = excessPath3d(p, txPt) + (tgt.delayNoiseKm ? tgt.delayNoiseKm(d.id) : 0);
      return {
        id: tgt.id || `${d.id}-t${ti}`, state: "ACTIVE",
        delay: delayKm / (C / d.output_sample_rate_hz),
        doppler, measured: true, source: "radar",
        ...(tgt.measurementEvidence ? {measurement_evidence: tgt.measurementEvidence} : {})
      };
    });
    const ts = 100000 + Math.round(index * cpiSec * 1000);
    return {
      id: d.id, sample_rate_hz: d.output_sample_rate_hz,
      capture_sample_position_available: true, capture_epoch: epoch,
      capture_first_input_sample: 1000 + index * 1000,
      capture_end_input_sample: 2000 + index * 1000,
      timestamp: ts,
      tracks: {timestamp: ts, data}
    };
  });
}

test("F01/F05/Astra#3,#5: arbitrary 3..8 channel monotonicity, honest horizontal-only motion, and bistatic Doppler ceiling", () => {
  const highTarget = geographicPoint3d(RX, [0, 10, 4 - RX.altitude / 1000]);
  for (const n of [3, 4, 5, 6, 8]) {
    const defs = MULTI_TX.slice(0, n);
    const cfg = {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs}}};
    const res = fuseTrackCohort(makeCohort(defs, [{point: highTarget}]), cfg);
    assert.equal(res.operational_localization, true, `N=${n} channels must resolve 4km target in 3D`);
  }
  const defs5 = MULTI_TX.slice(0, 5);
  const cfg5 = {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs5}}};
  const fuser = new MultiIlluminatorTrackFuser(cfg5);
  let last;
  for (let i = 0; i < 3; i += 1) {
    const pt = geographicPoint3d(RX, [-17.68 + i * 0.08, -17.68, (i % 2 ? 1.65 : 1.15) - RX.altitude / 1000]);
    last = fuser.update(makeCohort(defs5, [{point: pt, vel: [0.16, 0, 0]}], i));
  }
  const hTrack = last.tracks.find(t => t.state === "FUSED_HORIZONTAL_ACTIVE");
  assert.ok(hTrack, "Horizontal-only track confirms as FUSED_HORIZONTAL_ACTIVE");
  assert.equal(hTrack.altitude, null, "Horizontal-only track never fabricates altitude");
  assert.equal(hTrack.velocity_up_km_s, null, "Astra #5: horizontal-only track never publishes fabricated vertical velocity");
  assert.ok(hTrack.speed_m_s < 250, `Astra #5: horizontal speed must reflect horizontal motion only, got ${hTrack.speed_m_s}`);

  const fastPt = geographicPoint3d(RX, [-17.68, -17.68, 1.15]);
  const fastRes = fuseTrackCohort(makeCohort(defs5, [{point: fastPt, vel: [-0.65 / Math.SQRT2, -0.65 / Math.SQRT2, 0]}]), cfg5);
  assert.equal(fastRes.horizontal_localization, false, "Astra #3: range rates exceeding 2*v_max must not qualify");
  assert.equal(fastRes.operational_localization, false);
});

test("F04/F06/Astra#1,#2,#9,#33: verified negative-discriminant fallback, seed-lock tie-break, and multi-site envelope corroboration", () => {
  const defs3 = MULTI_TX.slice(0, 3);
  const cfg3 = {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs3}}};
  const tgt = geographicPoint3d(RX, [10, 12, 6]);
  for (const distId of ["AAA", "zzz"]) {
    const frames = makeCohort(defs3, [{point: tgt, vel: [0.15, 0.08, 0]}]);
    const realTrack = frames[0].tracks.data[0];
    frames[0].tracks.data.push({...realTrack, id: distId, doppler: 0});
    const res = fuseTrackCohort(frames, cfg3);
    assert.ok(res.hypotheses.some(h => h.resolved && h.contributors.some(c => c.track_id === realTrack.id)),
      `Astra #9: distractor ID ${distId} must not drop the Doppler-consistent solution`);
  }

  // Verified negative-discriminant tripleRoots fallback: perturb one ellipsoid so no exact intersection exists
  const tx0 = localPoint3d(RX, MULTI_TX[0].transmitter);
  const tx1 = localPoint3d(RX, MULTI_TX[1].transmitter);
  const tx2 = localPoint3d(RX, MULTI_TX[2].transmitter);
  const p = [12, 8, 0.2];
  const negRoots = tripleRoots([
    {transmitter: tx0, excessKm: excessPath3d(p, tx0) - 0.15},
    {transmitter: tx1, excessKm: excessPath3d(p, tx1) + 0.15},
    {transmitter: tx2, excessKm: excessPath3d(p, tx2) - 0.15}
  ]);
  assert.ok(negRoots.length >= 1, "Negative-discriminant tripleRoots yields vertex fallback");

  const defs4 = MULTI_TX.slice(0, 4);
  const cfg4 = {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs4}}};
  const tgt2 = geographicPoint3d(RX, [15, 10, 6]);
  const frames2 = makeCohort(defs4, [{point: tgt2}]);
  frames2[0].tracks.data = [];
  frames2[1].tracks.data = [];
  const envRes = fuseTrackCohort(frames2, cfg4);
  assert.ok(envRes.position_candidates.length >= 1);
  for (const cand of envRes.position_candidates) {
    const corrIds = new Set(cand.corroborating_contributors.map(c => c.illuminator));
    assert.ok(!corrIds.has("TX1") && !corrIds.has("TX2"),
      "Astra #33: TX3+TX4 envelope must never borrow corroboration from TX1/TX2");
  }
});

test("Astra#4,#6,#7,#12,#13,#14: exact continuous reachability, bidirectional Doppler history, and native support_sequences_exact dedup", () => {
  assert.equal(continuousReachable([0.436666667, 0, 0], [0.37, 0, 0], 1, 1, 0.45, 0.08), true,
    "Astra #12: valid continuous quadratic braking must be accepted");
  assert.equal(continuousReachable([0.405, 0, 0], [0.25, 0, 0], 2, 2, 0.45, 0.08), true,
    "Subagent #4: valid cruise-then-brake must be accepted");
  const f19 = boundedMotionTrajectory([
    {center: [0, 0, 5], timestamp: 0, covariance: [[1e-8,0,0],[0,1e-8,0],[0,0,1e-8]]},
    {center: [0.45, 0, 5], timestamp: 1000, covariance: [[1e-8,0,0],[0,1e-8,0],[0,0,1e-8]]},
    {center: [0.82, 0, 5], timestamp: 2000, covariance: [[1e-8,0,0],[0,1e-8,0],[0,0,1e-8]]}
  ], {maxSpeedKmS: 0.45, maxAccelerationKmS2: 0.08});
  assert.equal(f19, null, "F19: impossible braking deceleration rejected");
  const badTurn = boundedMotionTrajectory([
    {center: [0, 0, 5], timestamp: 0, covariance: [[1e-8,0,0],[0,1e-8,0],[0,0,1e-8]]},
    {center: [0.45, 0, 5], timestamp: 1000, covariance: [[1e-8,0,0],[0,1e-8,0],[0,0,1e-8]]},
    {center: [0.45 + 0.45 * Math.cos(0.15), 0.45 * Math.sin(0.15), 5], timestamp: 2000, covariance: [[1e-8,0,0],[0,1e-8,0],[0,0,1e-8]]}
  ], {maxSpeedKmS: 0.45, maxAccelerationKmS2: 0.08});
  assert.equal(badTurn, null, "Astra #13: impossible saturated direction turn rejected");

  const defs3 = MULTI_TX.slice(0, 3);
  const cfg025 = {location: {rx: RX}, process: {data: {cpi: 0.25}, multi_illuminator: {enabled: true, illuminators: defs3}, tracker: {initiate: {M: 3, N: 6}, delete: 3}}};
  const fuserStat = new MultiIlluminatorTrackFuser(cfg025);
  const statPt = geographicPoint3d(RX, [10, 10, 5]);
  let statRes;
  for (let i = 0; i < 4; i += 1) {
    statRes = fuserStat.update(makeCohort(defs3, [{point: statPt, vel: [0.22, 0.22, 0]}], i, RX, 1, 0.25));
  }
  assert.equal(statRes.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 0,
    "Astra #4a: stationary target with 311 m/s Doppler rejected at 0.25s CPI");

  const fuserZeroDop = new MultiIlluminatorTrackFuser(cfg025);
  let zeroRes;
  for (let i = 0; i < 6; i += 1) {
    const pt = geographicPoint3d(RX, [10 + i * 0.3, 10, 5]);
    zeroRes = fuserZeroDop.update(makeCohort(defs3, [{point: pt, dopplerOverride: 0}], i, RX, 1, 1.0));
  }
  assert.equal(zeroRes.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 0,
    "Astra #4b: 300 m/s moving target with zero Doppler rejected");

  const fuserDup = new MultiIlluminatorTrackFuser(cfg025);
  const dupEv = {capture_epoch_exact: "1", support_sequences_exact: ["8", "7", "6", "5"]};
  let dupRes;
  for (let i = 0; i < 4; i += 1) {
    dupRes = fuserDup.update(makeCohort(defs3, [{point: statPt, vel: [0, 0, 0], measurementEvidence: dupEv}], i));
  }
  assert.equal(dupRes.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 0,
    "Astra #6: repeated native support_sequences_exact must not confirm FUSED_ACTIVE");
});

test("F21-F30/Astra#15-#21: N-node federation restarts, alignment pre-filtering, startup missing lane, and timestamp mismatch", () => {
  const badObs = channelObservation({
    nodeId: "n1", serverSessionId: "s1", configRevision: "r1", id: "ch1",
    receiver: RX, transmitter: MULTI_TX[0].transmitter, frequencyHz: 551e6, sampleRateHz: 6.144e6, cpiSeconds: 0.5,
    frame: {timestamp: 100000, tracks: {timestamp: 99500, data: []}}
  });
  assert.equal(badObs, null, "Astra #18: mismatched frame.timestamp vs tracks.timestamp must be rejected");

  const cfg = {location: {rx: RX}, process: {data: {cpi: 1.0}, multi_illuminator: {enabled: true, illuminators: []}}};
  const target = geographicPoint3d(RX, [10, 12, 6]);
  const makeCh = (node, def, ts, idx, opts = {}) => {
    const dKm = excessPath3d(localPoint3d(RX, target), localPoint3d(RX, def.transmitter));
    return {
      id: def.id, source_key: `${node}:${def.id}`, node_id: node,
      receiver: RX, transmitter: def.transmitter,
      frequency_hz: def.frequency_hz, delay_reference_sample_rate_hz: def.output_sample_rate_hz,
      cpi_seconds: opts.cpi ?? 1.0,
      measurement_time: opts.timing ?? {basis: "producer-bounded-event-time", uncertainty_ms: (opts.cpi ?? 1.0) * 500},
      altitude_datum: "WGS84-ellipsoid", delay_units: "bins-at-delay-reference-sample-rate", doppler_units: "hz-positive-closing",
      timestamp: ts,
      lineage: {epoch: opts.epoch ?? "1", first_sample: String(idx * 1000), end_sample: String((idx + 1) * 1000)},
      tracks: {timestamp: ts, data: [{id: `${def.id}-1`, state: "ACTIVE", delay: dKm / (C / def.output_sample_rate_hz), doppler: 0}]}
    };
  };
  const fed = new FederatedGeographicFusion(cfg);
  let res;
  for (let i = 1; i <= 3; i += 1) {
    const ts = 200000 + i * 1000;
    res = fed.update([{
      schema: "vectorwarp-radar-observation-bundle-v1", node_id: "nodeA",
      server_session_id: "sA", config_revision: "r1", generated_at: ts + 50, federation_local: true,
      geographic_provenance: {mode: "live", replay: false},
      federation_transport: {request_started_at: ts + 60, received_at: ts + 70},
      channels: MULTI_TX.slice(0, 3).map(d => makeCh("nodeA", d, ts, i))
    }], ts + 70);
  }
  assert.equal(res.tracks[0].state, "FUSED_ACTIVE");
  const beforeFrames = res.tracks[0].supporting_frames;
  const ts4 = 204000;
  const resAdd = fed.update([
    {schema: "vectorwarp-radar-observation-bundle-v1", node_id: "nodeA", server_session_id: "sA", config_revision: "r1",
      generated_at: ts4 + 50, federation_local: true, geographic_provenance: {mode: "live", replay: false},
      federation_transport: {request_started_at: ts4 + 60, received_at: ts4 + 70},
      channels: MULTI_TX.slice(0, 3).map(d => makeCh("nodeA", d, ts4, 4))},
    {schema: "vectorwarp-radar-observation-bundle-v1", node_id: "nodeB", server_session_id: "sB", config_revision: "r1",
      generated_at: ts4 + 50, federation_local: false, geographic_provenance: {mode: "live", replay: false},
      federation_transport: {request_started_at: ts4 + 60, received_at: ts4 + 70},
      channels: [makeCh("nodeB", MULTI_TX[3], ts4, 4)]}
  ], ts4 + 70);
  assert.ok(resAdd.tracks[0].supporting_frames > beforeFrames, "F27: additive source preserves track support");

  const ts5 = 205000;
  const resRestart = fed.update([
    {schema: "vectorwarp-radar-observation-bundle-v1", node_id: "nodeA", server_session_id: "sA", config_revision: "r1",
      generated_at: ts5 + 50, federation_local: true, geographic_provenance: {mode: "live", replay: false},
      federation_transport: {request_started_at: ts5 + 60, received_at: ts5 + 70},
      channels: MULTI_TX.slice(0, 3).map(d => makeCh("nodeA", d, ts5, 5))},
    {schema: "vectorwarp-radar-observation-bundle-v1", node_id: "nodeB", server_session_id: "sB", config_revision: "r1",
      generated_at: ts5 + 50, federation_local: false, geographic_provenance: {mode: "live", replay: false},
      federation_transport: {request_started_at: ts5 + 60, received_at: ts5 + 70},
      channels: [makeCh("nodeB", MULTI_TX[3], ts5, 1, {epoch: "2"})]}
  ], ts5 + 70);
  assert.equal(resRestart.tracks[0].supporting_frames, 1, "Astra #15: peer epoch change resets track lineage");

  const hist = new IlluminatorFrameHistory({maxFramesPerIlluminator: 8});
  const emittedLengths = [];
  for (let i = 0; i < 4; i += 1) {
    for (const id of ["a", "b", "c"]) {
      hist.add({id, timestamp: 1000 + i * 500, capture_sample_position_available: true,
        capture_epoch: 1, capture_first_input_sample: i * 1000, capture_end_input_sample: (i + 1) * 1000});
      const c = hist.latestCohort(["a", "b", "c", "d"], {allowPartialWhenLagged: true});
      if (c) emittedLengths.push(c.length);
    }
  }
  assert.ok(emittedLengths.length >= 2 && emittedLengths.every(len => len === 3),
    `Astra #17: expected settled 3-lane cohorts, got ${JSON.stringify(emittedLengths)}`);

  const localActive = {available: true, capture_epoch_verified: true, operational_localization: true, tracks: [{id: "F0001", state: "FUSED_ACTIVE"}]};
  const fedExpiredCoast = {available: true, alignment_qualified: true, operational_localization: false,
    tracks: [{id: "F0002", state: "FUSED_COASTING", bounded_coast: false, coast_age_seconds: 6}],
    federation: {external_source_contributing: true}};
  assert.equal(selectFusedTrackerSnapshot({federated: fedExpiredCoast, localFused: localActive}), localActive,
    "Astra #20: expired invisible federated coast must not override active local track");
});

test("Astra#23-#32: coherent survival/threshold parity, epochBySource fading, scalar bearing rejection, and cooperative CPI dedup", () => {
  const thr = independentCfarSumThreshold(1.11e-20, [1, 1]);
  assert.ok(thr >= 1.8e20);
  const surv = independentCfarSumSurvival(thr, [1, 1]);
  assert.ok(Math.abs(surv - 1.11e-20) / 1.11e-20 < 1e-6, `Astra #29: survival ${surv} must match 1.11e-20`);
  assert.doesNotThrow(() => independentCfarSumThreshold(Number.MIN_VALUE, [32, 32]),
    "Subagent #8: Number.MIN_VALUE must not underflow log(pfa/k)");

  const cf = new CoherentMultisiteFuser({receiver: RX, m: 3, n: 6, defaultTrainingCells: 32});
  const p0 = [12, 16, 6], v = [0.16, -0.04, 0];
  let lastC;
  for (let step = 0; step < 5; step += 1) {
    const p = [p0[0] + v[0] * step * 0.5, p0[1] + v[1] * step * 0.5, p0[2]];
    const sites = step % 2 === 0 ? MULTI_TX.slice(0, 4) : MULTI_TX.slice(0, 3);
    const ts = 50000 + step * 500;
    const channels = sites.map(d => {
      const txPt = localPoint3d(RX, d.transmitter);
      const rRx = Math.hypot(...p), dTx = p.map((x, k) => x - txPt[k]), rTx = Math.hypot(...dTx);
      const rr = (p[0] / rRx + dTx[0] / rTx) * v[0] + (p[1] / rRx + dTx[1] / rTx) * v[1];
      return {
        source_key: `n1:${d.id}`, node_id: "n1", receiver: RX, transmitter: d.transmitter,
        frequency_hz: d.frequency_hz, sample_rate_hz: d.output_sample_rate_hz, cpi_seconds: 0.5,
        timestamp: ts, lineage: {epoch: 1, first_sample: step * 1000, end_sample: (step + 1) * 1000},
        candidates: [{excess_km: excessPath3d(p, txPt), range_rate_km_s: rr, snr_linear: 20, training_cells: 32}]
      };
    });
    lastC = cf.update({schema: "vectorwarp-coherent-candidates-v1", node_id: "n1", channels}, ts);
  }
  assert.ok(lastC.tracks.some(tr => tr.state === "COHERENT_MULTISITE_ACTIVE"),
    "Astra #25 / Subagent #3: 4-site coherent track with 4th site fading must confirm");

  const cfSlide = new CoherentMultisiteFuser({receiver: RX, m: 3, n: 5});
  const mk7 = (ts, f, e) => MULTI_TX.slice(0, 3).map(d => ({
    source_key: `n1:${d.id}`, node_id: "n1", receiver: RX, transmitter: d.transmitter,
    frequency_hz: d.frequency_hz, sample_rate_hz: d.output_sample_rate_hz, cpi_seconds: 0.5,
    timestamp: ts, lineage: {epoch: 1, first_sample: f, end_sample: e},
    candidates: [{excess_km: 15, range_rate_km_s: 0.1, snr_linear: 9, training_cells: 32}]
  }));
  cfSlide.update({schema: "vectorwarp-coherent-candidates-v1", node_id: "n1", channels: mk7(10000, 1, 8)}, 10000);
  const s7 = cfSlide.update({schema: "vectorwarp-coherent-candidates-v1", node_id: "n1", channels: mk7(10500, 2, 9)}, 10500);
  assert.ok(s7.rejected_channels.every(r => r.reason === "insufficient-sample-advance"),
    "Astra #28: 1/7 = 14.3% slide must be rejected");

  const coop = new CooperativeDetectionTracker({m: 2, n: 4, cpiSeconds: 0.5, deleteAfter: 2});
  const sA = {node: "A", key: "A:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6,
    receiver: {...RX, site_id: "R1"}, transmitter: {...MULTI_TX[0].transmitter, site_id: "T1"}};
  const sBFar = {node: "B", key: "B:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6,
    receiver: {...RX, site_id: "R1"}, transmitter: {...MULTI_TX[1].transmitter, site_id: "T1"}};
  coop.update([sA], [{source: "A:1", frame: {timestamp: 1000, delay: [12], doppler: [50], snr: [15]}}], 1000);
  const rFar = coop.update([sBFar], [{source: "B:1", frame: {timestamp: 1500, delay: [12], doppler: [50], snr: [15]}}], 1500);
  assert.equal(rFar.tracks.filter(t => t.state === "COOPERATIVE_ACTIVE").length, 0,
    "Astra #30: contradictory physical transmitter reusing site_id across updates must not confirm");

  const sB = {node: "B", key: "B:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: MULTI_TX[0].transmitter};
  const coopMiss = new CooperativeDetectionTracker({m: 2, n: 4, cpiSeconds: 0.5, deleteAfter: 2});
  coopMiss.update([sA, sB], [{source: "A:1", frame: {timestamp: 1000, delay: [12], doppler: [50], snr: [15]}}], 1000);
  coopMiss.update([sA, sB], [{source: "B:1", frame: {timestamp: 1500, delay: [12], doppler: [50], snr: [15]}}], 1500);
  let rM;
  for (let k = 1; k <= 4; k += 1) {
    rM = coopMiss.update([sA, sB], [{source: k % 2 ? "A:1" : "B:1", frame: {timestamp: 2000 + k, delay: [], doppler: [], snr: []}}], 2000 + k);
  }
  assert.equal(rM.tracks.length, 1, "Astra #31: 4 empty polls 1 ms apart within one CPI must not delete track");
  assert.equal(rM.tracks[0].misses, 1);
});

test("Astra#11,#34/Subagent#2,#16: global min-cost bipartite ADS-B matching and radar coast inspector fields", () => {
  const fused = {
    available: true, operational_localization: true, timestamp: 10000,
    tracks: [
      {id: "F0001", state: "FUSED_ACTIVE", latitude: 0, longitude: -0.04, altitude: 6000},
      {id: "F0002", state: "FUSED_ACTIVE", latitude: 0, longitude: 0.001, altitude: 6000},
      {id: "F0003", state: "FUSED_ACTIVE", latitude: 0, longitude: 0.041, altitude: 6000}
    ]
  };
  const val = validateFusionAgainstAdsb(fused, {aircraft: [
    {hex: "aaa111", lat: 0, lon: 0.0, alt_geom: 6000 / 0.3048},
    {hex: "bbb222", lat: 0, lon: 0.04, alt_geom: 6000 / 0.3048}
  ]});
  assert.equal(val.matched_candidates, 2);
  assert.deepEqual(val.matches.map(m => m.candidate_id).sort(), ["F0002", "F0003"],
    "Astra #11 / Subagent #2: must match optimal low-cost candidates regardless of order");
  assert.ok(val.error_km.maximum < 0.25, `Expected < 0.25 km, got ${val.error_km.maximum}`);

  const coastTrack = {id: "F0002", track_key: "inst1:F0002", state: "FUSED_COASTING", bounded_coast: true, coast_age_seconds: 2.4, local_east_km: 5, local_north_km: 6, altitude: 5000, contributors: []};
  const horizTrack = {id: "F0003", track_key: "inst1:F0003", state: "FUSED_HORIZONTAL_ACTIVE", localization_mode: "horizontal-only", altitude_resolved: false, altitude: null, velocity_up_km_s: -6.6, local_east_km: 7, local_north_km: 8, contributors: []};
  const recs = fusionAircraft.aircraft([], {available: true, capture_epoch_verified: true, horizontal_localization: true, tracks: [coastTrack, horizTrack]}, RX);
  const coastRec = recs.find(r => r.id === "radar:F0002");
  assert.equal(coastRec.coasting, true);
  assert.equal(typeof coastRec.ageSeconds, "number", "Astra #34: coasting radar record must include numeric ageSeconds");
  assert.equal(coastRec.ageSeconds.toFixed(0), "2");
  const mapped = fusionAircraft.mapAircraft([], {available: true, capture_epoch_verified: true, horizontal_localization: true, tracks: [coastTrack, horizTrack]}, RX);
  assert.equal(mapped.find(a => a.id === "radar:F0002").radar_track_id, "F0002", "Subagent #16: bounded coast sets radar_track_id");
  assert.equal(mapped.find(a => a.id === "radar:F0003").radar_track_id, "F0003", "Subagent #16: horizontal-only sets radar_track_id");
  assert.equal(mapped.find(a => a.id === "radar:F0003").geom_rate, null, "Astra #5 / Subagent #7: horizontal-only geom_rate must be null");
});
