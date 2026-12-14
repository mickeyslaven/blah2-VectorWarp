'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const net = require('node:net');
const http = require('node:http');
const {spawn} = require('node:child_process');
const express = require('express');
const yaml = require('js-yaml');
const {configurationForReceiver} = require('./config-store');

const {
  C_KM_S,
  gammaCfarSurvival,
  gammaCfarAlpha,
  gammaCfarSumThreshold,
  independentCfarSumSurvival,
  independentCfarSumThreshold,
  sidakCalibratedPfa,
  weightedCombinationUncertainty,
  weightedCombinationWithSharedUncertainty,
  weightedCovarianceCombination,
  jointGammaTest,
  combineColocatedSites,
  CoherentMultisiteFuser,
  buildCoherentCandidatesBundle
} = require('./coherent-multisite-fuser');
const {localPoint3d, geographicPoint3d, excessPath3d} = require('./multi-illuminator-track-fusion');
const {installNodeFederation, nodeCapabilities, READS} = require('./node-federation');

const RX = {latitude: 37.5, longitude: -122.0, altitude: 50, site_id: 'rx-main'};

function offsetPoint(origin, eastKm, northKm, altitudeM) {
  const pt = geographicPoint3d(origin, [eastKm, northKm, 0]);
  return {latitude: pt.latitude, longitude: pt.longitude, altitude: altitudeM};
}

// Generic topology-independent transmitters around RX (no station names or hardcoded frequencies)
const TX_SITES = {
  siteA: {...offsetPoint(RX, -18, 12, 180), site_id: 'tx-site-a'},
  siteB: {...offsetPoint(RX, 22, 14, 210), site_id: 'tx-site-b'},
  siteC: {...offsetPoint(RX, 3, -24, 150), site_id: 'tx-site-c'},
  siteD: {...offsetPoint(RX, -15, -16, 190), site_id: 'tx-site-d'}
};

function syntheticObservation(pointEnu, velEnu, tx, freqHz) {
  const txEnu = localPoint3d(RX, tx);
  const excessKm = excessPath3d(pointEnu, txEnu);
  const rxNorm = Math.hypot(...pointEnu);
  const fromTx = [pointEnu[0] - txEnu[0], pointEnu[1] - txEnu[1], pointEnu[2] - txEnu[2]];
  const txNorm = Math.hypot(...fromTx);
  const g = [
    pointEnu[0] / rxNorm + fromTx[0] / txNorm,
    pointEnu[1] / rxNorm + fromTx[1] / txNorm,
    pointEnu[2] / rxNorm + fromTx[2] / txNorm
  ];
  const rangeRateKmS = g[0] * velEnu[0] + g[1] * velEnu[1] + g[2] * velEnu[2];
  const dopplerHz = -rangeRateKmS * freqHz / C_KM_S;
  const bearingDegTrue = (Math.atan2(pointEnu[0], pointEnu[1]) * 180 / Math.PI + 360) % 360;
  return {excess_km: excessKm, range_rate_km_s: rangeRateKmS, doppler_hz: dopplerHz, bearing_deg_true: bearingDegTrue};
}

function makeChannel({
  sourceKey,
  nodeId = 'node-alpha',
  receiver = RX,
  transmitter,
  frequencyHz,
  sampleRateHz = 2.0e6,
  cpiSeconds = 0.5,
  timestamp,
  epoch = 1,
  firstSample,
  endSample,
  bearingLobes,
  searchedCells,
  upstreamTrials,
  inGateSearchedCells,
  colocatedGridAligned,
  candidates
}) {
  return {
    source_key: sourceKey,
    node_id: nodeId,
    receiver,
    transmitter,
    frequency_hz: frequencyHz,
    sample_rate_hz: sampleRateHz,
    cpi_seconds: cpiSeconds,
    timestamp,
    lineage: {epoch, first_sample: firstSample, end_sample: endSample},
    ...(bearingLobes ? {bearing_lobes: bearingLobes} : {}),
    ...(searchedCells !== undefined ? {searched_cells: searchedCells} : {}),
    ...(upstreamTrials !== undefined ? {upstream_trials: upstreamTrials} : {}),
    ...(inGateSearchedCells !== undefined ? {in_gate_searched_cells: inGateSearchedCells} : {}),
    ...(colocatedGridAligned !== undefined ? {colocated_grid_aligned: colocatedGridAligned} : {}),
    candidates
  };
}

test('exact Gamma(K) CA-CFAR survival and alpha match IntegratedCfar.h for K=1,2,3,4,8', () => {
  for (const trainingCells of [8, 16, 32, 64]) {
    for (const pfa of [1e-3, 1e-4, 1e-6, 1e-10]) {
      // K=1 exact closed form: alpha = N * (pfa^(-1/N) - 1)
      const closedFormK1 = trainingCells * (Math.pow(pfa, -1 / trainingCells) - 1);
      const alphaK1 = gammaCfarAlpha(pfa, trainingCells, 1);
      assert.ok(Math.abs(alphaK1 - closedFormK1) / closedFormK1 < 1e-12,
        `K=1 alpha mismatch for N=${trainingCells}, pfa=${pfa}`);
      assert.ok(Math.abs(gammaCfarSurvival(alphaK1, trainingCells, 1) - pfa) <= Math.max(1e-12, pfa * 1e-10));

      let previousAlpha = alphaK1;
      for (const k of [2, 3, 4, 8]) {
        const alpha = gammaCfarAlpha(pfa, trainingCells, k);
        const survival = gammaCfarSurvival(alpha, trainingCells, k);
        assert.ok(Math.abs(survival - pfa) <= Math.max(1e-12, pfa * 1e-9),
          `K=${k} survival inversion error: got ${survival}, expected ${pfa}`);
        assert.ok(alpha < previousAlpha,
          `Gamma(${k}) power-mean threshold must decrease strictly with K`);
        previousAlpha = alpha;
        assert.equal(gammaCfarSumThreshold(pfa, trainingCells, k), k * alpha);
      }
    }
  }
  // Exact boundary check matching IntegratedCfar.h parameter validation
  assert.throws(() => gammaCfarSurvival(1, 0, 1), RangeError);
  assert.throws(() => gammaCfarSurvival(1, 32, 0), RangeError);
  assert.throws(() => gammaCfarSurvival(1, 32, 9), RangeError);
  assert.throws(() => gammaCfarSurvival(-0.1, 32, 2), RangeError);
  assert.throws(() => gammaCfarAlpha(0, 32, 2), RangeError);
  assert.throws(() => gammaCfarAlpha(1, 32, 2), RangeError);
});

test('co-located 2-channel and 3-channel sub-threshold coherent SNR summing counts as only 1 geometry site', () => {
  const fuser = new CoherentMultisiteFuser({
    receiver: RX,
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    defaultTrainingCells: 32
  });
  const singleAlpha = gammaCfarAlpha(1e-4, 32, 1); // ~10.67
  const sumThresh2 = gammaCfarSumThreshold(1e-4, 32, 2); // ~13.52
  const sumThresh3 = gammaCfarSumThreshold(1e-4, 32, 3); // ~15.61

  // Two co-located carriers (20m apart, same tower) each at SNR 8.0 (< 10.67 single-channel)
  const txCo2 = offsetPoint(TX_SITES.siteA, 0.015, 0.01, 182);
  const obs = syntheticObservation([15, 22, 5.5], [0.16, -0.05, 0], TX_SITES.siteA, 100e6);
  const bundle2 = {
    schema: 'vectorwarp-coherent-candidates-v1',
    node_id: 'node-alpha',
    channels: [
      makeChannel({
        sourceKey: 'node-alpha:car-1',
        transmitter: {...TX_SITES.siteA, site_id: undefined},
        frequencyHz: 100e6,
        timestamp: 1000,
        firstSample: 0,
        endSample: 1000000,
        candidates: [{
          excess_km: obs.excess_km,
          range_rate_km_s: obs.range_rate_km_s,
          snr_linear: 8.0,
          coherent_depth: 4,
          coherence: 0.88,
          training_cells: 32
        }]
      }),
      makeChannel({
        sourceKey: 'node-alpha:car-2',
        transmitter: txCo2,
        frequencyHz: 112e6,
        timestamp: 1000,
        firstSample: 0,
        endSample: 1000000,
        candidates: [{
          excess_km: obs.excess_km + 0.02,
          range_rate_km_s: obs.range_rate_km_s - 0.001,
          snr_linear: 8.0,
          coherent_depth: 4,
          coherence: 0.85,
          training_cells: 32
        }]
      })
    ]
  };
  assert.ok(8.0 < singleAlpha && 16.0 > sumThresh2);
  const res2 = fuser.update(bundle2, 1000);
  assert.equal(res2.available, true);
  assert.equal(res2.adsb_used_by_solver, false);
  assert.equal(res2.pre_cfar_coherent_fusion, true);
  assert.equal(res2.distinct_transmitter_sites, 1, 'co-located carriers must count as 1 geometry site');
  assert.equal(res2.site_candidates.length, 1, 'co-located cluster must emit ONE site-level candidate');
  assert.equal(res2.site_candidates[0].carrier_count, 2);
  assert.equal(res2.site_candidates[0].snr_linear_sum, 16.0);
  assert.equal(res2.site_candidates[0].any_single_channel_cfar_passed, false);
  assert.equal(res2.site_candidates[0].site_cfar_passed, true);
  assert.equal(res2.site_candidates[0].pre_cfar_site_promoted, true);
  assert.equal(res2.hypotheses.length, 0, 'co-located carriers cannot fabricate 3D geometry');

  // Three co-located carriers (matching explicit site_id) each at SNR 6.0 (< 10.67), sum = 18.0 > Gamma(3)
  const fuser3 = new CoherentMultisiteFuser({receiver: RX, coLocationRadiusM: 100, defaultTrainingCells: 32});
  assert.ok(6.0 < singleAlpha && 18.0 > sumThresh3);
  const res3 = fuser3.update({
    schema: 'vectorwarp-coherent-candidates-v1',
    node_id: 'node-alpha',
    channels: [100e6, 118e6, 134e6].map((freq, idx) => makeChannel({
      sourceKey: `node-alpha:car-${idx + 1}`,
      transmitter: TX_SITES.siteA,
      frequencyHz: freq,
      timestamp: 2000,
      firstSample: 0,
      endSample: 1000000,
      candidates: [{
        excess_km: obs.excess_km + idx * 0.01,
        range_rate_km_s: obs.range_rate_km_s,
        snr_linear: 6.0,
        coherent_depth: 8,
        coherence: 0.9,
        training_cells: 32
      }]
    }))
  }, 2000);
  assert.equal(res3.distinct_transmitter_sites, 1, '3 co-located carriers still count as 1 geometry site');
  assert.equal(res3.site_candidates.length, 1);
  assert.equal(res3.site_candidates[0].carrier_count, 3);
  assert.equal(res3.site_candidates[0].snr_linear_sum, 18.0);
  assert.equal(res3.site_candidates[0].any_single_channel_cfar_passed, false);
  assert.equal(res3.site_candidates[0].site_cfar_passed, true);
  assert.equal(res3.site_candidates[0].pre_cfar_site_promoted, true);
  assert.equal(res3.hypotheses.length, 0);
});

test('3-site sub-threshold 3D track birth and M-of-N confirmation where zero channels pass single-channel CFAR', () => {
  const fuser = new CoherentMultisiteFuser({
    receiver: RX,
    m: 3,
    n: 5,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    defaultTrainingCells: 32
  });
  const singleAlpha = gammaCfarAlpha(1e-4, 32, 1);
  const perChannelSnr = 6.5; // strictly below single-channel CFAR (~10.67)
  assert.ok(perChannelSnr < singleAlpha);
  assert.ok(3 * perChannelSnr > gammaCfarSumThreshold(1e-4, 32, 3));

  const p0 = [12.0, 18.0, 6.0]; // km ENU (~6 km altitude)
  const v = [0.18, -0.06, 0.005]; // km/s (~190 m/s)
  const cpiSeconds = 0.5;
  const siteList = [
    {key: 'node-a:s1', node: 'node-a', tx: TX_SITES.siteA, freq: 100e6},
    {key: 'node-a:s2', node: 'node-a', tx: TX_SITES.siteB, freq: 115e6},
    {key: 'node-b:s3', node: 'node-b', tx: TX_SITES.siteC, freq: 130e6}
  ];

  let lastResult = null;
  for (let step = 0; step < 3; step += 1) {
    const tSec = step * cpiSeconds;
    const p = [p0[0] + v[0] * tSec, p0[1] + v[1] * tSec, p0[2] + v[2] * tSec];
    const ts = 10000 + step * 500;
    const firstSample = step * 1000000;
    const endSample = (step + 1) * 1000000;
    const channels = siteList.map(s => {
      const obs = syntheticObservation(p, v, s.tx, s.freq);
      return makeChannel({
        sourceKey: s.key,
        nodeId: s.node,
        transmitter: s.tx,
        frequencyHz: s.freq,
        cpiSeconds,
        timestamp: ts,
        firstSample,
        endSample,
        candidates: [{
          excess_km: obs.excess_km,
          range_rate_km_s: obs.range_rate_km_s,
          doppler_hz: obs.doppler_hz,
          snr_linear: perChannelSnr,
          coherent_depth: 4,
          coherence: 0.91,
          training_cells: 32
        }]
      });
    });
    lastResult = fuser.update({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'multi', channels}, ts);
    assert.equal(lastResult.adsb_used_by_solver, false);
    assert.equal(lastResult.pre_cfar_coherent_fusion, true);
    assert.equal(lastResult.site_candidates.every(c => !c.any_single_channel_cfar_passed), true);
    assert.equal(lastResult.tracks.length, 1);
    if (step < 2) {
      assert.equal(lastResult.tracks[0].state, 'COHERENT_MULTISITE_CANDIDATE');
    } else {
      assert.equal(lastResult.tracks[0].state, 'COHERENT_MULTISITE_ACTIVE');
    }
  }

  const finalTrueP = [p0[0] + v[0] * 1.0, p0[1] + v[1] * 1.0, p0[2] + v[2] * 1.0];
  const track = lastResult.tracks[0];
  assert.equal(track.pre_cfar_promoted, true);
  assert.equal(track.distinct_sites, 3);
  assert.equal(track.supporting_cpis, 3);
  const posErrKm = Math.hypot(
    track.local_east_km - finalTrueP[0],
    track.local_north_km - finalTrueP[1],
    track.local_up_km - finalTrueP[2]
  );
  assert.ok(posErrKm < 0.05, `3D position error too large: ${posErrKm} km`);
  const velErrMps = Math.hypot(
    track.velocity_east_km_s - v[0],
    track.velocity_north_km_s - v[1],
    track.velocity_up_km_s - v[2]
  ) * 1000;
  assert.ok(velErrMps < 5, `3D velocity error too large: ${velErrMps} m/s`);
});

test('2-site + bearing lobe (coherent array) 3D track birth and confirmation', () => {
  const fuser = new CoherentMultisiteFuser({
    receiver: RX,
    m: 3,
    n: 5,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    defaultTrainingCells: 32
  });
  const perChannelSnr = 8.0; // strictly sub-threshold (< 10.67), 2-site sum = 16.0 > Gamma(2) (~13.52)
  assert.ok(perChannelSnr < gammaCfarAlpha(1e-4, 32, 1));
  assert.ok(2 * perChannelSnr > gammaCfarSumThreshold(1e-4, 32, 2));

  const p0 = [16.0, 14.0, 5.2];
  const v = [0.14, 0.07, 0.0];
  const cpiSeconds = 0.5;

  let lastResult = null;
  for (let step = 0; step < 3; step += 1) {
    const tSec = step * cpiSeconds;
    const p = [p0[0] + v[0] * tSec, p0[1] + v[1] * tSec, p0[2] + v[2] * tSec];
    const ts = 20000 + step * 500;
    const obsA = syntheticObservation(p, v, TX_SITES.siteA, 100e6);
    const obsB = syntheticObservation(p, v, TX_SITES.siteB, 118e6);
    const channels = [
      makeChannel({
        sourceKey: 'array-node:s1',
        nodeId: 'array-node',
        transmitter: TX_SITES.siteA,
        frequencyHz: 100e6,
        cpiSeconds,
        timestamp: ts,
        firstSample: step * 1000000,
        endSample: (step + 1) * 1000000,
        bearingLobes: [{bearing_deg_true: obsA.bearing_deg_true, half_width_deg: 4.0}],
        candidates: [{
          excess_km: obsA.excess_km,
          range_rate_km_s: obsA.range_rate_km_s,
          snr_linear: perChannelSnr,
          coherent_depth: 4,
          training_cells: 32
        }]
      }),
      makeChannel({
        sourceKey: 'peer-node:s2',
        nodeId: 'peer-node',
        transmitter: TX_SITES.siteB,
        frequencyHz: 118e6,
        cpiSeconds,
        timestamp: ts,
        firstSample: step * 1000000,
        endSample: (step + 1) * 1000000,
        candidates: [{
          excess_km: obsB.excess_km,
          range_rate_km_s: obsB.range_rate_km_s,
          snr_linear: perChannelSnr,
          coherent_depth: 4,
          training_cells: 32
        }]
      })
    ];
    lastResult = fuser.update({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'array-node', channels}, ts);
    assert.equal(lastResult.distinct_transmitter_sites, 2);
  }

  const active = lastResult.tracks.filter(t => t.state === 'COHERENT_MULTISITE_ACTIVE');
  assert.equal(active.length, 1);
  assert.equal(active[0].geometry_mode, 'two-site-plus-bearing');
  assert.equal(active[0].pre_cfar_promoted, true);
  assert.ok(active[0].bearing_lobe !== null);
  const finalTrueP = [p0[0] + v[0] * 1.0, p0[1] + v[1] * 1.0, p0[2] + v[2] * 1.0];
  const errKm = Math.hypot(
    active[0].local_east_km - finalTrueP[0],
    active[0].local_north_km - finalTrueP[1],
    active[0].local_up_km - finalTrueP[2]
  );
  assert.ok(errKm < 0.2, `2-site+bearing 3D error too large: ${errKm} km`);
});

test('trajectory-cued fade continuation via projectTrackCues sustains active track when channels fade', () => {
  const fuser = new CoherentMultisiteFuser({
    receiver: RX,
    m: 3,
    n: 5,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    continuationPfa: 1e-3,
    defaultTrainingCells: 32
  });
  const p0 = [10.0, 20.0, 5.8];
  const v = [0.2, -0.04, 0.0];
  const cpiSeconds = 0.5;
  const siteDefs = [
    {key: 'node-a:s1', node: 'node-a', tx: TX_SITES.siteA, freq: 100e6},
    {key: 'node-a:s2', node: 'node-a', tx: TX_SITES.siteB, freq: 112e6},
    {key: 'node-a:s3', node: 'node-a', tx: TX_SITES.siteC, freq: 128e6}
  ];

  // Confirm track over 3 CPIs
  for (let step = 0; step < 3; step += 1) {
    const tSec = step * cpiSeconds;
    const p = [p0[0] + v[0] * tSec, p0[1] + v[1] * tSec, p0[2] + v[2] * tSec];
    const ts = 30000 + step * 500;
    const channels = siteDefs.map(s => {
      const obs = syntheticObservation(p, v, s.tx, s.freq);
      return makeChannel({
        sourceKey: s.key,
        nodeId: s.node,
        transmitter: s.tx,
        frequencyHz: s.freq,
        cpiSeconds,
        timestamp: ts,
        firstSample: step * 1000000,
        endSample: (step + 1) * 1000000,
        candidates: [{
          excess_km: obs.excess_km,
          range_rate_km_s: obs.range_rate_km_s,
          snr_linear: 6.8,
          coherent_depth: 4,
          training_cells: 32
        }]
      });
    });
    const res = fuser.update({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'node-a', channels}, ts);
    if (step === 2) assert.equal(res.tracks[0].state, 'COHERENT_MULTISITE_ACTIVE');
  }

  // Project cues 0.5 s ahead and verify exact delay/range-rate/Doppler predictions
  const pLeadTrue = [p0[0] + v[0] * 1.5, p0[1] + v[1] * 1.5, p0[2] + v[2] * 1.5];
  const cueProjection = fuser.projectTrackCues(siteDefs.map(s => ({
    source_key: s.key,
    node_id: s.node,
    receiver: RX,
    transmitter: s.tx,
    frequency_hz: s.freq,
    sample_rate_hz: 2.0e6,
    cpi_seconds: cpiSeconds
  })), 0.5);
  assert.equal(cueProjection.schema, 'vectorwarp-coherent-track-cues-v1');
  assert.equal(cueProjection.adsb_used_by_solver, false);
  assert.equal(cueProjection.pre_cfar_coherent_fusion, true);
  assert.equal(cueProjection.cues.length, 3);
  for (const s of siteDefs) {
    const cue = cueProjection.cues.find(c => c.source_key === s.key);
    const truth = syntheticObservation(pLeadTrue, v, s.tx, s.freq);
    assert.ok(cue, `missing cue for ${s.key}`);
    assert.ok(Math.abs(cue.excess_km - truth.excess_km) < 1e-3, `cue excess mismatch for ${s.key}`);
    assert.ok(Math.abs(cue.range_rate_km_s - truth.range_rate_km_s) < 1e-4, `cue range rate mismatch for ${s.key}`);
    assert.ok(Math.abs(cue.doppler_hz - truth.doppler_hz) < 0.5, `cue doppler mismatch for ${s.key}`);
  }

  // Deep fade on CPI 3 and CPI 4: Site C drops completely, Sites A & B fade to SNR 6.0
  // (below single-channel ~10.67 and below 2-site blind-birth ~13.52, but above cued Gamma(2) pfa=1e-3 ~10.65)
  const fadedSnr = 6.0;
  assert.ok(fadedSnr < gammaCfarAlpha(1e-4, 32, 1));
  assert.ok(2 * fadedSnr < gammaCfarSumThreshold(1e-4, 32, 2));
  assert.ok(2 * fadedSnr > gammaCfarSumThreshold(1e-3, 32, 2));

  for (const step of [3, 4]) {
    const tSec = step * cpiSeconds;
    const p = [p0[0] + v[0] * tSec, p0[1] + v[1] * tSec, p0[2] + v[2] * tSec];
    const ts = 30000 + step * 500;
    const channels = siteDefs.map((s, idx) => {
      const obs = syntheticObservation(p, v, s.tx, s.freq);
      return makeChannel({
        sourceKey: s.key,
        nodeId: s.node,
        transmitter: s.tx,
        frequencyHz: s.freq,
        cpiSeconds,
        timestamp: ts,
        firstSample: step * 1000000,
        endSample: (step + 1) * 1000000,
        candidates: idx < 2 ? [{
          excess_km: obs.excess_km,
          range_rate_km_s: obs.range_rate_km_s,
          snr_linear: fadedSnr,
          coherent_depth: 8,
          training_cells: 32
        }] : [] // Site C faded out completely
      });
    });
    const res = fuser.update({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'node-a', channels}, ts);
    assert.equal(res.hypotheses.length, 0, 'faded 2-site without bearing must not blind-birth');
    assert.equal(res.tracks.length, 1);
    assert.equal(res.tracks[0].state, 'COHERENT_MULTISITE_ACTIVE',
      `track must stay ACTIVE via trajectory-cued continuation at step ${step}`);
    assert.equal(res.tracks[0].misses, 0);
    assert.equal(res.tracks[0].continuation_mode, 'trajectory-cued');
  }
});

