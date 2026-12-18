"use strict";

const test = require("node:test");
const assert = require("node:assert/strict");
const {
  localPoint3d, geographicPoint3d, excessPath3d, tripleRoots,
  cohortIdentity, fuseTrackCohort, validateFusionAgainstAdsb,
  MultiIlluminatorTrackFuser
} = require("./multi-illuminator-track-fusion");
const {boundedMotionTrajectory} = require("./bounded-motion-feasibility");
const {FederatedGeographicFusion} = require("./federated-geographic-fusion");
const {selectFusedTrackerSnapshot} = require("./node-federation");
const {IlluminatorFrameHistory, RadarSessionStore} = require("./presentation-history");
const {
  independentCfarSumThreshold, sidakCalibratedPfa, CoherentMultisiteFuser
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

function makeCohort(defs, targets, index = 0, rx = RX, epoch = 1) {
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
      const doppler = -rr * d.frequency_hz / C;
      const delayKm = excessPath3d(p, txPt) + (tgt.delayNoiseKm ? tgt.delayNoiseKm(d.id) : 0);
      return {
        id: `${d.id}-t${ti}`, state: "ACTIVE",
        delay: delayKm / (C / d.output_sample_rate_hz),
        doppler, measured: true, source: "radar"
      };
    });
    return {
      id: d.id, sample_rate_hz: d.output_sample_rate_hz,
      capture_sample_position_available: true, capture_epoch: epoch,
      capture_first_input_sample: 1000 + index * 1000,
      capture_end_input_sample: 2000 + index * 1000,
      timestamp: 100000 + index * 500,
      tracks: {timestamp: 100000 + index * 500, data}
    };
  });
}

test("F01/F05: arbitrary 3..8 channel localization stays monotonic and emits honest horizontal-only fixes when altitude is unobservable", () => {
  const highTarget = geographicPoint3d(RX, [0, 10, 4 - RX.altitude / 1000]);
  for (const n of [3, 4, 5, 6, 8]) {
    const defs = MULTI_TX.slice(0, n);
    const cfg = {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs}}};
    const res = fuseTrackCohort(makeCohort(defs, [{point: highTarget}]), cfg);
    assert.equal(res.operational_localization, true, `N=${n} channels must resolve 4km target in 3D`);
  }
  const lowTarget = geographicPoint3d(RX, [-17.68, -17.68, 1.5 - RX.altitude / 1000]);
  const defs5 = MULTI_TX.slice(0, 5);
  const cfg5 = {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs5}}};
  const lowRes = fuseTrackCohort(makeCohort(defs5, [{point: lowTarget}]), cfg5);
  assert.equal(lowRes.operational_localization, false, "Low-altitude vertical ridge must not fake 3D localization");
  assert.equal(lowRes.horizontal_localization, true, "Low-altitude vertical ridge qualifies horizontally");
  const fuser = new MultiIlluminatorTrackFuser(cfg5);
  let last;
  for (let i = 0; i < 3; i += 1) {
    const pt = geographicPoint3d(RX, [-17.68 + i * 0.08, -17.68, 1.5 - RX.altitude / 1000]);
    last = fuser.update(makeCohort(defs5, [{point: pt, vel: [0.16, 0, 0]}], i));
  }
  const hTrack = last.tracks.find(t => t.state === "FUSED_HORIZONTAL_ACTIVE");
  assert.ok(hTrack, "Horizontal-only track confirms as FUSED_HORIZONTAL_ACTIVE");
  assert.equal(hTrack.altitude, null, "Horizontal-only track never fabricates altitude");
  assert.equal(hTrack.altitude_resolved, false);
});

