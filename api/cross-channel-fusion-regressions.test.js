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
  independentCfarSumThreshold, independentCfarSumSurvival, sidakCalibratedPfa,
  CoherentMultisiteFuser, buildCoherentCandidatesBundle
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
  for (const n of [3, 4, 5, 6, 7, 8]) {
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
  // Keep TX1 & TX2 active on a disjoint far-away target so groups.length === 4 and TX3+TX4
  // genuinely exercise pairGroups[siteIndex] indexing without borrowing TX1/TX2 corroboration.
  const farTgt = geographicPoint3d(RX, [-55, -50, 9]);
  const farFrames = makeCohort(defs4.slice(0, 2), [{point: farTgt}]);
  frames2[0].tracks.data = farFrames[0].tracks.data;
  frames2[1].tracks.data = farFrames[1].tracks.data;
  const envRes = fuseTrackCohort(frames2, cfg4);
  const tx34Cands = envRes.position_candidates.filter(cand => {
    const ids = new Set((cand.contributors || []).map(c => c.illuminator));
    return ids.has("TX3") && ids.has("TX4");
  });
  assert.ok(tx34Cands.length >= 1, "Astra #33: TX3+TX4 pair must produce an envelope candidate");
  for (const cand of tx34Cands) {
    const corrIds = new Set((cand.corroborating_contributors || []).map(c => c.illuminator));
    assert.ok(!corrIds.has("TX1") && !corrIds.has("TX2"),
      "Astra #33: TX3+TX4 envelope must never borrow corroboration from unrelated TX1/TX2");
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


test("Round3/Astra#1-#11: Doppler reversal, duplicate expiry, depth-4 sliding, 5ch LM dedup, envelope bisection, motion bounds, updateConfig, exact lineage, 16ch fast-path", () => {
  const defs3 = MULTI_TX.slice(0, 3);
  const statPt = geographicPoint3d(RX, [10, 12, 6]);

  // Astra #1: alternating +0.22 / -0.22 km/s velocity reversal must NOT confirm
  for (const cpi of [0.25, 0.5, 1.0, 2.0]) {
    const fuser = new MultiIlluminatorTrackFuser({
      location: {rx: RX},
      process: {data: {cpi}, multi_illuminator: {enabled: true, illuminators: defs3}, tracker: {initiate: {M: 3, N: 6}, delete: 3}}
    });
    let res;
    for (let i = 0; i < 4; i += 1) {
      const sign = i % 2 === 0 ? 1 : -1;
      res = fuser.update(makeCohort(defs3, [{point: statPt, vel: [sign * 0.22, sign * 0.22, 0]}], i, RX, 1, cpi));
    }
    assert.equal(res.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 0,
      `Astra #1: alternating Doppler reversal at CPI=${cpi}s must not confirm`);
  }

  // Astra #2: repeated evidence after confirmation must age and expire track (not sustain forever)
  {
    const fuser = new MultiIlluminatorTrackFuser({
      location: {rx: RX},
      process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}, tracker: {initiate: {M: 3, N: 6}, delete: 3}}
    });
    let res;
    for (let i = 0; i < 3; i += 1) {
      res = fuser.update(makeCohort(defs3, [{
        point: statPt, vel: [0, 0, 0],
        measurementEvidence: {epoch_exact: "1", support_sequences_exact: [String(i + 1)]}
      }], i, RX, 1, 0.5));
    }
    assert.equal(res.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1);
    for (let i = 3; i < 12; i += 1) {
      res = fuser.update(makeCohort(defs3, [{
        point: statPt, vel: [0, 0, 0],
        measurementEvidence: {epoch_exact: "1", support_sequences_exact: ["3"]}
      }], i, RX, 1, 0.5));
    }
    assert.equal(res.tracks.length, 0, "Astra #2: 9 repeated sequences must age out and delete active track");
  }

  // Subagent #2: depth-4 sliding support_sequences_exact ([4..1], [5..2], ..., [12..9]) MUST confirm
  {
    const fuser = new MultiIlluminatorTrackFuser({
      location: {rx: RX},
      process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}, tracker: {initiate: {M: 3, N: 6}, delete: 3}}
    });
    let res;
    for (let i = 0; i < 9; i += 1) {
      const seqs = [String(i + 4), String(i + 3), String(i + 2), String(i + 1)];
      res = fuser.update(makeCohort(defs3, [{
        point: statPt, vel: [0, 0, 0],
        measurementEvidence: {epoch_exact: "1", support_sequences_exact: seqs}
      }], i, RX, 1, 0.5));
    }
    assert.equal(res.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1,
      "Subagent #2: depth-4 sliding native sequences must confirm once 3 disjoint windows elapse");
  }

  // Astra #4: 5-transmitter numerical LM self-competition must consolidate and qualify
  {
    const tx9 = {id: "TX9", enabled: true, frequency_hz: 563e6, output_sample_rate_hz: 6.144e6,
      transmitter: geographicPoint3d(RX, [20, 0, 0.25])};
    const tx13 = {id: "TX13", enabled: true, frequency_hz: 569e6, output_sample_rate_hz: 6.144e6,
      transmitter: geographicPoint3d(RX, [20 * Math.cos(3), 20 * Math.sin(3), 0.25])};
    const defs5 = [MULTI_TX[2], MULTI_TX[3], MULTI_TX[4], tx9, tx13];
    const cfg5 = {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs5}}};
    const res5 = fuseTrackCohort(makeCohort(defs5, [{point: statPt}]), cfg5);
    assert.equal(res5.operational_localization, true,
      "Astra #4: 5-tx equivalent LM minima must consolidate instead of self-competing");
    assert.equal(res5.hypotheses.filter(h => h.resolved).length, 1);
  }

  // Astra #5: horizontal profiling must NOT certify an underestimated envelope exceeding 2.0 km
  {
    const defs4 = MULTI_TX.slice(0, 4);
    const cfg4 = {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs4}}};
    const edgePt = geographicPoint3d(RX, [-42.056, -37.334, 1.494]);
    const res = fuseTrackCohort(makeCohort(defs4, [{point: edgePt}]), cfg4);
    for (const h of res.hypotheses) {
      if (h.horizontal_qualified) {
        assert.ok(h.horizontal_profile_radius_km <= 2.0,
          "Astra #5: qualified horizontal hypothesis must have conservative profile radius <= 2.0 km");
      }
    }
    const nonResolved = res.hypotheses.filter(h => !h.resolved);
    assert.equal(nonResolved.filter(h => h.horizontal_qualified).length, 0,
      "Astra #5: [-42.056,-37.334,1.494] exceeds 2.0 km true profile radius and must not certify horizontally");
  }

  // Astra #6, #7, #8 / Subagent #3: Cauchy-Schwarz turn, 3-interval kernel, and valid direction reversal
  {
    const s = 0.4498;
    const v0 = [s, 0, 0];
    const v1 = [s * Math.cos(0.154), s * Math.sin(0.154), 0];
    assert.equal(continuousReachable(v0, v1, 1, 1, 0.45, 0.08), false,
      "Astra #6: impossible high-speed turn must be rejected by Cauchy-Schwarz compensating-mean bound");
    const osc = boundedMotionTrajectory([
      {center: [0, 0, 5], timestamp: 0, covariance: [[1e-10,0,0],[0,1e-10,0],[0,0,1e-10]]},
      {center: [0.037, 0, 5], timestamp: 1000, covariance: [[1e-10,0,0],[0,1e-10,0],[0,0,1e-10]]},
      {center: [0, 0, 5], timestamp: 2000, covariance: [[1e-10,0,0],[0,1e-10,0],[0,0,1e-10]]},
      {center: [0.037, 0, 5], timestamp: 3000, covariance: [[1e-10,0,0],[0,1e-10,0],[0,0,1e-10]]}
    ], {maxSpeedKmS: 0.45, maxAccelerationKmS2: 0.08});
    assert.equal(osc, null, "Astra #7: globally impossible [0, 0.037, 0, 0.037] oscillation rejected");
    assert.equal(continuousReachable([0.1, 0, 0], [0.02, 0, 0], 0.5, 2, 0.1, 0.08), true,
      "Astra #8 / Subagent #3: valid deceleration through zero to negative final velocity must be accepted");
  }

  // Astra #9: updateConfig refreshes dependent trackers and resets when existing transmitter moves
  {
    const fuser = new MultiIlluminatorTrackFuser({
      location: {rx: RX},
      process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}, tracker: {initiate: {M: 3, N: 6}}}
    });
    for (let i = 0; i < 3; i += 1) fuser.update(makeCohort(defs3, [{point: statPt}], i));
    assert.equal(fuser.snapshot().tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1);
    const movedDefs = defs3.map((d, i) => i === 0 ?
      {...d, transmitter: {...d.transmitter, latitude: d.transmitter.latitude + 1.0}} : d);
    fuser.updateConfig({
      location: {rx: RX},
      process: {data: {cpi: 2.0}, multi_illuminator: {enabled: true, illuminators: movedDefs}, tracker: {initiate: {M: 6, N: 8}}}
    });
    assert.equal(fuser.m, 6);
    assert.equal(fuser.crossFrequencySupport.m, 6);
    assert.equal(fuser.envelopePersistence.required, 6);
    assert.equal(fuser.envelopePersistence.cpiSeconds, 2.0);
    assert.equal(fuser.snapshot(), null, "Astra #9: moving an existing transmitter must reset stale active tracks");
  }

  // Astra #10: identical input_lineage exact identity must NOT confirm even if compatibility fields advance
  {
    const fuser = new MultiIlluminatorTrackFuser({
      location: {rx: RX},
      process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}, tracker: {initiate: {M: 3, N: 6}}}
    });
    let res;
    for (let i = 0; i < 3; i += 1) {
      const cohort = makeCohort(defs3, [{point: statPt}], i).map(f => ({
        ...f,
        input_lineage: {available: true, captureEpochExact: "1", firstInputSampleExact: "1000", endInputSampleExact: "2000"}
      }));
      res = fuser.update(cohort);
    }
    assert.equal((res.tracks || []).filter(t => t.state === "FUSED_ACTIVE").length, 0,
      "Astra #10: identical exact input_lineage must not advance confirmation when legacy fields advance");
  }
});