test('adversarial null test: random uncorrelated clutter across 4 sites produces zero promoted tracks', () => {
  // Deterministic Mulberry32 PRNG
  let seed = 0x51a7c0de;
  const rand = () => {
    seed |= 0; seed = (seed + 0x6d2b79f5) | 0;
    let t = Math.imul(seed ^ (seed >>> 15), 1 | seed);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
  const expSample = () => -Math.log(Math.max(1e-12, 1 - rand()));

  const fuser = new CoherentMultisiteFuser({
    receiver: RX,
    m: 3,
    n: 5,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    defaultTrainingCells: 32
  });

  const siteDefs = [
    {key: 'n1:a', node: 'n1', tx: TX_SITES.siteA, freq: 100e6},
    {key: 'n1:b', node: 'n1', tx: TX_SITES.siteB, freq: 112e6},
    {key: 'n2:c', node: 'n2', tx: TX_SITES.siteC, freq: 124e6},
    {key: 'n2:d', node: 'n2', tx: TX_SITES.siteD, freq: 138e6}
  ];

  for (let step = 0; step < 12; step += 1) {
    const ts = 40000 + step * 500;
    const channels = siteDefs.map(s => {
      const candidates = Array.from({length: 10}, () => ({
        excess_km: 5 + rand() * 90,
        range_rate_km_s: (rand() - 0.5) * 0.9,
        snr_linear: 2.5 + Math.min(5.5, expSample() * 1.8), // uncorrelated sub-threshold noise peaks
        coherent_depth: 4,
        training_cells: 32
      }));
      return makeChannel({
        sourceKey: s.key,
        nodeId: s.node,
        transmitter: s.tx,
        frequencyHz: s.freq,
        cpiSeconds: 0.5,
        timestamp: ts,
        firstSample: step * 1000000,
        endSample: (step + 1) * 1000000,
        candidates
      });
    });
    const res = fuser.update({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'null-test', channels}, ts);
    const countsBySite = new Map();
    for (const sc of res.site_candidates) {
      countsBySite.set(sc.site_id, (countsBySite.get(sc.site_id) || 0) + 1);
    }
    const counts = [...countsBySite.values()];
    let expectedTrials = 0;
    for (let i = 0; i < counts.length; i += 1) {
      for (let j = i + 1; j < counts.length; j += 1) {
        for (let k = j + 1; k < counts.length; k += 1) {
          expectedTrials += counts[i] * counts[j] * counts[k];
        }
      }
    }
    assert.ok(expectedTrials > 1000);
    assert.equal(res.effective_trials, expectedTrials, 'effective_trials must match exact site-triple combinatorial count');
    assert.ok(res.calibrated_pfa < 1e-4 &&
      Math.abs(res.calibrated_pfa - sidakCalibratedPfa(1e-4, expectedTrials)) < 1e-18);
    const promoted = res.tracks.filter(t =>
      t.state === 'COHERENT_MULTISITE_ACTIVE' || t.state === 'COHERENT_MULTISITE_COASTING');
    assert.equal(promoted.length, 0, `unexpected promoted clutter track at step ${step}`);
  }
});

test('anti-replay rejects repeated or regressing end_sample while permitting advancing overlapping CPIs', () => {
  const fuser = new CoherentMultisiteFuser({
    receiver: RX,
    m: 3,
    n: 5,
    defaultTrainingCells: 32
  });
  const p0 = [14.0, 16.0, 5.5];
  const v = [0.16, -0.04, 0.0];
  const siteDefs = [
    {key: 'node-a:s1', node: 'node-a', tx: TX_SITES.siteA, freq: 100e6},
    {key: 'node-a:s2', node: 'node-a', tx: TX_SITES.siteB, freq: 115e6},
    {key: 'node-a:s3', node: 'node-a', tx: TX_SITES.siteC, freq: 130e6}
  ];

  const makeBundleAt = (tSec, ts, firstSample, endSample) => {
    const p = [p0[0] + v[0] * tSec, p0[1] + v[1] * tSec, p0[2] + v[2] * tSec];
    return {
      schema: 'vectorwarp-coherent-candidates-v1',
      node_id: 'node-a',
      channels: siteDefs.map(s => {
        const obs = syntheticObservation(p, v, s.tx, s.freq);
        return makeChannel({
          sourceKey: s.key,
          nodeId: s.node,
          transmitter: s.tx,
          frequencyHz: s.freq,
          cpiSeconds: 0.5,
          timestamp: ts,
          epoch: 1,
          firstSample,
          endSample,
          candidates: [{
            excess_km: obs.excess_km,
            range_rate_km_s: obs.range_rate_km_s,
            snr_linear: 7.0,
            coherent_depth: 4,
            training_cells: 32
          }]
        });
      })
    };
  };

  // Initial CPI [0, 1_000_000]
  const r1 = fuser.update(makeBundleAt(0.0, 50000, 0, 1000000), 50000);
  assert.equal(r1.accepted_channels.length, 3);
  assert.equal(r1.tracks.length, 1);
  assert.equal(r1.tracks[0].supporting_cpis, 1);

  // Exact replay [0, 1_000_000] with later timestamp -> REJECTED
  const replay = fuser.update(makeBundleAt(0.0, 50250, 0, 1000000), 50250);
  assert.equal(replay.accepted_channels.length, 0);
  assert.equal(replay.rejected_channels.length, 3);
  assert.ok(replay.rejected_channels.every(item => item.reason === 'replayed-or-non-advancing-sample-interval'));
  assert.equal(replay.tracks[0].supporting_cpis, 1, 'replayed CPI must not increment support');

  // Regressing end_sample [100_000, 900_000] -> REJECTED
  const regressed = fuser.update(makeBundleAt(0.1, 50300, 100000, 900000), 50300);
  assert.equal(regressed.accepted_channels.length, 0);
  assert.equal(regressed.rejected_channels.length, 3);
  assert.equal(regressed.tracks[0].supporting_cpis, 1);

  // Non-advancing first_sample [0, 1_500_000] -> REJECTED
  const nonAdvFirst = fuser.update(makeBundleAt(0.25, 50350, 0, 1500000), 50350);
  assert.equal(nonAdvFirst.accepted_channels.length, 0);
  assert.equal(nonAdvFirst.rejected_channels.length, 3);
  assert.ok(nonAdvFirst.rejected_channels.every(item => item.reason === 'non-advancing-first-sample'));
  assert.equal(nonAdvFirst.tracks[0].supporting_cpis, 1);

  // Valid advancing OVERLAPPING CPI [500_000, 1_500_000] (50% overlap, both first & end advance) -> ACCEPTED
  const overlap1 = fuser.update(makeBundleAt(0.25, 50250, 500000, 1500000), 50250);
  assert.equal(overlap1.accepted_channels.length, 3);
  assert.equal(overlap1.rejected_channels.length, 0);
  assert.equal(overlap1.tracks[0].supporting_cpis, 2);

  // Second valid advancing OVERLAPPING CPI [1_000_000, 2_000_000] -> ACCEPTED & promoted ACTIVE
  const overlap2 = fuser.update(makeBundleAt(0.50, 50500, 1000000, 2000000), 50500);
  assert.equal(overlap2.accepted_channels.length, 3);
  assert.equal(overlap2.tracks[0].supporting_cpis, 3);
  assert.equal(overlap2.tracks[0].state, 'COHERENT_MULTISITE_ACTIVE');
});

test('coordinator kiosk role proxies peer radar /api/federation/coherent-multisite with zero local fusion compute', async t => {
  assert.ok(READS.has('/api/radar/coherent-candidates'));
  assert.ok(READS.has('/api/federation/coherent-multisite'));

  const serve = async handler => {
    const server = http.createServer(handler);
    await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
    t.after(() => new Promise(resolve => { server.close(resolve); server.closeAllConnections(); }));
    return {server, port: server.address().port, origin: `http://127.0.0.1:${server.address().port}`};
  };

  let candidateRequestsToPeers = 0;
  const makeRadarPeer = async (id, coherentResponse) => {
    return serve((req, res) => {
      const pathname = new URL(req.url, 'http://localhost').pathname;
      res.setHeader('X-VectorWarp-Node-Id', id);
      res.setHeader('Content-Type', 'application/json');
      if (pathname === '/api/federation/identity') return res.end(JSON.stringify({identity: id}));
      if (pathname === '/api/federation/capabilities') {
        return res.end(JSON.stringify({...nodeCapabilities(), node_role: 'radar'}));
      }
      if (pathname === '/api/radar/coherent-candidates') {
        candidateRequestsToPeers += 1;
        return res.end(JSON.stringify({schema: 'vectorwarp-coherent-candidates-v1', node_id: id, channels: []}));
      }
      if (pathname === '/api/federation/coherent-multisite') {
        return res.end(JSON.stringify(coherentResponse));
      }
      res.end('{}');
    });
  };

  const stalePeer = await makeRadarPeer('radar-peer-older', {
    schema: 'vectorwarp-coherent-multisite-fusion-v1',
    available: true,
    adsb_used_by_solver: false,
    pre_cfar_coherent_fusion: true,
    timestamp: 60000,
    distinct_transmitter_sites: 3,
    tracks: [],
    hypotheses: []
  });
  const freshPeer = await makeRadarPeer('radar-peer-fresh', {
    schema: 'vectorwarp-coherent-multisite-fusion-v1',
    available: true,
    adsb_used_by_solver: false,
    pre_cfar_coherent_fusion: true,
    timestamp: 61500,
    distinct_transmitter_sites: 3,
    tracks: [{
      id: 'CM0001',
      state: 'COHERENT_MULTISITE_ACTIVE',
      latitude: 37.65,
      longitude: -121.85,
      altitude: 5800,
      pre_cfar_promoted: true
    }],
    hypotheses: []
  });

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-coherent-coord-'));
  t.after(() => fs.rmSync(tmpDir, {recursive: true, force: true}));
  const regFile = path.join(tmpDir, 'nodes.json');
  fs.writeFileSync(regFile, JSON.stringify({
    nodes: [
      {id: 'radar-peer-older', label: 'Older Radar', expectedIdentity: 'radar-peer-older', url: stalePeer.origin, role: 'radar'},
      {id: 'radar-peer-fresh', label: 'Fresh Radar', expectedIdentity: 'radar-peer-fresh', url: freshPeer.origin, role: 'radar'}
    ]
  }), {mode: 0o600});

  const prevRole = process.env.VECTORWARP_NODE_ROLE;
  const prevId = process.env.VECTORWARP_NODE_ID;
  process.env.VECTORWARP_NODE_ROLE = 'coordinator';
  process.env.VECTORWARP_NODE_ID = 'kiosk-display';
  const app = express();
  app.use(express.json());
  const coordinator = await serve(app);
  try {
    installNodeFederation(app, regFile, {config: {network: {ports: {api: coordinator.port}}}});
  } finally {
    if (prevRole === undefined) delete process.env.VECTORWARP_NODE_ROLE;
    else process.env.VECTORWARP_NODE_ROLE = prevRole;
    if (prevId === undefined) delete process.env.VECTORWARP_NODE_ID;
    else process.env.VECTORWARP_NODE_ID = prevId;
  }

  const response = await fetch(`${coordinator.origin}/api/federation/coherent-multisite`);
  assert.equal(response.status, 200);
  const body = await response.json();
  assert.equal(body.schema, 'vectorwarp-coherent-multisite-fusion-v1');
  assert.equal(body.available, true);
  assert.equal(body.node_role, 'coordinator');
  assert.equal(body.local_fusion_executed, false, 'coordinator must not execute local coherent fusion');
  assert.equal(body.federation_proxied, true);
  assert.equal(body.federation_source_node, 'radar-peer-fresh', 'coordinator must select freshest active radar peer');
  assert.equal(body.adsb_used_by_solver, false);
  assert.equal(body.pre_cfar_coherent_fusion, true);
  assert.equal(body.tracks.length, 1);
  assert.equal(body.tracks[0].id, 'CM0001');
  assert.equal(candidateRequestsToPeers, 0, 'coordinator must never poll /api/radar/coherent-candidates');

  // Verify buildCoherentCandidatesBundle produces canonical vectorwarp-coherent-candidates-v1
  const bundle = buildCoherentCandidatesBundle({
    nodeId: 'radar-peer-fresh',
    serverSessionId: 'sess-1',
    configRevision: 'rev-1',
    config: {
      capture: {fc: 100e6, fs: 2e6},
      location: {rx: RX, tx: TX_SITES.siteA},
      process: {data: {cpi: 0.5}, detection: {ntrain: 16}}
    },
    primaryDetections: {
      timestamp: 62000,
      input_lineage: {available: true, captureEpochExact: '1', firstInputSampleExact: '0', endInputSampleExact: '1000000'},
      delay: [25.5],
      doppler: [120],
      snr: [8.5]
    }
  });
  assert.equal(bundle.schema, 'vectorwarp-coherent-candidates-v1');
  assert.equal(bundle.adsb_used_by_solver, false);
  assert.equal(bundle.channels.length, 1);
  assert.equal(bundle.channels[0].source_key, 'radar-peer-fresh:primary');
  assert.equal(bundle.channels[0].lineage.epoch, '1');
  assert.equal(bundle.channels[0].lineage.first_sample, '0');
  assert.equal(bundle.channels[0].lineage.end_sample, '1000000');
  assert.equal(bundle.channels[0].candidates.length, 1);
  assert.equal(bundle.channels[0].candidates[0].training_cells, 32);
});

test('server exposes /api/radar/coherent-candidates on radar role and returns HTTP 409 on coordinator role', async t => {
  const freePort = () => new Promise((resolve, reject) => {
    const probe = net.createServer();
    probe.once('error', reject);
    probe.listen(0, '127.0.0.1', () => {
      const value = probe.address().port;
      probe.close(() => resolve(value));
    });
  });

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-coherent-server-'));
  t.after(() => fs.rmSync(tmpDir, {recursive: true, force: true}));
  const regFile = path.join(tmpDir, 'nodes.json');
  fs.writeFileSync(regFile, JSON.stringify({nodes: []}), {mode: 0o600});

  const startServer = async role => {
    const config = configurationForReceiver('Usrp');
    config.network.ip = '127.0.0.1';
    config.save.path = tmpDir + '/';
    for (const key of Object.keys(config.network.ports)) {
      config.network.ports[key] = await freePort();
    }
    const cfgFile = path.join(tmpDir, `config-${role}.yml`);
    fs.writeFileSync(cfgFile, yaml.dump(config));
    const child = spawn(process.execPath, ['--max-old-space-size=192', path.join(__dirname, 'server.js'), cfgFile], {
      env: {
        ...process.env,
        BLAH2_PREVIEW: 'true',
        VECTORWARP_NODE_ROLE: role,
        VECTORWARP_NODE_ID: `test-${role}-node`,
        VECTORWARP_NODE_REGISTRY: regFile
      },
      stdio: ['ignore', 'ignore', 'pipe']
    });
    let stderr = '';
    child.stderr.on('data', chunk => { stderr += chunk; });
    t.after(async () => {
      if (child.exitCode === null) {
        child.kill('SIGTERM');
        await new Promise(resolve => child.once('exit', resolve));
      }
    });
    const origin = `http://127.0.0.1:${config.network.ports.api}`;
    for (let attempt = 0; attempt < 80; attempt += 1) {
      if (child.exitCode !== null) throw new Error(`server (${role}) exited early: ${stderr}`);
      try {
        const res = await fetch(`${origin}/api/federation/capabilities`);
        if (res.status === 200) return {origin, child};
      } catch (_) {}
      await new Promise(resolve => setTimeout(resolve, 50));
    }
    throw new Error(`server (${role}) did not become ready: ${stderr}`);
  };

  const radarServer = await startServer('radar');
  const radarResp = await fetch(`${radarServer.origin}/api/radar/coherent-candidates`);
  assert.equal(radarResp.status, 200);
  assert.equal(radarResp.headers.get('x-vectorwarp-node-id'), 'test-radar-node');
  const radarBody = await radarResp.json();
  assert.equal(radarBody.schema, 'vectorwarp-coherent-candidates-v1');
  assert.equal(radarBody.node_id, 'test-radar-node');
  assert.equal(radarBody.adsb_used_by_solver, false);
  assert.ok(Array.isArray(radarBody.channels));

  const coordServer = await startServer('coordinator');
  const coordResp = await fetch(`${coordServer.origin}/api/radar/coherent-candidates`);
  assert.equal(coordResp.status, 409);
  const coordBody = await coordResp.json();
  assert.equal(coordBody.node_role, 'coordinator');
  assert.equal(coordBody.available, false);

  const coordMultiResp = await fetch(`${coordServer.origin}/api/federation/coherent-multisite`);
  assert.equal(coordMultiResp.status, 200);
  const coordMultiBody = await coordMultiResp.json();
  assert.equal(coordMultiBody.schema, 'vectorwarp-coherent-multisite-fusion-v1');
  assert.equal(coordMultiBody.node_role, 'coordinator');
  assert.equal(coordMultiBody.local_fusion_executed, false);
  assert.equal(coordMultiBody.federation_proxied, true);
});

test('birthPolicy seeded-or-4site and 4site-only gate unseeded 3-site births while allowing seeded or 4-site births', () => {
  const siteDefs = [
    {key: 'node-a:site-a', node: 'node-a', tx: TX_SITES.siteA, freq: 539e6},
    {key: 'node-a:site-b', node: 'node-a', tx: TX_SITES.siteB, freq: 551e6},
    {key: 'node-a:site-c', node: 'node-a', tx: TX_SITES.siteC, freq: 557e6},
    {key: 'node-a:site-d', node: 'node-a', tx: TX_SITES.siteD, freq: 545e6}
  ];
  const p0 = [6.0, 5.0, 2.5];
  const v = [0.14, -0.08, 0.005]; // ~161 m/s horizontal
  const cpiSeconds = 0.5;

  const runScenario = (birthPolicy, useFourSites, includeSeed) => {
    const fuser = new CoherentMultisiteFuser({
      receiver: RX,
      birthPolicy,
      m: 3,
      n: 5,
      singleChannelPfa: 1e-4,
      sitePfa: 1e-4,
      multisitePfa: 1e-4,
      defaultTrainingCells: 32
    });
    let lastRes = null;
    for (let step = 0; step < 4; step += 1) {
      const tSec = step * cpiSeconds;
      const p = [p0[0] + v[0] * tSec, p0[1] + v[1] * tSec, p0[2] + v[2] * tSec];
      const ts = 60000 + step * 500;
      const activeDefs = useFourSites ? siteDefs : siteDefs.slice(0, 3);
      const channels = activeDefs.map((s, idx) => {
        const obs = syntheticObservation(p, v, s.tx, s.freq);
        const ch = makeChannel({
          sourceKey: s.key,
          nodeId: s.node,
          transmitter: s.tx,
          frequencyHz: s.freq,
          cpiSeconds,
          timestamp: ts,
          firstSample: step * 1000000,
          endSample: (step + 1) * 1000000,
          candidates: [{
            excess_km: obs.excess_km,
            range_rate_km_s: obs.range_rate_km_s,
            snr_linear: 6.5,
            coherent_depth: 4,
            training_cells: 32
          }]
        });
        if (includeSeed && idx === 0) {
          ch.track_seeds = [{excess_km: obs.excess_km, doppler_hz: obs.doppler_hz}];
        }
        return ch;
      });
      lastRes = fuser.update({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'node-a', channels}, ts);
    }
    return lastRes.tracks.filter(t => t.state === 'COHERENT_MULTISITE_ACTIVE').length;
  };

  // Unseeded 3-site birth: blocked by both seeded-or-4site and 4site-only
  assert.equal(runScenario('seeded-or-4site', false, false), 0);
  assert.equal(runScenario('4site-only', false, false), 0);
  // Seeded 3-site birth: allowed by seeded-or-4site, blocked by 4site-only
  assert.equal(runScenario('seeded-or-4site', false, true), 1);
  assert.equal(runScenario('4site-only', false, true), 0);
  // Unseeded 4-site overdetermined birth: allowed by both
  assert.equal(runScenario('seeded-or-4site', true, false), 1);
  assert.equal(runScenario('4site-only', true, false), 1);
});

test('exact independent-Lomax sum CFAR survival and threshold control FA rate under H0', () => {
  // K=1 exact closed form
  for (const m of [8, 12, 32, 64]) {
    for (const pfa of [1e-3, 1e-5, 1e-9]) {
      const expected = m * Math.expm1(-Math.log(pfa) / m);
      const got = independentCfarSumThreshold(pfa, [m]);
      assert.ok(Math.abs(got - expected) / expected < 1e-12);
      assert.ok(Math.abs(independentCfarSumSurvival(got, [m]) - pfa) / pfa < 1e-12);
    }
  }

  // K=2, M=(1,1) exact analytical closed form: S_{1,1}(t) = 2/(t+2) + 2*ln(t+1)/(t+2)^2
  for (const t of [0.5, 5, 50, 5000]) {
    const exact = 2 / (t + 2) + (2 * Math.log1p(t)) / ((t + 2) * (t + 2));
    const got = independentCfarSumSurvival(t, [1, 1]);
    assert.ok(Math.abs(got - exact) / exact < 1e-10, `K=2 M=(1,1) mismatch at t=${t}`);
  }

  // High-tail accuracy down to pfa = 1e-9 for homogeneous and heterogeneous M, plus permutation invariance
  for (const [mList, pfa] of [
    [[12, 12, 12, 12], 1e-5],
    [[12, 12, 12, 12], 1e-9],
    [[8, 16, 32, 64], 1e-9],
    [[32, 32, 32], 1e-4]
  ]) {
    const threshold = independentCfarSumThreshold(pfa, mList);
    const survival = independentCfarSumSurvival(threshold, mList);
    assert.ok(Math.abs(survival - pfa) / pfa < 1e-5,
      `survival inversion error for M=[${mList}], pfa=${pfa}: got ${survival}`);
  }
  const tAsc = independentCfarSumThreshold(1e-6, [8, 16, 32, 64]);
  const tDesc = independentCfarSumThreshold(1e-6, [64, 32, 16, 8]);
  assert.equal(tAsc, tDesc, 'threshold must be invariant to channel ordering');

  // Strict parameter validation
  assert.throws(() => independentCfarSumSurvival(-1, [12]), RangeError);
  assert.throws(() => independentCfarSumSurvival(1, []), RangeError);
  assert.throws(() => independentCfarSumSurvival(1, [0, 12]), RangeError);
  assert.throws(() => independentCfarSumThreshold(0, [12, 12]), RangeError);
  assert.throws(() => independentCfarSumThreshold(1, [12, 12]), RangeError);

  // Fast 250,000-trial Monte Carlo for K=4, M=12, pfa=1e-3 (expect ~250 FA within [190, 320])
  const k = 4;
  const m = 12;
  const pfaMc = 1e-3;
  const exactThresh = independentCfarSumThreshold(pfaMc, [m, m, m, m]);
  const pooledThresh = gammaCfarSumThreshold(pfaMc, m, k);
  assert.ok(exactThresh > pooledThresh, 'independent-Lomax threshold must exceed pooled-Gamma threshold');

  let s0 = 0x243f6a88;
  let s1 = 0x85a308d3;
  let s2 = 0x13198a2e;
  let s3 = 0x03707344;
  const rand = () => {
    const t = s1 << 9;
    let r = Math.imul(s1, 5);
    r = Math.imul((r << 7) | (r >>> 25), 9);
    s2 ^= s0; s3 ^= s1; s1 ^= s2; s0 ^= s3; s2 ^= t;
    s3 = (s3 << 11) | (s3 >>> 21);
    return ((r >>> 0) + 0.5) / 4294967296;
  };
  const trials = 250000;
  const invM = -1 / m;
  let faExact = 0;
  let faPooled = 0;
  for (let i = 0; i < trials; i += 1) {
    let sum = 0;
    for (let c = 0; c < k; c += 1) {
      sum += m * (Math.pow(rand(), invM) - 1);
    }
    if (sum > exactThresh) faExact += 1;
    if (sum > pooledThresh) faPooled += 1;
  }
  assert.ok(faExact >= 190 && faExact <= 320,
    `250k-trial MC FA count out of calibrated range [190, 320]: got ${faExact}`);
  assert.ok(faPooled > 500,
    `expected pooled-Gamma threshold to severely over-trigger on independent Lomax: got ${faPooled}`);
});

test('time-staggered 3-site measurements propagate to common reference timestamp for 200 m/s target', () => {
  const fuser = new CoherentMultisiteFuser({
    receiver: RX,
    m: 3,
    n: 5,
    maximumSkewMs: 1500,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    defaultTrainingCells: 32
  });

  // 200 m/s target observed at referenceTimestamp (0 s), -0.75 s, and -1.5 s
  const refTimestamp = 70000;
  const pRef = [12.0, 18.0, 6.0];
  const vel = [0.16, -0.12, 0.004]; // speed = 200.04 m/s
  const siteSpecs = [
    {key: 'node-a:s1', node: 'node-a', tx: TX_SITES.siteA, freq: 100e6, lagSec: 0.0},
    {key: 'node-b:s2', node: 'node-b', tx: TX_SITES.siteB, freq: 115e6, lagSec: 0.75},
    {key: 'node-c:s3', node: 'node-c', tx: TX_SITES.siteC, freq: 130e6, lagSec: 1.5}
  ];

  const channels = siteSpecs.map((spec, idx) => {
    const pMeas = [
      pRef[0] - vel[0] * spec.lagSec,
      pRef[1] - vel[1] * spec.lagSec,
      pRef[2] - vel[2] * spec.lagSec
    ];
    const obs = syntheticObservation(pMeas, vel, spec.tx, spec.freq);
    const chTs = refTimestamp - Math.round(spec.lagSec * 1000);
    const ch = makeChannel({
      sourceKey: spec.key,
      nodeId: spec.node,
      transmitter: spec.tx,
      frequencyHz: spec.freq,
      cpiSeconds: 0.5,
      timestamp: chTs,
      firstSample: 0,
      endSample: 1000000,
      candidates: [{
        excess_km: obs.excess_km,
        range_rate_km_s: obs.range_rate_km_s,
        snr_linear: 8.0,
        coherent_depth: 4,
        training_cells: 32
      }]
    });
    if (idx === 2) {
      // Track seed from the lagged channel at -1.5 s must still match after propagation to refTimestamp
      ch.track_seeds = [{excess_km: obs.excess_km, doppler_hz: obs.doppler_hz}];
    }
    return ch;
  });

  const res = fuser.update({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'multi', channels}, refTimestamp);
  assert.equal(res.reference_timestamp, refTimestamp);
  assert.equal(res.timestamp, refTimestamp);
  assert.equal(res.hypotheses.length, 1, 'staggered 3-site measurements must intersect after time propagation');

  const hyp = res.hypotheses[0];
  assert.equal(hyp.reference_timestamp, refTimestamp);
  const posErrKm = Math.hypot(
    hyp.local_east_km - pRef[0],
    hyp.local_north_km - pRef[1],
    hyp.local_up_km - pRef[2]
  );
  assert.ok(posErrKm < 0.05,
    `3D position error at referenceTimestamp must be < 0.05 km (50 m), got ${(posErrKm * 1000).toFixed(1)} m`);

  // Verify contributor metadata preserves measured values, time offsets, and honest sigma inflation
  const bySource = new Map();
  for (const contrib of hyp.contributors) {
    for (const ch of contrib.channels) bySource.set(ch.source_key, ch);
  }
  const ch0 = bySource.get('node-a:s1');
  const chMid = bySource.get('node-b:s2');
  const chLag = bySource.get('node-c:s3');
  assert.equal(ch0.time_offset_s, 0);
  assert.equal(chMid.time_offset_s, 0.75);
  assert.equal(chLag.time_offset_s, 1.5);
  assert.equal(chLag.measured_timestamp, refTimestamp - 1500);
  assert.ok(Math.abs((chLag.excess_km - chLag.measured_excess_km) - chLag.range_rate_km_s * 1.5) < 1e-12);
  assert.ok(chLag.sigma_km > chMid.sigma_km && chMid.sigma_km > ch0.sigma_km,
    'propagated range sigma must increase monotonically with time offset');

  // Verify track seed on the -1.5 s channel matched after propagation
  const laggedSiteCand = res.site_candidates.find(c => c.contributors.some(ch => ch.source_key === 'node-c:s3'));
  assert.equal(laggedSiteCand.seeded_by_track, true);
});

test('weighted-average combination propagates exact variance sqrt(sum w_i^2 sigma_i^2) instead of Math.min', () => {
  // Direct helper check: equal weights (w1=w2=0.5) with 50 m (0.05 km) and 1000 m (1.0 km)
  const expectedKm = Math.sqrt(0.25 * 0.05 * 0.05 + 0.25 * 1.0 * 1.0); // ~0.5006246 km (500.62 m)
  const helperKm = weightedCombinationUncertainty([8.0, 8.0], [0.05, 1.0]);
  assert.ok(Math.abs(helperKm - expectedKm) < 1e-12);
  assert.ok(Math.abs(helperKm - 0.5006246) < 1e-3, 'must be ~500.62 m, not 50 m');

  // Covariance helper check for 3D weighted average
  const covComb = weightedCovarianceCombination(
    [1, 1],
    [
      [[0.05 ** 2, 0, 0], [0, 0.05 ** 2, 0], [0, 0, 0.05 ** 2]],
      [[1.0 ** 2, 0, 0], [0, 1.0 ** 2, 0], [0, 0, 1.0 ** 2]]
    ]
  );
  assert.ok(Math.abs(covComb.vertical_sigma_km - expectedKm) < 1e-12);
  assert.ok(Math.abs(covComb.horizontal_sigma_km - Math.SQRT2 * expectedKm) < 1e-12);

  // End-to-end check through combineColocatedSites with two equal-SNR co-located channels (0.05 km and 1.0 km sigma)
  const obs = syntheticObservation([15, 22, 5.5], [0.16, -0.05, 0], TX_SITES.siteA, 100e6);
  const channels = [
    makeChannel({
      sourceKey: 'node-a:wide',
      transmitter: TX_SITES.siteA,
      frequencyHz: 100e6,
      sampleRateHz: 2.0e6,
      timestamp: 80000,
      firstSample: 0,
      endSample: 1000000,
      candidates: [{
        excess_km: obs.excess_km,
        range_rate_km_s: obs.range_rate_km_s,
        snr_linear: 8.0,
        sigma_km: 0.05,
        training_cells: 32
      }]
    }),
    makeChannel({
      sourceKey: 'node-a:narrow',
      transmitter: TX_SITES.siteA,
      frequencyHz: 112e6,
      sampleRateHz: 2.0e6,
      timestamp: 80000,
      firstSample: 0,
      endSample: 1000000,
      candidates: [{
        excess_km: obs.excess_km + 0.01,
        range_rate_km_s: obs.range_rate_km_s,
        snr_linear: 8.0,
        sigma_km: 1.0,
        training_cells: 32
      }]
    })
  ];
  const sites = combineColocatedSites(channels, RX, {
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    defaultTrainingCells: 32,
    rangeNoiseSigmaKm: 0.05,
    maxCandidatesPerChannel: 32,
    maxCandidatesPerSite: 24
  }, 80000);
  assert.equal(sites.length, 1);
  assert.equal(sites[0].candidates.length, 1);
  const combinedSigmaKm = sites[0].candidates[0].sigma_km;
  assert.ok(Math.abs(combinedSigmaKm - expectedKm) < 0.001,
    `expected combined sigma ~${(expectedKm * 1000).toFixed(2)} m (within 1 m), got ${(combinedSigmaKm * 1000).toFixed(2)} m`);
});

test('Sidak multi-site trial calibration raises joint threshold as candidate clutter grows', () => {
  // Exact numerical stability check at tiny pfa
  assert.equal(sidakCalibratedPfa(1e-4, 1), 1e-4);
  const pTiny = sidakCalibratedPfa(1e-12, 1e6);
  assert.ok(Math.abs(pTiny - 1e-18) / 1e-18 < 1e-9, `underflow in Sidak at pfa=1e-12: got ${pTiny}`);

  const p = [12.0, 18.0, 6.0];
  const v = [0.18, -0.06, 0.005];
  const siteDefs = [
    {key: 'n1:a', node: 'n1', tx: TX_SITES.siteA, freq: 100e6},
    {key: 'n1:b', node: 'n1', tx: TX_SITES.siteB, freq: 115e6},
    {key: 'n2:c', node: 'n2', tx: TX_SITES.siteC, freq: 130e6}
  ];

  const runWithClutter = clutterPerSite => {
    const fuser = new CoherentMultisiteFuser({
      receiver: RX,
      singleChannelPfa: 1e-4,
      sitePfa: 1e-4,
      multisitePfa: 1e-4,
      defaultTrainingCells: 32
    });
    const channels = siteDefs.map((s, sIdx) => {
      const obs = syntheticObservation(p, v, s.tx, s.freq);
      const candidates = [{
        excess_km: obs.excess_km,
        range_rate_km_s: obs.range_rate_km_s,
        snr_linear: 9.5, // strong enough to pass even with 1000-trial Sidak calibration (sum=28.5)
        coherent_depth: 4,
        training_cells: 32
      }];
      for (let c = 0; c < clutterPerSite; c += 1) {
        candidates.push({
          excess_km: obs.excess_km + 5.0 + c * 3.0 + sIdx * 0.7,
          range_rate_km_s: -0.35 + c * 0.07,
          snr_linear: 3.0,
          coherent_depth: 4,
          training_cells: 32
        });
      }
      return makeChannel({
        sourceKey: s.key,
        nodeId: s.node,
        transmitter: s.tx,
        frequencyHz: s.freq,
        cpiSeconds: 0.5,
        timestamp: 90000,
        firstSample: 0,
        endSample: 1000000,
        candidates
      });
    });
    return fuser.update({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'multi', channels}, 90000);
  };

  const clean = runWithClutter(0); // 1 x 1 x 1 = 1 trial
  const cluttered = runWithClutter(9); // 10 x 10 x 10 = 1000 trials

  assert.equal(clean.effective_trials, 1);
  assert.equal(clean.calibrated_pfa, 1e-4);
  assert.equal(clean.hypotheses.length, 1);
  assert.equal(clean.hypotheses[0].effective_trials, 1);
  assert.equal(clean.hypotheses[0].calibrated_pfa, 1e-4);

  assert.equal(cluttered.effective_trials, 1000);
  const expectedCalPfa = sidakCalibratedPfa(1e-4, 1000);
  assert.ok(Math.abs(cluttered.calibrated_pfa - expectedCalPfa) < 1e-18);
  assert.equal(cluttered.hypotheses.length, 1);
  assert.equal(cluttered.hypotheses[0].effective_trials, 1000);
  assert.ok(Math.abs(cluttered.hypotheses[0].calibrated_pfa - expectedCalPfa) < 1e-18);

  const expectedThresh1000 = independentCfarSumThreshold(expectedCalPfa, [32, 32, 32]);
  assert.ok(Math.abs(cluttered.hypotheses[0].gamma_sum_threshold - expectedThresh1000) < 1e-12);
  assert.ok(cluttered.hypotheses[0].gamma_sum_threshold > clean.hypotheses[0].gamma_sum_threshold + 5.0,
    `1000-trial Sidak calibration must raise joint threshold substantially: clean=${clean.hypotheses[0].gamma_sum_threshold}, cluttered=${cluttered.hypotheses[0].gamma_sum_threshold}`);
});

test('upstream peak-selection calibration controls FA across 5,000 3x9 noise-only trials and fails honestly when omitted', () => {
  // Deterministic xoshiro128** PRNG
  let s0 = 0x13579bdf;
  let s1 = 0x2468ace0;
  let s2 = 0xfedcba98;
  let s3 = 0x76543210;
  const rand = () => {
    const t = s1 << 9;
    let r = Math.imul(s1, 5);
    r = Math.imul((r << 7) | (r >>> 25), 9);
    s2 ^= s0; s3 ^= s1; s1 ^= s2; s0 ^= s3; s2 ^= t;
    s3 = (s3 << 11) | (s3 >>> 21);
    return ((r >>> 0) + 0.5) / 4294967296;
  };

  // Exact valid 3D geometry so every noise triple passes geometry/Doppler (worst-case CFAR test)
  const p = [12.0, 18.0, 6.0];
  const v = [0.18, -0.06, 0.005];
  const trainingCells = 32;
  const invM = -1 / trainingCells;
  const searchedPerSite = 9;
  const siteDefs = [
    {key: 'n1:a', node: 'n1', tx: TX_SITES.siteA, freq: 100e6, obs: syntheticObservation(p, v, TX_SITES.siteA, 100e6)},
    {key: 'n1:b', node: 'n1', tx: TX_SITES.siteB, freq: 115e6, obs: syntheticObservation(p, v, TX_SITES.siteB, 115e6)},
    {key: 'n2:c', node: 'n2', tx: TX_SITES.siteC, freq: 130e6, obs: syntheticObservation(p, v, TX_SITES.siteC, 130e6)}
  ];

  // Pre-generate 5,000 independent trials: each site draws 9 i.i.d. F(2, 2M) = Lomax(M, M) noise cells
  // and exports ONLY the single strongest peak.
  const numEvals = 5000;
  const maxPeaksByEval = new Array(numEvals);
  for (let evalIdx = 0; evalIdx < numEvals; evalIdx += 1) {
    const peaks = new Array(3);
    for (let s = 0; s < 3; s += 1) {
      let best = 0;
      for (let cell = 0; cell < searchedPerSite; cell += 1) {
        const snr = trainingCells * (Math.pow(rand(), invM) - 1);
        if (snr > best) best = snr;
      }
      peaks[s] = best;
    }
    maxPeaksByEval[evalIdx] = peaks;
  }

  const fuserCalibrated = new CoherentMultisiteFuser({
    receiver: RX,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    defaultTrainingCells: trainingCells
  });
  const expectedCalPfa = sidakCalibratedPfa(1e-4, 729);
  let calibratedFalseHypotheses = 0;

  for (let evalIdx = 0; evalIdx < numEvals; evalIdx += 1) {
    const peaks = maxPeaksByEval[evalIdx];
    const ts = 100000 + evalIdx * 500;
    const channels = siteDefs.map((s, sIdx) => makeChannel({
      sourceKey: s.key,
      nodeId: s.node,
      transmitter: s.tx,
      frequencyHz: s.freq,
      cpiSeconds: 0.5,
      timestamp: ts,
      firstSample: evalIdx * 1000000,
      endSample: (evalIdx + 1) * 1000000,
      searchedCells: searchedPerSite,
      candidates: [{
        excess_km: s.obs.excess_km,
        range_rate_km_s: s.obs.range_rate_km_s,
        snr_linear: peaks[sIdx],
        coherent_depth: 1,
        training_cells: trainingCells
      }]
    }));
    const res = fuserCalibrated.update(
      {schema: 'vectorwarp-coherent-candidates-v1', node_id: 'mc-cal', channels},
      ts
    );
    if (evalIdx === 0) {
      assert.equal(res.effective_trials, 729, '3 sites x 9 searched cells must yield 729 effective trials');
      assert.equal(res.upstream_selection_calibrated, true);
      assert.equal(res.calibration_basis, 'upstream-search-space');
      assert.ok(Math.abs(res.calibrated_pfa - expectedCalPfa) < 1e-18);
    }
    calibratedFalseHypotheses += res.hypotheses.length;
  }

  assert.ok(calibratedFalseHypotheses <= 4,
    `expected <= 4 false hypotheses in 5,000 calibrated 3x9 peak-selection trials (expected <= 0.5), got ${calibratedFalseHypotheses}`);

  // Fail-honest check: omitting searched_cells must explicitly mark calibration as uncalibrated
  const fuserUncalibrated = new CoherentMultisiteFuser({
    receiver: RX,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    defaultTrainingCells: trainingCells
  });
  const uncalChannels = siteDefs.map(s => makeChannel({
    sourceKey: s.key,
    nodeId: s.node,
    transmitter: s.tx,
    frequencyHz: s.freq,
    cpiSeconds: 0.5,
    timestamp: 200000,
    firstSample: 0,
    endSample: 1000000,
    candidates: [{
      excess_km: s.obs.excess_km,
      range_rate_km_s: s.obs.range_rate_km_s,
      snr_linear: 8.0,
      coherent_depth: 1,
      training_cells: trainingCells
    }]
  }));
  const uncalRes = fuserUncalibrated.update(
    {schema: 'vectorwarp-coherent-candidates-v1', node_id: 'mc-uncal', channels: uncalChannels},
    200000
  );
  assert.equal(uncalRes.effective_trials, 1);
  assert.equal(uncalRes.upstream_selection_calibrated, false);
  assert.equal(uncalRes.calibration_basis, 'retained-candidates-only-uncalibrated');
  assert.equal(uncalRes.hypotheses.length, 1);
  assert.equal(uncalRes.hypotheses[0].upstream_selection_calibrated, false);
  assert.equal(uncalRes.hypotheses[0].calibration_basis, 'retained-candidates-only-uncalibrated');
  assert.equal(uncalRes.tracks.length, 1);
  assert.equal(uncalRes.tracks[0].upstream_selection_calibrated, false);
  assert.equal(uncalRes.tracks[0].calibration_basis, 'retained-candidates-only-uncalibrated');

  // Partial declaration (2 sites declare searched_cells: 9, 1 omits) must also report uncalibrated
  const fuserPartial = new CoherentMultisiteFuser({
    receiver: RX,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    defaultTrainingCells: trainingCells
  });
  const partialChannels = siteDefs.map((s, idx) => makeChannel({
    sourceKey: s.key,
    nodeId: s.node,
    transmitter: s.tx,
    frequencyHz: s.freq,
    cpiSeconds: 0.5,
    timestamp: 200500,
    firstSample: 0,
    endSample: 1000000,
    ...(idx < 2 ? {searchedCells: 9} : {}),
    candidates: [{
      excess_km: s.obs.excess_km,
      range_rate_km_s: s.obs.range_rate_km_s,
      snr_linear: 10.0,
      coherent_depth: 1,
      training_cells: trainingCells
    }]
  }));
  const partialRes = fuserPartial.update(
    {schema: 'vectorwarp-coherent-candidates-v1', node_id: 'mc-partial', channels: partialChannels},
    200500
  );
  assert.equal(partialRes.effective_trials, 81);
  assert.equal(partialRes.upstream_selection_calibrated, false);
  assert.equal(partialRes.calibration_basis, 'retained-candidates-only-uncalibrated');

  // Calibrated single-cell channels (searched_cells: 1) report calibrated with effective_trials === 1
  const fuserSingleCell = new CoherentMultisiteFuser({
    receiver: RX,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    defaultTrainingCells: trainingCells
  });
  const singleCellRes = fuserSingleCell.update({
    schema: 'vectorwarp-coherent-candidates-v1',
    node_id: 'mc-single',
    channels: siteDefs.map(s => makeChannel({
      sourceKey: s.key,
      nodeId: s.node,
      transmitter: s.tx,
      frequencyHz: s.freq,
      cpiSeconds: 0.5,
      timestamp: 201000,
      firstSample: 0,
      endSample: 1000000,
      searchedCells: 1,
      candidates: [{
        excess_km: s.obs.excess_km,
        range_rate_km_s: s.obs.range_rate_km_s,
        snr_linear: 8.0,
        coherent_depth: 1,
        training_cells: trainingCells
      }]
    }))
  }, 201000);
  assert.equal(singleCellRes.effective_trials, 1);
  assert.equal(singleCellRes.upstream_selection_calibrated, true);
  assert.equal(singleCellRes.calibration_basis, 'upstream-search-space');
  assert.equal(singleCellRes.hypotheses[0].upstream_selection_calibrated, true);
  assert.equal(singleCellRes.tracks[0].upstream_selection_calibrated, true);
});

test('upstream searched_cells handles co-located pairing, buildCoherentCandidatesBundle, and trajectory-cued continuation', () => {
  // 1) buildCoherentCandidatesBundle auto-populates searched_cells from map dims or explicit field, else null
  const baseCfg = {
    capture: {fc: 100e6, fs: 2e6},
    location: {rx: RX, tx: TX_SITES.siteA},
    process: {data: {cpi: 0.5}, detection: {ntrain: 16}}
  };
  const baseDet = {
    timestamp: 62000,
    input_lineage: {available: true, captureEpochExact: '1', firstInputSampleExact: '0', endInputSampleExact: '1000000'},
    delay: [25.5],
    doppler: [120],
    snr: [8.5]
  };
  const bundleNoMap = buildCoherentCandidatesBundle({nodeId: 'n1', config: baseCfg, primaryDetections: baseDet});
  assert.equal(bundleNoMap.channels[0].searched_cells, null, 'unavailable search space must remain null');

  const bundleMapDims = buildCoherentCandidatesBundle({
    nodeId: 'n1',
    config: baseCfg,
    primaryDetections: {...baseDet, map: {nRows: 64, nCols: 128}}
  });
  assert.equal(bundleMapDims.channels[0].searched_cells, 8192);

  const bundlePooledMap = buildCoherentCandidatesBundle({
    nodeId: 'n1',
    config: baseCfg,
    primaryDetections: {...baseDet, map: {sourceRows: 128, sourceCols: 256, nRows: 64, nCols: 128}}
  });
  assert.equal(bundlePooledMap.channels[0].searched_cells, 32768,
    'pooled presentation map must use unpooled sourceRows * sourceCols');

  const bundleExplicit = buildCoherentCandidatesBundle({
    nodeId: 'n1',
    config: baseCfg,
    primaryDetections: {...baseDet, searched_cells: 512}
  });
  assert.equal(bundleExplicit.channels[0].searched_cells, 512);

  // 2) Co-located channels: independent product (9*9=81) vs colocated_grid_aligned max (9)
  const obs = syntheticObservation([15, 22, 5.5], [0.16, -0.05, 0], TX_SITES.siteA, 100e6);
  const colocatedIndependent = [100e6, 112e6].map((freq, idx) => makeChannel({
    sourceKey: `n1:co-${idx}`,
    transmitter: TX_SITES.siteA,
    frequencyHz: freq,
    timestamp: 80000,
    firstSample: 0,
    endSample: 1000000,
    searchedCells: 9,
    candidates: [{
      excess_km: obs.excess_km,
      range_rate_km_s: obs.range_rate_km_s,
      snr_linear: 9.0,
      training_cells: 32
    }]
  }));
  const sitesIndep = combineColocatedSites(colocatedIndependent, RX, {
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    defaultTrainingCells: 32,
    rangeNoiseSigmaKm: 0.05,
    maxCandidatesPerChannel: 32,
    maxCandidatesPerSite: 24
  }, 80000);
  assert.equal(sitesIndep[0].upstream_selection_known, true);
  assert.equal(sitesIndep[0].upstream_trials, 81);
  assert.equal(sitesIndep[0].candidates[0].site_effective_trials, 81);
  assert.ok(Math.abs(sitesIndep[0].candidates[0].site_calibrated_pfa - sidakCalibratedPfa(1e-4, 81)) < 1e-18);

  // colocated_grid_aligned WITHOUT joint_cell_id must NOT discount product trials (stays 81)
  const colocatedAlignedNoCell = colocatedIndependent.map(ch => ({...ch, colocated_grid_aligned: true}));
  const sitesAlignedNoCell = combineColocatedSites(colocatedAlignedNoCell, RX, {
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    defaultTrainingCells: 32,
    rangeNoiseSigmaKm: 0.05,
    maxCandidatesPerChannel: 32,
    maxCandidatesPerSite: 24
  }, 80000);
  assert.equal(sitesAlignedNoCell[0].joint_cell_search_enforced, false);
  assert.equal(sitesAlignedNoCell[0].upstream_trials, 81);
  assert.equal(sitesAlignedNoCell[0].candidates[0].site_effective_trials, 81);

  // colocated_grid_aligned WITH matching joint_cell_id enforces joint-cell search (9 trials)
  const colocatedAlignedWithCell = colocatedIndependent.map(ch => ({
    ...ch,
    colocated_grid_aligned: true,
    candidates: ch.candidates.map(c => ({...c, joint_cell_id: 'cell-4'}))
  }));
  const sitesAlignedWithCell = combineColocatedSites(colocatedAlignedWithCell, RX, {
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    defaultTrainingCells: 32,
    rangeNoiseSigmaKm: 0.05,
    maxCandidatesPerChannel: 32,
    maxCandidatesPerSite: 24
  }, 80000);
  assert.equal(sitesAlignedWithCell[0].joint_cell_search_enforced, true);
  assert.equal(sitesAlignedWithCell[0].upstream_trials, 9);
  assert.equal(sitesAlignedWithCell[0].candidates[0].site_effective_trials, 9);
  assert.equal(sitesAlignedWithCell[0].candidates[0].joint_cell_id, 'cell-4');

  // colocated_grid_aligned WITH mismatched joint_cell_id refuses to merge and retains product (81)
  const colocatedMismatchedCell = colocatedIndependent.map((ch, idx) => ({
    ...ch,
    colocated_grid_aligned: true,
    candidates: ch.candidates.map(c => ({...c, joint_cell_id: idx === 0 ? 'cell-3' : 'cell-7'}))
  }));
  const sitesMismatched = combineColocatedSites(colocatedMismatchedCell, RX, {
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    defaultTrainingCells: 32,
    rangeNoiseSigmaKm: 0.05,
    maxCandidatesPerChannel: 32,
    maxCandidatesPerSite: 24
  }, 80000);
  assert.equal(sitesMismatched[0].candidates.length, 2, 'mismatched joint_cell_id must not merge');
  assert.equal(sitesMismatched[0].upstream_trials, 81);
  assert.equal(sitesMismatched[0].candidates[0].site_effective_trials, 81);

  // 3) Step 4 trajectory-cued continuation uses in_gate_searched_cells when provided
  const fuser = new CoherentMultisiteFuser({
    receiver: RX,
    m: 3,
    n: 5,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    continuationPfa: 1e-3,
    defaultTrainingCells: 32
  });
  const p0 = [10.0, 20.0, 5.8];
  const v = [0.2, -0.04, 0.0];
  const siteDefs = [
    {key: 'node-a:s1', node: 'node-a', tx: TX_SITES.siteA, freq: 100e6},
    {key: 'node-a:s2', node: 'node-a', tx: TX_SITES.siteB, freq: 112e6},
    {key: 'node-a:s3', node: 'node-a', tx: TX_SITES.siteC, freq: 128e6}
  ];
  for (let step = 0; step < 3; step += 1) {
    const tSec = step * 0.5;
    const p = [p0[0] + v[0] * tSec, p0[1] + v[1] * tSec, p0[2] + v[2] * tSec];
    const ts = 300000 + step * 500;
    const channels = siteDefs.map(s => {
      const sObs = syntheticObservation(p, v, s.tx, s.freq);
      return makeChannel({
        sourceKey: s.key,
        nodeId: s.node,
        transmitter: s.tx,
        frequencyHz: s.freq,
        cpiSeconds: 0.5,
        timestamp: ts,
        firstSample: step * 1000000,
        endSample: (step + 1) * 1000000,
        searchedCells: 1,
        candidates: [{
          excess_km: sObs.excess_km,
          range_rate_km_s: sObs.range_rate_km_s,
          snr_linear: 6.8,
          training_cells: 32
        }]
      });
    });
    fuser.update({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'node-a', channels}, ts);
  }
  const pFade = [p0[0] + v[0] * 1.5, p0[1] + v[1] * 1.5, p0[2] + v[2] * 1.5];
  const tsFade = 301500;
  const fadeChannels = siteDefs.map((s, idx) => {
    const sObs = syntheticObservation(pFade, v, s.tx, s.freq);
    return makeChannel({
      sourceKey: s.key,
      nodeId: s.node,
      transmitter: s.tx,
      frequencyHz: s.freq,
      cpiSeconds: 0.5,
      timestamp: tsFade,
      firstSample: 3000000,
      endSample: 4000000,
      searchedCells: 100,
      inGateSearchedCells: 4,
      candidates: idx < 2 ? [{
        excess_km: sObs.excess_km,
        range_rate_km_s: sObs.range_rate_km_s,
        snr_linear: 8.5,
        training_cells: 32
      }] : []
    });
  });
  const fadeRes = fuser.update({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'node-a', channels: fadeChannels}, tsFade);
  assert.equal(fadeRes.tracks.length, 1);
  assert.equal(fadeRes.tracks[0].continuation_mode, 'trajectory-cued');
  assert.equal(fadeRes.tracks[0].effective_trials, 16, 'in-gate cue trials must be 4 x 4 = 16');
  assert.equal(fadeRes.tracks[0].upstream_selection_calibrated, true);
  assert.equal(fadeRes.tracks[0].calibration_basis, 'upstream-search-space');
});

test('co-located uncertainty combination preserves shared motion/acceleration error without sqrt(N) shrinkage (8 carriers, 1.5 s)', () => {
  // Direct helper verification
  const eightWeights = Array.from({length: 8}, () => 8.0);
  const indepSingleKm = Math.hypot(0.05, 0.002 * 1.5); // 50.0899 m
  const sharedSingleKm = 0.5 * 0.08 * 1.5 * 1.5; // 90.0 m (default 80 m/s^2 over 1.5 s)
  const expectedIndepKm = indepSingleKm / Math.sqrt(8); // ~17.71 m
  const expectedCombinedKm = Math.hypot(expectedIndepKm, sharedSingleKm); // ~91.73 m

  const direct = weightedCombinationWithSharedUncertainty(
    eightWeights,
    Array.from({length: 8}, () => indepSingleKm),
    Array.from({length: 8}, () => sharedSingleKm)
  );
  assert.ok(Math.abs(direct.independent_sigma - expectedIndepKm) < 1e-12);
  assert.ok(Math.abs(direct.shared_sigma - sharedSingleKm) < 1e-12);
  assert.ok(Math.abs(direct.combined_sigma - expectedCombinedKm) < 1e-12);
  assert.ok(Math.abs(direct.combined_sigma * 1000 - 91.73) < 0.05,
    `expected ~91.73 m, got ${(direct.combined_sigma * 1000).toFixed(2)} m`);

  // Input validation on weightedCombinationWithSharedUncertainty
  assert.throws(() => weightedCombinationWithSharedUncertainty([], [], []), RangeError);
  assert.throws(() => weightedCombinationWithSharedUncertainty([1], [0.1], [0.1, 0.2]), RangeError);
  assert.throws(() => weightedCombinationWithSharedUncertainty([0], [0.1], [0.1]), RangeError);
  assert.throws(() => weightedCombinationWithSharedUncertainty([1], [-0.1], [0.1]), RangeError);
  assert.throws(() => weightedCombinationWithSharedUncertainty([1], [0.1], [-0.1]), RangeError);

  // End-to-end check through combineColocatedSites: 8 co-located carriers propagated by 1.5 s
  const refTimestamp = 90000;
  const lagMs = 1500;
  const obs = syntheticObservation([15, 22, 5.5], [0.16, -0.05, 0], TX_SITES.siteA, 500e6);
  const eightChannels = Array.from({length: 8}, (_, idx) => makeChannel({
    sourceKey: `node-a:car-${idx + 1}`,
    transmitter: TX_SITES.siteA,
    frequencyHz: 500e6 + idx * 6e6,
    sampleRateHz: 2.0e6,
    cpiSeconds: 0.5,
    timestamp: refTimestamp - lagMs,
    firstSample: 0,
    endSample: 1000000,
    searchedCells: 1,
    candidates: [{
      excess_km: obs.excess_km,
      range_rate_km_s: obs.range_rate_km_s,
      snr_linear: 8.0,
      sigma_km: 0.05,
      range_rate_sigma_km_s: 0.002,
      training_cells: 32
    }]
  }));
  const sites = combineColocatedSites(eightChannels, RX, {
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    defaultTrainingCells: 32,
    rangeNoiseSigmaKm: 0.05,
    maxCandidatesPerChannel: 32,
    maxCandidatesPerSite: 24
  }, refTimestamp);

  assert.equal(sites.length, 1);
  assert.equal(sites[0].candidates.length, 1);
  const combined = sites[0].candidates[0];
  assert.equal(combined.carrier_count, 8);
  assert.ok(Math.abs(combined.independent_sigma_km - expectedIndepKm) < 1e-12,
    `independent_sigma_km mismatch: got ${combined.independent_sigma_km}, expected ${expectedIndepKm}`);
  assert.ok(Math.abs(combined.shared_motion_sigma_km - sharedSingleKm) < 1e-12,
    `shared_motion_sigma_km must stay 90.0 m (no sqrt(8) shrinkage): got ${(combined.shared_motion_sigma_km * 1000).toFixed(2)} m`);
  assert.ok(Math.abs(combined.sigma_km - expectedCombinedKm) * 1000 < 0.5,
    `expected combined sigma ~${(expectedCombinedKm * 1000).toFixed(2)} m (within 0.5 m, NOT 36.4 m), got ${(combined.sigma_km * 1000).toFixed(2)} m`);

  // Verify range-rate shared acceleration drift is also preserved without sqrt(8) shrinkage
  const expectedIndepRate = 0.002 / Math.sqrt(8);
  const expectedSharedRate = 0.08 * 1.5; // 0.12 km/s
  const expectedCombinedRate = Math.hypot(expectedIndepRate, expectedSharedRate);
  assert.ok(Math.abs(combined.independent_rate_sigma_km_s - expectedIndepRate) < 1e-12);
  assert.ok(Math.abs(combined.shared_motion_rate_sigma_km_s - expectedSharedRate) < 1e-12);
  assert.ok(Math.abs(combined.range_rate_sigma_km_s - expectedCombinedRate) < 1e-12);

  // Verify purely independent measurement sigmas (dt = 0, 50 m and 1000 m) still report ~500.62 m
  const dtZeroChannels = [
    makeChannel({
      sourceKey: 'node-a:wide',
      transmitter: TX_SITES.siteA,
      frequencyHz: 100e6,
      timestamp: refTimestamp,
      firstSample: 0,
      endSample: 1000000,
      candidates: [{excess_km: obs.excess_km, range_rate_km_s: obs.range_rate_km_s, snr_linear: 8.0, sigma_km: 0.05, training_cells: 32}]
    }),
    makeChannel({
      sourceKey: 'node-a:narrow',
      transmitter: TX_SITES.siteA,
      frequencyHz: 112e6,
      timestamp: refTimestamp,
      firstSample: 0,
      endSample: 1000000,
      candidates: [{excess_km: obs.excess_km + 0.01, range_rate_km_s: obs.range_rate_km_s, snr_linear: 8.0, sigma_km: 1.0, training_cells: 32}]
    })
  ];
  const dtZeroSites = combineColocatedSites(dtZeroChannels, RX, {
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    defaultTrainingCells: 32,
    rangeNoiseSigmaKm: 0.05,
    maxCandidatesPerChannel: 32,
    maxCandidatesPerSite: 24
  }, refTimestamp);
  const expectedDtZeroKm = Math.sqrt(0.25 * 0.05 * 0.05 + 0.25 * 1.0 * 1.0); // 500.62 m
  assert.equal(dtZeroSites[0].candidates[0].shared_motion_sigma_km, 0);
  assert.ok(Math.abs(dtZeroSites[0].candidates[0].sigma_km - expectedDtZeroKm) < 1e-12);
});

test('16 noise-only co-located carriers do not suffer SNR top-8 selection bias (50,000-trial probe)', () => {
  // Deterministic Mulberry32 PRNG + exact Lomax(M, M) inverse-CDF sampler: R = M * (U^(-1/M) - 1)
  let seed = 0x16ca881e;
  const rand = () => {
    seed |= 0; seed = (seed + 0x6d2b79f5) | 0;
    let t = Math.imul(seed ^ (seed >>> 15), 1 | seed);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
  const M = 32;
  const drawLomax = () => M * (Math.pow(Math.max(1e-12, 1 - rand()), -1 / M) - 1);

  const trials = 50000;
  const sitePfa = 0.001; // expected ~50 crossings in 50,000 trials (NOT 1,820!)
  const obs = syntheticObservation([15, 22, 5.5], [0.16, -0.05, 0], TX_SITES.siteA, 500e6);
  const baseOptsAll16 = {
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-4,
    sitePfa,
    defaultTrainingCells: M,
    rangeNoiseSigmaKm: 0.05,
    maxCandidatesPerChannel: 32,
    maxCandidatesPerSite: 24
  };
  const baseOptsFixed8 = {...baseOptsAll16, maxCarriersPerSite: 8};

  // Pre-build static channel templates to keep 50k trials fast
  const templates = Array.from({length: 16}, (_, idx) => makeChannel({
    sourceKey: `node-a:car-${String(idx).padStart(2, '0')}`,
    transmitter: TX_SITES.siteA,
    frequencyHz: 470e6 + idx * 6e6,
    timestamp: 100000,
    firstSample: 0,
    endSample: 1000000,
    searchedCells: 1,
    candidates: [{
      excess_km: obs.excess_km,
      range_rate_km_s: obs.range_rate_km_s,
      snr_linear: 1.0,
      training_cells: M
    }]
  }));

  let crossingsAll16 = 0;
  let crossingsFixed8 = 0;
  for (let t = 0; t < trials; t += 1) {
    for (let i = 0; i < 16; i += 1) {
      templates[i].candidates[0].snr_linear = drawLomax();
    }
    const res16 = combineColocatedSites(templates, RX, baseOptsAll16, 100000);
    assert.equal(res16[0].candidates[0].carrier_count, 16);
    if (res16[0].candidates[0].site_cfar_passed) crossingsAll16 += 1;

    const res8 = combineColocatedSites(templates, RX, baseOptsFixed8, 100000);
    assert.equal(res8[0].candidates[0].carrier_count, 8);
    if (res8[0].candidates[0].site_cfar_passed) crossingsFixed8 += 1;
  }

  // Binomial(50000, 0.001): mean = 50, sd = 7.07 -> 5-sigma window [18, 86] (vs biased 1,820!)
  assert.ok(crossingsAll16 >= 18 && crossingsAll16 <= 86,
    `16-carrier unbiased FA crossings out of bounds: got ${crossingsAll16}/50000 (expected ~50)`);
  assert.ok(crossingsFixed8 >= 18 && crossingsFixed8 <= 86,
    `fixed-8 static carrier cap FA crossings out of bounds: got ${crossingsFixed8}/50000 (expected ~50)`);
});

test('colocated_grid_aligned enforces joint-cell search across 50,000 2x9 independent-peak & joint-search trials', () => {
  let seed = 0x209a11ed;
  const rand = () => {
    seed |= 0; seed = (seed + 0x6d2b79f5) | 0;
    let t = Math.imul(seed ^ (seed >>> 15), 1 | seed);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
  const M = 32;
  const drawLomax = () => M * (Math.pow(Math.max(1e-12, 1 - rand()), -1 / M) - 1);

  const trials = 50000;
  const sitePfa = 0.001; // expected <= 50 crossings in 50,000 trials (NOT 117!)
  const obs = syntheticObservation([15, 22, 5.5], [0.16, -0.05, 0], TX_SITES.siteA, 500e6);
  const opts = {
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-4,
    sitePfa,
    defaultTrainingCells: M,
    rangeNoiseSigmaKm: 0.05,
    maxCandidatesPerChannel: 32,
    maxCandidatesPerSite: 24
  };

  const chNoCell = [500e6, 512e6].map((freq, idx) => makeChannel({
    sourceKey: `n1:aligned-nocell-${idx}`,
    transmitter: TX_SITES.siteA,
    frequencyHz: freq,
    timestamp: 110000,
    firstSample: 0,
    endSample: 1000000,
    searchedCells: 9,
    colocatedGridAligned: true,
    candidates: [{excess_km: obs.excess_km, range_rate_km_s: obs.range_rate_km_s, snr_linear: 1.0, training_cells: M}]
  }));

  const chIndepWithCell = [500e6, 512e6].map((freq, idx) => makeChannel({
    sourceKey: `n1:aligned-indepcell-${idx}`,
    transmitter: TX_SITES.siteA,
    frequencyHz: freq,
    timestamp: 110000,
    firstSample: 0,
    endSample: 1000000,
    searchedCells: 9,
    colocatedGridAligned: true,
    candidates: [{excess_km: obs.excess_km, range_rate_km_s: obs.range_rate_km_s, snr_linear: 1.0, training_cells: M, joint_cell_id: 'c0'}]
  }));

  const chTrueJoint = [500e6, 512e6].map((freq, idx) => makeChannel({
    sourceKey: `n1:aligned-joint-${idx}`,
    transmitter: TX_SITES.siteA,
    frequencyHz: freq,
    timestamp: 110000,
    firstSample: 0,
    endSample: 1000000,
    searchedCells: 9,
    colocatedGridAligned: true,
    candidates: [{excess_km: obs.excess_km, range_rate_km_s: obs.range_rate_km_s, snr_linear: 1.0, training_cells: M, joint_cell_id: 'c0'}]
  }));

  let crossingsNoCell = 0;
  let crossingsIndepCell = 0;
  let crossingsTrueJoint = 0;
  const r0 = new Float64Array(9);
  const r1 = new Float64Array(9);

  for (let t = 0; t < trials; t += 1) {
    let best0 = -1, arg0 = 0;
    let best1 = -1, arg1 = 0;
    let bestJoint = -1, argJoint = 0;
    for (let c = 0; c < 9; c += 1) {
      const v0 = drawLomax();
      const v1 = drawLomax();
      r0[c] = v0;
      r1[c] = v1;
      if (v0 > best0) { best0 = v0; arg0 = c; }
      if (v1 > best1) { best1 = v1; arg1 = c; }
      if (v0 + v1 > bestJoint) { bestJoint = v0 + v1; argJoint = c; }
    }

    // 1) Independent per-carrier peak selection claiming colocated_grid_aligned WITHOUT joint_cell_id
    chNoCell[0].candidates[0].snr_linear = best0;
    chNoCell[1].candidates[0].snr_linear = best1;
    const resNoCell = combineColocatedSites(chNoCell, RX, opts, 110000);
    if (resNoCell[0].candidates.some(c => c.site_cfar_passed)) crossingsNoCell += 1;

    // 2) Independent per-carrier peak selection WITH true joint_cell_id (only merges when arg0 === arg1)
    chIndepWithCell[0].candidates[0].snr_linear = best0;
    chIndepWithCell[0].candidates[0].joint_cell_id = `c${arg0}`;
    chIndepWithCell[1].candidates[0].snr_linear = best1;
    chIndepWithCell[1].candidates[0].joint_cell_id = `c${arg1}`;
    const resIndep = combineColocatedSites(chIndepWithCell, RX, opts, 110000);
    if (resIndep[0].candidates.some(c => c.site_cfar_passed)) crossingsIndepCell += 1;

    // 3) True joint-cell search over 9 shared cells: argmax_c (R_{0,c} + R_{1,c})
    chTrueJoint[0].candidates[0].snr_linear = r0[argJoint];
    chTrueJoint[0].candidates[0].joint_cell_id = `c${argJoint}`;
    chTrueJoint[1].candidates[0].snr_linear = r1[argJoint];
    chTrueJoint[1].candidates[0].joint_cell_id = `c${argJoint}`;
    const resJoint = combineColocatedSites(chTrueJoint, RX, opts, 110000);
    if (resJoint[0].candidates.some(c => c.site_cfar_passed)) crossingsTrueJoint += 1;
  }

  assert.ok(crossingsNoCell <= 50,
    `aligned flag without joint_cell_id must not exceed nominal 50/50000: got ${crossingsNoCell}`);
  assert.ok(crossingsIndepCell <= 65,
    `independent peaks with enforced joint_cell_id exceeded calibration: got ${crossingsIndepCell}/50000`);
  assert.ok(crossingsTrueJoint >= 18 && crossingsTrueJoint <= 86,
    `true 9-cell joint search out of bounds: got ${crossingsTrueJoint}/50000 (expected ~50)`);
});

test('production frame JSON with coherent_detections, coherent_candidates, and searched_cells flows through RadarSessionStore -> buildCoherentCandidatesBundle -> CoherentMultisiteFuser', () => {
  const {RadarSessionStore} = require('./presentation-history');
  const config = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      detection: {ntrain: 12},
      multi_illuminator: {
        enabled: true,
        illuminators: [
          {id: 'WOSC', enabled: true, frequency_hz: 545000000, output_sample_rate_hz: 6144000, transmitter: TX_SITES.siteA},
          {id: 'KDKA', enabled: true, frequency_hz: 539000000, output_sample_rate_hz: 6144000, transmitter: TX_SITES.siteB},
          {id: 'WTAE', enabled: true, frequency_hz: 551000000, output_sample_rate_hz: 6144000, transmitter: TX_SITES.siteC}
        ]
      }
    }
  };
  const session = new RadarSessionStore({config});
  const p = [14.0, 16.0, 7.5];
  const v = [0.12, -0.09, 0.0];
  const ts = 200000;
  const specs = [
    {id: 'WOSC', freq: 545000000, tx: TX_SITES.siteA},
    {id: 'KDKA', freq: 539000000, tx: TX_SITES.siteB},
    {id: 'WTAE', freq: 551000000, tx: TX_SITES.siteC}
  ];

  // Emit exact vectorwarp-multi-illuminator-frame-v1 JSON with native coherent_detections + searched_cells
  for (const s of specs) {
    const obs = syntheticObservation(p, v, s.tx, s.freq);
    const payload = JSON.stringify({
      schema: 'vectorwarp-multi-illuminator-frame-v1',
      id: s.id,
      timestamp: ts,
      frequency_hz: s.freq,
      sample_rate_hz: 6144000,
      first_input_sample: 0,
      end_input_sample: 3072000,
      capture_sample_position_available: true,
      capture_epoch: 1,
      capture_first_input_sample: 0,
      capture_end_input_sample: 3072000,
      map: {timestamp: ts, data_omitted: true},
      detections: {timestamp: ts, delay: [], doppler: [], snr: []},
      tracks: {timestamp: ts, data: []},
      coherent_detections: [{
        excess_km: obs.excess_km,
        delay_km: obs.excess_km,
        range_rate_km_s: obs.range_rate_km_s,
        doppler_hz: obs.doppler_hz,
        snr_db: 17.8,
        snr_linear: 60.0,
        coherent_depth: 2,
        coherence: 0.92,
        contributing_lanes: 2,
        statistic_kind: 'independent_lomax_sum',
        lane_ids: [s.id, `${s.id}-PAIR`],
        lane_training_cells: [24, 24],
        training_cells: 24
      }],
      searched_cells: 128
    });
    session.acceptIlluminator(payload);
  }

  const bundle = buildCoherentCandidatesBundle({
    nodeId: 'homeportal',
    serverSessionId: 'srv-1',
    configRevision: 1,
    config,
    illuminatorFrames: session
  });
  assert.equal(bundle.channels.length, 3);
  for (const ch of bundle.channels) {
    assert.equal(ch.searched_cells, 128, 'native searched_cells must flow through RadarSessionStore');
    assert.equal(ch.candidates.length, 1, 'native coherent_detections must flow into bundle candidates');
    assert.equal(ch.candidates[0].coherent_depth, 2);
    assert.equal(ch.candidates[0].contributing_lanes, 2);
    assert.deepEqual(ch.candidates[0].lane_training_cells, [24, 24]);
    assert.equal(ch.candidates[0].lane_ids.length, 2);
  }

  const fuser = new CoherentMultisiteFuser({
    receiver: RX, m: 1, n: 1, birthPolicy: 'unseeded', multisitePfa: 1e-4, defaultTrainingCells: 24
  });
  const snap = fuser.update([bundle], ts);
  assert.equal(snap.hypotheses.length, 1, 'native coherent_detections must produce a 3D hypothesis in CoherentMultisiteFuser');
  assert.equal(snap.tracks.length, 1, 'native coherent_detections must promote to a track in CoherentMultisiteFuser');
  assert.equal(bundle.selection_stage, 'post_cfar', 'native coherent_detections-only bundle must be marked post_cfar');
  assert.equal(snap.selection_stage, 'post_cfar', 'native coherent_detections-only fuser output must be marked post_cfar');
  assert.equal(snap.pre_cfar_coherent_fusion, false, 'native jointly-gated coherent_detections alone must NOT claim pre_cfar_coherent_fusion=true');
  assert.equal(snap.hypotheses[0].selection_stage, 'post_cfar');
  assert.equal(snap.hypotheses[0].pre_cfar_coherent_fusion, false);
  assert.equal(snap.tracks[0].selection_stage, 'post_cfar');
  assert.equal(snap.tracks[0].pre_cfar_coherent_fusion, false);
  assert.equal(snap.hypotheses[0].gamma_k, 6, '3 sites x 2 native lanes each must evaluate K=6 Lomax sum, NOT K=3');
  assert.equal(snap.hypotheses[0].upstream_selection_calibrated, true);
  const posErrKm = Math.hypot(
    snap.hypotheses[0].local_east_km - p[0],
    snap.hypotheses[0].local_north_km - p[1],
    snap.hypotheses[0].local_up_km - p[2]
  );
  assert.ok(posErrKm < 0.05, `3D localization error must be < 50 m, got ${(posErrKm * 1000).toFixed(1)} m`);
});

test('Issue 2: aggregate-statistic handoff preserves 2-lane distribution through native publication -> API -> fusion (100,000-trial H0)', () => {
  const {RadarSessionStore} = require('./presentation-history');
  const ts = 910000;
  const config = {
    location: {rx: RX, tx: TX_SITES.siteA},
    process: {
      data: {cpi: 0.5},
      detection: {ntrain: 6},
      multi_illuminator: {
        enabled: true,
        illuminators: [
          {id: 'WOSC', enabled: true, transmitter: TX_SITES.siteA, frequency_hz: 545000000, output_sample_rate_hz: 6144000}
        ]
      }
    }
  };

  // (1) Verify full native JSON -> RadarSessionStore -> buildCoherentCandidatesBundle -> combineColocatedSites
  //     preserves contributing_lanes, lane_ids, lane_training_cells, statistic_kind, and exact K=2 threshold.
  const session = new RadarSessionStore({config});
  const nativePayload = JSON.stringify({
    schema: 'vectorwarp-multi-illuminator-frame-v1',
    id: 'WOSC',
    timestamp: ts,
    frequency_hz: 545000000,
    sample_rate_hz: 6144000,
    first_input_sample: 0,
    end_input_sample: 3072000,
    capture_sample_position_available: true,
    capture_epoch: 1,
    capture_first_input_sample: 0,
    capture_end_input_sample: 3072000,
    map: {timestamp: ts, data_omitted: true},
    detections: {timestamp: ts, delay: [], doppler: [], snr: []},
    tracks: {timestamp: ts, data: []},
    coherent_candidates: [{
      excess_km: 15.0,
      delay_km: 15.0,
      range_rate_km_s: -0.1,
      doppler_hz: 181.8,
      snr_db: 13.0,
      snr_linear: 20.0,
      coherent_depth: 2,
      coherence: 0.85,
      contributing_lanes: 2,
      motion_search_trials: 4,
      statistic_kind: 'independent_lomax_sum',
      lane_ids: ['WOSC', 'WWAT'],
      lane_training_cells: [12, 12],
      training_cells: 12
    }],
    searched_cells: 1
  });
  session.acceptIlluminator(nativePayload);
  const bundle = buildCoherentCandidatesBundle({
    nodeId: 'homeportal',
    serverSessionId: 'srv-issue2',
    configRevision: 1,
    config,
    illuminatorFrames: session
  });
  assert.equal(bundle.channels.length, 1);
  const c0 = bundle.channels[0].candidates[0];
  assert.equal(c0.contributing_lanes, 2);
  assert.equal(c0.statistic_kind, 'independent_lomax_sum');
  assert.deepEqual(c0.lane_training_cells, [12, 12]);
  assert.deepEqual(c0.lane_ids, ['homeportal:WOSC', 'homeportal:WWAT']);

  const siteOpts = {
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-3,
    sitePfa: 1e-3,
    defaultTrainingCells: 12,
    rangeNoiseSigmaKm: 0.05,
    maxCandidatesPerChannel: 32,
    maxCandidatesPerSite: 24
  };
  const sitesSingle = combineColocatedSites(bundle.channels, RX, siteOpts, ts);
  assert.equal(sitesSingle.length, 1);
  assert.equal(sitesSingle[0].candidates.length, 1);
  const sc0 = sitesSingle[0].candidates[0];
  const expected2LaneThr = independentCfarSumThreshold(1e-3, [12, 12]);
  const wrong1LaneThr = independentCfarSumThreshold(1e-3, [12]);
  assert.equal(sc0.site_gamma_k, 2);
  assert.deepEqual(sc0.training_cells_list, [12, 12]);
  assert.ok(Math.abs(sc0.site_cfar_sum_threshold - expected2LaneThr) < 1e-12);
  assert.ok(sc0.site_cfar_sum_threshold > wrong1LaneThr + 1.0);
  assert.equal(sc0.upstream_selection_calibrated, true);

  // (2) Reviewer's exact 100,000-trial 2-lane H0 reproduction (M=12 per lane, PFA=0.001):
  //     Old bug produced ~479 crossings; exact 2-lane handoff must produce ~100 (within [68, 138]).
  let s0 = 0x12345678, s1 = 0x9abcdef0, s2 = 0x0fedcba9, s3 = 0x87654321;
  const rand = () => {
    const t = s1 << 9;
    let r = Math.imul(s1, 5);
    r = Math.imul((r << 7) | (r >>> 25), 9);
    s2 ^= s0; s3 ^= s1; s1 ^= s2; s0 ^= s3; s2 ^= t;
    s3 = (s3 << 11) | (s3 >>> 21);
    return ((r >>> 0) + 0.5) / 4294967296;
  };
  const m = 12;
  const invM = -1 / m;
  const trials = 100000;
  let crossings = 0;
  let wrong1LaneCrossings = 0;
  for (let i = 0; i < trials; i += 1) {
    const r1 = m * (Math.pow(rand(), invM) - 1);
    const r2 = m * (Math.pow(rand(), invM) - 1);
    const sum = r1 + r2;
    if (sum > wrong1LaneThr) wrong1LaneCrossings += 1;
    // Reuse bundle shape produced by buildCoherentCandidatesBundle to test full combineColocatedSites path
    bundle.channels[0].candidates[0].snr_linear = sum;
    bundle.channels[0].candidates[0].snr_db = 10 * Math.log10(Math.max(1e-12, sum));
    const res = combineColocatedSites(bundle.channels, RX, siteOpts, ts);
    if (res[0].candidates[0].site_cfar_passed) crossings += 1;
  }
  assert.ok(wrong1LaneCrossings > 350, `sanity: 1-lane threshold should over-trigger (~479), got ${wrong1LaneCrossings}`);
  assert.ok(crossings >= 68 && crossings <= 138,
    `100k-trial 2-lane handoff crossings must be calibrated around 100 [68, 138], got ${crossings}`);
});

test('Issue 2: overlapping pre-combined and single-lane contributors are never double-counted (100,000-trial H0 + edge cases)', () => {
  const {RadarSessionStore} = require('./presentation-history');
  const ts = 920000;
  const config = {
    location: {rx: RX, tx: TX_SITES.siteA},
    process: {
      data: {cpi: 0.5},
      detection: {ntrain: 6},
      multi_illuminator: {
        enabled: true,
        illuminators: [
          {id: 'WOSC', enabled: true, transmitter: TX_SITES.siteA, frequency_hz: 545000000, output_sample_rate_hz: 6144000},
          {id: 'WWAT', enabled: true, transmitter: TX_SITES.siteA, frequency_hz: 563000000, output_sample_rate_hz: 6144000},
          {id: 'WXYZ', enabled: true, transmitter: TX_SITES.siteA, frequency_hz: 575000000, output_sample_rate_hz: 6144000}
        ]
      }
    }
  };
  const session = new RadarSessionStore({config});
  // Frame WOSC carries BOTH pre-combined [WOSC, WWAT] in coherent_candidates AND raw WOSC in detections.
  // Frame WWAT carries raw WWAT in detections (same physical target cell).
  session.acceptIlluminator(JSON.stringify({
    schema: 'vectorwarp-multi-illuminator-frame-v1',
    id: 'WOSC',
    timestamp: ts,
    frequency_hz: 545000000,
    sample_rate_hz: 6144000,
    first_input_sample: 0,
    end_input_sample: 3072000,
    capture_sample_position_available: true,
    capture_epoch: 1,
    capture_first_input_sample: 0,
    capture_end_input_sample: 3072000,
    map: {timestamp: ts, data_omitted: true},
    detections: {timestamp: ts, delay: [15.0], doppler: [181.792], snr: [6.0]},
    tracks: {timestamp: ts, data: []},
    coherent_detections: [{
      excess_km: 15.0,
      range_rate_km_s: -0.1,
      doppler_hz: 181.792,
      snr_linear: 9.0,
      snr_db: 9.54,
      coherent_depth: 2,
      contributing_lanes: 2,
      statistic_kind: 'independent_lomax_sum',
      lane_ids: ['WOSC', 'WWAT'],
      lane_training_cells: [12, 12],
      training_cells: 12
    }],
    coherent_candidates: [{
      excess_km: 15.0,
      range_rate_km_s: -0.1,
      doppler_hz: 181.792,
      snr_linear: 9.0,
      snr_db: 9.54,
      coherent_depth: 2,
      contributing_lanes: 2,
      statistic_kind: 'independent_lomax_sum',
      lane_ids: ['WOSC', 'WWAT'],
      lane_training_cells: [12, 12],
      training_cells: 12
    }],
    searched_cells: 2
  }));
  session.acceptIlluminator(JSON.stringify({
    schema: 'vectorwarp-multi-illuminator-frame-v1',
    id: 'WWAT',
    timestamp: ts,
    frequency_hz: 563000000,
    sample_rate_hz: 6144000,
    first_input_sample: 0,
    end_input_sample: 3072000,
    capture_sample_position_available: true,
    capture_epoch: 1,
    capture_first_input_sample: 0,
    capture_end_input_sample: 3072000,
    map: {timestamp: ts, data_omitted: true},
    detections: {timestamp: ts, delay: [15.0], doppler: [187.796], snr: [7.0]},
    tracks: {timestamp: ts, data: []},
    searched_cells: 1
  }));
  const bundle2 = buildCoherentCandidatesBundle({
    nodeId: 'homeportal',
    serverSessionId: 'srv-ovlp',
    configRevision: 1,
    config,
    illuminatorFrames: session
  });
  // WOSC must deduplicate identical coherent_detections vs coherent_candidates, leaving 2 distinct entries:
  // the 2-lane aggregate [WOSC, WWAT] and the 1-lane detection [WOSC].
  assert.equal(bundle2.channels[0].candidates.length, 2);
  assert.equal(bundle2.channels[1].candidates.length, 1);

  const siteOpts = {
    coLocationRadiusM: 100,
    singleChannelPfa: 1e-3,
    sitePfa: 1e-3,
    defaultTrainingCells: 12,
    rangeNoiseSigmaKm: 0.05,
    maxCandidatesPerChannel: 32,
    maxCandidatesPerSite: 24
  };
  const combinedOverlap = combineColocatedSites(bundle2.channels, RX, siteOpts, ts);
  assert.equal(combinedOverlap.length, 1);
  assert.equal(combinedOverlap[0].candidates.length, 1);
  const ov = combinedOverlap[0].candidates[0];
  assert.equal(ov.site_gamma_k, 2, 'must keep K=2 without double-counting overlapping WOSC or WWAT');
  assert.equal(ov.overlapping_contributors_prevented, 2, 'must prevent both overlapping single-lane candidates');
  assert.ok(Math.abs(ov.snr_linear_sum - 9.0) < 1e-9, `must not double-count SNR, expected 9.0 got ${ov.snr_linear_sum}`);
  assert.deepEqual(ov.training_cells_list, [12, 12]);
  assert.deepEqual(ov.contributor_lane_ids, ['homeportal:WOSC', 'homeportal:WWAT']);

  // (2) 100,000-trial H0 overlapping-contributor Monte Carlo:
  //     Pre-combined [WOSC, WWAT] (R1 + R2) AND raw single-lane WWAT (R2) both arrive at searched_cells=1!
  const overlapChannels = [
    makeChannel({
      sourceKey: 'homeportal:WOSC',
      nodeId: 'homeportal',
      transmitter: TX_SITES.siteA,
      frequencyHz: 545000000,
      sampleRateHz: 6144000,
      timestamp: ts,
      searchedCells: 1,
      candidates: [{
        excess_km: 15.0,
        range_rate_km_s: -0.1,
        snr_linear: 1.0,
        contributing_lanes: 2,
        statistic_kind: 'independent_lomax_sum',
        lane_ids: ['WOSC', 'WWAT'],
        lane_training_cells: [12, 12],
        training_cells: 12
      }]
    }),
    makeChannel({
      sourceKey: 'homeportal:WWAT',
      nodeId: 'homeportal',
      transmitter: TX_SITES.siteA,
      frequencyHz: 563000000,
      sampleRateHz: 6144000,
      timestamp: ts,
      searchedCells: 1,
      candidates: [{
        excess_km: 15.0,
        range_rate_km_s: -0.1,
        snr_linear: 1.0,
        contributing_lanes: 1,
        statistic_kind: 'single_lane_cfar',
        lane_ids: ['WWAT'],
        lane_training_cells: [12],
        training_cells: 12
      }]
    })
  ];
  let s0 = 0x55aa33cc, s1 = 0x11223344, s2 = 0x99887766, s3 = 0xabcdef01;
  const rand = () => {
    const t = s1 << 9;
    let r = Math.imul(s1, 5);
    r = Math.imul((r << 7) | (r >>> 25), 9);
    s2 ^= s0; s3 ^= s1; s1 ^= s2; s0 ^= s3; s2 ^= t;
    s3 = (s3 << 11) | (s3 >>> 21);
    return ((r >>> 0) + 0.5) / 4294967296;
  };
  const m = 12;
  const invM = -1 / m;
  let overlapCrossings = 0;
  for (let i = 0; i < 100000; i += 1) {
    const r1 = m * (Math.pow(rand(), invM) - 1);
    const r2 = m * (Math.pow(rand(), invM) - 1);
    overlapChannels[0].candidates[0].snr_linear = r1 + r2;
    overlapChannels[1].candidates[0].snr_linear = r2;
    const res = combineColocatedSites(overlapChannels, RX, siteOpts, ts);
    const c = res[0].candidates[0];
    if (i === 0) {
      assert.equal(c.overlapping_contributors_prevented, 1);
      assert.equal(c.site_gamma_k, 2);
      assert.ok(Math.abs(c.snr_linear_sum - (r1 + r2)) < 1e-12);
    }
    if (c.site_cfar_passed) overlapCrossings += 1;
  }
  assert.ok(overlapCrossings >= 68 && overlapCrossings <= 138,
    `100k-trial overlapping-contributor crossings must stay calibrated [68, 138], got ${overlapCrossings}`);

  // (3) Disjoint 3rd lane [WXYZ] combines cleanly with pre-combined [WOSC, WWAT] to K=3, [12, 12, 16]:
  const disjointChannels = [
    overlapChannels[0],
    makeChannel({
      sourceKey: 'homeportal:WXYZ',
      nodeId: 'homeportal',
      transmitter: TX_SITES.siteA,
      frequencyHz: 575000000,
      sampleRateHz: 6144000,
      timestamp: ts,
      searchedCells: 1,
      candidates: [{
        excess_km: 15.0,
        range_rate_km_s: -0.1,
        snr_linear: 4.5,
        contributing_lanes: 1,
        statistic_kind: 'single_lane_cfar',
        lane_ids: ['WXYZ'],
        lane_training_cells: [16],
        training_cells: 16
      }]
    })
  ];
  disjointChannels[0].candidates[0].snr_linear = 11.5;
  const disjRes = combineColocatedSites(disjointChannels, RX, siteOpts, ts);
  assert.equal(disjRes[0].candidates[0].site_gamma_k, 3);
  assert.deepEqual(disjRes[0].candidates[0].training_cells_list, [12, 12, 16]);
  assert.equal(disjRes[0].candidates[0].overlapping_contributors_prevented, 0);
  assert.ok(Math.abs(disjRes[0].candidates[0].snr_linear_sum - 16.0) < 1e-12);
  assert.equal(disjRes[0].candidates[0].upstream_selection_calibrated, true);

  // (4) Missing lane_ids on a 2-lane aggregate alongside another candidate on the same site
  //     must refuse to sum and fail-honest as unverified-contributor-overlap:
  const unidentifiedChannels = [
    makeChannel({
      sourceKey: 'homeportal:WOSC',
      nodeId: 'homeportal',
      transmitter: TX_SITES.siteA,
      frequencyHz: 545000000,
      sampleRateHz: 6144000,
      timestamp: ts,
      searchedCells: 1,
      candidates: [{
        excess_km: 15.0,
        range_rate_km_s: -0.1,
        snr_linear: 10.0,
        contributing_lanes: 2,
        lane_training_cells: [12, 12]
      }]
    }),
    overlapChannels[1]
  ];
  const unidRes = combineColocatedSites(unidentifiedChannels, RX, siteOpts, ts);
  assert.equal(unidRes[0].candidates[0].site_gamma_k, 2);
  assert.equal(unidRes[0].candidates[0].unverified_overlap_blocked, true);
  assert.equal(unidRes[0].candidates[0].upstream_selection_calibrated, false);
  assert.equal(unidRes[0].candidates[0].calibration_basis, 'unverified-contributor-overlap');

  // (5) Incompatible noncoherent statistic_kind must NOT be misthresholded as a Lomax sum:
  const ncChannel = makeChannel({
    sourceKey: 'homeportal:WOSC',
    nodeId: 'homeportal',
    transmitter: TX_SITES.siteA,
    frequencyHz: 545000000,
    sampleRateHz: 6144000,
    timestamp: ts,
    searchedCells: 1,
    candidates: [{
      excess_km: 15.0,
      range_rate_km_s: -0.1,
      snr_linear: 50.0,
      contributing_lanes: 2,
      statistic_kind: 'noncoherent_integrated_cfar',
      lane_ids: ['WOSC', 'WWAT'],
      lane_training_cells: [12, 12]
    }]
  });
  const ncRes = combineColocatedSites([ncChannel], RX, siteOpts, ts);
  assert.equal(ncRes[0].candidates[0].distribution_compatible, false);
  assert.equal(ncRes[0].candidates[0].site_cfar_passed, false);
  assert.equal(ncRes[0].candidates[0].upstream_selection_calibrated, false);
  assert.equal(ncRes[0].candidates[0].calibration_basis, 'incompatible-aggregate-distribution');

  // (6) Cross-site overlap defense in jointGammaTest refuses to double-count shared lane_ids:
  const sharedLaneTest = jointGammaTest([
    {carrier_count: 2, training_cells: 12, training_cells_list: [12, 12], snr_linear_sum: 80,
      contributor_lane_ids: ['n1:WOSC', 'n1:WWAT'], distribution_compatible: true},
    {carrier_count: 1, training_cells: 12, training_cells_list: [12], snr_linear_sum: 40,
      contributor_lane_ids: ['n1:WWAT'], distribution_compatible: true}
  ], 1e-4, 1);
  assert.equal(sharedLaneTest.overlapping_contributors_detected, true);
  assert.equal(sharedLaneTest.passed, false);
});

test('federation isolates hung coherent candidate peer from legacy cooperative & geographic ticks and discards stale responses after registry reset', async t => {
  const serve = async handler => {
    const server = http.createServer(handler);
    await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
    t.after(() => new Promise(resolve => { server.close(resolve); server.closeAllConnections(); }));
    return {server, port: server.address().port, origin: `http://127.0.0.1:${server.address().port}`};
  };
  const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
  const waitFor = async (predicate, timeoutMs = 2000, stepMs = 15) => {
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      const value = await predicate();
      if (value) return value;
      await sleep(stepMs);
    }
    throw new Error(`Timed out after ${timeoutMs}ms waiting for condition`);
  };

  const sharedConfig = {
    capture: {fc: 100e6, fs: 2e6},
    location: {rx: RX, tx: TX_SITES.siteA},
    process: {data: {cpi: 0.25}, detection: {ntrain: 16}, tracker: {initiate: {M: 2, N: 3}, delete: 3}}
  };

  let detectionTs = Date.now();
  const makeDetectionFrame = () => {
    detectionTs += 250;
    return {timestamp: detectionTs, delay: [25.0], doppler: [120.0], snr: [14.0]};
  };
  const makeObservationBundle = nodeId => ({
    schema: 'vectorwarp-radar-observation-bundle-v1',
    node_id: nodeId,
    server_session_id: `sess-${nodeId}`,
    config_revision: 'rev-1',
    generated_at: Date.now(),
    channels: []
  });

  // Build a valid 3-site coherent candidates payload that WOULD create a coherent hypothesis/track if applied.
  const targetPoint = [12, 18, 5.0];
  const targetVel = [0.15, -0.05, 0];
  const makeHungThreeSiteBundle = nodeId => {
    const ts = Date.now();
    const sites = [
      ['siteA', TX_SITES.siteA, 100e6],
      ['siteB', TX_SITES.siteB, 102e6],
      ['siteC', TX_SITES.siteC, 104e6]
    ];
    return {
      schema: 'vectorwarp-coherent-candidates-v1',
      node_id: nodeId,
      server_session_id: `sess-${nodeId}`,
      config_revision: 'rev-1',
      generated_at: ts,
      adsb_used_by_solver: false,
      channels: sites.map(([name, tx, freq]) => {
        const obs = syntheticObservation(targetPoint, targetVel, tx, freq);
        return makeChannel({
          sourceKey: `${nodeId}:${name}`,
          nodeId,
          receiver: RX,
          transmitter: tx,
          frequencyHz: freq,
          sampleRateHz: 2e6,
          cpiSeconds: 0.25,
          timestamp: ts,
          epoch: 1,
          firstSample: 0,
          endSample: 500000,
          searchedCells: 1,
          candidates: [{
            excess_km: obs.excess_km,
            range_rate_km_s: obs.range_rate_km_s,
            snr_linear: 24.0,
            coherent_depth: 4,
            coherence: 0.92,
            training_cells: 32
          }]
        });
      })
    };
  };

  // Self-verify fixture: the late payload from hung-peer WOULD produce 3-site tracks/hypotheses if not discarded.
  const controlFuser = new CoherentMultisiteFuser(sharedConfig, {coLocationRadiusM: 100});
  const controlResult = controlFuser.update([makeHungThreeSiteBundle('hung-peer')]);
  assert.equal(controlResult.distinct_transmitter_sites, 3, 'Control fixture must span 3 transmitter sites');
  assert.ok(controlResult.hypotheses.length >= 1 || controlResult.tracks.length >= 1,
    'Control fixture must produce coherent evidence if applied');

  let healthyObservationPolls = 0;
  let healthyDetectionPolls = 0;
  let healthyCoherentPolls = 0;
  const healthyPeer = await serve((req, res) => {
    const pathname = new URL(req.url, 'http://localhost').pathname;
    res.setHeader('X-VectorWarp-Node-Id', 'healthy-peer');
    res.setHeader('Content-Type', 'application/json');
    if (pathname === '/api/runtime/config') return res.end(JSON.stringify(sharedConfig));
    if (pathname === '/api/radar/observations') {
      healthyObservationPolls += 1;
      return res.end(JSON.stringify(makeObservationBundle('healthy-peer')));
    }
    if (pathname === '/api/detection') {
      healthyDetectionPolls += 1;
      return res.end(JSON.stringify(makeDetectionFrame()));
    }
    if (pathname === '/api/radar/coherent-candidates') {
      healthyCoherentPolls += 1;
      return res.end(JSON.stringify({
        schema: 'vectorwarp-coherent-candidates-v1',
        node_id: 'healthy-peer',
        channels: []
      }));
    }
    res.end('{}');
  });

  let hungCoherentPolls = 0;
  let hungCoherentStartedAt = null;
  let releaseHungCoherent = null;
  const hungCoherentGate = new Promise(resolve => { releaseHungCoherent = resolve; });
  // Ensure gate resolves after 1400ms even if test exits early, simulating a 1.4s coherent stall.
  const hungFallbackTimer = setTimeout(() => releaseHungCoherent?.(), 1400);
  t.after(() => { clearTimeout(hungFallbackTimer); releaseHungCoherent?.(); });

  const hungPeer = await serve(async (req, res) => {
    const pathname = new URL(req.url, 'http://localhost').pathname;
    res.setHeader('X-VectorWarp-Node-Id', 'hung-peer');
    res.setHeader('Content-Type', 'application/json');
    if (pathname === '/api/runtime/config') return res.end(JSON.stringify(sharedConfig));
    if (pathname === '/api/radar/observations') {
      return res.end(JSON.stringify(makeObservationBundle('hung-peer')));
    }
    if (pathname === '/api/detection') {
      return res.end(JSON.stringify(makeDetectionFrame()));
    }
    if (pathname === '/api/radar/coherent-candidates') {
      hungCoherentPolls += 1;
      if (hungCoherentStartedAt === null) hungCoherentStartedAt = Date.now();
      await hungCoherentGate;
      if (!res.writableEnded && !res.destroyed) {
        return res.end(JSON.stringify(makeHungThreeSiteBundle('hung-peer')));
      }
      return;
    }
    res.end('{}');
  });

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-fed-iso-'));
  t.after(() => fs.rmSync(tmpDir, {recursive: true, force: true}));
  const regFile = path.join(tmpDir, 'nodes.json');
  fs.writeFileSync(regFile, JSON.stringify({
    nodes: [
      {id: 'healthy-peer', label: 'Healthy Peer', expectedIdentity: 'healthy-peer', url: healthyPeer.origin, role: 'radar'},
      {id: 'hung-peer', label: 'Hung Coherent Peer', expectedIdentity: 'hung-peer', url: hungPeer.origin, role: 'radar'}
    ]
  }), {mode: 0o600});

  const prevRole = process.env.VECTORWARP_NODE_ROLE;
  const prevId = process.env.VECTORWARP_NODE_ID;
  process.env.VECTORWARP_NODE_ROLE = 'radar';
  process.env.VECTORWARP_NODE_ID = 'local-radar';
  const app = express();
  app.use(express.json());
  const localServer = await serve(app);
  let federation;
  try {
    federation = installNodeFederation(app, regFile, {
      config: {...sharedConfig, network: {ports: {api: localServer.port}}}
    });
  } finally {
    if (prevRole === undefined) delete process.env.VECTORWARP_NODE_ROLE;
    else process.env.VECTORWARP_NODE_ROLE = prevRole;
    if (prevId === undefined) delete process.env.VECTORWARP_NODE_ID;
    else process.env.VECTORWARP_NODE_ID = prevId;
  }
  t.after(() => federation?.stop?.());

  app.get('/api/radar/observations', (_req, res) =>
    res.json(makeObservationBundle('local-radar')));
  app.get('/api/detection', (_req, res) =>
    res.json(makeDetectionFrame()));
  app.get('/api/radar/coherent-candidates', (_req, res) =>
    res.json({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'local-radar', channels: []}));

  // 1. Wait for the coherent fetch to enter its hung stall, and confirm legacy cooperative update
  //    advances promptly (well before the 1400ms hung coherent timeout).
  await waitFor(() => hungCoherentPolls >= 1, 1500);
  const firstCoop = await waitFor(async () => {
    const body = await (await fetch(`${localServer.origin}/api/federation/cooperative`)).json();
    return body?.polling?.last_poll_at ? body : null;
  }, 1000);
  const firstElapsedMs = Date.now() - hungCoherentStartedAt;
  assert.ok(firstElapsedMs < 700,
    `Legacy cooperative tick must complete promptly while coherent peer is hung (took ${firstElapsedMs}ms)`);
  assert.equal(firstCoop.polling.busy, false);
  assert.equal(firstCoop.polling.coherent_busy, true,
    'Coherent refresh must remain tracked independently via coherent_busy');
  assert.ok(firstCoop.polling.available_sources >= 2,
    'Legacy raw-bin cooperative sources must update without waiting on hung coherent peer');
  assert.ok(healthyDetectionPolls >= 1, 'Healthy peer detection endpoint must be polled');

  // 2. Confirm a subsequent geographic & cooperative tick runs without waiting for the hung coherent peer,
  //    and bounded single-flight prevents stacking duplicate coherent fetches.
  const secondCoop = await waitFor(async () => {
    const body = await (await fetch(`${localServer.origin}/api/federation/cooperative`)).json();
    return body?.polling?.last_poll_at > firstCoop.polling.last_poll_at &&
      healthyObservationPolls >= 2 && healthyDetectionPolls >= 2 ? body : null;
  }, 1000);
  const secondElapsedMs = Date.now() - hungCoherentStartedAt;
  assert.ok(secondElapsedMs < 1100,
    `Subsequent geographic/cooperative tick must run before hung coherent timeout (took ${secondElapsedMs}ms)`);
  assert.ok(secondCoop.polling.last_poll_at > firstCoop.polling.last_poll_at);
  assert.ok(healthyObservationPolls >= 2, 'Subsequent geographic observation tick must run unblocked');
  assert.equal(hungCoherentPolls, 1, 'Bounded single-flight must not stack requests to hung coherent peer');
  assert.equal(healthyCoherentPolls, 1, 'Bounded single-flight must not duplicate coherent polls while busy');

  // 3. Bump registry generation (remove hung-peer) while its coherent fetch is still in flight,
  //    then release its valid 3-site response and confirm the late response is safely discarded.
  const deleteRes = await fetch(`${localServer.origin}/api/federation/nodes/hung-peer`, {
    method: 'DELETE',
    headers: {'X-VectorWarp-Intent': 'local-node-remove-v1'}
  });
  assert.equal(deleteRes.status, 200);

  clearTimeout(hungFallbackTimer);
  releaseHungCoherent();
  await sleep(80);

  const coherentAfterReset = await (await fetch(`${localServer.origin}/api/federation/coherent-multisite`)).json();
  assert.equal(coherentAfterReset.schema, 'vectorwarp-coherent-multisite-fusion-v1');
  assert.equal(coherentAfterReset.distinct_transmitter_sites, 0,
    'Late coherent response from pre-reset generation must be discarded');
  assert.equal(coherentAfterReset.tracks.length, 0);
  assert.equal(coherentAfterReset.hypotheses.length, 0);
  assert.equal(JSON.stringify(coherentAfterReset).includes('hung-peer'), false,
    'No state from removed peer may leak into post-reset coherent snapshot');

  // 4. Clean stop/shutdown is idempotent and leaves no dangling timers or unhandled rejections.
  federation.stop();
  federation.stop();
});