test("F04/F06/C4: noisy non-intersecting roots, 2-site envelopes with extra sites, and 5-site 6-track traffic", () => {
  const tx0 = localPoint3d(RX, MULTI_TX[0].transmitter);
  const tx1 = localPoint3d(RX, MULTI_TX[1].transmitter);
  const tx2 = localPoint3d(RX, MULTI_TX[2].transmitter);
  const p = [12, 8, 5];
  const roots = tripleRoots([
    {transmitter: tx0, excessKm: excessPath3d(p, tx0) + 0.08},
    {transmitter: tx1, excessKm: excessPath3d(p, tx1) - 0.08},
    {transmitter: tx2, excessKm: excessPath3d(p, tx2) + 0.08}
  ]);
  assert.ok(roots.length >= 1, "Noisy non-intersecting tripleRoots yields lightcone fallback seed");

  // F06: 4 configured sites, 1 aircraft only seen on 2 sites -> envelope still emitted
  const defs4 = MULTI_TX.slice(0, 4);
  const cfg4 = {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs4}}};
  const tgt2 = geographicPoint3d(RX, [15, 10, 6]);
  const frames2 = makeCohort(defs4, [{point: tgt2}]);
  frames2[2].tracks.data = [];
  frames2[3].tracks.data = [];
  const envRes = fuseTrackCohort(frames2, cfg4);
  assert.ok(envRes.position_candidates.length >= 1, "2-site unclaimed tracks keep envelope when 4 sites are configured");

  // C4/F07: 5 sites x 6 well-separated targets must not truncate
  const defs5 = MULTI_TX.slice(0, 5);
  const cfg5 = {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs5}}};
  const sixTargets = [0, 1, 2, 3, 4, 5].map(i => ({
    point: geographicPoint3d(RX, [
      (12 + i * 5) * Math.cos(i * 1.05),
      (12 + i * 5) * Math.sin(i * 1.05),
      5 + i * 0.8
    ])
  }));
  const busyRes = fuseTrackCohort(makeCohort(defs5, sixTargets), cfg5);
  assert.ok(!busyRes.diagnostic_reasons.includes("incomplete-bounded-search"),
    "5-site x 6-track scenario must not hit pairEvaluations truncation");
});

test("F08/C1/C2/F19: Doppler-position inconsistency rejected, braking violation rejected, 20-scan noisy cruise survives", () => {
  // F19: continuous-time braking violation [0, 0.45, 0.82] km with dt=1s, maxSpeed=0.45, maxAcc=0.08
  const bad = boundedMotionTrajectory([
    {point: [0, 0, 5], timestamp: 0, covariance: [[1e-6,0,0],[0,1e-6,0],[0,0,1e-6]]},
    {point: [0.45, 0, 5], timestamp: 1000, covariance: [[1e-6,0,0],[0,1e-6,0],[0,0,1e-6]]},
    {point: [0.82, 0, 5], timestamp: 2000, covariance: [[1e-6,0,0],[0,1e-6,0],[0,0,1e-6]]},
    {point: [0.82, 0, 5], timestamp: 3000, covariance: [[1e-6,0,0],[0,1e-6,0],[0,0,1e-6]]}
  ], {maxSpeedKmS: 0.45, maxAccelerationKmS2: 0.08});
  assert.equal(bad, null, "F19: impossible braking deceleration must be rejected");

  // F08: stationary target with large inconsistent Doppler must not confirm
  const defs3 = MULTI_TX.slice(0, 3);
  const cfg3 = {location: {rx: RX}, process: {multi_illuminator: {enabled: true, illuminators: defs3}, tracker: {initiate: {M: 3, N: 6}, delete: 3}}};
  const fuserStat = new MultiIlluminatorTrackFuser(cfg3);
  const statPt = geographicPoint3d(RX, [10, 10, 5]);
  let statRes;
  for (let i = 0; i < 6; i += 1) {
    const frames = makeCohort(defs3, [{point: statPt, vel: [0.22, 0.22, 0]}], i);
    frames.forEach(f => { f.timestamp = f.tracks.timestamp = 100000 + i * 1000; });
    statRes = fuserStat.update(frames);
  }
  assert.equal(statRes.tracks.filter(t => t.state === "FUSED_ACTIVE").length, 0,
    "F08: stationary position with 220 m/s Doppler must not confirm as active aircraft");

  // C1/C2: 20-scan deterministic noisy cruise survives confirmation and continuation
  const fuserCruise = new MultiIlluminatorTrackFuser(cfg3);
  let seed = 42;
  const randn = () => {
    seed = (seed * 1664525 + 1013904223) >>> 0;
    const u1 = Math.max(1e-9, seed / 4294967296);
    seed = (seed * 1664525 + 1013904223) >>> 0;
    const u2 = seed / 4294967296;
    return Math.sqrt(-2 * Math.log(u1)) * Math.cos(2 * Math.PI * u2);
  };
  let cruiseRes;
  for (let i = 0; i < 20; i += 1) {
    const pt = geographicPoint3d(RX, [-15 + i * 0.1, 12 + i * 0.04, 6]);
    const noiseMap = new Map(defs3.map(d => [d.id, randn() * 0.03]));
    cruiseRes = fuserCruise.update(makeCohort(defs3, [{point: pt, vel: [0.2, 0.08, 0], delayNoiseKm: id => noiseMap.get(id)}], i));
  }
  assert.ok(cruiseRes.tracks.some(t => t.state === "FUSED_ACTIVE"),
    "C1/C2: 20-scan noisy cruise trajectory must remain FUSED_ACTIVE");
});

