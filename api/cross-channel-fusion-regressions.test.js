"use strict";

const test = require("node:test");
const assert = require("node:assert/strict");
const {
  localPoint3d, geographicPoint3d, excessPath3d, tripleRoots,
  cohortIdentity, fuseTrackCohort, validateFusionAgainstAdsb,
  CrossFrequencySupportTracker, MultiIlluminatorTrackFuser
} = require("./multi-illuminator-track-fusion");
const {boundedMotionTrajectory, continuousReachable, continuousSequenceFeasible} = require("./bounded-motion-feasibility");
const {EnvelopePersistence} = require("./altitude-envelope-fusion");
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
    for (let k = 0; k < 15; k += 1) {
      const rep = f16.update(c16);
      assert.strictEqual(rep, first, "M1/M5: repeated 16ch cohort must return cached result reference without re-solving");
    }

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
    for (let i = 0; i < 31; i += 1) {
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
    // M5/Astra #17: uncalibrated continuation must keep original track coasting (misses >= 1), never refresh misses = 0
    const origId = rC.tracks[0].id;
    const rUncal = cf.update([mkCoher(52000, 4, {calibrated: false})], 52000);
    assert.equal(rUncal.tracks.length, 1, "M5/#17: original track must survive uncalibrated frame");
    assert.equal(rUncal.tracks[0].id, origId, "M5/#17: original track identity must persist");
    assert.ok(rUncal.tracks[0].misses >= 1, "M5/#17: uncalibrated continuation must coast rather than refresh active state");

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

test("Round5/AstraR4: R4-C2..C3, R4-H1..H12, R4-M1..M3, R4-L1 deterministic behavioral regressions", () => {
  const mkTx = (e, n, altM, freqHz, id) => {
    const pt = geographicPoint3d(RX, [e, n, (altM - RX.altitude) / 1000]);
    return {id, enabled: true, frequency_hz: freqHz, output_sample_rate_hz: 6.144e6,
      transmitter: {latitude: pt.latitude, longitude: pt.longitude, altitude: pt.altitude}};
  };
  const mkRing = N => Array.from({length: N}, (_, i) => {
    const ang = (2 * Math.PI * i) / N;
    return mkTx(20 * Math.cos(ang), 20 * Math.sin(ang), 350 + 200 * (i % 3), 500e6 + 6e6 * i, `r5ch${i}`);
  });
  const mkF = (def, ts, step, targets, extra = {}) => ({
    id: def.id, sample_rate_hz: def.output_sample_rate_hz, timestamp: ts,
    capture_sample_position_available: true,
    capture_epoch: extra.epoch ?? 1,
    capture_first_input_sample: step * 1000000,
    capture_end_input_sample: (step + 1) * 1000000,
    ...(extra.frameExtra || {}),
    tracks: {
      timestamp: ts,
      data: targets.map((t, ti) => {
        const tx = localPoint3d(RX, def.transmitter);
        const ex = excessPath3d(t.pos, tx);
        const v = t.vel || [0, 0, 0];
        const rRx = Math.hypot(...t.pos), dTx = t.pos.map((x, k) => x - tx[k]), rTx = Math.hypot(...dTx);
        const rr = (t.pos[0] / rRx + dTx[0] / rTx) * v[0] + (t.pos[1] / rRx + dTx[1] / rTx) * v[1] + (t.pos[2] / rRx + dTx[2] / rTx) * v[2];
        return {
          id: t.id || `T${ti + 1}`, state: "ACTIVE", measured: true, source: "radar",
          delay: ex / (C / def.output_sample_rate_hz), doppler: -rr * def.frequency_hz / C,
          ...(t.ev ? {measurement_evidence: t.ev} : {})
        };
      })
    }
  });
  const mkRingCoh = N => Array.from({length: N}, (_, i) => {
    const ang = (2 * Math.PI * i) / N;
    const pt = geographicPoint3d(RX, [20 * Math.cos(ang), 20 * Math.sin(ang), (350 + 200 * (i % 3) - RX.altitude) / 1000]);
    return {source_key: `n0:ch${i}`, node_id: "n0", channel_id: `ch${i}`,
      frequency_hz: 500e6 + 6e6 * i, sample_rate_hz: 6.144e6, cpi_seconds: 0.5,
      receiver: RX, transmitter: {latitude: pt.latitude, longitude: pt.longitude, altitude: pt.altitude}};
  });
  const mkCohCh = (ch, ts, step, targets, extra = {}) => ({
    ...ch, timestamp: ts, server_session_id: "s1", config_revision: "r1", searched_cells: 1000,
    lineage: {epoch: 1, first_sample: step * 1000000, end_sample: (step + 1) * 1000000},
    candidates: targets.map(t => {
      const tx = localPoint3d(RX, ch.transmitter);
      const ex = excessPath3d(t.pos, tx);
      return {excess_km: ex, range_rate_km_s: 0, snr_linear: 40, training_cells: 32, ...(t.candExtra || {})};
    }),
    ...extra
  });
  const wrapCoh = (channels, ts) => ([{
    schema: "vectorwarp-coherent-candidates-v1", node_id: "n0",
    server_session_id: "s1", config_revision: "r1", generated_at: ts, channels
  }]);

  // R4-C2: 3-site 2-target coherent tracking confirms 0 ghosts (with 1-target positive control)
  {
    const chs3 = mkRingCoh(3);
    const f1 = new CoherentMultisiteFuser({location: {rx: RX}}, {requireUpstreamCalibration: true, birthPolicy: "any", m: 3, n: 5, minimumHorizontalSpeedMps: 0});
    let r1;
    for (let i = 1; i <= 3; i += 1) r1 = f1.update(wrapCoh(chs3.map(ch => mkCohCh(ch, 50000 + i * 500, i, [{pos: [10, 12, 6]}])), 50000 + i * 500));
    assert.equal(r1.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 1, "R4-C2 positive control");

    const f2 = new CoherentMultisiteFuser({location: {rx: RX}}, {requireUpstreamCalibration: true, birthPolicy: "any", m: 3, n: 5, minimumHorizontalSpeedMps: 0});
    let r2;
    for (let i = 1; i <= 3; i += 1) r2 = f2.update(wrapCoh(chs3.map(ch => mkCohCh(ch, 50000 + i * 500, i, [{pos: [10, 12, 6]}, {pos: [13, 8, 7]}])), 50000 + i * 500));
    assert.equal(r2.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 0, "R4-C2: 3-site 2-target must confirm 0 ghosts");
  }

  // R4-C3: noncanonical sequence strings ("1","01","001","0001") AND post-eviction replay (1..129 then 1..5)
  {
    const defs3 = mkRing(3), defs2 = mkRing(2);
    const f3 = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}}});
    const f2 = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs2}}});
    let l3, l2;
    for (const [i, sq] of ["1", "01", "001", "0001"].entries()) {
      l3 = f3.update(defs3.map(d => mkF(d, 1000 + i * 500, i + 1, [{pos: [10, 12, 6], ev: {epoch_exact: "1", support_sequences_exact: [sq]}}])));
      l2 = f2.update(defs2.map(d => mkF(d, 1000 + i * 500, i + 1, [{pos: [10, 12, 6], ev: {epoch_exact: "1", support_sequences_exact: [sq]}}])));
    }
    assert.equal(l3.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 0, "R4-C3A 3-site");
    assert.equal(l2.position_candidates.filter(c => c.state === "ENVELOPE_SUPPORTED").length, 0, "R4-C3A 2-site");

    const fEv = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}}});
    let step = 1, mid, after;
    for (let s = 1; s <= 129; s += 1, step += 1)
      mid = fEv.update(defs3.map(d => mkF(d, 1000 + step * 500, step, [{pos: [10, 12, 6], ev: {epoch_exact: "1", support_sequences_exact: [String(s)]}}])));
    assert.equal(mid.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1);
    for (let s = 1; s <= 5; s += 1, step += 1)
      after = fEv.update(defs3.map(d => mkF(d, 1000 + step * 500, step, [{pos: [10, 12, 6], ev: {epoch_exact: "1", support_sequences_exact: [String(s)]}}])));
    assert.equal(after.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 0, "R4-C3B eviction replay must expire track");
  }

  // R4-H1: two targets sharing advancing native sequence at N=7, 8, 16
  for (const N of [7, 8, 16]) {
    const defs = mkRing(N);
    const f = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs}}});
    let res;
    for (let i = 1; i <= 4; i += 1) {
      res = f.update(defs.map(d => mkF(d, 1000 + i * 500, i, [
        {id: "TA", pos: [10, 12, 6], ev: {epoch_exact: "1", support_sequences_exact: [String(i)]}},
        {id: "TB", pos: [13, 8, 7], ev: {epoch_exact: "1", support_sequences_exact: [String(i)]}}
      ])));
    }
    assert.equal(res.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 2, `R4-H1 N=${N}`);
  }

  // R4-H2 & R4-H4: exact impossible turn & 3D vector acceleration counterexample
  {
    const cov = [[1e-10, 0, 0], [0, 1e-10, 0], [0, 0, 1e-10]];
    assert.equal(boundedMotionTrajectory([
      {timestamp: 0, center: [0, 0, 5], covariance: cov, fixed: true},
      {timestamp: 1000, center: [0.4498, 0, 5], covariance: cov, fixed: true},
      {timestamp: 2000, center: [0.895385450, 0.061430015, 5], covariance: cov, fixed: true}
    ], {maxSpeedKmS: 0.45, maxAccelerationKmS2: 0.08}), null, "R4-H2 exact turn");
    assert.equal(boundedMotionTrajectory([
      {timestamp: 0, center: [0, 0, 5], covariance: cov, fixed: true},
      {timestamp: 1000, center: [0, 0, 5], covariance: cov, fixed: true},
      {timestamp: 2000, center: [0.075, 0, 5], covariance: cov, fixed: true},
      {timestamp: 3000, center: [0.150, 0.075, 5], covariance: cov, fixed: true}
    ], {maxSpeedKmS: 0.45, maxAccelerationKmS2: 0.08}), null, "R4-H4 vector acceleration");
  }

  // R4-H3: production association never accepts [0,0,0.079,0.119] as point-estimate across N=3, 8, 16
  for (const N of [3, 8, 16]) {
    const defs = mkRing(N);
    const f = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 1.0}, multi_illuminator: {enabled: true, illuminators: defs}}});
    const xs = [0, 0, 0.079, 0.119], vs = [0, 0.035, 0.08, 0.04];
    let res;
    for (let i = 0; i < 4; i += 1) res = f.update(defs.map(d => mkF(d, 1000 + i * 1000, i + 1, [{pos: [10 + xs[i], 12, 6], vel: [vs[i], 0, 0]}])));
    assert.ok(res.tracks.length >= 1, `R4-H3 N=${N} non-empty track list`);
    assert.ok(res.tracks.every(t => t.motion_association?.method !== "point-estimate"), `R4-H3 N=${N} point-estimate rejected`);
  }

  // R4-H5 & R4-H6: CrossFrequencySupportTracker exact >2^53, compat<->exact switch, bundle contradiction, federation 2^64, decimation offset
  {
    const col = [mkTx(20, 0, 400, 500e6, "a"), mkTx(20, 0, 400, 600e6, "b")];
    const cfs = new CrossFrequencySupportTracker({location: {rx: RX}, process: {data: {cpi: 1}, tracker: {initiate: {M: 3, N: 5, maxAcc: 10}, delete: 1}, multi_illuminator: {enabled: true, illuminators: col}}}, {m: 3, n: 5});
    let rCfs;
    for (let i = 0; i < 3; i += 1) {
      const ts = 100000 + i * 1000, sel = col[i % 2].id;
      rCfs = cfs.update(col.map(d => ({
        id: d.id, frequency_hz: d.frequency_hz, sample_rate_hz: d.output_sample_rate_hz, timestamp: ts,
        input_lineage: {available: true, captureEpochExact: "9", firstInputSampleExact: String(9007199254740993n + BigInt(i * 1000)), endInputSampleExact: String(9007199254740993n + BigInt((i + 1) * 1000))},
        detections: {timestamp: ts, delay: d.id === sel ? [12 + 0.01 * i] : [], doppler: d.id === sel ? [-0.01 * d.frequency_hz / C] : [], snr: d.id === sel ? [4] : [], provenance: d.id === sel ? [{source: "raw-cfar"}] : [], false_alarm_probability: 1e-6},
        tracks: {timestamp: ts, data: []}
      })));
      assert.equal(rCfs.available, true, "R4-H5#1");
    }
    assert.equal(rCfs.tracks[0].state, "SUPPORT_ACTIVE");

    const obsBad = channelObservation({
      nodeId: "n1", serverSessionId: "s1", configRevision: "r1", id: "a",
      receiver: RX, transmitter: col[0].transmitter, frequencyHz: col[0].frequency_hz,
      sampleRateHz: col[0].output_sample_rate_hz, cpiSeconds: 0.5,
      frame: {
        timestamp: 100000, capture_sample_position_available: true, capture_epoch: 1,
        capture_first_input_sample: 1000, capture_end_input_sample: 2000,
        input_lineage: {available: true, captureEpochExact: "2", firstInputSampleExact: "1000", endInputSampleExact: "2000"},
        data: []
      }
    });
    assert.equal(obsBad.lineage.epoch, null, "R4-H5#2 contradictory bundle epoch rejected");

    const defs3 = mkRing(3);
    const fSw = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}}});
    fSw.update(defs3.map(d => mkF(d, 1000, 1, [{pos: [10, 12, 6]}])));
    fSw.update(defs3.map(d => mkF(d, 1500, 2, [{pos: [10, 12, 6]}], {frameExtra: {input_lineage: {available: true, captureEpochExact: "1", firstInputSampleExact: "2000000", endInputSampleExact: "3000000"}}})));
    const rSw = fSw.update(defs3.map(d => mkF(d, 2000, 3, [{pos: [10, 12, 6]}])));
    assert.equal(rSw.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1, "R4-H5#4 epoch representation switch");

    const decimFrames = defs3.map(d => ({
      id: d.id, timestamp: 1000, capture_sample_position_available: true,
      capture_epoch: 1, capture_first_input_sample: 1000, capture_end_input_sample: 2000,
      input_samples_per_output: 2,
      input_lineage: {available: true, captureEpochExact: "1", firstInputSampleExact: "1001", endInputSampleExact: "2001"},
      tracks: {timestamp: 1000, data: []}
    }));
    assert.ok(cohortIdentity(decimFrames) !== null, "R4-H6 valid decimation offset accepted");
    decimFrames[0].input_lineage.firstInputSampleExact = "1002";
    decimFrames[0].input_lineage.endInputSampleExact = "2002";
    assert.equal(cohortIdentity(decimFrames), null, "R4-H6 invalid decimation offset rejected");
  }

  // R4-H7: 2-site near-receiver constant velocity envelope persistence
  {
    const defs2 = mkRing(2);
    const f2 = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.25}, multi_illuminator: {enabled: true, illuminators: defs2}}});
    let last;
    for (let i = 0; i < 5; i += 1) last = f2.update(defs2.map(d => mkF(d, 1000 + i * 250, i + 1, [{pos: [-0.1 + 0.1 * i, 0, 0.6], vel: [0.4, 0, 0]}])));
    assert.ok(Math.max(...last.position_candidates.map(c => c.supporting_cpis)) >= 3, "R4-H7 2-site near-RX envelope");
  }

  // R4-H8 (geo & coherent), R4-H9 (coherent 2-target at N=7,8,12,16), R4-H10 (bearing veto)
  {
    const fgf = new FederatedGeographicFusion({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: []}}});
    const defs3 = mkRing(3);
    const mkB = (nodeId, defs, ts, firstS, endS, timing, sess) => ({
      schema: "vectorwarp-radar-observation-bundle-v1", node_id: nodeId,
      server_session_id: sess, config_revision: "r1", generated_at: ts + 10,
      geographic_provenance: {mode: "live", replay: false},
      federation_transport: {request_started_at: ts + 10, received_at: ts + 20},
      channels: defs.map(d => {
        const ex = excessPath3d([10, 12, 6], localPoint3d(RX, d.transmitter));
        return {
          id: d.id, node_id: nodeId, source_key: `${nodeId}:${d.id}`,
          receiver: RX, transmitter: d.transmitter,
          frequency_hz: d.frequency_hz, delay_reference_sample_rate_hz: d.output_sample_rate_hz,
          cpi_seconds: 0.5, timestamp: ts, measurement_time: timing,
          altitude_datum: "WGS84-ellipsoid", delay_units: "bins-at-delay-reference-sample-rate", doppler_units: "hz-positive-closing",
          lineage: {epoch: "1", first_sample: String(firstS), end_sample: String(endS)},
          tracks: {timestamp: ts, data: [{id: `${d.id}-1`, state: "ACTIVE", delay: ex / (C / d.output_sample_rate_hz), doppler: 0}]}
        };
      })
    });
    const bT = {basis: "producer-bounded-event-time", uncertainty_ms: 250};
    const uT = {basis: "producer-unbounded-event-time", uncertainty_ms: null};
    assert.equal(fgf.update([mkB("n1", defs3, 100000, "18446744073709551616", "18446744073709552616", bT, "s1")], 100020).available, false, "R4-H5#3 2^64 rejected");
    fgf.reset();
    assert.equal(fgf.update([mkB("n1", defs3.slice(0, 2), 100500, 1000, 2000, bT, "s1"), mkB("n2", defs3.slice(2), 100500, 1000, 2000, bT, "s1")], 100520).available, true);
    assert.equal(fgf.update([mkB("n1", defs3.slice(0, 2), 101000, 2000, 3000, bT, "s1"), mkB("n2", defs3.slice(2), 101000, 2000, 3000, bT, "s1")], 101020).available, true);
    assert.equal(fgf.update([mkB("n1", defs3.slice(0, 2), 101500, 1000, 2000, uT, "s2"), mkB("n2", defs3.slice(2), 101500, 1000, 2000, uT, "s2")], 101520).alignment_qualified, false);
    const rRec = fgf.update([mkB("n1", defs3.slice(0, 2), 101500, 3000, 4000, bT, "s1"), mkB("n2", defs3.slice(2), 101500, 3000, 4000, bT, "s1")], 101520);
    assert.equal(rRec.available, true, "R4-H8 geo healthy recovery at diagnostic timestamp");
    assert.equal(rRec.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1);

    const chs3 = mkRingCoh(3), extraCh = mkRingCoh(4)[3];
    const fCoh8 = new CoherentMultisiteFuser({location: {rx: RX}}, {requireUpstreamCalibration: true, birthPolicy: "any", m: 3, n: 5, minimumHorizontalSpeedMps: 0});
    assert.equal(fCoh8.update(wrapCoh(chs3.map(ch => mkCohCh(ch, 51000, 1, [{pos: [10, 12, 6]}])), 51000)).available, true);
    fCoh8.update(wrapCoh([mkCohCh(extraCh, 53100, 1, [{pos: [10, 12, 6]}])], 53100));
    let rC8;
    for (let i = 1; i <= 4; i += 1) {
      rC8 = fCoh8.update(wrapCoh(chs3.map(ch => mkCohCh(ch, 51000 + i * 500, i + 1, [{pos: [10, 12, 6]}])), 51000 + i * 500));
      assert.equal(rC8.available, true, `R4-H8 coherent step ${i}`);
    }
    assert.equal(rC8.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 1);

    for (const N of [7, 8, 12, 16]) {
      const chs = mkRingCoh(N);
      const f = new CoherentMultisiteFuser({location: {rx: RX}}, {requireUpstreamCalibration: true, m: 3, n: 5, minimumHorizontalSpeedMps: 0});
      let r;
      for (let i = 1; i <= 3; i += 1) r = f.update(wrapCoh(chs.map(ch => mkCohCh(ch, 50000 + i * 500, i, [{pos: [10, 12, 6]}, {pos: [13, 8, 7]}])), 50000 + i * 500));
      assert.equal(r.computation.search_truncated, false, `R4-H9 N=${N} no truncation`);
      assert.equal(r.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 2, `R4-H9 N=${N} 2 tracks`);
    }

    const chs2 = mkRingCoh(2), bearingDeg = (Math.atan2(10, 12) * 180 / Math.PI + 360) % 360;
    const fB1 = new CoherentMultisiteFuser({location: {rx: RX}}, {requireUpstreamCalibration: true, m: 3, n: 5, minimumHorizontalSpeedMps: 0});
    const fB2 = new CoherentMultisiteFuser({location: {rx: RX}}, {requireUpstreamCalibration: true, m: 3, n: 5, minimumHorizontalSpeedMps: 0});
    let rB1, rB2;
    for (let i = 1; i <= 3; i += 1) {
      rB1 = fB1.update(wrapCoh(chs2.map(ch => mkCohCh(ch, 50000 + i * 500, i, [{pos: [10, 12, 6], candExtra: {bearing_resolved: false}}],
        {bearing_lobes: [{candidate_index: 0, bearing_deg_true: bearingDeg, half_width_deg: 2, resolved: true, publishable: true}]})), 50000 + i * 500));
      rB2 = fB2.update(wrapCoh(chs2.map(ch => mkCohCh(ch, 50000 + i * 500, i, [{pos: [10, 12, 6]}],
        {bearing_resolved: false, bearing_lobes: [{bearing_deg_true: bearingDeg, half_width_deg: 2, resolved: true, publishable: true}]})), 50000 + i * 500));
    }
    assert.equal(rB1.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 0, "R4-H10 candidate veto");
    assert.equal(rB2.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 0, "R4-H10 channel veto");
  }

  // R4-M1 ([10,12,6]+[10,12,7] at 16ch respects hypothesis limit), R4-M3 (updateConfig site_id/removal)
  {
    const defs16 = mkRing(16);
    const rM1 = fuseTrackCohort(defs16.map(d => mkF(d, 1000, 1, [{pos: [10, 12, 6]}, {pos: [10, 12, 7]}])),
      {location: {rx: RX}, process: {data: {cpi: 0.25}, multi_illuminator: {enabled: true, illuminators: defs16}}});
    assert.ok(rM1.hypotheses.length <= rM1.computation.hypothesis_limit, "R4-M1 total hypotheses <= limit");
    assert.equal(rM1.computation.truncated, false, "R4-M1 no truncation");
    assert.equal(rM1.hypotheses.filter(h => h.resolved).length, 2, "R4-M1 resolves 2 targets");

    const defs3 = mkRing(3);
    const fM3 = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}}});
    for (let i = 1; i <= 3; i += 1) fM3.update(defs3.map(d => mkF(d, 1000 + i * 500, i, [{pos: [10, 12, 6]}])));
    assert.equal(fM3.snapshot().tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1);
    fM3.updateConfig({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, transmitter_site_grouping: "explicit", illuminators: defs3.map(d => ({...d, site_id: "SAME"}))}}});
    assert.equal(fM3.snapshot(), null, "R4-M3 site_id collapse invalidates snapshot");
    fM3.updateConfig({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3}}});
    for (let i = 1; i <= 3; i += 1) fM3.update(defs3.map(d => mkF(d, 5000 + i * 500, i, [{pos: [10, 12, 6]}])));
    assert.equal(fM3.snapshot().tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1);
    fM3.updateConfig({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs3.slice(0, 2)}}});
    assert.equal(fM3.snapshot(), null, "R4-M3 illuminator removal invalidates snapshot");
  }

  // R4-H11, R4-H12, R4-L1 (cooperative capacity/snapshot expiry/staggered timestamps & bounded ledgers)
  {
    const baseTx = {latitude: 40.5, longitude: -79.9, altitude: 500};
    const coop11 = new CooperativeDetectionTracker({coLocationRadiusM: 100, m: 2, n: 4, cpiSeconds: 0.5});
    coop11.update(Array.from({length: 32}, (_, i) => ({
      key: `n0:anon${i}`, node: "n0", channel: `anon${i}`, frequency_hz: 500e6, sample_rate_hz: 6.144e6,
      receiver: RX, transmitter: {...baseTx, altitude: 500 + i}
    })), [], 1000);
    const sX = {key: "nX:c0", node: "nX", channel: "c0", frequency_hz: 500e6, sample_rate_hz: 6.144e6, receiver: RX, transmitter: {...baseTx, site_id: "X"}};
    const sY = {key: "nY:c0", node: "nY", channel: "c0", frequency_hz: 500e6, sample_rate_hz: 6.144e6, receiver: RX, transmitter: {...baseTx, site_id: "Y"}};
    coop11.update([sX, sY], [{source: "nX:c0", frame: {timestamp: 2000, delay: [10], doppler: [50], snr: [20]}}], 2000);
    assert.equal(coop11.update([sX, sY], [{source: "nY:c0", frame: {timestamp: 2500, delay: [10], doppler: [50], snr: [20]}}], 2500).tracks.filter(t => t.state === "COOPERATIVE_ACTIVE").length, 0, "R4-H11");

    const coop12 = new CooperativeDetectionTracker({maximumCoastSeconds: 10, m: 2, n: 4, cpiSeconds: 0.5});
    const sA = {key: "nA:c0", node: "nA", channel: "c0", frequency_hz: 500e6, sample_rate_hz: 6.144e6, receiver: RX, transmitter: baseTx};
    const sB = {key: "nB:c0", node: "nB", channel: "c0", frequency_hz: 500e6, sample_rate_hz: 6.144e6, receiver: RX, transmitter: baseTx};
    coop12.update([sA, sB], [{source: "nA:c0", frame: {timestamp: 1000, delay: [10], doppler: [50], snr: [20]}}], 1000);
    assert.equal(coop12.update([sA, sB], [{source: "nB:c0", frame: {timestamp: 1500, delay: [10], doppler: [50], snr: [20]}}], 1500).tracks[0].state, "COOPERATIVE_ACTIVE");
    const snapExp = coop12.snapshot(11100);
    assert.equal(snapExp.tracks.filter(t => t.state === "COOPERATIVE_ACTIVE").length, 0, "R4-H12 snapshot corroboration expiry");
    assert.equal(snapExp.operational_track_claim, false);

    const hist = new IlluminatorFrameHistory({maxFramesPerLane: 8});
    for (let ep = 1; ep <= 1000; ep += 1) {
      hist.add({id: "a", timestamp: ep * 1000, capture_sample_position_available: true, capture_epoch: ep, capture_first_input_sample: 1000, capture_end_input_sample: 2000});
    }
    assert.ok(hist.epochOrder.size <= 256, "R4-L1 presentation-history epochOrder bounded");

    const coopL1 = new CooperativeDetectionTracker({coLocationRadiusM: 100});
    for (let g = 0; g < 380; g += 1) {
      const sg = {key: `n0:g${g}`, node: "n0", channel: `g${g}`, frequency_hz: 500e6, sample_rate_hz: 6.144e6,
        receiver: RX, transmitter: {latitude: 40.5 + g * 0.01, longitude: -79.9, altitude: 500}};
      coopL1.update([sg], [{source: sg.key, frame: {timestamp: 1000 + g, delay: [10], doppler: [50], snr: [20]}}], 1000 + g);
    }
    assert.ok(coopL1.geometryGroups.length <= 256 && coopL1.lastGeometryTimestamp.size <= 256 && coopL1.lastSourceTimestamp.size <= 256, "R4-L1 cooperative maps bounded");
  }
});