test('coordinator proxy isolates hung coherent peer from cooperative ticks and discards stale peer snapshot on registry reset', async t => {
  const serve = async handler => {
    const server = http.createServer(handler);
    await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
    t.after(() => new Promise(resolve => { server.close(resolve); server.closeAllConnections(); }));
    return {server, port: server.address().port, origin: `http://127.0.0.1:${server.address().port}`};
  };
  const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
  const waitFor = async (predicate, timeoutMs = 2000, stepMs = 15) => {
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      const value = await predicate();
      if (value) return value;
      await sleep(stepMs);
    }
    throw new Error(`Timed out after ${timeoutMs}ms waiting for condition`);
  };

  let candidateRequests = 0;
  let healthyObsPolls = 0;
  const healthyPeer = await serve((req, res) => {
    const pathname = new URL(req.url, 'http://localhost').pathname;
    res.setHeader('X-VectorWarp-Node-Id', 'coord-healthy');
    res.setHeader('Content-Type', 'application/json');
    if (pathname === '/api/radar/coherent-candidates') candidateRequests += 1;
    if (pathname === '/api/radar/observations') {
      healthyObsPolls += 1;
      return res.end(JSON.stringify({
        schema: 'vectorwarp-radar-observation-bundle-v1',
        node_id: 'coord-healthy', server_session_id: 's1', config_revision: 'r1',
        generated_at: Date.now(), channels: []
      }));
    }
    if (pathname === '/api/federation/coherent-multisite') {
      return res.end(JSON.stringify({
        schema: 'vectorwarp-coherent-multisite-fusion-v1',
        available: false, timestamp: Date.now(), distinct_transmitter_sites: 0,
        tracks: [], hypotheses: []
      }));
    }
    res.end('{}');
  });

  let hungProxyPolls = 0;
  let hungProxyStartedAt = null;
  let releaseHungProxy = null;
  const hungProxyGate = new Promise(resolve => { releaseHungProxy = resolve; });
  const hungTimer = setTimeout(() => releaseHungProxy?.(), 1400);
  t.after(() => { clearTimeout(hungTimer); releaseHungProxy?.(); });

  const hungPeer = await serve(async (req, res) => {
    const pathname = new URL(req.url, 'http://localhost').pathname;
    res.setHeader('X-VectorWarp-Node-Id', 'coord-hung');
    res.setHeader('Content-Type', 'application/json');
    if (pathname === '/api/radar/coherent-candidates') candidateRequests += 1;
    if (pathname === '/api/federation/coherent-multisite') {
      hungProxyPolls += 1;
      if (hungProxyStartedAt === null) hungProxyStartedAt = Date.now();
      await hungProxyGate;
      if (!res.writableEnded && !res.destroyed) {
        return res.end(JSON.stringify({
          schema: 'vectorwarp-coherent-multisite-fusion-v1',
          available: true, timestamp: Date.now(), distinct_transmitter_sites: 3,
          tracks: [{id: 'CM9999', state: 'COHERENT_MULTISITE_ACTIVE', latitude: 37.6, longitude: -121.8, altitude: 5000}],
          hypotheses: []
        }));
      }
      return;
    }
    res.end('{}');
  });

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-coord-iso-'));
  t.after(() => fs.rmSync(tmpDir, {recursive: true, force: true}));
  const regFile = path.join(tmpDir, 'nodes.json');
  fs.writeFileSync(regFile, JSON.stringify({
    nodes: [
      {id: 'coord-healthy', label: 'Healthy', expectedIdentity: 'coord-healthy', url: healthyPeer.origin, role: 'radar'},
      {id: 'coord-hung', label: 'Hung', expectedIdentity: 'coord-hung', url: hungPeer.origin, role: 'radar'}
    ]
  }), {mode: 0o600});

  const prevRole = process.env.VECTORWARP_NODE_ROLE;
  const prevId = process.env.VECTORWARP_NODE_ID;
  process.env.VECTORWARP_NODE_ROLE = 'coordinator';
  process.env.VECTORWARP_NODE_ID = 'kiosk-coord-iso';
  const app = express();
  app.use(express.json());
  const coordServer = await serve(app);
  let federation;
  try {
    federation = installNodeFederation(app, regFile, {
      config: {network: {ports: {api: coordServer.port}}, process: {data: {cpi: 0.25}}}
    });
  } finally {
    if (prevRole === undefined) delete process.env.VECTORWARP_NODE_ROLE;
    else process.env.VECTORWARP_NODE_ROLE = prevRole;
    if (prevId === undefined) delete process.env.VECTORWARP_NODE_ID;
    else process.env.VECTORWARP_NODE_ID = prevId;
  }
  t.after(() => federation?.stop?.());

  await waitFor(() => hungProxyPolls >= 1, 1500);
  const firstCoop = await waitFor(async () => {
    const body = await (await fetch(`${coordServer.origin}/api/federation/cooperative`)).json();
    return body?.polling?.last_poll_at ? body : null;
  }, 1000);
  assert.ok(Date.now() - hungProxyStartedAt < 700,
    'Coordinator cooperative tick must advance promptly while peer coherent proxy stalls');
  const secondCoop = await waitFor(async () => {
    const body = await (await fetch(`${coordServer.origin}/api/federation/cooperative`)).json();
    return body?.polling?.last_poll_at > firstCoop.polling.last_poll_at && healthyObsPolls >= 2 ? body : null;
  }, 1000);
  assert.ok(secondCoop.polling.last_poll_at > firstCoop.polling.last_poll_at);
  assert.equal(hungProxyPolls, 1, 'Coordinator single-flight must not stack coherent proxy requests');
  assert.equal(candidateRequests, 0, 'Coordinator must stay strictly proxy-only and never poll coherent-candidates');

  // Remove hung peer mid-flight, release its active track response, and verify cache stays clean.
  const del = await fetch(`${coordServer.origin}/api/federation/nodes/coord-hung`, {
    method: 'DELETE',
    headers: {'X-VectorWarp-Intent': 'local-node-remove-v1'}
  });
  assert.equal(del.status, 200);
  clearTimeout(hungTimer);
  releaseHungProxy();
  await sleep(80);

  const snap = federation.coherentMultisiteSnapshot();
  assert.equal(snap.local_fusion_executed, false);
  assert.equal(snap.federation_proxied, true);
  assert.equal(snap.tracks.length, 0, 'Stale pre-reset peer coherent track must be discarded');
  assert.notEqual(snap.federation_source_node, 'coord-hung');
  federation.stop();
});