test("Round3/Astra#3,#12-#17,#19-#24: replay isolation, outlier cohort, coherent reset/equal-time/truncation/eligibility/CFAR, cooperative registry/expiry/misses, history stall, display eligibility", () => {
  const target = geographicPoint3d(RX, [10, 12, 6]);

  // Astra #12: 1 advancing timing outlier 1,500 ms ahead must NOT wipe 3 mutually aligned healthy sources
  {
    const cfg = {location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: []}}};
    const fed = new FederatedGeographicFusion(cfg, {maximumSkewMs: 1250});
    const mkCh = (node, def, ts) => {
      const dKm = excessPath3d(localPoint3d(RX, target), localPoint3d(RX, def.transmitter));
      return {
        source_key: `${node}:${def.id}`, node_id: node, receiver: RX, transmitter: def.transmitter,
        frequency_hz: def.frequency_hz, delay_reference_sample_rate_hz: def.output_sample_rate_hz,
        cpi_seconds: 0.5, timestamp: ts,
        measurement_time: {basis: "producer-bounded-event-time", uncertainty_ms: 5},
        altitude_datum: "WGS84-ellipsoid", delay_units: "bins-at-delay-reference-sample-rate", doppler_units: "hz-positive-closing",
        lineage: {epoch: "1", first_sample: "1000", end_sample: "2000"},
        tracks: {timestamp: ts, data: [{id: `${def.id}-t0`, state: "ACTIVE",
          delay: dKm / (C / def.output_sample_rate_hz), doppler: 0, measured: true, source: "radar"}]}
      };
    };
    const res = fed.update([
      {schema: "vectorwarp-radar-observation-bundle-v1", node_id: "n1", server_session_id: "s1", config_revision: "r1",
        generated_at: 100000, federation_transport: {request_started_at: 99998, received_at: 100000},
        channels: [mkCh("n1", MULTI_TX[0], 100000), mkCh("n1", MULTI_TX[1], 100000), mkCh("n1", MULTI_TX[2], 100000)]},
      {schema: "vectorwarp-radar-observation-bundle-v1", node_id: "n2", server_session_id: "s2", config_revision: "r1",
        generated_at: 101500, federation_transport: {request_started_at: 101498, received_at: 101500},
        channels: [mkCh("n2", MULTI_TX[3], 101500)]}
    ], 101500);
    assert.equal(res.available, true, "Astra #12: 3 aligned channels must survive 1 timing outlier 1,500 ms ahead");
    assert.equal(res.hypotheses.filter(h => h.resolved).length, 1);
  }

  // Astra #22 / Subagent #5: stalled lane C drops requiredPartial 3->2 and ingestion-order epoch ranking works
  {
    const hist = new IlluminatorFrameHistory({maxFramesPerIlluminator: 8});
    const mkF = (id, epoch, first, end) => ({
      id, timestamp: 100000 + end,
      capture_sample_position_available: true, capture_epoch: epoch,
      capture_first_input_sample: first, capture_end_input_sample: end
    });
    for (const id of ["a", "b", "c"]) hist.add(mkF(id, 1, 0, 1000));
    assert.equal(hist.latestCohort(["a", "b", "c"], {allowPartialWhenLagged: true}).length, 3);
    // Channel c stops; a and b advance two more intervals
    for (const id of ["a", "b"]) hist.add(mkF(id, 1, 1000, 2000));
    for (const id of ["a", "b"]) hist.add(mkF(id, 1, 2000, 3000));
    const partial = hist.latestCohort(["a", "b", "c"], {allowPartialWhenLagged: true});
    assert.ok(partial && partial.length === 2 && partial[0].capture_first_input_sample === 1000,
      "Astra #22: surviving lanes a+b must advance once lane c stops");

    // Epoch ranking registered at ingestion time
    const hist2 = new IlluminatorFrameHistory({maxFramesPerIlluminator: 8});
    for (const id of ["b", "c", "d"]) hist2.add(mkF(id, 10, 0, 1000));
    for (const id of ["b", "c", "d"]) hist2.add(mkF(id, 10, 1000, 2000));
    for (const id of ["a", "b", "c", "d"]) hist2.add(mkF(id, 20, 0, 1000));
    const latest = hist2.latestCohort(["a", "b", "c", "d"], {allowPartialWhenLagged: true});
    assert.equal(latest.length, 4);
    assert.equal(latest[0].capture_epoch, 20, "Subagent #5: newer ingestion epoch 20 must win over older epoch 10");
  }

  // Astra #23: selection and ADS-B validation eligibility
  {
    const localCand = {available: true, capture_epoch_verified: true, tracks: [{id: "L1", state: "FUSED_CANDIDATE"}]};
    const peerCoast = {available: true, capture_epoch_verified: true, tracks: [{id: "P1", state: "FUSED_COASTING", bounded_coast: true, coast_age_seconds: 2}]};
    assert.equal(selectFusedTrackerSnapshot({localFused: localCand, peerFused: peerCoast}), peerCoast,
      "Astra #23a: verified displayable peer coast must beat local candidate-only snapshot");
    const disqFed = {available: true, alignment_qualified: true, operational_localization: true,
      federation: {external_source_contributing: true},
      tracks: [{id: "F1", state: "FUSED_ACTIVE", qualification: {qualified: false}}]};
    const validLocal = {available: true, capture_epoch_verified: true, operational_localization: true,
      tracks: [{id: "L2", state: "FUSED_ACTIVE", qualification: {qualified: true}}]};
    assert.equal(selectFusedTrackerSnapshot({federated: disqFed, localFused: validLocal}), validLocal,
      "Astra #23b: disqualified federated track must not override valid local active track");
    const valExpired = validateFusionAgainstAdsb({
      available: true, timestamp: 10000,
      tracks: [
        {id: "EXP", state: "FUSED_COASTING", bounded_coast: true, coast_age_seconds: 6.0, latitude: 0, longitude: 0, altitude: 5000},
        {id: "ACT", state: "FUSED_ACTIVE", latitude: 0, longitude: 0.001, altitude: 5000}
      ]
    }, {aircraft: [{hex: "abc123", lat: 0, lon: 0, alt_geom: 5000 / 0.3048}]});
    assert.equal(valExpired.matches.length, 1);
    assert.equal(valExpired.matches[0].candidate_id, "ACT",
      "Astra #23c: expired 6s coast must not steal ADS-B match from active track");
  }

  // Astra #3, #14, #15, #16, #24 / Subagent #1: CoherentMultisiteFuser fixes
  {
    const cf = new CoherentMultisiteFuser({}, {receiver: RX});
    const mkBundle = (ts, f, e, extra = {}) => ({
      schema: "vectorwarp-coherent-candidates-v1", node_id: "n1", ...extra,
      channels: MULTI_TX.slice(0, 3).map(d => ({
        source_key: `n1:${d.id}`, node_id: "n1", receiver: RX, transmitter: d.transmitter,
        frequency_hz: d.frequency_hz, sample_rate_hz: d.output_sample_rate_hz, cpi_seconds: 0.5,
        timestamp: ts, lineage: {epoch: "1", first_sample: String(f), end_sample: String(e)},
        candidates: [{excess_km: 15, range_rate_km_s: 0.1, snr_linear: 20, training_cells: 32}]
      }))
    });
    // Astra #3: replay bundle rejected in live mode
    const repRej = cf.update([mkBundle(100000, 0, 1000000, {replay: true})], 100000);
    assert.equal(repRej.accepted_channels.length, 0);
    assert.ok(repRej.rejected_channels.some(r => r.reason === "replay-bundle-rejected-in-live-mode"),
      "Astra #3: replay-marked coherent bundle must be rejected in live mode");
    // Astra #14 / Subagent #1: reset() clears lastAcceptedReferenceTimestamp without throwing emptyResult
    cf.update([mkBundle(101500, 0, 1000000)], 101500);
    cf.reset();
    const afterReset = cf.update([mkBundle(100500, 0, 1000000)], 102000);
    assert.equal(afterReset.accepted_channels.length, 3,
      "Astra #14 / Subagent #1: post-reset update at earlier timestamp must succeed without TypeError");
    // Astra #15: equal-time cohort from a new node population rejected cleanly without charging misses
    const mkNodeBundle = (nodeId, ts, f, e) => ({
      schema: "vectorwarp-coherent-candidates-v1", node_id: nodeId,
      channels: MULTI_TX.slice(0, 3).map(d => ({
        source_key: `${nodeId}:${d.id}`, node_id: nodeId, receiver: RX, transmitter: d.transmitter,
        frequency_hz: d.frequency_hz, sample_rate_hz: d.output_sample_rate_hz, cpi_seconds: 0.5,
        timestamp: ts, lineage: {epoch: "1", first_sample: String(f), end_sample: String(e)},
        candidates: [{excess_km: 15, range_rate_km_s: 0.1, snr_linear: 20, training_cells: 32}]
      }))
    });
    const eqRes = cf.update([mkNodeBundle("n2", 100500, 0, 1000000)], 102100);
    assert.equal(eqRes.accepted_channels.length, 0);
    assert.ok(eqRes.rejected_channels.some(r => r.reason === "non-advancing-event-timestamp"),
      "Astra #15: equal-time coherent cohort rejected cleanly without advancing misses");
    // Astra #16: buildCoherentCandidatesBundle reports candidates_truncated when raw > cap
    const manyDets = {
      timestamp: 100000,
      delay: Array.from({length: 33}, (_, i) => 10 + i * 0.01),
      doppler: Array.from({length: 33}, () => 50),
      snr: Array.from({length: 33}, (_, i) => 15 + i * 0.1)
    };
    const bCfg = {location: {rx: RX, tx: MULTI_TX[0].transmitter}, capture: {fc: 551e6, fs: 6.144e6},
      process: {data: {cpi: 0.5}, detection: {ntrain: 16}}};
    const bundle = buildCoherentCandidatesBundle({
      nodeId: "n1", serverSessionId: "s1", configRevision: "r1",
      config: bCfg, primaryDetections: manyDets, maxCandidatesPerChannel: 32
    });
    assert.equal(bundle.channels[0].candidates.length, 32);
    assert.equal(bundle.channels[0].raw_candidate_count, 33);
    assert.equal(bundle.channels[0].candidates_truncated, true,
      "Astra #16: producer truncation beyond maxCandidatesPerChannel must be flagged");
    // Astra #24: extreme representable CFAR threshold succeeds
    const thr = independentCfarSumThreshold(1.5e-308, [1, 1]);
    assert.ok(Number.isFinite(thr) && thr > 1e308 && thr < 1.5e308,
      `Astra #24: independentCfarSumThreshold(1.5e-308, [1,1]) should be ~1.333e308, got ${thr}`);
  }

  // Astra #19, #20, #21 / Subagent #4: CooperativeDetectionTracker fixes
  {
    // #19: unlabelled midpoint A cannot bridge conflicting explicit site IDs B(X) and C(Y)
    const coop19 = new CooperativeDetectionTracker({m: 2, n: 4, coLocationRadiusM: 100, cpiSeconds: 0.5});
    const txMid = {latitude: 40.3, longitude: -79.8, altitude: 500};
    const txN = {latitude: 40.3 + 80 / 111320, longitude: -79.8, altitude: 500};
    const txS = {latitude: 40.3 - 80 / 111320, longitude: -79.8, altitude: 500};
    const sA = {node: "A", key: "A:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: txMid};
    const sB = {node: "B", key: "B:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: txN, transmitter_site_id: "X"};
    const sC = {node: "C", key: "C:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: txS, transmitter_site_id: "Y"};
    coop19.update([sA], [{source: "A:1", frame: {timestamp: 1000, delay: [], doppler: [], snr: []}}], 1000);
    coop19.update([sB], [{source: "B:1", frame: {timestamp: 1500, delay: [12], doppler: [50], snr: [15]}}], 1500);
    const rC = coop19.update([sC], [{source: "C:1", frame: {timestamp: 2000, delay: [12], doppler: [50], snr: [15]}}], 2000);
    assert.equal(rC.tracks.filter(t => t.state === "COOPERATIVE_ACTIVE").length, 0,
      "Astra #19 / Subagent #4: unlabelled midpoint must not bridge incompatible B(X) and C(Y)");

    // #20: expired corroboration must NOT confirm
    const coop20 = new CooperativeDetectionTracker({m: 3, n: 6, maximumCoastSeconds: 10, cpiSeconds: 0.5});
    const nA = {node: "A", key: "A:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: txMid};
    const nB = {node: "B", key: "B:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: txMid};
    coop20.update([nA, nB], [{source: "A:1", frame: {timestamp: 1000, delay: [12], doppler: [0], snr: [15]}}], 1000);
    coop20.update([nA, nB], [{source: "B:1", frame: {timestamp: 7000, delay: [12], doppler: [0], snr: [15]}}], 7000);
    const rExp = coop20.update([nA, nB], [{source: "B:1", frame: {timestamp: 13000, delay: [12], doppler: [0], snr: [15]}}], 13000);
    assert.equal(rExp.tracks.filter(t => t.state === "COOPERATIVE_ACTIVE").length, 0,
      "Astra #20: expired node A corroboration (>10s old) must not confirm COOPERATIVE_ACTIVE");

    // #21: empty frames from unrelated geometry 2 km away must NOT charge misses
    const coop21 = new CooperativeDetectionTracker({m: 2, n: 4, deleteAfter: 1, cpiSeconds: 0.5});
    const farTx = {latitude: 40.3 + 2000 / 111320, longitude: -79.8, altitude: 500};
    const nFar = {node: "C", key: "C:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: farTx};
    coop21.update([nA, nB], [{source: "A:1", frame: {timestamp: 1000, delay: [12], doppler: [0], snr: [15]}}], 1000);
    coop21.update([nA, nB], [{source: "B:1", frame: {timestamp: 1500, delay: [12], doppler: [0], snr: [15]}}], 1500);
    coop21.update([nFar], [{source: "C:1", frame: {timestamp: 2000, delay: [], doppler: [], snr: []}}], 2000);
    const rUnrel = coop21.update([nFar], [{source: "C:1", frame: {timestamp: 2500, delay: [], doppler: [], snr: []}}], 2500);
    assert.equal(rUnrel.tracks.filter(t => t.state === "COOPERATIVE_ACTIVE").length, 1,
      "Astra #21: empty frames from unrelated geometry 2 km away must not charge misses or delete active track");
  }
});


test("Round4/AstraC2,C3,H1-H13,M1-M5: full N=3..16 generalization, 16ch 2-target, exact motion/Doppler/lineage/replay/federation/coherent/cooperative/scope/CFAR regressions", () => {
  const mkRing = n => Array.from({length: n}, (_, j) => ({
    id: `R${j}`, enabled: true, frequency_hz: 500e6 + j * 6e6, output_sample_rate_hz: 6.144e6,
    transmitter: geographicPoint3d(RX, [20 * Math.cos(2.4 * j), 20 * Math.sin(2.4 * j), 0.1 * j])
  }));
  const mkRingCoh = (defs, tgts, idx = 0, cpi = 0.5) => defs.map(d => {
    const tx = localPoint3d(RX, d.transmitter);
    const ts = 100000 + Math.round(idx * cpi * 1000);
    return {
      id: d.id, sample_rate_hz: d.output_sample_rate_hz,
      capture_sample_position_available: true, capture_epoch: 1,
      capture_first_input_sample: 1000 + idx * 1000, capture_end_input_sample: 2000 + idx * 1000,
      timestamp: ts,
      tracks: {timestamp: ts, data: tgts.map((t, i) => {
        const pt = t.pt, v = t.vel || [0, 0, 0], rRx = Math.hypot(...pt);
        const dTx = pt.map((x, k) => x - tx[k]), rTx = Math.hypot(...dTx);
        const rr = (pt[0] / rRx + dTx[0] / rTx) * v[0] +
          (pt[1] / rRx + dTx[1] / rTx) * v[1] + (pt[2] / rRx + dTx[2] / rTx) * v[2];
        return {
          id: `${d.id}-t${i}`, state: "ACTIVE",
          delay: excessPath3d(pt, tx) / (C / d.output_sample_rate_hz),
          doppler: -rr * d.frequency_hz / C, measured: true, source: "radar",
          ...(t.ev ? {measurement_evidence: typeof t.ev === "function" ? t.ev(d.id) : t.ev} : {})
        };
      })}
    };
  });

  // H2 & M5: every channel count N = 3..16 resolves the ring target cleanly
  for (let n = 3; n <= 16; n += 1) {
    const defs = mkRing(n);
    const r = fuseTrackCohort(mkRingCoh(defs, [{pt: [10, 12, 6]}]),
      {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs}}});
    assert.equal(r.operational_localization, true, `H2: N=${n} ring must resolve`);
  }

  // M1 & M5: 16-channel duplicate fast-path + 16-channel fresh 2-target without truncation
  {
    const defs16 = mkRing(16);
    const cfg16 = {location: {rx: RX}, process: {data: {cpi: 0.25}, multi_illuminator: {enabled: true, illuminators: defs16}}};
    const f16 = new MultiIlluminatorTrackFuser(cfg16);
    const c16 = mkRingCoh(defs16, [{pt: [10, 12, 6]}], 0, 0.25);
    const first = f16.update(c16);
    assert.equal(first.available, true);
    assert.equal(first.hypotheses.filter(h => h.resolved).length, 1);
    const tDup0 = Date.now();
    for (let k = 0; k < 15; k += 1) assert.equal(f16.update(c16), first);
    assert.ok(Date.now() - tDup0 < 100, "M1/M5: 15 repeated 16ch cohorts must short-circuit before solve");

    const r16Two = fuseTrackCohort(mkRingCoh(defs16, [{pt: [10, 12, 6]}, {pt: [13, 8, 7]}]), cfg16);
    assert.equal(r16Two.computation.truncated, false, "M1: 16ch 2-target must not exhaust hypothesis budget");
    assert.equal(r16Two.hypotheses.filter(h => h.resolved).length, 2, "M1: both 16ch targets must resolve");
  }

  // H1: near-receiver constant-velocity motion (high geometric curvature, zero aircraft acceleration)
  {
    const defs4 = MULTI_TX.slice(0, 4);
    const fH1 = new MultiIlluminatorTrackFuser({
      location: {rx: RX},
      process: {data: {cpi: 0.25}, multi_illuminator: {enabled: true, illuminators: defs4}}
    });
    let rH1;
    for (let i = 0; i < 4; i += 1) {
      rH1 = fH1.update(mkRingCoh(defs4, [{pt: [-0.1 + 0.1 * i, 0, 0.6], vel: [0.4, 0, 0]}], i, 0.25));
    }
    assert.ok(rH1.tracks.some(t => t.state === "FUSED_ACTIVE" || t.state === "FUSED_HORIZONTAL_ACTIVE"),
      "H1: constant-velocity near-receiver motion must not be rejected by fixed curvature allowance");
  }

  // C2 + Subagent #1: repeated [4,3] expires, 2-site envelope repeat never promotes, mixed cohort confirms
  {
    const defs3 = MULTI_TX.slice(0, 3);
    const fC2 = new MultiIlluminatorTrackFuser({
      location: {rx: RX},
      process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}, tracker: {initiate: {M: 3, N: 6}, delete: 3}}
    });
    const seqs = [["1"], ["2"], ["3"], ["4", "3"], ["4", "3"], ["4", "3"], ["4", "3"], ["4", "3"], ["4", "3"]];
    let rC2;
    for (let i = 0; i < seqs.length; i += 1) {
      rC2 = fC2.update(mkRingCoh(defs3, [{pt: [10, 12, 6], ev: {epoch_exact: "1", support_sequences_exact: seqs[i]}}], i));
    }
    assert.equal(rC2.tracks.length, 0, "C2: repeated [4,3] sliding window must expire and not rebirth");

    const defs2 = MULTI_TX.slice(0, 2);
    const fEnv = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs2}}});
    let rEnv;
    for (let i = 0; i < 10; i += 1) {
      rEnv = fEnv.update(mkRingCoh(defs2, [{pt: [10, 12, 6], ev: {epoch_exact: "1", support_sequences_exact: ["1"]}}], i));
    }
    assert.equal(rEnv.position_candidates.filter(c => c.state === "ENVELOPE_SUPPORTED").length, 0,
      "C2/M5: repeated native evidence must not promote 2-site envelope to ENVELOPE_SUPPORTED");

    const fMix = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}}});
    let rMix;
    for (let i = 0; i < 3; i += 1) {
      rMix = fMix.update(mkRingCoh(defs3, [{
        pt: [10 + 0.1 * i, 12, 6], vel: [0.2, 0, 0],
        ev: id => id === "TX3" ? undefined : {epoch_exact: "1", support_sequences_exact: [String(i + 1)]}
      }], i));
    }
    assert.equal(rMix.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1,
      "Subagent #1: mixed cohort (with/without measurement_evidence) must confirm normally");
  }

  // H3, H4: exact clipped-linear variance turn bound + full sequence knot propagation
  {
    const s = 0.4498;
    assert.equal(continuousReachable([s, 0, 0], [s * Math.cos(0.137), s * Math.sin(0.137), 0], 1, 1, 0.45, 0.08), false,
      "H3: 0.137-radian impossible turn must be rejected");
    assert.equal(boundedMotionTrajectory([
      {center: [0, 0, 5], timestamp: 0, covariance: [[1e-10, 0, 0], [0, 1e-10, 0], [0, 0, 1e-10]]},
      {center: [0, 0, 5], timestamp: 1000, covariance: [[1e-10, 0, 0], [0, 1e-10, 0], [0, 0, 1e-10]]},
      {center: [0.079, 0, 5], timestamp: 2000, covariance: [[1e-10, 0, 0], [0, 1e-10, 0], [0, 0, 1e-10]]},
      {center: [0.119, 0, 5], timestamp: 3000, covariance: [[1e-10, 0, 0], [0, 1e-10, 0], [0, 0, 1e-10]]}
    ], {maxSpeedKmS: 0.45, maxAccelerationKmS2: 0.08}), null,
      "H4: asymmetric [0,0,0.079,0.119] sequence must be rejected");
  }

  // H5: tightening maximumAltitudeM invalidates active snapshot immediately
  {
    const defs3 = MULTI_TX.slice(0, 3);
    const fH5 = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}}});
    for (let i = 0; i < 3; i += 1) fH5.update(mkRingCoh(defs3, [{pt: [10, 12, 6]}], i));
    assert.equal(fH5.snapshot().tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1);
    fH5.updateConfig({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3, localization: {maximumAltitudeM: 1000}}}});
    assert.equal(fH5.snapshot(), null, "H5: tightening maximumAltitudeM must invalidate stale active snapshot");
  }

  // H6: malformed exact lineage & contradictory frame/tracks lineage rejected
  {
    const defs3 = MULTI_TX.slice(0, 3);
    const badExact = mkRingCoh(defs3, [{pt: [10, 12, 6]}], 0).map(f => ({
      ...f, input_lineage: {available: true, captureEpochExact: "1", firstInputSampleExact: "x", endInputSampleExact: "2000"}
    }));
    assert.equal(cohortIdentity(badExact), null, "H6a: malformed exact lineage must fail closed without compatibility fallback");
    const conflictExact = mkRingCoh(defs3, [{pt: [10, 12, 6]}], 0).map(f => ({
      ...f,
      input_lineage: {available: true, captureEpochExact: "1", firstInputSampleExact: "2000", endInputSampleExact: "3000"},
      tracks: {...f.tracks, input_lineage: {available: true, captureEpochExact: "1", firstInputSampleExact: "1000", endInputSampleExact: "2000"}}
    }));
    assert.equal(cohortIdentity(conflictExact), null, "H6b: conflicting frame vs tracks exact lineage must fail closed");
  }

  // C3, H7, H8: geographic federation replay isolation, advancing anchor preference, and unbounded session isolation
  {
    const cfg = {location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: []}}};
    const tgt = [10, 12, 6];
    const mkCh = (node, def, ts, idx, opts = {}) => {
      const dKm = excessPath3d(tgt, localPoint3d(RX, def.transmitter));
      return {
        source_key: `${node}:${def.id}`, node_id: node, receiver: RX, transmitter: def.transmitter,
        frequency_hz: def.frequency_hz, delay_reference_sample_rate_hz: def.output_sample_rate_hz,
        cpi_seconds: 0.5, timestamp: ts,
        measurement_time: opts.unbounded ? {basis: "producer-unbounded-event-time", uncertainty_ms: null} :
          {basis: "producer-bounded-event-time", uncertainty_ms: 5},
        altitude_datum: "WGS84-ellipsoid", delay_units: "bins-at-delay-reference-sample-rate", doppler_units: "hz-positive-closing",
        lineage: {epoch: "1", first_sample: String(1000 + idx * 1000), end_sample: String(2000 + idx * 1000)},
        ...(opts.chReplay !== undefined ? {replay: opts.chReplay} : {}),
        tracks: {timestamp: ts, data: [{id: `${def.id}-0`, state: "ACTIVE",
          delay: dKm / (C / def.output_sample_rate_hz), doppler: 0, measured: true, source: "radar"}]}
      };
    };
    const fedC3 = new FederatedGeographicFusion(cfg);
    const repRes = fedC3.update([{
      schema: "vectorwarp-radar-observation-bundle-v1", node_id: "n1", server_session_id: "s1", config_revision: "r1",
      generated_at: 100000, replay: true, federation_transport: {request_started_at: 99998, received_at: 100000},
      channels: MULTI_TX.slice(0, 3).map(d => mkCh("n1", d, 100000, 0))
    }], 100000);
    assert.equal(repRes.available, false, "C3: top-level replay:true federated bundle must be rejected in live mode");

    // H8: unbounded new-session diagnostic must NOT retire healthy session s1
    const fedH8 = new FederatedGeographicFusion(cfg);
    for (let i = 0; i < 2; i += 1) {
      const ts = 100000 + i * 500;
      const ok = fedH8.update([{
        schema: "vectorwarp-radar-observation-bundle-v1", node_id: "n1", server_session_id: "s1", config_revision: "r1",
        generated_at: ts, federation_transport: {request_started_at: ts - 2, received_at: ts},
        channels: MULTI_TX.slice(0, 3).map(d => mkCh("n1", d, ts, i))
      }], ts);
      assert.equal(ok.available, true);
    }
    const diagH8 = fedH8.update([{
      schema: "vectorwarp-radar-observation-bundle-v1", node_id: "n1", server_session_id: "s2", config_revision: "r1",
      generated_at: 101000, federation_transport: {request_started_at: 100998, received_at: 101000},
      channels: MULTI_TX.slice(0, 3).map(d => mkCh("n1", d, 101000, 0, {unbounded: true}))
    }], 101000);
    assert.deepEqual(diagH8.tracks, []);
    const recH8 = fedH8.update([{
      schema: "vectorwarp-radar-observation-bundle-v1", node_id: "n1", server_session_id: "s1", config_revision: "r1",
      generated_at: 101500, federation_transport: {request_started_at: 101498, received_at: 101500},
      channels: MULTI_TX.slice(0, 3).map(d => mkCh("n1", d, 101500, 2))
    }], 101500);
    assert.equal(recH8.available, true, "H8: returning healthy session s1 must not be retired by transient unbounded s2");
  }

  // H7 (coherent outlier), H12 (array bearing contradiction), M4 (multichannel 1e-308 CFAR), M5 (ineligible continuation)
  {
    for (const k of [3, 4, 8, 16]) {
      const thr = independentCfarSumThreshold(1e-308, Array(k).fill(32));
      assert.ok(Number.isFinite(thr) && thr > 1e10 && thr < 1e14, `M4: K=${k} at 1e-308 must be finite`);
    }
    const cf = new CoherentMultisiteFuser({}, {receiver: RX, m: 3, n: 5, deleteAfter: 2, requireUpstreamCalibration: true});
    const pt0 = [10, 12, 6], vel = [0.2, 0.05, 0];
    const mkCoher = (ts, idx, opts = {}) => ({
      schema: "vectorwarp-coherent-candidates-v1", node_id: opts.node || "n1",
      channels: MULTI_TX.slice(0, 3).map(d => {
        const p = pt0.map((x, k) => x + vel[k] * idx * 0.5);
        const tx = localPoint3d(RX, d.transmitter), rRx = Math.hypot(...p);
        const dTx = p.map((x, k) => x - tx[k]), rTx = Math.hypot(...dTx);
        const rr = (p[0] / rRx + dTx[0] / rTx) * vel[0] + (p[1] / rRx + dTx[1] / rTx) * vel[1];
        return {
          source_key: `${opts.node || "n1"}:${d.id}`, node_id: opts.node || "n1", receiver: RX, transmitter: d.transmitter,
          frequency_hz: d.frequency_hz, sample_rate_hz: d.output_sample_rate_hz, cpi_seconds: 0.5,
          timestamp: ts, ...(opts.calibrated !== false ? {searched_cells: 1000} : {}),
          lineage: {epoch: "1", first_sample: String(idx * 1000000), end_sample: String((idx + 1) * 1000000)},
          candidates: [{excess_km: excessPath3d(p, tx), range_rate_km_s: rr, snr_linear: 40, training_cells: 32}]
        };
      })
    });
    let rC;
    for (let i = 0; i < 3; i += 1) rC = cf.update([mkCoher(50000 + i * 500, i)], 50000 + i * 500);
    assert.equal(rC.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 1);
    // H7: 1 outlier channel at 53100 alongside 3 healthy channels at 51500 must NOT displace healthy channels
    const outlierBundle = {
      schema: "vectorwarp-coherent-candidates-v1", node_id: "n2",
      channels: [{...mkCoher(53100, 3, {node: "n2"}).channels[0], timestamp: 53100}]
    };
    const rOut = cf.update([mkCoher(51500, 3), outlierBundle], 53100);
    assert.equal(rOut.accepted_channels.length, 3, "H7: 3 healthy coherent channels at 51500 must beat 1 outlier at 53100");
    // M5/Astra #17: uncalibrated continuation must coast (misses > 0), never refresh misses = 0
    const rUncal = cf.update([mkCoher(52000, 4, {calibrated: false})], 52000);
    assert.ok(rUncal.tracks.every(t => t.misses >= 1), "M5/#17: uncalibrated continuation must coast rather than refresh active state");

    // H12: array bearing_lobes with contradictory resolved:false / bearing_resolved:false must be rejected
    const cfBear = new CoherentMultisiteFuser({}, {receiver: RX, m: 3, n: 5});
    const trueBearing = ((Math.atan2(pt0[0], pt0[1]) * 180 / Math.PI) + 360) % 360;
    let rBear;
    for (let i = 0; i < 3; i += 1) {
      const b = mkCoher(60000 + i * 500, i);
      b.channels = b.channels.slice(0, 2);
      b.channels[0].candidates[0].resolved = false;
      b.channels[0].candidates[0].bearing_lobes = [{
        bearing_deg_true: trueBearing, half_width_deg: 1, resolved: true, bearing_resolved: false, publishable: true
      }];
      rBear = cfBear.update([b], 60000 + i * 500);
    }
    assert.equal(rBear.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 0,
      "H12: contradictory array bearing_lobes must not confirm 2-site track");
  }

  // H10, H11, H13, M2, M3
  {
    const tx0 = {latitude: 40.3, longitude: -79.8, altitude: 500};
    const coop = new CooperativeDetectionTracker({m: 2, n: 4, coLocationRadiusM: 100, maximumCoastSeconds: 10, maximumSkewMs: 500, cpiSeconds: 0.5});
    const s0 = {node: "A", key: "A:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: tx0};
    const sX = {node: "B", key: "B:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: {...tx0, site_id: "X"}};
    const sY = {node: "C", key: "C:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: {...tx0, site_id: "Y"}};
    coop.update([s0], [{source: "A:1", frame: {timestamp: 1000, delay: [], doppler: [], snr: []}}], 1000);
    coop.update([sX], [{source: "B:1", frame: {timestamp: 1500, delay: [12], doppler: [0], snr: [15]}}], 1500);
    const rNest = coop.update([sY], [{source: "C:1", frame: {timestamp: 2000, delay: [12], doppler: [0], snr: [15]}}], 2000);
    assert.equal(rNest.tracks.filter(t => t.state === "COOPERATIVE_ACTIVE").length, 0, "H10: nested site_id must not bridge");

    const peerRx = geographicPoint3d(RX, [40, 0, 0]);
    const trackGeo = geographicPoint3d(peerRx, [1, 2, 5]);
    const pt = fusionAircraft.radarPoint({local_east_km: 1, local_north_km: 2, latitude: trackGeo.latitude, longitude: trackGeo.longitude, altitude: trackGeo.altitude}, RX);
    assert.ok(Math.abs(pt[0] - 41.0) < 0.15 && Math.abs(pt[1] - 2.0) < 0.15, "H13: remote peer coordinates must reproject to local scope ENU");

    const emptyFed = {available: true, alignment_qualified: true, operational_localization: true, federation: {external_source_contributing: true}, tracks: []};
    const validLoc = {available: true, capture_epoch_verified: true, operational_localization: true, tracks: [{id: "L1", state: "FUSED_ACTIVE"}]};
    assert.equal(selectFusedTrackerSnapshot({federated: emptyFed, localFused: validLoc}), validLoc, "M3: empty tracks:[] must not outrank local active");
    assert.equal(fusionAircraft.operationalTracks({available: true, capture_epoch_verified: true, tracks: [{id: "C1", state: "FUSED_COASTING", bounded_coast: true, coast_age_seconds: -1, local_east_km: 1, local_north_km: 1}]}, RX).length, 0, "M3: negative coast age rejected");
    assert.equal(fusionAircraft.operationalTracks({available: true, capture_epoch_verified: true, tracks: [{id: "C2", state: "FUSED_COASTING", bounded_coast: true, local_east_km: 1, local_north_km: 1}]}, RX).length, 0, "M3: missing coast age rejected");
  }
});