test("Round6/AstraR5: R5-C2..C4, R5-H2..H12, SubR5 #1..#3, bounded scopes, compat lineage, and serialization regressions", () => {
  const mkTxEnu = (e, n, u = 0, freq = 500e6, id = "TX", extra = {}) => {
    const g = geographicPoint3d(RX, [e, n, u]);
    return {id, enabled: true, frequency_hz: freq, output_sample_rate_hz: 6.144e6,
      transmitter: {latitude: g.latitude, longitude: g.longitude, altitude: g.altitude}, ...extra};
  };
  const mkRing = (n, coplanar = false) => Array.from({length: n}, (_, i) => {
    const a = (2 * Math.PI * i) / n;
    return mkTxEnu(20 * Math.cos(a), 20 * Math.sin(a), coplanar ? 0 : 0.1 * (i % 3), 500e6 + i * 2e6, `TX${i}`, {site_id: `S${i}`});
  });
  const obsAt = (tx, pos, vel = [0, 0, 0]) => {
    const txE = localPoint3d(RX, tx);
    const excessKm = excessPath3d(pos, txE);
    const rp = Math.hypot(...pos), rt = Math.hypot(pos[0] - txE[0], pos[1] - txE[1], pos[2] - txE[2]);
    const rangeRateKmS = (pos[0] * vel[0] + pos[1] * vel[1] + pos[2] * vel[2]) / rp +
      ((pos[0] - txE[0]) * vel[0] + (pos[1] - txE[1]) * vel[1] + (pos[2] - txE[2]) * vel[2]) / rt;
    return {excessKm, rangeRateKmS};
  };
  const mkCohChan = (d, ts, k, cands, extra = {}) => ({
    source_key: `n:${d.id}`, node_id: "n", receiver: RX,
    transmitter: {...d.transmitter, site_id: d.site_id},
    frequency_hz: d.frequency_hz, sample_rate_hz: 2e6, cpi_seconds: 0.5, timestamp: ts,
    lineage: {epoch: extra.epoch ?? 1, first_sample: k * 1000, end_sample: (k + 1) * 1000},
    searched_cells: 1000, ...(extra.bearing_lobes ? {bearing_lobes: extra.bearing_lobes} : {}),
    candidates: cands
  });
  const wrapCoh = (channels, ts = 1000) => ({schema: "vectorwarp-coherent-candidates-v1", node_id: "n", timestamp: ts, channels});

  // R5-C2: 4-site recall (10,12,6)+(13,8,7), and 3-site ghost suppression (10,12,6)+(10,12,6.1) & (10,12,0.3)+(-3,-7,0.15)
  {
    const defs4 = mkRing(4);
    const f4 = new CoherentMultisiteFuser({receiver: RX, defaultTrainingCells: 32, birthPolicy: "3site-any"});
    const P = [10, 12, 6], Q = [13, 8, 7];
    let r4;
    for (let k = 0; k < 4; k += 1) {
      const ts = 10000 + k * 500;
      r4 = f4.update(wrapCoh(defs4.map(d => {
        const oP = obsAt(d.transmitter, P), oQ = obsAt(d.transmitter, Q);
        return mkCohChan(d, ts, k, [
          {excess_km: oP.excessKm, range_rate_km_s: oP.rangeRateKmS, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar"},
          {excess_km: oQ.excessKm, range_rate_km_s: oQ.rangeRateKmS, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar"}
        ]);
      }), ts), ts);
    }
    const act4 = r4.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE");
    assert.equal(act4.length, 2, "R5-C2 4-site recall must confirm both P and Q");
    for (const target of [P, Q]) {
      const bestErr = Math.min(...act4.map(t => Math.hypot(t.local_east_km - target[0], t.local_north_km - target[1], t.local_up_km - target[2])));
      assert.ok(bestErr < 0.05, "R5-C2 4-site target accuracy");
    }

    const defs3 = mkRing(3);
    for (const [A, B, label] of [
      [[10, 12, 6], [10, 12, 6.1], "close-z"],
      [[10, 12, 0.3], [-3, -7, 0.15], "low-z"]
    ]) {
      const f3 = new CoherentMultisiteFuser({receiver: RX, defaultTrainingCells: 32, birthPolicy: "3site-any"});
      let r3;
      for (let k = 0; k < 4; k += 1) {
        const ts = 20000 + k * 500;
        r3 = f3.update(wrapCoh(defs3.map(d => {
          const oA = obsAt(d.transmitter, A), oB = obsAt(d.transmitter, B);
          return mkCohChan(d, ts, k, [
            {excess_km: oA.excessKm, range_rate_km_s: oA.rangeRateKmS, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar"},
            {excess_km: oB.excessKm, range_rate_km_s: oB.rangeRateKmS, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar"}
          ]);
        }), ts), ts);
      }
      for (const t of r3.tracks.filter(x => x.state === "COHERENT_MULTISITE_ACTIVE")) {
        const err = Math.min(
          Math.hypot(t.local_east_km - A[0], t.local_north_km - A[1], t.local_up_km - A[2]),
          Math.hypot(t.local_east_km - B[0], t.local_north_km - B[1], t.local_up_km - B[2])
        );
        assert.ok(err < 0.05, `R5-C2 3-site ${label} confirmed ghost with err=${err}`);
      }
    }
  }

  // R5-C3 / SubR5 #2,#3: 8 coplanar sites, P=(1,1,-0.2) -> both JS solvers suppress mirror ambiguity
  {
    const defs8c = mkRing(8, true);
    const P = [1, 1, -0.2];
    const fCoh = new CoherentMultisiteFuser({receiver: RX, defaultTrainingCells: 32, birthPolicy: "3site-any"});
    const fMi = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs8c}}});
    let rCoh, rMi;
    for (let k = 0; k < 4; k += 1) {
      const ts = 30000 + k * 500;
      rCoh = fCoh.update(wrapCoh(defs8c.map(d => {
        const o = obsAt(d.transmitter, P);
        return mkCohChan(d, ts, k, [{excess_km: o.excessKm, range_rate_km_s: o.rangeRateKmS, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar"}]);
      }), ts), ts);
      rMi = fMi.update(defs8c.map(d => {
        const o = obsAt(d.transmitter, P);
        return {
          id: d.id, timestamp: ts, capture_sample_position_available: true, capture_epoch: 1,
          capture_first_input_sample: k * 1000, capture_end_input_sample: (k + 1) * 1000,
          tracks: {timestamp: ts, data: [{id: 1, state: "ACTIVE", delay: o.excessKm * d.output_sample_rate_hz / C, doppler: -o.rangeRateKmS * d.frequency_hz / C}]}
        };
      }), ts);
    }
    assert.equal(rCoh.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 0, "R5-C3 coherent coplanar mirror");
    assert.equal(rMi.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 0, "R5-C3 multi-illuminator coplanar mirror");
  }

  // R5-C4 & R5-H12 / SubR5 #1: exact separating dual rejection & exact V-kink feasible reversal acceptance
  {
    const cov = [[1e-10, 0, 0], [0, 1e-10, 0], [0, 0, 1e-10]];
    const bounds = {maxSpeedKmS: 0.45, maxAccelerationKmS2: 0.08};
    const r5c4Pts = [[0, 0, 0], [0, 0, 0], [0.079, 0.008, 0], [0.186, 0.081, 0]];
    const toSecants = pts => pts.slice(1).map((q, i) => q.map((v, k) => v - pts[i][k]));
    assert.equal(continuousSequenceFeasible(toSecants(r5c4Pts), [1, 1, 1], 0.45, 0.08), false, "R5-C4 direct dual rejection");
    assert.equal(boundedMotionTrajectory(r5c4Pts.map((center, i) => ({timestamp: i * 1000, center, covariance: cov, fixed: true})), bounds), null, "R5-C4 trajectory rejection");

    // Production check at N=3, 8, 16
    const r5c4Vels = [[0, 0, 0], [0.040, 0.004, 0], [0.090, 0.040, 0], [0.107, 0.073, 0]];
    for (const N of [3, 8, 16]) {
      const defs = mkRing(N);
      const f = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 1.0}, multi_illuminator: {enabled: true, illuminators: defs}}});
      let res;
      for (let i = 0; i < 4; i += 1) {
        const ts = 1000 + i * 1000;
        const pos = [10 + r5c4Pts[i][0], 12 + r5c4Pts[i][1], 6];
        res = f.update(defs.map(d => {
          const o = obsAt(d.transmitter, pos, r5c4Vels[i]);
          return {
            id: d.id, timestamp: ts, capture_sample_position_available: true, capture_epoch: 1,
            capture_first_input_sample: i * 1000, capture_end_input_sample: (i + 1) * 1000,
            tracks: {timestamp: ts, data: [{id: 1, state: "ACTIVE", delay: o.excessKm * d.output_sample_rate_hz / C, doppler: -o.rangeRateKmS * d.frequency_hz / C}]}
          };
        }), ts);
      }
      assert.ok(res.tracks.length >= 1, `R5-C4 production N=${N} non-empty track list`);
      assert.ok(res.tracks.every(t => t.motion_association?.method !== "point-estimate"), `R5-C4 production N=${N} must reject point-estimate`);
    }

    // R5-H12 & SubR5 #1: feasible V-kink reversal [0, 0, 0.059, 0.059] MUST BE ACCEPTED
    const r5h12Pts = [[0, 0, 0], [0, 0, 0], [0.059, 0, 0], [0.059, 0, 0]];
    assert.equal(continuousSequenceFeasible(toSecants(r5h12Pts), [1, 1, 1], 0.45, 0.08), true, "R5-H12 feasible reversal accepted");
    assert.ok(boundedMotionTrajectory(r5h12Pts.map((center, i) => ({timestamp: i * 1000, center, covariance: cov, fixed: true})), bounds) !== null, "R5-H12 trajectory witness");
    assert.equal(continuousSequenceFeasible(toSecants([[0, 0, 0], [0, 0, 0], [0.061, 0, 0], [0.061, 0, 0]]), [1, 1, 1], 0.45, 0.08), false, "SubR5 #1 1.01*A reversal rejected");
  }

  // R5-H2: unrestricted global channel lobe vetoed by candidate bearing_resolved:false
  {
    const defs2 = mkRing(2), P = [10, 12, 6];
    const azP = (Math.atan2(P[0], P[1]) * 180 / Math.PI + 360) % 360;
    const f = new CoherentMultisiteFuser({receiver: RX, defaultTrainingCells: 32, birthPolicy: "3site-any"});
    let r;
    for (let k = 0; k < 4; k += 1) {
      const ts = 40000 + k * 500;
      r = f.update(wrapCoh(defs2.map((d, i) => {
        const o = obsAt(d.transmitter, P);
        return mkCohChan(d, ts, k,
          [{excess_km: o.excessKm, range_rate_km_s: o.rangeRateKmS, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar", bearing_resolved: false}],
          i === 0 ? {bearing_lobes: [{azimuth_deg: azP, half_width_deg: 2, sigma_deg: 2}]} : {});
      }), ts), ts);
    }
    assert.equal(r.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 0, "R5-H2 unrestricted lobe bypass blocked");
  }

  // R5-H3, R5-H4, Medium bounded envelope scopes, Low internal ledger strip
  {
    const ep = new EnvelopePersistence({required: 3, cpiSeconds: 0.5});
    const mkCand = (seq, epoch = "1") => ({
      position_envelope: {horizontal_radius_km: 1.0, vertices: [{local_east_km: 10, local_north_km: 12, local_up_km: 6}]},
      contributors: [
        {illuminator: "ch0", transmitter_site: "S0", excess_path_km: 15, bistatic_range_rate_km_s: 0, range_sigma_km: 0.1, carrier_frequency_hz: 500e6, measurement_evidence: {epoch_exact: epoch, support_sequences_exact: [String(seq)]}},
        {illuminator: "ch1", transmitter_site: "S1", excess_path_km: 18, bistatic_range_rate_km_s: 0, range_sigma_km: 0.1, carrier_frequency_hz: 500e6, measurement_evidence: {epoch_exact: epoch, support_sequences_exact: [String(seq)]}}
      ]
    });
    let ts = 1000, lastOut;
    for (let s = 1; s <= 129; s += 1) { ts += 500; lastOut = ep.update([mkCand(s)], ts, true); }
    assert.equal("_observedLedger" in lastOut[0], false, "Low: no _observedLedger leak");
    assert.equal("_creditedLedger" in lastOut[0], false, "Low: no _creditedLedger leak");
    ts += 500; ep.update([], ts, true);
    for (let s = 1; s <= 5; s += 1) {
      ts += 500;
      const out = ep.update([mkCand(s)], ts, true);
      assert.notEqual(out[0].state, "ENVELOPE_SUPPORTED", `R5-H3 replay seq=${s} after empty CPI`);
    }
    for (const badSeqs of [["bad1", "bad2", "bad3"], ["18446744073709551617", "18446744073709551618", "18446744073709551619"]]) {
      ep.reset();
      for (const sq of badSeqs) {
        ts += 500;
        const out = ep.update([mkCand(sq)], ts, true);
        assert.notEqual(out[0].state, "ENVELOPE_SUPPORTED", `R5-H4 envelope ${sq}`);
      }
    }
    ep.reset();
    for (let e = 1; e <= 300; e += 1) { ts += 500; ep.update([mkCand(1, String(e))], ts, true); }
    assert.ok(ep.globalObservedLedger.size <= 128 && ep.previous[0]._observedLedger.size <= 128, "Medium envelope scope cap <= 128");
  }

  // R5-H4 (fusion), R5-H5, R5-H6, R5-H11, Medium contradictory compat lineage
  {
    const B = (1n << 53n) + 1024n;
    const mkL = (id, natSt, natEn, capSt, capEn, decim = 2) => ({
      id, timestamp: 10000, capture_sample_position_available: true, capture_epoch: 1,
      capture_first_input_sample: capSt, capture_end_input_sample: capEn, input_samples_per_output: decim,
      input_lineage: {available: true, captureEpochExact: "1", firstInputSampleExact: natSt.toString(), endInputSampleExact: natEn.toString(), input_samples_per_output: decim},
      tracks: {timestamp: 10000, data: []}
    });
    const badShadow = [0, 1, 2].map(i => mkL(`ch${i}`, B, B + 1024n, Number(B + 64n), Number(B + 1024n), 2));
    assert.equal(cohortIdentity(badShadow), null, "R5-H5 cohortIdentity rejects inconsistent >2^53 compat shadow");
    const hBad = new IlluminatorFrameHistory({maxFramesPerLane: 8});
    for (const f of badShadow) hBad.add(f);
    assert.equal(hBad.latestCohort(["ch0", "ch1", "ch2"]), null, "R5-H5 presentation-history rejects inconsistent >2^53 compat shadow");
    const obsBad = channelObservation({nodeId: "n", serverSessionId: "s", configRevision: "r", id: "ch0", receiver: RX, transmitter: mkRing(1)[0].transmitter, frequencyHz: 500e6, sampleRateHz: 2e6, cpiSeconds: 0.5, frame: badShadow[0]});
    assert.equal(obsBad.lineage.first_sample, null, "R5-H5 radar-observation-bundle rejects inconsistent >2^53 compat shadow");

    for (const base of [100000n, B]) {
      const mixed = [0n, 1n, 0n].map((off, i) => mkL(`ch${i}`, base + off, base + off + 1024n, Number(base), Number(base + 1024n), 2));
      assert.ok(cohortIdentity(mixed) !== null, `R5-H6 cohortIdentity accepts mixed decim-2 offsets at ${base}`);
      const hOk = new IlluminatorFrameHistory({maxFramesPerLane: 8});
      for (const f of mixed) hOk.add(f);
      assert.equal(hOk.latestCohort(["ch0", "ch1", "ch2"])?.length, 3, `R5-H6 latestCohort accepts mixed decim-2 offsets at ${base}`);
    }

    const tx0 = mkRing(1)[0].transmitter;
    const obsConf1 = channelObservation({nodeId: "n", serverSessionId: "s", configRevision: "r", id: "ch0", receiver: RX, transmitter: tx0, frequencyHz: 500e6, sampleRateHz: 2e6, cpiSeconds: 0.5,
      frame: {id: "ch0", timestamp: 10000, capture_sample_position_available: true, capture_epoch: 1, capture_first_input_sample: 0, capture_end_input_sample: 1000, tracks: {timestamp: 10000, eventTime: {epoch: 2, firstSample: 0, endSample: 1000}, data: []}}});
    assert.equal(obsConf1.lineage.epoch, null, "Medium compat epoch contradiction refused");
    const obsConf2 = channelObservation({nodeId: "n", serverSessionId: "s", configRevision: "r", id: "ch0", receiver: RX, transmitter: tx0, frequencyHz: 500e6, sampleRateHz: 2e6, cpiSeconds: 0.5,
      frame: {id: "ch0", timestamp: 10000, input_lineage: {available: true, captureEpochExact: "1", firstInputSampleExact: "0", endInputSampleExact: "1000"}, tracks: {timestamp: 10000, eventTime: {epoch: 1, firstSample: 50, endSample: 1050}, data: []}}});
    assert.equal(obsConf2.lineage.first_sample, null, "Medium native vs eventTime bounds contradiction refused");

    // R5-H11: transmitter_site_id-only updateConfig change (same grouping mode!) invalidates state
    const defs3 = mkRing(3);
    const mkCfgSiteIds = ids => ({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, transmitter_site_grouping: "explicit", illuminators: defs3.map((d, i) => ({...d, site_id: undefined, transmitter_site_id: ids[i]}))}}});
    const f11 = new MultiIlluminatorTrackFuser(mkCfgSiteIds(["S0", "S1", "S2"]));
    const P = [10, 12, 6];
    const mkF11 = (k, seqVal = null) => defs3.map(d => {
      const o = obsAt(d.transmitter, P);
      return {id: d.id, timestamp: 1000 + k * 500, capture_sample_position_available: true, capture_epoch: 1, capture_first_input_sample: k * 1000, capture_end_input_sample: (k + 1) * 1000,
        tracks: {timestamp: 1000 + k * 500, data: [{id: 1, state: "ACTIVE", delay: o.excessKm * d.output_sample_rate_hz / C, doppler: 0, ...(seqVal ? {measurement_evidence: {epoch_exact: "1", support_sequences_exact: [seqVal]}} : {})}]}};
    });
    for (let k = 0; k < 4; k += 1) f11.update(mkF11(k), 1000 + k * 500);
    assert.equal(f11.snapshot(2500).tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1);
    f11.updateConfig(mkCfgSiteIds(["SAME", "SAME", "SAME"]));
    assert.equal(f11.snapshot(2600), null, "R5-H11 transmitter_site_id-only change invalidates tracks");

    for (const seqs of [["bad1", "bad2", "bad3", "bad4"], ["18446744073709551617", "18446744073709551618", "18446744073709551619", "18446744073709551620"]]) {
      const fBad = new MultiIlluminatorTrackFuser(mkCfgSiteIds(["S0", "S1", "S2"]));
      let last;
      for (let k = 0; k < seqs.length; k += 1) last = fBad.update(mkF11(k, seqs[k]), 1000 + k * 500);
      assert.equal(last.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 0, `R5-H4 fusion rejects ${seqs[0]}`);
    }
  }

  // R5-H7 (federation unsafe numeric & coherent 2^64 epoch), R5-H8 (existing-source singleton), R5-H9 (12/16-site partial Q)
  {
    const defs3 = mkRing(3), P = [10, 12, 6];
    const fg = new FederatedGeographicFusion({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: []}}});
    const B = Number((1n << 53n) + 1024n);
    const rFg = fg.update([{
      schema: "vectorwarp-radar-observation-bundle-v1", node_id: "node-a", server_session_id: "s1", config_revision: "r1", generated_at: 10000,
      federation_transport: {request_started_at: 9998, received_at: 10000},
      channels: defs3.map((d, i) => ({
        source_key: `node-a:ch${i}`, node_id: "node-a", channel_id: `ch${i}`, frequency_hz: 500e6, delay_reference_sample_rate_hz: 2e6,
        altitude_datum: "WGS84-ellipsoid", delay_units: "bins-at-delay-reference-sample-rate", doppler_units: "hz-positive-closing",
        cpi_seconds: 0.5, timestamp: 10000, receiver: RX, transmitter: d.transmitter,
        measurement_time: {basis: "producer-bounded-event-time", uncertainty_ms: 5},
        lineage: {epoch: 1, first_sample: B, end_sample: B + 1025},
        tracks: {timestamp: 10000, data: [{id: 1, state: "ACTIVE", delay: obsAt(d.transmitter, P).excessKm * 2e6 / C, doppler: 0}]}
      }))
    }], 10000);
    assert.equal(rFg.available, false, "R5-H7 federation rejects unsafe numeric lineage");
    assert.equal(fg.sourceStatus.rejected.length, 3);

    const fEp = new CoherentMultisiteFuser({receiver: RX, defaultTrainingCells: 32, birthPolicy: "3site-any"});
    const rEp = fEp.update(wrapCoh(defs3.map(d => mkCohChan(d, 50000, 0, [{excess_km: obsAt(d.transmitter, P).excessKm, range_rate_km_s: 0, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar"}], {epoch: "18446744073709551616"})), 50000), 50000);
    assert.equal(rEp.accepted_channels.length, 0, "R5-H7 coherent rejects 2^64 epoch");

    // R5-H8: existing-source singleton at 53100 must not poison watermark or jump timestamp
    const f8 = new CoherentMultisiteFuser({receiver: RX, defaultTrainingCells: 32, birthPolicy: "3site-any"});
    const mkC8 = (ts, k) => wrapCoh(defs3.map(d => mkCohChan(d, ts, k, [{excess_km: obsAt(d.transmitter, P).excessKm, range_rate_km_s: 0, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar"}])), ts);
    f8.update(mkC8(51000, 0), 51000);
    const rSing = f8.update(wrapCoh([mkCohChan(defs3[0], 53100, 1, [{excess_km: obsAt(defs3[0].transmitter, P).excessKm, range_rate_km_s: 0, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar"}])], 53100), 53100);
    assert.equal(rSing.timestamp, 51000, "R5-H8 singleton must not jump published timestamp");
    let r8;
    for (let k = 1; k <= 4; k += 1) r8 = f8.update(mkC8(51000 + k * 500, k), 51000 + k * 500);
    assert.equal(r8.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 1, "R5-H8 existing-source singleton recovery");
    assert.equal(r8.rejected_channels.length, 0);

    // R5-H9: 12 & 16 sites, all see P=(10,12,6), first 4 see Q=(-9,8,5) -> both confirm without truncation
    for (const nSites of [12, 16]) {
      const defs = mkRing(nSites), Q = [-9, 8, 5];
      const f9 = new CoherentMultisiteFuser({receiver: RX, defaultTrainingCells: 32, birthPolicy: "3site-any"});
      let r9;
      for (let k = 0; k < 4; k += 1) {
        const ts = 60000 + k * 500;
        r9 = f9.update(wrapCoh(defs.map((d, i) => {
          const cands = [{excess_km: obsAt(d.transmitter, P).excessKm, range_rate_km_s: 0, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar"}];
          if (i < 4) cands.push({excess_km: obsAt(d.transmitter, Q).excessKm, range_rate_km_s: 0, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar"});
          return mkCohChan(d, ts, k, cands);
        }), ts), ts);
      }
      assert.equal(r9.computation.search_truncated, false, `R5-H9 nSites=${nSites} no truncation`);
      assert.equal(r9.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 2, `R5-H9 nSites=${nSites} confirms P and Q`);
    }
  }

  // R5-H10 & Medium bounded cooperative per-track maps
  {
    const txA = mkRing(2)[0].transmitter, txB = mkRing(2)[1].transmitter;
    const coop = new CooperativeDetectionTracker({m: 2, n: 4, maximumCoastSeconds: 10});
    const sA = {key: "nA:c0", node: "nA", channel: "c0", receiver: RX, transmitter: txA, frequency_hz: 500e6, sample_rate_hz: 2e6};
    const sB = {key: "nB:c0", node: "nB", channel: "c0", receiver: RX, transmitter: txA, frequency_hz: 500e6, sample_rate_hz: 2e6};
    const sC = {key: "nC:c0", node: "nC", channel: "c0", receiver: RX, transmitter: txB, frequency_hz: 500e6, sample_rate_hz: 2e6};
    const df = ts => ({timestamp: ts, delay: [10], doppler: [10], snr: [15]});
    coop.update([sA, sB, sC], [{source: sA.key, frame: df(1000)}], 3000);
    assert.equal(coop.update([sA, sB, sC], [{source: sB.key, frame: df(1500)}], 3500).operational_track_claim, true);
    assert.equal(coop.snapshot(13100).operational_track_claim, false);
    assert.equal(coop.update([sA, sB, sC], [{source: sC.key, frame: df(1500)}], 13200).operational_track_claim, false, "R5-H10 monotonic expiry");

    const coopB = new CooperativeDetectionTracker({m: 2, n: 4, maximumCoastSeconds: 10});
    for (let i = 0; i < 300; i += 1) {
      const s = {key: `n${i}:c0`, node: `n${i}`, channel: "c0", receiver: RX, transmitter: txA, frequency_hz: 500e6, sample_rate_hz: 2e6};
      coopB.update([s], [{source: s.key, frame: df(1000 + i * 50)}], 1000 + i * 50);
    }
    for (const tr of coopB.tracks.values()) {
      assert.ok(tr.nodeLastSeen.size <= 64 && tr.qualificationNodes.length <= 64, "Medium per-track maps <= 64");
    }
  }
});

test("Round7/Operational: multi-target track fusion (HIGH-3), multi-target envelope (SubR6 #1), odd >2^53 alignment (SubR6 #3), partition bridge (HIGH-8), cooperative recovery (HIGH-9), and singleton session guard (HIGH-6)", () => {
  const mkRing = n => Array.from({length: n}, (_, i) => {
    const a = (2 * Math.PI * i) / n;
    const g = geographicPoint3d(RX, [20 * Math.cos(a), 20 * Math.sin(a), 0.1 * (i % 3)]);
    return {id: `TX${i}`, enabled: true, frequency_hz: 500e6 + i * 2e6, output_sample_rate_hz: 6.144e6,
      transmitter: {latitude: g.latitude, longitude: g.longitude, altitude: g.altitude}};
  });
  const ex = (tx, pos) => excessPath3d(pos, localPoint3d(RX, tx));

  // HIGH-3: 4/5-site full visibility & 8/12-site partial visibility confirm 2/2 exact targets
  for (const n of [4, 5]) {
    const defs = mkRing(n), P = [10, 12, 6], Q = [13, 8, 7];
    const f = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs}}});
    let res;
    for (let k = 0; k < 4; k += 1) {
      const ts = 1000 + k * 500;
      res = f.update(defs.map(d => ({id: d.id, timestamp: ts, capture_sample_position_available: true, capture_epoch: 1,
        capture_first_input_sample: k * 1000, capture_end_input_sample: (k + 1) * 1000,
        tracks: {timestamp: ts, data: [
          {id: 1, state: "ACTIVE", delay: ex(d.transmitter, P) * d.output_sample_rate_hz / C, doppler: 0},
          {id: 2, state: "ACTIVE", delay: ex(d.transmitter, Q) * d.output_sample_rate_hz / C, doppler: 0}
        ]}})), ts);
    }
    assert.equal(res.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 2, `HIGH-3 ${n}-site`);
  }
  for (const n of [8, 12]) {
    const defs = mkRing(n), P = [10, 12, 6], Q = [-9, 8, 5];
    const f = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: defs}}});
    let res;
    for (let k = 0; k < 4; k += 1) {
      const ts = 1000 + k * 500;
      res = f.update(defs.map((d, i) => ({id: d.id, timestamp: ts, capture_sample_position_available: true, capture_epoch: 1,
        capture_first_input_sample: k * 1000, capture_end_input_sample: (k + 1) * 1000,
        tracks: {timestamp: ts, data: [
          {id: 1, state: "ACTIVE", delay: ex(d.transmitter, P) * d.output_sample_rate_hz / C, doppler: 0},
          ...(i < 4 ? [{id: 2, state: "ACTIVE", delay: ex(d.transmitter, Q) * d.output_sample_rate_hz / C, doppler: 0}] : [])
        ]}})), ts);
    }
    assert.equal(res.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 2, `HIGH-3 partial ${n}-site`);
    assert.equal(res.computation.truncated, false);
  }

  // SubR6 #1: multi-target EnvelopePersistence on shared illuminators
  const ep = new EnvelopePersistence({required: 3, cpiSeconds: 0.5});
  const mkEnv = (tid, ex0, ex1, pos, seq) => ({
    position_envelope: {horizontal_radius_km: 1.0, vertices: [{local_east_km: pos[0], local_north_km: pos[1], local_up_km: pos[2]}]},
    contributors: [
      {illuminator: "ch0", track_id: tid, transmitter_site: "S0", excess_path_km: ex0, bistatic_range_rate_km_s: 0, range_sigma_km: 0.1, carrier_frequency_hz: 500e6, measurement_evidence: {epoch_exact: "1", support_sequences_exact: [String(seq)]}},
      {illuminator: "ch1", track_id: tid, transmitter_site: "S1", excess_path_km: ex1, bistatic_range_rate_km_s: 0, range_sigma_km: 0.1, carrier_frequency_hz: 500e6, measurement_evidence: {epoch_exact: "1", support_sequences_exact: [String(seq)]}}
    ]
  });
  let envOut;
  for (let s = 1; s <= 4; s += 1) {
    envOut = ep.update([mkEnv(1, 15, 18, [10, 12, 6], 10 + s), mkEnv(2, 25, 22, [-8, -6, 5], 10 + s)], 1000 + s * 500, true);
  }
  assert.equal(envOut.filter(c => c.state === "ENVELOPE_SUPPORTED").length, 2, "SubR6 #1 2 targets confirmed");

  // SubR6 #3: >2^53 odd-start decim=1 / decim=2 alignment
  const oddB = (1n << 53n) + 1n;
  const fOdd0 = {id: "c0", timestamp: 10000, capture_sample_position_available: true, capture_epoch: 1,
    capture_first_input_sample: Number(oddB), capture_end_input_sample: Number(oddB + 1024n), input_samples_per_output: 1,
    input_lineage: {available: true, captureEpochExact: "1", firstInputSampleExact: oddB.toString(), endInputSampleExact: (oddB + 1024n).toString(), input_samples_per_output: 1},
    tracks: {timestamp: 10000, data: []}};
  const fOdd1 = {id: "c1", timestamp: 10000, capture_sample_position_available: true, capture_epoch: 1,
    capture_first_input_sample: Number(oddB), capture_end_input_sample: Number(oddB + 1024n), input_samples_per_output: 2,
    input_lineage: {available: true, captureEpochExact: "1", firstInputSampleExact: (oddB + 1n).toString(), endInputSampleExact: (oddB + 1025n).toString(), input_samples_per_output: 2},
    tracks: {timestamp: 10000, data: []}};
  assert.ok(cohortIdentity([fOdd0, fOdd1]) !== null, "SubR6 #3 cohortIdentity");
  const hOdd = new IlluminatorFrameHistory({maxFramesPerLane: 8});
  hOdd.add(fOdd0); hOdd.add(fOdd1);
  assert.equal(hOdd.latestCohort(["c0", "c1"])?.length, 2, "SubR6 #3 latestCohort");

  // HIGH-8: bridge illuminator collapsing TX0 and D invalidates updateConfig
  const defs4 = mkRing(4), gD = geographicPoint3d(RX, [20.15, 0, 0]), gE = geographicPoint3d(RX, [20.075, 0, 0]);
  const txD = {id: "TXD", enabled: true, frequency_hz: 520e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: gD.latitude, longitude: gD.longitude, altitude: gD.altitude}};
  const txE = {id: "TXE", enabled: true, frequency_hz: 522e6, output_sample_rate_hz: 6.144e6, transmitter: {latitude: gE.latitude, longitude: gE.longitude, altitude: gE.altitude}};
  const f8 = new MultiIlluminatorTrackFuser({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: [...defs4, txD]}}});
  for (let k = 0; k < 4; k += 1) {
    const ts = 1000 + k * 500;
    f8.update([...defs4, txD].map(d => ({id: d.id, timestamp: ts, capture_sample_position_available: true, capture_epoch: 1,
      capture_first_input_sample: k * 1000, capture_end_input_sample: (k + 1) * 1000,
      tracks: {timestamp: ts, data: [{id: 1, state: "ACTIVE", delay: ex(d.transmitter, [10, 12, 6]) * d.output_sample_rate_hz / C, doppler: 0}]}})), ts);
  }
  assert.equal(f8.snapshot(2500).tracks.filter(t => t.state === "FUSED_ACTIVE").length, 1);
  f8.updateConfig({location: {rx: RX}, process: {data: {cpi: 0.5}, multi_illuminator: {enabled: true, illuminators: [...defs4, txD, txE]}}});
  assert.equal(f8.snapshot(2600), null, "HIGH-8 bridge invalidates tracks");

  // HIGH-9: stray future timestamp on unrelated geometry does not block healthy recovery
  const txA = mkRing(2)[0].transmitter, txB = mkRing(2)[1].transmitter;
  const coop = new CooperativeDetectionTracker({m: 2, n: 4, maximumCoastSeconds: 10});
  const sA = {key: "nA:c0", node: "nA", channel: "c0", receiver: RX, transmitter: txA, frequency_hz: 500e6, sample_rate_hz: 2e6};
  const sB = {key: "nB:c0", node: "nB", channel: "c0", receiver: RX, transmitter: txA, frequency_hz: 500e6, sample_rate_hz: 2e6};
  const sC = {key: "nC:c0", node: "nC", channel: "c0", receiver: RX, transmitter: txB, frequency_hz: 500e6, sample_rate_hz: 2e6};
  const df = ts => ({timestamp: ts, delay: [10], doppler: [10], snr: [15]});
  coop.update([sA, sB, sC], [{source: sA.key, frame: df(1000)}], 3000);
  coop.update([sA, sB, sC], [{source: sB.key, frame: df(1500)}], 3500);
  coop.update([sA, sB, sC], [{source: sC.key, frame: df(25000)}], 4000);
  let lastCoop;
  for (let i = 0; i < 6; i += 1) {
    const t = 5000 + i * 1000;
    coop.update([sA, sB, sC], [{source: sA.key, frame: df(t)}], t);
    lastCoop = coop.update([sA, sB, sC], [{source: sB.key, frame: df(t + 500)}], t + 500);
  }
  assert.equal(lastCoop.operational_track_claim, true, "HIGH-9 healthy recovery after stray future timestamp");

  // HIGH-6: stray session-changing singleton does not retire healthy session A or delete tracks
  const defs3 = mkRing(3), P = [10, 12, 6];
  const fCoh = new CoherentMultisiteFuser({receiver: RX, defaultTrainingCells: 32, birthPolicy: "3site-any"});
  const mkCoh = (d, ts, k) => ({source_key: `n:${d.id}`, node_id: "n", receiver: RX, transmitter: {...d.transmitter, site_id: d.id},
    frequency_hz: d.frequency_hz, sample_rate_hz: 2e6, cpi_seconds: 0.5, timestamp: ts,
    lineage: {epoch: 1, first_sample: k * 1000, end_sample: (k + 1) * 1000}, searched_cells: 1000,
    candidates: [{excess_km: ex(d.transmitter, P), range_rate_km_s: 0, snr_linear: 20, training_cells: 32, selection_stage: "post_cfar"}]});
  for (let k = 0; k < 4; k += 1) {
    const ts = 10000 + k * 500;
    fCoh.update({schema: "vectorwarp-coherent-candidates-v1", node_id: "n", server_session_id: "sess-A", config_revision: "r1", channels: defs3.map(d => mkCoh(d, ts, k))}, ts);
  }
  fCoh.update({schema: "vectorwarp-coherent-candidates-v1", node_id: "n", server_session_id: "sess-B", config_revision: "r1", channels: [mkCoh(defs3[0], 12000, 4)]}, 12000);
  const afterSing = fCoh.update({schema: "vectorwarp-coherent-candidates-v1", node_id: "n", server_session_id: "sess-A", config_revision: "r1", channels: defs3.map(d => mkCoh(d, 12500, 5))}, 12500);
  assert.equal(afterSing.rejected_channels.length, 0, "HIGH-6 session A preserved");
  assert.equal(afterSing.tracks.filter(t => t.state === "COHERENT_MULTISITE_ACTIVE").length, 1, "HIGH-6 active track preserved");
});