test('Astra Finding 1: pre-CFAR provenance preserves selection_stage across pre_threshold, mixed, legacy post_cfar, and empty inputs', () => {
  const {RadarSessionStore} = require('./presentation-history');
  const p = [12.5, 17.5, 6.2];
  const v = [0.16, -0.05, 0.002];
  const ts = 500000;
  const specs = [
    {id: 'S1', freq: 545000000, tx: TX_SITES.siteA},
    {id: 'S2', freq: 539000000, tx: TX_SITES.siteB},
    {id: 'S3', freq: 551000000, tx: TX_SITES.siteC}
  ];
  const makeConfig = () => ({
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      detection: {ntrain: 16},
      multi_illuminator: {
        enabled: true,
        illuminators: specs.map(s => ({
          id: s.id,
          enabled: true,
          frequency_hz: s.freq,
          output_sample_rate_hz: 6144000,
          transmitter: s.tx
        }))
      }
    }
  });
  const makeFrame = (s, {preThreshold = false, postCfar = false}) => {
    const obs = syntheticObservation(p, v, s.tx, s.freq);
    return JSON.stringify({
      schema: 'vectorwarp-multi-illuminator-frame-v1',
      id: s.id,
      timestamp: ts,
      frequency_hz: s.freq,
      sample_rate_hz: 6144000,
      first_input_sample: 0,
      end_input_sample: 3072000,
      capture_sample_position_available: true,
      capture_epoch: 1,
      capture_first_input_sample: 0,
      capture_end_input_sample: 3072000,
      map: {timestamp: ts, data_omitted: true},
      detections: postCfar ? {
        timestamp: ts,
        delay: [obs.excess_km],
        doppler: [obs.doppler_hz],
        snr: [16.0]
      } : {timestamp: ts, delay: [], doppler: [], snr: []},
      tracks: {timestamp: ts, data: []},
      ...(preThreshold ? {
        coherent_candidates: [{
          excess_km: obs.excess_km,
          delay_km: obs.excess_km,
          range_rate_km_s: obs.range_rate_km_s,
          doppler_hz: obs.doppler_hz,
          snr_linear: 7.5,
          snr_db: 10 * Math.log10(7.5),
          coherent_depth: 2,
          coherence: 0.9,
          contributing_lanes: 1,
          statistic_kind: 'single_lane_cfar',
          training_cells: 32
        }]
      } : {}),
      searched_cells: 1
    });
  };

  // 0. Fresh empty fuser snapshot and empty update must fail closed (selection_stage='none', pre_cfar_coherent_fusion=false)
  const emptyFuser = new CoherentMultisiteFuser({receiver: RX, m: 2, n: 3, defaultTrainingCells: 32});
  const initialSnap = emptyFuser.snapshot(ts);
  assert.equal(initialSnap.selection_stage, 'none');
  assert.equal(initialSnap.pre_cfar_coherent_fusion, false);
  const emptyUpdate = emptyFuser.update([], ts);
  assert.equal(emptyUpdate.selection_stage, 'none');
  assert.equal(emptyUpdate.pre_cfar_coherent_fusion, false);
  const emptyCues = emptyFuser.projectTrackCues([], 0.5);
  assert.equal(emptyCues.selection_stage, 'none');
  assert.equal(emptyCues.pre_cfar_coherent_fusion, false);

  // 1. Pure pre-threshold inputs
  const preConfig = makeConfig();
  const preSession = new RadarSessionStore({config: preConfig});
  for (const s of specs) preSession.acceptIlluminator(makeFrame(s, {preThreshold: true}));
  const preBundle = buildCoherentCandidatesBundle({
    nodeId: 'node-pre', serverSessionId: 'sess-pre', configRevision: 'rev-1',
    config: preConfig, illuminatorFrames: preSession
  });
  assert.equal(preBundle.selection_stage, 'pre_threshold');
  assert.equal(preBundle.channels.every(ch => ch.selection_stage === 'pre_threshold'), true);
  assert.equal(preBundle.channels.every(ch => ch.candidates[0].selection_stage === 'pre_threshold'), true);
  const preFuser = new CoherentMultisiteFuser({receiver: RX, m: 2, n: 3, defaultTrainingCells: 32});
  const preRes = preFuser.update([preBundle], ts);
  assert.equal(preRes.selection_stage, 'pre_threshold');
  assert.equal(preRes.input_selection_stage, 'pre_threshold');
  assert.equal(preRes.pre_cfar_coherent_fusion, true);
  assert.equal(preRes.site_candidates.every(c => c.selection_stage === 'pre_threshold' && c.pre_cfar_coherent_fusion === true), true);
  assert.equal(preRes.hypotheses.length, 1);
  assert.equal(preRes.hypotheses[0].selection_stage, 'pre_threshold');
  assert.equal(preRes.hypotheses[0].pre_cfar_coherent_fusion, true);
  assert.equal(preRes.tracks.length, 1);
  assert.equal(preRes.tracks[0].selection_stage, 'pre_threshold');
  assert.equal(preRes.tracks[0].pre_cfar_coherent_fusion, true);
  const preCues = preFuser.projectTrackCues(preBundle.channels, 0.5);
  assert.equal(preCues.selection_stage, 'pre_threshold');
  assert.equal(preCues.pre_cfar_coherent_fusion, true);

  // 2. Pure legacy post-CFAR inputs (detections.delay/doppler/snr as single_lane_cfar)
  const postConfig = makeConfig();
  const postSession = new RadarSessionStore({config: postConfig});
  for (const s of specs) postSession.acceptIlluminator(makeFrame(s, {postCfar: true}));
  const postBundle = buildCoherentCandidatesBundle({
    nodeId: 'node-post', serverSessionId: 'sess-post', configRevision: 'rev-1',
    config: postConfig, illuminatorFrames: postSession
  });
  assert.equal(postBundle.selection_stage, 'post_cfar');
  assert.equal(postBundle.channels.every(ch => ch.selection_stage === 'post_cfar'), true);
  assert.equal(postBundle.channels.every(ch => ch.candidates[0].statistic_kind === 'single_lane_cfar'), true);
  assert.equal(postBundle.channels.every(ch => ch.candidates[0].selection_stage === 'post_cfar'), true);
  const postFuser = new CoherentMultisiteFuser({receiver: RX, m: 2, n: 3, defaultTrainingCells: 32});
  const postRes = postFuser.update([postBundle], ts);
  assert.equal(postRes.available, true);
  assert.equal(postRes.selection_stage, 'post_cfar');
  assert.equal(postRes.input_selection_stage, 'post_cfar');
  assert.equal(postRes.pre_cfar_coherent_fusion, false,
    'Legacy finalized post-CFAR-only inputs must NEVER claim pre_cfar_coherent_fusion=true');
  assert.equal(postRes.site_candidates.every(c => c.selection_stage === 'post_cfar' && c.pre_cfar_coherent_fusion === false), true);
  assert.equal(postRes.hypotheses.length, 1);
  assert.equal(postRes.hypotheses[0].selection_stage, 'post_cfar');
  assert.equal(postRes.hypotheses[0].pre_cfar_coherent_fusion, false);
  assert.equal(postRes.hypotheses[0].pre_cfar_promoted, false);
  assert.equal(postRes.tracks.length, 1);
  assert.equal(postRes.tracks[0].selection_stage, 'post_cfar');
  assert.equal(postRes.tracks[0].pre_cfar_coherent_fusion, false);
  assert.equal(postRes.tracks[0].pre_cfar_promoted, false);
  const postCues = postFuser.projectTrackCues(postBundle.channels, 0.5);
  assert.equal(postCues.selection_stage, 'post_cfar');
  assert.equal(postCues.pre_cfar_coherent_fusion, false);

  // 3. Mixed pre-threshold + legacy post-CFAR inputs (S1 & S2 pre_threshold, S3 post_cfar)
  const mixedConfig = makeConfig();
  const mixedSession = new RadarSessionStore({config: mixedConfig});
  mixedSession.acceptIlluminator(makeFrame(specs[0], {preThreshold: true}));
  mixedSession.acceptIlluminator(makeFrame(specs[1], {preThreshold: true}));
  mixedSession.acceptIlluminator(makeFrame(specs[2], {postCfar: true}));
  const mixedBundle = buildCoherentCandidatesBundle({
    nodeId: 'node-mixed', serverSessionId: 'sess-mixed', configRevision: 'rev-1',
    config: mixedConfig, illuminatorFrames: mixedSession
  });
  assert.equal(mixedBundle.selection_stage, 'mixed');
  assert.equal(mixedBundle.channels.find(c => c.source_key === 'node-mixed:S1').selection_stage, 'pre_threshold');
  assert.equal(mixedBundle.channels.find(c => c.source_key === 'node-mixed:S2').selection_stage, 'pre_threshold');
  assert.equal(mixedBundle.channels.find(c => c.source_key === 'node-mixed:S3').selection_stage, 'post_cfar');
  const mixedFuser = new CoherentMultisiteFuser({receiver: RX, m: 2, n: 3, defaultTrainingCells: 32});
  const mixedRes = mixedFuser.update([mixedBundle], ts);
  assert.equal(mixedRes.selection_stage, 'mixed');
  assert.equal(mixedRes.input_selection_stage, 'mixed');
  assert.equal(mixedRes.pre_cfar_coherent_fusion, true,
    'Mixed outcome with actual pre-threshold support preserves pre_cfar_coherent_fusion=true while marking selection_stage=mixed');
  assert.equal(mixedRes.hypotheses.length, 1);
  assert.equal(mixedRes.hypotheses[0].selection_stage, 'mixed');
  assert.equal(mixedRes.hypotheses[0].pre_cfar_coherent_fusion, true);
  assert.equal(mixedRes.tracks.length, 1);
  assert.equal(mixedRes.tracks[0].selection_stage, 'mixed');
  assert.equal(mixedRes.tracks[0].pre_cfar_coherent_fusion, true);
  const contribStages = new Set(mixedRes.hypotheses[0].contributors.map(c => c.selection_stage));
  assert.equal(contribStages.has('pre_threshold'), true);
  assert.equal(contribStages.has('post_cfar'), true);

  // 4. Stale snapshot must drop pre_cfar_coherent_fusion to false and selection_stage to 'none'
  const staleSnap = preFuser.snapshot(ts + 60000);
  assert.equal(staleSnap.available, false);
  assert.equal(staleSnap.selection_stage, 'none');
  assert.equal(staleSnap.pre_cfar_coherent_fusion, false);
});