test("F21-F30: N-node federation co-clocked timing, CPI=1s, staleness, live/replay isolation, additive growth, and snapshot selection", () => {
  const cfg = {
    location: {rx: RX},
    process: {data: {cpi: 1.0}, multi_illuminator: {enabled: true, illuminators: []}}
  };
  const target = geographicPoint3d(RX, [10, 12, 6]);
  const makeCh = (node, def, ts, idx, opts = {}) => {
    const dKm = excessPath3d(localPoint3d(RX, target), localPoint3d(RX, def.transmitter));
    return {
      id: def.id, source_key: `${node}:${def.id}`, node_id: node,
      receiver: RX, transmitter: def.transmitter,
      frequency_hz: def.frequency_hz, delay_reference_sample_rate_hz: def.output_sample_rate_hz,
      cpi_seconds: opts.cpi ?? 1.0,
      measurement_time: opts.timing ?? {basis: "producer-bounded-event-time", uncertainty_ms: (opts.cpi ?? 1.0) * 500},
      altitude_datum: "WGS84-ellipsoid",
      delay_units: "bins-at-delay-reference-sample-rate",
      doppler_units: "hz-positive-closing",
      timestamp: ts,
      lineage: {epoch: "1", first_sample: String(idx * 1000), end_sample: String((idx + 1) * 1000)},
      tracks: {timestamp: ts, data: [{id: `${def.id}-1`, state: "ACTIVE", delay: dKm / (C / def.output_sample_rate_hz), doppler: 0}]}
    };
  };
  // CPI=1.0s co-clocked channels must not self-reject (F21/C5)
  const fed = new FederatedGeographicFusion(cfg);
  let res;
  for (let i = 1; i <= 3; i += 1) {
    const ts = 200000 + i * 1000;
    const b = [{
      schema: "vectorwarp-radar-observation-bundle-v1", node_id: "nodeA",
      server_session_id: "sA", config_revision: "r1", generated_at: ts + 50, federation_local: true,
      geographic_provenance: {mode: "live", replay: false},
      federation_transport: {request_started_at: ts + 60, received_at: ts + 70},
      channels: MULTI_TX.slice(0, 3).map(d => makeCh("nodeA", d, ts, i))
    }];
    res = fed.update(b, ts + 70);
  }
  assert.equal(res.available, true, "CPI=1.0s co-clocked federation must not self-reject");
  assert.ok(res.tracks.some(t => t.state === "FUSED_ACTIVE"));
  const beforeFrames = res.tracks[0].supporting_frames;

  // F27: Adding a second node (4th site) must NOT reset established tracks!
  const ts4 = 204000;
  const b4 = [
    {
      schema: "vectorwarp-radar-observation-bundle-v1", node_id: "nodeA",
      server_session_id: "sA", config_revision: "r1", generated_at: ts4 + 50, federation_local: true,
      geographic_provenance: {mode: "live", replay: false},
      federation_transport: {request_started_at: ts4 + 60, received_at: ts4 + 70},
      channels: MULTI_TX.slice(0, 3).map(d => makeCh("nodeA", d, ts4, 4))
    },
    {
      schema: "vectorwarp-radar-observation-bundle-v1", node_id: "nodeB",
      server_session_id: "sB", config_revision: "r1", generated_at: ts4 + 50, federation_local: false,
      geographic_provenance: {mode: "live", replay: false},
      federation_transport: {request_started_at: ts4 + 60, received_at: ts4 + 70},
      channels: [makeCh("nodeB", MULTI_TX[3], ts4, 4)]
    }
  ];
  const res4 = fed.update(b4, ts4 + 70);
  assert.ok(res4.tracks[0].supporting_frames > beforeFrames,
    "F27: adding a new node/channel must preserve existing track history");

  // F23: Replay bundle rejected on live coordinator
  const ts5 = 205000;
  const bReplay = structuredClone(b4);
  bReplay[1].geographic_provenance = {mode: "replay", replay: true};
  bReplay[0].generated_at = ts5 + 50; bReplay[0].federation_transport = {request_started_at: ts5 + 60, received_at: ts5 + 70};
  bReplay[1].generated_at = ts5 + 50; bReplay[1].federation_transport = {request_started_at: ts5 + 60, received_at: ts5 + 70};
  bReplay[0].channels.forEach(c => { c.timestamp = ts5; c.tracks.timestamp = ts5; c.lineage.first_sample = "5000"; c.lineage.end_sample = "6000"; });
  bReplay[1].channels.forEach(c => { c.timestamp = ts5; c.tracks.timestamp = ts5; c.lineage.first_sample = "5000"; c.lineage.end_sample = "6000"; });
  const res5 = fed.update(bReplay, ts5 + 70);
  assert.ok(res5.federation.rejected_sources.some(r => r.reason === "mixed-live-and-replay-provenance"),
    "F23: replay bundle must be rejected on live coordinator");

  // F25: One unbounded remote node must not wipe 3 qualified sources
  const ts6 = 206000;
  const bUnb = structuredClone(b4);
  bUnb[0].generated_at = ts6 + 50; bUnb[0].federation_transport = {request_started_at: ts6 + 60, received_at: ts6 + 70};
  bUnb[1].generated_at = ts6 + 50; bUnb[1].federation_transport = {request_started_at: ts6 + 60, received_at: ts6 + 70};
  bUnb[0].channels.forEach(c => { c.timestamp = ts6; c.tracks.timestamp = ts6; c.lineage.first_sample = "6000"; c.lineage.end_sample = "7000"; });
  bUnb[1].channels.forEach(c => { c.timestamp = ts6; c.tracks.timestamp = ts6; c.lineage.first_sample = "6000"; c.lineage.end_sample = "7000"; c.measurement_time = {basis: "producer-unbounded-event-time", uncertainty_ms: null}; });
  const res6 = fed.update(bUnb, ts6 + 70);
  assert.equal(res6.alignment_qualified, true, "F25: 3 qualified sources stay qualified when 1 extra node is unbounded");
  assert.ok(res6.tracks.some(t => t.state === "FUSED_ACTIVE"));

  // F24: Qualified 0-track federated snapshot must not replace verified local/peer tracks
  const localActive = {available: true, capture_epoch_verified: true, operational_localization: true, tracks: [{id: "F0001", state: "FUSED_ACTIVE"}]};
  const fedEmptyQualified = {available: true, alignment_qualified: true, operational_localization: false, tracks: [], federation: {external_source_contributing: true}};
  assert.equal(selectFusedTrackerSnapshot({federated: fedEmptyQualified, localFused: localActive}), localActive,
    "F24: 0-track qualified federated snapshot must never erase verified active tracks");

  // F28/C7: latestCohort partial fallback when 1 of 4 lanes stalls
  const hist = new IlluminatorFrameHistory({maxFramesPerIlluminator: 8});
  for (let i = 0; i < 3; i += 1) {
    for (const id of ["a", "b", "c"]) {
      hist.add({id, timestamp: 1000 + i * 500, capture_sample_position_available: true,
        capture_epoch: 1, capture_first_input_sample: i * 1000, capture_end_input_sample: (i + 1) * 1000});
    }
    if (i === 0) {
      hist.add({id: "d", timestamp: 1000, capture_sample_position_available: true,
        capture_epoch: 1, capture_first_input_sample: 0, capture_end_input_sample: 1000});
    }
  }
  const partial = hist.latestCohort(["a", "b", "c", "d"], {allowPartialWhenLagged: true});
  assert.equal(partial.length, 3, "F28: stalled 4th lane yields 3-lane cohort once healthy lanes advance");

  // F29: mismatched outer vs nested tracks.timestamp rejected
  assert.equal(cohortIdentity([
    {id: "a", timestamp: 500, capture_sample_position_available: true, capture_epoch: 1, capture_first_input_sample: 0, capture_end_input_sample: 100, tracks: {timestamp: 100, data: []}},
    {id: "b", timestamp: 500, capture_sample_position_available: true, capture_epoch: 1, capture_first_input_sample: 0, capture_end_input_sample: 100, tracks: {timestamp: 100, data: []}}
  ]), null, "F29: mismatched nested tracks.timestamp must be rejected");
});