test('Astra Finding 1: coordinator proxy preserves truthful selection_stage & pre_cfar_coherent_fusion and fails closed on missing/contradictory peer fields', async t => {
  const serve = async handler => {
    const server = http.createServer(handler);
    await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
    t.after(() => new Promise(resolve => { server.closeAllConnections(); server.close(resolve); }));
    return {server, port: server.address().port, origin: `http://127.0.0.1:${server.address().port}`};
  };

  let activePeerPayload = null;
  let peerEnabled = true;
  const peer = await serve((req, res) => {
    const pathname = new URL(req.url, 'http://localhost').pathname;
    res.setHeader('X-VectorWarp-Node-Id', 'radar-provenance-peer');
    res.setHeader('Content-Type', 'application/json');
    if (pathname === '/api/federation/coherent-multisite') {
      if (!peerEnabled) {
        res.statusCode = 503;
        return res.end(JSON.stringify({error: 'unavailable'}));
      }
      return res.end(JSON.stringify(activePeerPayload));
    }
    res.end('{}');
  });

  const runCoordinatorQuery = async payload => {
    activePeerPayload = payload;
    peerEnabled = payload !== null;
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-coord-prov-'));
    t.after(() => fs.rmSync(tmpDir, {recursive: true, force: true}));
    const regFile = path.join(tmpDir, 'nodes.json');
    fs.writeFileSync(regFile, JSON.stringify({
      nodes: [{
        id: 'radar-provenance-peer',
        label: 'Provenance Peer',
        expectedIdentity: 'radar-provenance-peer',
        url: peer.origin,
        role: 'radar'
      }]
    }), {mode: 0o600});
    const prevRole = process.env.VECTORWARP_NODE_ROLE;
    const prevId = process.env.VECTORWARP_NODE_ID;
    process.env.VECTORWARP_NODE_ROLE = 'coordinator';
    process.env.VECTORWARP_NODE_ID = 'kiosk-prov';
    const app = express();
    app.use(express.json());
    const coord = await serve(app);
    let fed;
    try {
      fed = installNodeFederation(app, regFile, {config: {network: {ports: {api: coord.port}}}});
    } finally {
      if (prevRole === undefined) delete process.env.VECTORWARP_NODE_ROLE;
      else process.env.VECTORWARP_NODE_ROLE = prevRole;
      if (prevId === undefined) delete process.env.VECTORWARP_NODE_ID;
      else process.env.VECTORWARP_NODE_ID = prevId;
    }
    t.after(() => fed?.stop?.());
    const res = await fetch(`${coord.origin}/api/federation/coherent-multisite`);
    assert.equal(res.status, 200);
    const body = await res.json();
    fed.stop();
    return body;
  };

  // (a) Pure pre_threshold peer
  const preBody = await runCoordinatorQuery({
    schema: 'vectorwarp-coherent-multisite-fusion-v1',
    available: true,
    adsb_used_by_solver: false,
    selection_stage: 'pre_threshold',
    pre_cfar_coherent_fusion: true,
    timestamp: 70000,
    distinct_transmitter_sites: 3,
    tracks: [{id: 'CM0001', state: 'COHERENT_MULTISITE_ACTIVE', selection_stage: 'pre_threshold', pre_cfar_coherent_fusion: true}],
    hypotheses: []
  });
  assert.equal(preBody.selection_stage, 'pre_threshold');
  assert.equal(preBody.pre_cfar_coherent_fusion, true);
  assert.equal(preBody.tracks[0].selection_stage, 'pre_threshold');

  // (b) Mixed peer
  const mixedBody = await runCoordinatorQuery({
    schema: 'vectorwarp-coherent-multisite-fusion-v1',
    available: true,
    adsb_used_by_solver: false,
    selection_stage: 'mixed',
    pre_cfar_coherent_fusion: true,
    timestamp: 70500,
    distinct_transmitter_sites: 3,
    tracks: [{id: 'CM0002', state: 'COHERENT_MULTISITE_ACTIVE', selection_stage: 'mixed', pre_cfar_coherent_fusion: true}],
    hypotheses: []
  });
  assert.equal(mixedBody.selection_stage, 'mixed');
  assert.equal(mixedBody.pre_cfar_coherent_fusion, true);
  assert.equal(mixedBody.tracks[0].selection_stage, 'mixed');

  // (c) Pure legacy post_cfar peer -> MUST NOT be force-stamped pre_cfar_coherent_fusion=true
  const postBody = await runCoordinatorQuery({
    schema: 'vectorwarp-coherent-multisite-fusion-v1',
    available: true,
    adsb_used_by_solver: false,
    selection_stage: 'post_cfar',
    pre_cfar_coherent_fusion: false,
    timestamp: 71000,
    distinct_transmitter_sites: 3,
    tracks: [{id: 'CM0003', state: 'COHERENT_MULTISITE_ACTIVE', selection_stage: 'post_cfar', pre_cfar_coherent_fusion: false}],
    hypotheses: []
  });
  assert.equal(postBody.selection_stage, 'post_cfar');
  assert.equal(postBody.pre_cfar_coherent_fusion, false);
  assert.equal(postBody.tracks[0].selection_stage, 'post_cfar');

  // (d) Missing pre_cfar_coherent_fusion & selection_stage -> fail-closed false / 'none'
  const missingBody = await runCoordinatorQuery({
    schema: 'vectorwarp-coherent-multisite-fusion-v1',
    available: true,
    adsb_used_by_solver: false,
    timestamp: 71500,
    distinct_transmitter_sites: 3,
    tracks: [{id: 'CM0004', state: 'COHERENT_MULTISITE_ACTIVE'}],
    hypotheses: []
  });
  assert.equal(missingBody.selection_stage, 'none');
  assert.equal(missingBody.pre_cfar_coherent_fusion, false);

  // (e) Contradictory peer claiming pre_cfar_coherent_fusion=true with selection_stage='post_cfar' -> fail-closed false
  const bogusBody = await runCoordinatorQuery({
    schema: 'vectorwarp-coherent-multisite-fusion-v1',
    available: true,
    adsb_used_by_solver: false,
    selection_stage: 'post_cfar',
    pre_cfar_coherent_fusion: true,
    timestamp: 72000,
    distinct_transmitter_sites: 3,
    tracks: [{id: 'CM0005', state: 'COHERENT_MULTISITE_ACTIVE', selection_stage: 'post_cfar'}],
    hypotheses: []
  });
  assert.equal(bogusBody.selection_stage, 'post_cfar');
  assert.equal(bogusBody.pre_cfar_coherent_fusion, false);

  // (f) No peer available fallback -> fail-closed false / 'none'
  const unavailableBody = await runCoordinatorQuery(null);
  assert.equal(unavailableBody.available, false);
  assert.equal(unavailableBody.selection_stage, 'none');
  assert.equal(unavailableBody.pre_cfar_coherent_fusion, false);

  // (g) End-to-end native jointly-gated coherent_detections-only bundle -> fuser -> coordinator proxy
  //     AND mixed (native coherent_detections + true subthreshold coherent_candidates) -> fuser -> proxy
  const {RadarSessionStore} = require('./presentation-history');
  const pNative = [14.0, 22.0, 5.5];
  const vNative = [0.16, -0.07, 0.004];
  const nativeSites = [
    {id: 'NAT-A', tx: TX_SITES.siteA, fc: 539e6},
    {id: 'NAT-B', tx: TX_SITES.siteB, fc: 551e6},
    {id: 'NAT-C', tx: TX_SITES.siteC, fc: 563e6}
  ];
  const nativeConfig = {
    location: {rx: RX},
    process: {
      data: {cpi: 0.5},
      detection: {ntrain: 12},
      multi_illuminator: {
        enabled: true,
        illuminators: nativeSites.map(s => ({
          id: s.id,
          enabled: true,
          frequency_hz: s.fc,
          output_sample_rate_hz: 6144000,
          transmitter: s.tx
        }))
      }
    }
  };
  const makeNativeSession = ({includeSubthresholdOnSite0 = false} = {}) => {
    const session = new RadarSessionStore({config: nativeConfig});
    for (let i = 0; i < nativeSites.length; ++i) {
      const s = nativeSites[i];
      const o = syntheticObservation(pNative, vNative, s.tx, s.fc);
      const isSub = includeSubthresholdOnSite0 && i === 0;
      const snrLin = isSub ? 4.5 : 60.0;
      const item = {
        excess_km: o.excess_km,
        delay_km: o.excess_km,
        range_rate_km_s: o.range_rate_km_s,
        doppler_hz: o.doppler_hz,
        snr_linear: snrLin,
        snr_db: 10 * Math.log10(snrLin),
        coherent_depth: 4,
        coherence: 0.9,
        contributing_lanes: 2,
        statistic_kind: 'independent_lomax_sum',
        lane_ids: [`${s.id}-A`, `${s.id}-B`],
        lane_training_cells: [24, 24],
        training_cells: 24
      };
      const frameObj = {
        schema: 'vectorwarp-multi-illuminator-frame-v1',
        id: s.id,
        timestamp: 73000,
        frequency_hz: s.fc,
        sample_rate_hz: 6144000,
        first_input_sample: 0,
        end_input_sample: 3072000,
        capture_sample_position_available: true,
        capture_epoch: 1,
        capture_first_input_sample: 0,
        capture_end_input_sample: 3072000,
        map: {timestamp: 73000, data_omitted: true},
        detections: {timestamp: 73000, delay: [], doppler: [], snr: []},
        tracks: {timestamp: 73000, data: []},
        searched_cells: 128
      };
      if (isSub) frameObj.coherent_candidates = [item];
      else frameObj.coherent_detections = [item];
      session.acceptIlluminator(JSON.stringify(frameObj));
    }
    return session;
  };

  // Native coherent_detections-only -> post_cfar / pre_cfar_coherent_fusion=false (fuser + coordinator proxy)
  const nativeOnlyBundle = buildCoherentCandidatesBundle({
    nodeId: 'native-radar',
    serverSessionId: 'srv-native-det',
    configRevision: 1,
    config: nativeConfig,
    illuminatorFrames: makeNativeSession({includeSubthresholdOnSite0: false})
  });
  assert.equal(nativeOnlyBundle.selection_stage, 'post_cfar');
  assert.equal(nativeOnlyBundle.channels.every(ch => ch.selection_stage === 'post_cfar'), true);
  assert.equal(nativeOnlyBundle.channels.every(ch => ch.candidates[0].selection_stage === 'post_cfar'), true);
  const nativeFuser = new CoherentMultisiteFuser({
    receiver: RX, m: 1, n: 1, birthPolicy: 'unseeded', multisitePfa: 1e-4, defaultTrainingCells: 24
  });
  const nativeSnap = nativeFuser.update([nativeOnlyBundle], 73000);
  assert.equal(nativeSnap.selection_stage, 'post_cfar');
  assert.equal(nativeSnap.pre_cfar_coherent_fusion, false);
  assert.equal(nativeSnap.hypotheses.length, 1);
  assert.equal(nativeSnap.hypotheses[0].selection_stage, 'post_cfar');
  assert.equal(nativeSnap.hypotheses[0].pre_cfar_coherent_fusion, false);
  assert.equal(nativeSnap.tracks.length, 1);
  assert.equal(nativeSnap.tracks[0].selection_stage, 'post_cfar');
  assert.equal(nativeSnap.tracks[0].pre_cfar_coherent_fusion, false);
  const nativeProxyBody = await runCoordinatorQuery(nativeSnap);
  assert.equal(nativeProxyBody.selection_stage, 'post_cfar');
  assert.equal(nativeProxyBody.pre_cfar_coherent_fusion, false);
  assert.equal(nativeProxyBody.tracks[0].selection_stage, 'post_cfar');

  // Mixed native coherent_detections + true subthreshold coherent_candidates -> mixed / pre_cfar_coherent_fusion=true (fuser + proxy)
  const mixedNativeBundle = buildCoherentCandidatesBundle({
    nodeId: 'native-radar',
    serverSessionId: 'srv-native-mixed',
    configRevision: 1,
    config: nativeConfig,
    illuminatorFrames: makeNativeSession({includeSubthresholdOnSite0: true})
  });
  assert.equal(mixedNativeBundle.selection_stage, 'mixed');
  assert.equal(mixedNativeBundle.channels[0].selection_stage, 'pre_threshold');
  assert.equal(mixedNativeBundle.channels[1].selection_stage, 'post_cfar');
  assert.equal(mixedNativeBundle.channels[2].selection_stage, 'post_cfar');
  const mixedNativeFuser = new CoherentMultisiteFuser({
    receiver: RX, m: 1, n: 1, birthPolicy: 'unseeded', multisitePfa: 1e-4, defaultTrainingCells: 24
  });
  const mixedNativeSnap = mixedNativeFuser.update([mixedNativeBundle], 73000);
  assert.equal(mixedNativeSnap.selection_stage, 'mixed');
  assert.equal(mixedNativeSnap.pre_cfar_coherent_fusion, true);
  assert.equal(mixedNativeSnap.tracks.length, 1);
  assert.equal(mixedNativeSnap.tracks[0].selection_stage, 'mixed');
  assert.equal(mixedNativeSnap.tracks[0].pre_cfar_coherent_fusion, true);
  const mixedProxyBody = await runCoordinatorQuery(mixedNativeSnap);
  assert.equal(mixedProxyBody.selection_stage, 'mixed');
  assert.equal(mixedProxyBody.pre_cfar_coherent_fusion, true);
  assert.equal(mixedProxyBody.tracks[0].selection_stage, 'mixed');
});

test('Astra Finding 2: peer restart session/revision transition recovers watermarks, clears affected temporal state, and rejects late former-session messages', async t => {
  const fuser = new CoherentMultisiteFuser({
    receiver: RX,
    m: 3,
    n: 5,
    singleChannelPfa: 1e-4,
    sitePfa: 1e-4,
    multisitePfa: 1e-4,
    defaultTrainingCells: 32
  });

  // Target 1 observed by peer-a (sites A & B) + peer-b (site C)
  const p1Base = [12.0, 18.0, 6.0];
  const v1 = [0.18, -0.06, 0.005];
  // Target 2 observed exclusively by unaffected peer-c on distinct physical Tx sites
  const txPeerC1 = {...offsetPoint(RX, -12, 24, 160), site_id: 'TX-PEER-C1'};
  const txPeerC2 = {...offsetPoint(RX, 20, -20, 190), site_id: 'TX-PEER-C2'};
  const txPeerC3 = {...offsetPoint(RX, -26, -12, 140), site_id: 'TX-PEER-C3'};
  const p2Base = [-18.0, -14.0, 7.2];
  const v2 = [-0.14, 0.09, -0.002];
  const cpiSeconds = 0.5;

  const makeBundle = ({peerId, sessionId, revision, epoch = '1', firstSample, endSample, ts, specs}) => ({
    schema: 'vectorwarp-coherent-candidates-v1',
    node_id: peerId,
    federation_peer_id: peerId,
    server_session_id: sessionId,
    config_revision: revision,
    channels: specs.map(s => {
      const obs = syntheticObservation(s.p, s.v, s.tx, s.freq);
      return makeChannel({
        sourceKey: `${peerId}:${s.ch}`,
        nodeId: peerId,
        transmitter: s.tx,
        frequencyHz: s.freq,
        cpiSeconds,
        timestamp: ts,
        epoch,
        firstSample,
        endSample,
        candidates: [{
          excess_km: obs.excess_km,
          range_rate_km_s: obs.range_rate_km_s,
          doppler_hz: obs.doppler_hz,
          snr_linear: 7.0,
          coherent_depth: 4,
          training_cells: 32,
          selection_stage: 'pre_threshold'
        }]
      });
    })
  });

  // 1. Run 3 CPIs to confirm BOTH Target 1 (peer-a + peer-b) and Target 2 (peer-c only), advancing sample counters to 3,000,000
  let preRestartRes = null;
  for (let step = 0; step < 3; step += 1) {
    const tSec = step * cpiSeconds;
    const p1 = [p1Base[0] + v1[0] * tSec, p1Base[1] + v1[1] * tSec, p1Base[2] + v1[2] * tSec];
    const p2 = [p2Base[0] + v2[0] * tSec, p2Base[1] + v2[1] * tSec, p2Base[2] + v2[2] * tSec];
    const ts = 100000 + step * 500;
    const firstSample = step * 1000000;
    const endSample = (step + 1) * 1000000;
    preRestartRes = fuser.update([
      makeBundle({
        peerId: 'peer-a', sessionId: 'sess-a-1', revision: 'rev-1', firstSample, endSample, ts,
        specs: [
          {ch: 's1', tx: TX_SITES.siteA, freq: 100e6, p: p1, v: v1},
          {ch: 's2', tx: TX_SITES.siteB, freq: 115e6, p: p1, v: v1}
        ]
      }),
      makeBundle({
        peerId: 'peer-b', sessionId: 'sess-b-1', revision: 'rev-1', firstSample, endSample, ts,
        specs: [{ch: 's3', tx: TX_SITES.siteC, freq: 130e6, p: p1, v: v1}]
      }),
      makeBundle({
        peerId: 'peer-c', sessionId: 'sess-c-1', revision: 'rev-1', firstSample, endSample, ts,
        specs: [
          {ch: 's1', tx: txPeerC1, freq: 104e6, p: p2, v: v2},
          {ch: 's2', tx: txPeerC2, freq: 119e6, p: p2, v: v2},
          {ch: 's3', tx: txPeerC3, freq: 134e6, p: p2, v: v2}
        ]
      })
    ], ts);
  }
  assert.equal(preRestartRes.tracks.length, 2);
  const track1Before = preRestartRes.tracks.find(tr => tr.local_east_km > 0);
  const track2Before = preRestartRes.tracks.find(tr => tr.local_east_km < 0);
  assert.equal(track1Before.state, 'COHERENT_MULTISITE_ACTIVE');
  assert.equal(track1Before.supporting_cpis, 3);
  assert.equal(track2Before.state, 'COHERENT_MULTISITE_ACTIVE');
  assert.equal(track2Before.supporting_cpis, 3);

  // 2. Peer-a restarts with UNCHANGED registry/node_id: new server_session_id='sess-a-2', SAME epoch='1',
  //    and sample counters RESET to [0, 1000000] (strictly below prior watermark 3,000,000!).
  const step3Sec = 3 * cpiSeconds;
  const p1At3 = [p1Base[0] + v1[0] * step3Sec, p1Base[1] + v1[1] * step3Sec, p1Base[2] + v1[2] * step3Sec];
  const p2At3 = [p2Base[0] + v2[0] * step3Sec, p2Base[1] + v2[1] * step3Sec, p2Base[2] + v2[2] * step3Sec];
  const ts3 = 101500;
  const restartRes = fuser.update([
    makeBundle({
      peerId: 'peer-a', sessionId: 'sess-a-2', revision: 'rev-1', epoch: '1',
      firstSample: 0, endSample: 1000000, ts: ts3,
      specs: [
        {ch: 's1', tx: TX_SITES.siteA, freq: 100e6, p: p1At3, v: v1},
        {ch: 's2', tx: TX_SITES.siteB, freq: 115e6, p: p1At3, v: v1}
      ]
    }),
    makeBundle({
      peerId: 'peer-b', sessionId: 'sess-b-1', revision: 'rev-1', epoch: '1',
      firstSample: 3000000, endSample: 4000000, ts: ts3,
      specs: [{ch: 's3', tx: TX_SITES.siteC, freq: 130e6, p: p1At3, v: v1}]
    }),
    makeBundle({
      peerId: 'peer-c', sessionId: 'sess-c-1', revision: 'rev-1', epoch: '1',
      firstSample: 3000000, endSample: 4000000, ts: ts3,
      specs: [
        {ch: 's1', tx: txPeerC1, freq: 104e6, p: p2At3, v: v2},
        {ch: 's2', tx: txPeerC2, freq: 119e6, p: p2At3, v: v2},
        {ch: 's3', tx: txPeerC3, freq: 134e6, p: p2At3, v: v2}
      ]
    })
  ], ts3);

  assert.equal(restartRes.rejected_channels.length, 0,
    'Restarted peer with new server_session_id and reset sample counter must NOT be suppressed');
  assert.ok(restartRes.accepted_channels.includes('peer-a:s1'));
  assert.ok(restartRes.accepted_channels.includes('peer-a:s2'));
  assert.equal(restartRes.session_transitions.length, 1);
  assert.equal(restartRes.session_transitions[0].peer_id, 'peer-a');
  assert.equal(restartRes.session_transitions[0].previous_server_session_id, 'sess-a-1');
  assert.equal(restartRes.session_transitions[0].server_session_id, 'sess-a-2');
  assert.deepEqual(restartRes.session_transitions[0].cleared_track_ids, [track1Before.id]);

  // Target 1 must be a freshly born CANDIDATE (not inheriting pre-restart confirmed track1Before!)
  const track1After = restartRes.tracks.find(tr => tr.local_east_km > 0);
  assert.ok(track1After, 'Restarted peer must form a fresh candidate track on its first new CPI');
  assert.notEqual(track1After.id, track1Before.id, 'Pre-restart temporal track must be cleared, not inherited');
  assert.equal(track1After.state, 'COHERENT_MULTISITE_CANDIDATE');
  assert.equal(track1After.supporting_cpis, 1);

  // Target 2 (unaffected peer-c) must survive intact without losing confirmation!
  const track2After = restartRes.tracks.find(tr => tr.local_east_km < 0);
  assert.ok(track2After);
  assert.equal(track2After.id, track2Before.id, 'Unaffected peer track must survive peer-a restart');
  assert.equal(track2After.state, 'COHERENT_MULTISITE_ACTIVE');
  assert.equal(track2After.supporting_cpis, 4);

  // 3. Late/replayed message from retired former session 'sess-a-1' (even with huge end_sample=9,000,000)
  //    MUST be rejected and cannot revert watermarks or inject stale evidence!
  const lateRes = fuser.update([
    makeBundle({
      peerId: 'peer-a', sessionId: 'sess-a-1', revision: 'rev-1', epoch: '1',
      firstSample: 8000000, endSample: 9000000, ts: ts3 + 250,
      specs: [
        {ch: 's1', tx: TX_SITES.siteA, freq: 100e6, p: p1At3, v: v1},
        {ch: 's2', tx: TX_SITES.siteB, freq: 115e6, p: p1At3, v: v1}
      ]
    })
  ], ts3 + 250);
  assert.equal(lateRes.accepted_channels.length, 0);
  assert.equal(lateRes.rejected_channels.length, 2);
  assert.equal(lateRes.rejected_channels.every(r => r.reason === 'retired-server-session'), true);

  // 4. Subsequent advancing frame on 'sess-a-2' continues smoothly after rejected late 'sess-a-1' message
  const step4Sec = 4 * cpiSeconds;
  const p1At4 = [p1Base[0] + v1[0] * step4Sec, p1Base[1] + v1[1] * step4Sec, p1Base[2] + v1[2] * step4Sec];
  const ts4 = 102000;
  const nextSess2 = fuser.update([
    makeBundle({
      peerId: 'peer-a', sessionId: 'sess-a-2', revision: 'rev-1', epoch: '1',
      firstSample: 1000000, endSample: 2000000, ts: ts4,
      specs: [
        {ch: 's1', tx: TX_SITES.siteA, freq: 100e6, p: p1At4, v: v1},
        {ch: 's2', tx: TX_SITES.siteB, freq: 115e6, p: p1At4, v: v1}
      ]
    }),
    makeBundle({
      peerId: 'peer-b', sessionId: 'sess-b-1', revision: 'rev-1', epoch: '1',
      firstSample: 4000000, endSample: 5000000, ts: ts4,
      specs: [{ch: 's3', tx: TX_SITES.siteC, freq: 130e6, p: p1At4, v: v1}]
    })
  ], ts4);
  assert.equal(nextSess2.rejected_channels.length, 0);
  const track1Adv = nextSess2.tracks.find(tr => tr.id === track1After.id);
  assert.equal(track1Adv.supporting_cpis, 2);

  // 5. Valid config_revision transition ('rev-1' -> 'rev-2') within 'sess-a-2' resetting samples to [0, 1000000]
  //    clears affected track and retires old revision!
  const step5Sec = 5 * cpiSeconds;
  const p1At5 = [p1Base[0] + v1[0] * step5Sec, p1Base[1] + v1[1] * step5Sec, p1Base[2] + v1[2] * step5Sec];
  const ts5 = 102500;
  const revTransitionRes = fuser.update([
    makeBundle({
      peerId: 'peer-a', sessionId: 'sess-a-2', revision: 'rev-2', epoch: '1',
      firstSample: 0, endSample: 1000000, ts: ts5,
      specs: [
        {ch: 's1', tx: TX_SITES.siteA, freq: 100e6, p: p1At5, v: v1},
        {ch: 's2', tx: TX_SITES.siteB, freq: 115e6, p: p1At5, v: v1}
      ]
    }),
    makeBundle({
      peerId: 'peer-b', sessionId: 'sess-b-1', revision: 'rev-1', epoch: '1',
      firstSample: 5000000, endSample: 6000000, ts: ts5,
      specs: [{ch: 's3', tx: TX_SITES.siteC, freq: 130e6, p: p1At5, v: v1}]
    })
  ], ts5);
  assert.equal(revTransitionRes.rejected_channels.length, 0);
  assert.equal(revTransitionRes.session_transitions.length, 1);
  assert.equal(revTransitionRes.session_transitions[0].previous_config_revision, 'rev-1');
  assert.equal(revTransitionRes.session_transitions[0].config_revision, 'rev-2');
  assert.deepEqual(revTransitionRes.session_transitions[0].cleared_track_ids, [track1After.id]);
  const track1PostRev = revTransitionRes.tracks.find(tr => tr.local_east_km > 0);
  assert.notEqual(track1PostRev.id, track1After.id);
  assert.equal(track1PostRev.supporting_cpis, 1);

  // Late message from retired revision 'rev-1' under 'sess-a-2' must be rejected!
  const lateRevRes = fuser.update([
    makeBundle({
      peerId: 'peer-a', sessionId: 'sess-a-2', revision: 'rev-1', epoch: '1',
      firstSample: 2000000, endSample: 3000000, ts: ts5 + 200,
      specs: [{ch: 's1', tx: TX_SITES.siteA, freq: 100e6, p: p1At5, v: v1}]
    })
  ], ts5 + 200);
  assert.equal(lateRevRes.accepted_channels.length, 0);
  assert.equal(lateRevRes.rejected_channels[0].reason, 'retired-session-or-config-revision');

  // 6. End-to-end federation HTTP poll with UNCHANGED registry: peer restarts (new server_session_id,
  //    sample counter resets to 0) and later replays a stale former-session packet once.
  const serve = async handler => {
    const server = http.createServer(handler);
    await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
    t.after(() => new Promise(resolve => { server.closeAllConnections(); server.close(resolve); }));
    return {server, port: server.address().port, origin: `http://127.0.0.1:${server.address().port}`};
  };
  const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
  const waitFor = async (predicate, timeoutMs = 3000, stepMs = 20) => {
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      const value = await predicate();
      if (value) return value;
      await sleep(stepMs);
    }
    throw new Error(`Timed out after ${timeoutMs}ms waiting for condition`);
  };

  let peerPhase = 'sess-1';
  let peerSampleStep = 0;
  let replayOldOnce = false;
  let tsCounter = 200000;
  const restartablePeer = await serve((req, res) => {
    const pathname = new URL(req.url, 'http://localhost').pathname;
    res.setHeader('X-VectorWarp-Node-Id', 'peer-restart');
    res.setHeader('Content-Type', 'application/json');
    if (pathname === '/api/radar/coherent-candidates') {
      tsCounter += 500;
      const pNow = [p1Base[0] + v1[0] * (peerSampleStep * 0.5), p1Base[1] + v1[1] * (peerSampleStep * 0.5), p1Base[2]];
      if (replayOldOnce) {
        replayOldOnce = false;
        return res.end(JSON.stringify(makeBundle({
          peerId: 'peer-restart', sessionId: 'live-sess-1', revision: 'r1',
          firstSample: 50000000, endSample: 51000000, ts: tsCounter,
          specs: [
            {ch: 's1', tx: TX_SITES.siteA, freq: 100e6, p: pNow, v: v1},
            {ch: 's2', tx: TX_SITES.siteB, freq: 115e6, p: pNow, v: v1},
            {ch: 's3', tx: TX_SITES.siteC, freq: 130e6, p: pNow, v: v1}
          ]
        })));
      }
      const step = peerSampleStep++;
      return res.end(JSON.stringify(makeBundle({
        peerId: 'peer-restart',
        sessionId: peerPhase === 'sess-1' ? 'live-sess-1' : 'live-sess-2',
        revision: 'r1',
        firstSample: step * 1000000,
        endSample: (step + 1) * 1000000,
        ts: tsCounter,
        specs: [
          {ch: 's1', tx: TX_SITES.siteA, freq: 100e6, p: pNow, v: v1},
          {ch: 's2', tx: TX_SITES.siteB, freq: 115e6, p: pNow, v: v1},
          {ch: 's3', tx: TX_SITES.siteC, freq: 130e6, p: pNow, v: v1}
        ]
      })));
    }
    res.end('{}');
  });

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-peer-restart-'));
  t.after(() => fs.rmSync(tmpDir, {recursive: true, force: true}));
  const regFile = path.join(tmpDir, 'nodes.json');
  fs.writeFileSync(regFile, JSON.stringify({
    nodes: [{
      id: 'peer-restart', label: 'Restartable Peer', expectedIdentity: 'peer-restart',
      url: restartablePeer.origin, role: 'radar'
    }]
  }), {mode: 0o600});

  const prevRole = process.env.VECTORWARP_NODE_ROLE;
  const prevId = process.env.VECTORWARP_NODE_ID;
  process.env.VECTORWARP_NODE_ROLE = 'radar';
  process.env.VECTORWARP_NODE_ID = 'local-restart-host';
  const app = express();
  app.use(express.json());
  const localServer = await serve(app);
  let fed;
  try {
    fed = installNodeFederation(app, regFile, {
      config: {location: {rx: RX, tx: TX_SITES.siteA}, process: {data: {cpi: 0.25}}, network: {ports: {api: localServer.port}}}
    });
  } finally {
    if (prevRole === undefined) delete process.env.VECTORWARP_NODE_ROLE;
    else process.env.VECTORWARP_NODE_ROLE = prevRole;
    if (prevId === undefined) delete process.env.VECTORWARP_NODE_ID;
    else process.env.VECTORWARP_NODE_ID = prevId;
  }
  t.after(() => fed?.stop?.());
  app.get('/api/radar/coherent-candidates', (_req, res) =>
    res.json({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'local-restart-host', channels: []}));

  // Wait for sess-1 track to establish
  const snap1 = await waitFor(() => {
    const s = fed.coherentMultisiteSnapshot();
    return s?.available === true && s.tracks.length === 1 && s.tracks[0].supporting_cpis >= 2 ? s : null;
  }, 3000);
  const oldTrackId = snap1.tracks[0].id;

  // Simulate peer restart with UNCHANGED registry: switch to live-sess-2 and reset sample counter to 0!
  peerPhase = 'sess-2';
  peerSampleStep = 0;
  const snap2 = await waitFor(() => {
    const s = fed.coherentMultisiteSnapshot();
    return s?.available === true && s.tracks.length === 1 && s.tracks[0].id !== oldTrackId ? s : null;
  }, 3000);
  assert.notEqual(snap2.tracks[0].id, oldTrackId, 'Restarted peer over unchanged registry must clear old track and birth fresh track');

  // Inject one late former-session response, then ensure sess-2 continues advancing cleanly
  const tsBeforeLate = snap2.timestamp;
  replayOldOnce = true;
  const snap3 = await waitFor(() => {
    const s = fed.coherentMultisiteSnapshot();
    return s?.timestamp > tsBeforeLate && s.tracks.length === 1 && s.tracks[0].id === snap2.tracks[0].id &&
      s.tracks[0].supporting_cpis > snap2.tracks[0].supporting_cpis ? s : null;
  }, 3000);
  assert.equal(snap3.tracks[0].id, snap2.tracks[0].id);
  fed.stop();
});