test("F31/F36/F37/F42/F46-F49: coherent CFAR tail/trials/anti-replay and cooperative geometry/clustering", () => {
  // F36: extreme tail threshold cannot understate max_i R_i bound
  const thr = independentCfarSumThreshold(1.11e-20, [1, 1]);
  assert.ok(thr >= 1.8e20, `F36: expected >= 1.8e20, got ${thr}`);
  // F31: large trial count > MAX_SAFE_INTEGER scales smoothly without saturating
  const pSmall = sidakCalibratedPfa(1e-4, 1e16);
  const pLarge = sidakCalibratedPfa(1e-4, 1e22);
  assert.ok(pLarge < pSmall * 1e-5, "F31: trial counts above MAX_SAFE_INTEGER must continue tightening p_trial");

  // F37 & F42: 1-sample sliding rejected + regressing event timestamp rejected
  const cf = new CoherentMultisiteFuser({receiver: RX, m: 3, n: 5});
  const chAt = (ts, first, end) => MULTI_TX.slice(0, 3).map(d => ({
    source_key: `n1:${d.id}`, node_id: "n1", receiver: RX, transmitter: d.transmitter,
    frequency_hz: d.frequency_hz, sample_rate_hz: d.output_sample_rate_hz, cpi_seconds: 0.5,
    timestamp: ts, lineage: {epoch: 1, first_sample: first, end_sample: end},
    candidates: [{excess_km: 15, range_rate_km_s: 0.1, snr_linear: 9, training_cells: 32}]
  }));
  cf.update({schema: "vectorwarp-coherent-candidates-v1", node_id: "n1", channels: chAt(10000, 1, 101)}, 10000);
  const slide = cf.update({schema: "vectorwarp-coherent-candidates-v1", node_id: "n1", channels: chAt(10500, 2, 102)}, 10500);
  assert.ok(slide.rejected_channels.every(r => r.reason === "insufficient-sample-advance"), "F37: 99% overlap slide rejected");
  const regTs = cf.update({schema: "vectorwarp-coherent-candidates-v1", node_id: "n1", channels: chAt(9500, 101, 201)}, 10500);
  assert.ok(regTs.rejected_channels.every(r => r.reason === "regressing-event-timestamp"), "F42: regressing timestamp rejected");

  // F46: matching site_id with contradictory coordinates rejected
  assert.equal(compatibleGeometry(
    {receiver: {...RX, site_id: "R1"}, transmitter: {...MULTI_TX[0].transmitter, site_id: "T1"}},
    {receiver: {...RX, site_id: "R1"}, transmitter: {...MULTI_TX[1].transmitter, site_id: "T1"}},
    100
  ), false, "F46: matching site_id cannot override contradictory coordinates");

  // F47: 1 ms staggered polls count as 1 CPI hit, not 2
  const coop = new CooperativeDetectionTracker({m: 2, n: 4, cpiSeconds: 0.5});
  const sA = {node: "A", key: "A:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: MULTI_TX[0].transmitter};
  const sB = {node: "B", key: "B:1", channel: "1", frequency_hz: 500e6, sample_rate_hz: 2e6, receiver: RX, transmitter: MULTI_TX[0].transmitter};
  coop.update([sA, sB], [{source: "A:1", frame: {timestamp: 1000, delay: [12], doppler: [50], snr: [15]}}], 1000);
  const r2 = coop.update([sA, sB], [{source: "B:1", frame: {timestamp: 1001, delay: [12], doppler: [50], snr: [15]}}], 1001);
  assert.equal(r2.tracks[0].supporting_cpis, 1, "F47: 1 ms staggered same-CPI polls must not double-vote");
  assert.equal(coop.snapshot(50000).operational_track_claim, false, "F49: expired snapshot clears operational_track_claim");
});

test("F60/F61/F63/F16/F59/F64: ADS-B validation altitude/bipartite/p90 and map bounded-coast/horizontal-only/LineString", () => {
  // F60: altitude mismatch blocks ADS-B match
  const fused = {
    available: true, operational_localization: true, timestamp: 10000,
    tracks: [{id: "F0001", state: "FUSED_ACTIVE", latitude: 40.44, longitude: -80.05, altitude: 5000}]
  };
  const valBadAlt = validateFusionAgainstAdsb(fused, {aircraft: [{hex: "aaa", lat: 40.44, lon: -80.05, alt_geom: 11000 / 0.3048}]});
  assert.equal(valBadAlt.matched_candidates, 0, "F60: 6 km altitude separation must not match");

  // F61: min-cost bipartite matching matches BOTH aircraft instead of greedy 1
  const fused2 = {
    available: true, operational_localization: true, timestamp: 10000,
    tracks: [
      {id: "F1", state: "FUSED_ACTIVE", latitude: 0, longitude: 0, altitude: 6000},
      {id: "F2", state: "FUSED_ACTIVE", latitude: 0, longitude: -0.036, altitude: 6000}
    ]
  };
  const val2 = validateFusionAgainstAdsb(fused2, {aircraft: [
    {hex: "x", lat: 0, lon: 0.004, alt_geom: 6000 / 0.3048},
    {hex: "y", lat: 0, lon: 0.036, alt_geom: 6000 / 0.3048}
  ]});
  assert.equal(val2.matched_candidates, 2, "F61: bipartite matching achieves full cardinality 2");
  // F63: empirical p90 of 2 errors is the larger error, not the smaller
  assert.ok(val2.error_km.p90 >= 3.5, `F63: p90 must not understate error (${val2.error_km.p90})`);

  // F16/F59/F64: fusion_aircraft handles horizontal-only, bounded coasting, explicit unverified rejection, and open LineString envelopes
  const coastTrack = {id: "F0002", track_key: "inst1:F0002", state: "FUSED_COASTING", bounded_coast: true, coast_age_seconds: 2.0, local_east_km: 5, local_north_km: 6, altitude: 5000, contributors: []};
  const horizTrack = {id: "F0003", track_key: "inst1:F0003", state: "FUSED_HORIZONTAL_ACTIVE", localization_mode: "horizontal-only", altitude_resolved: false, altitude: null, local_east_km: 7, local_north_km: 8, contributors: []};
  const mapped = fusionAircraft.mapAircraft([], {available: true, capture_epoch_verified: true, horizontal_localization: true, tracks: [coastTrack, horizTrack]}, RX);
  assert.equal(mapped.length, 2, "Bounded coasting and horizontal-only tracks both render on map");
  assert.equal(mapped.find(a => a.id === "radar:F0003").alt_geom, null, "Horizontal-only track keeps alt_geom null");
  assert.equal(mapped.find(a => a.id === "radar:F0002").coasting, true);
  assert.equal(fusionAircraft.operationalTracks({available: true, capture_epoch_verified: false, alignment_qualified: false, tracks: [coastTrack]}, RX).length, 0,
    "F59: explicitly unverified snapshot fails closed");
  const envFc = fusionAircraft.envelopeGeoJson({
    available: true,
    position_candidates: [{id: "E1", operational_position: false, state: "ENVELOPE_SUPPORTED",
      position_envelope: {closed: false, vertices: [{latitude: 40.4, longitude: -80.0}, {latitude: 40.5, longitude: -79.9}, {latitude: 40.6, longitude: -79.8}]}}]
  }, RX, true);
  assert.equal(envFc.features[0].geometry.type, "LineString", "F64: open envelope emits LineString instead of closed Polygon");
});