test('Astra Finding 3: federation destroys partly streamed non-200 & unsupported-encoding responses, keeps pooled sockets available for legacy polls, and stops cleanly', async t => {
  const activeErrorTimers = new Set();
  const activeErrorSockets = new Set();
  const serve = async handler => {
    const server = http.createServer(handler);
    await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
    t.after(async () => {
      for (const timer of activeErrorTimers) clearInterval(timer);
      server.closeAllConnections();
      await new Promise(resolve => server.close(resolve));
    });
    return {server, port: server.address().port, origin: `http://127.0.0.1:${server.address().port}`};
  };
  const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
  const waitFor = async (predicate, timeoutMs = 4000, stepMs = 20) => {
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      const value = await predicate();
      if (value) return value;
      await sleep(stepMs);
    }
    throw new Error(`Timed out after ${timeoutMs}ms waiting for condition`);
  };

  const sharedConfig = {
    capture: {fc: 100e6, fs: 2e6},
    location: {rx: RX, tx: TX_SITES.siteA},
    process: {data: {cpi: 0.25}, detection: {ntrain: 16}}
  };
  let obsPolls = 0;
  let detectionPolls = 0;
  let errorStreamCount = 0;

  // Same peer host:port serves healthy legacy polls (/api/runtime/config, /api/radar/observations, /api/detection)
  // AND alternates partly-streamed slowly-infinite 503 and unsupported Content-Encoding on /api/radar/coherent-candidates.
  const mixedFaultPeer = await serve((req, res) => {
    const pathname = new URL(req.url, 'http://localhost').pathname;
    if (pathname === '/api/radar/coherent-candidates') {
      errorStreamCount += 1;
      const sock = req.socket;
      activeErrorSockets.add(sock);
      if (errorStreamCount % 2 === 1) {
        res.writeHead(503, {'Content-Type': 'text/plain', 'Transfer-Encoding': 'chunked', 'X-VectorWarp-Node-Id': 'faulty-peer'});
      } else {
        res.writeHead(200, {'Content-Type': 'application/json', 'Content-Encoding': 'br', 'Transfer-Encoding': 'chunked', 'X-VectorWarp-Node-Id': 'faulty-peer'});
      }
      res.write('partial-error-body\n');
      const timer = setInterval(() => {
        if (!res.destroyed && !res.writableEnded) res.write('drip\n');
      }, 30);
      timer.unref();
      activeErrorTimers.add(timer);
      const cleanup = () => {
        clearInterval(timer);
        activeErrorTimers.delete(timer);
        activeErrorSockets.delete(sock);
      };
      res.once('close', cleanup);
      sock.once('close', cleanup);
      return;
    }
    res.setHeader('X-VectorWarp-Node-Id', 'faulty-peer');
    res.setHeader('Content-Type', 'application/json');
    if (pathname === '/api/runtime/config') return res.end(JSON.stringify(sharedConfig));
    if (pathname === '/api/radar/observations') {
      obsPolls += 1;
      return res.end(JSON.stringify({
        schema: 'vectorwarp-radar-observation-bundle-v1',
        node_id: 'faulty-peer', server_session_id: 's1', config_revision: 'r1',
        generated_at: Date.now(), channels: []
      }));
    }
    if (pathname === '/api/detection') {
      detectionPolls += 1;
      return res.end(JSON.stringify({timestamp: Date.now(), delay: [], doppler: [], snr: []}));
    }
    res.end('{}');
  });

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-slow503-'));
  t.after(() => fs.rmSync(tmpDir, {recursive: true, force: true}));
  const regFile = path.join(tmpDir, 'nodes.json');
  fs.writeFileSync(regFile, JSON.stringify({
    nodes: [{
      id: 'faulty-peer', label: 'Faulty Coherent Peer', expectedIdentity: 'faulty-peer',
      url: mixedFaultPeer.origin, role: 'radar'
    }]
  }), {mode: 0o600});

  const prevRole = process.env.VECTORWARP_NODE_ROLE;
  const prevId = process.env.VECTORWARP_NODE_ID;
  process.env.VECTORWARP_NODE_ROLE = 'radar';
  process.env.VECTORWARP_NODE_ID = 'local-pool-host';
  const app = express();
  app.use(express.json());
  const localServer = await serve(app);
  let fed;
  try {
    fed = installNodeFederation(app, regFile, {
      config: {...sharedConfig, network: {ports: {api: localServer.port}}}
    });
  } finally {
    if (prevRole === undefined) delete process.env.VECTORWARP_NODE_ROLE;
    else process.env.VECTORWARP_NODE_ROLE = prevRole;
    if (prevId === undefined) delete process.env.VECTORWARP_NODE_ID;
    else process.env.VECTORWARP_NODE_ID = prevId;
  }
  t.after(() => fed?.stop?.());
  app.get('/api/radar/observations', (_req, res) => res.json({
    schema: 'vectorwarp-radar-observation-bundle-v1',
    node_id: 'local-pool-host', server_session_id: 'ls1', config_revision: 'r1',
    generated_at: Date.now(), channels: []
  }));
  app.get('/api/detection', (_req, res) => res.json({timestamp: Date.now(), delay: [], doppler: [], snr: []}));
  app.get('/api/radar/coherent-candidates', (_req, res) =>
    res.json({schema: 'vectorwarp-coherent-candidates-v1', node_id: 'local-pool-host', channels: []}));

  // Also hammer the same peer origin directly with 18 partly-streamed error responses (> maxSockets=16)
  // while federation polling is active, to guarantee pooled sockets cannot be starved.
  const {probeJson} = require('./node-federation');
  for (let i = 0; i < 18; i += 1) {
    await assert.rejects(
      probeJson(mixedFaultPeer.origin, '/api/radar/coherent-candidates', 1500),
      /HTTP 503|unsupported Content-Encoding/
    );
  }

  // Legacy cooperative/observation polls on the same peer host:port must continue succeeding promptly!
  await waitFor(() => errorStreamCount >= 20 && obsPolls >= 2 && detectionPolls >= 2, 4000);
  assert.ok(obsPolls >= 2, 'Legacy observation polls must not be starved by slowly infinite error responses');
  assert.ok(detectionPolls >= 2, 'Legacy detection polls must not be starved by slowly infinite error responses');

  // Stop federation and verify zero slowly-infinite error sockets remain open!
  fed.stop();
  const drained = await waitFor(() => activeErrorSockets.size === 0, 1500);
  assert.equal(drained, true,
    `No slowly infinite error sockets may remain pinned after stop() (remaining: ${activeErrorSockets.size})`);
});
