'use strict';
const assert = require('assert');
const profiles = require('../html/js/config_profiles');
const geometry = require('../html/js/kraken_geometry');
const {validateConfig, getDeviceProfiles} = require('./config-manager');
const {processingControlCapabilities} = require('../html/js/config_ui');

const {configurationForReceiver, setupDefaults} = require('./config-store');
const source = configurationForReceiver('Kraken');
const clone = value => JSON.parse(JSON.stringify(value));
const displayChange = clone(source);
displayChange.display.max_hold_decay_db_per_second = .001;
assert.equal(profiles.displayOnlyChange(source, displayChange), true);
assert.equal(profiles.displayOnlyChange(source, JSON.parse(profiles.serializeConfig(displayChange))), true,
  'Configuration key order cannot change display-only save classification');
assert.equal(profiles.displayOnlyChange(source, clone(source)), false);
displayChange.process.data.cpi += .1;
assert.equal(profiles.displayOnlyChange(source, displayChange), false, 'Mixed radar edits require their normal apply path');
const configured = () => {
  const config = clone(source);
  config.capture.device.channel_count = 5;
  geometry.applyPreset(config, 'pentagon5');
  config.capture.device.array_geometry.x_axis_bearing_deg_true = 0;
  Object.assign(config.capture.device.array_geometry, {
    mapping_confirmed:true, geometry_confirmed:true, orientation_confirmed:true});
  config.process.performance = {...config.process.performance, acceleration: 'gpu-resident'};
  config.process.tracker.gpu_capacity = 64;
  config.process.tracker.initiate.stationary_clutter = {enable: true, persistence_cpis: 12, max_doppler_hz: 0};
  return config;
};
const qualifyTemporalFixture = config => {
  assert.ok(profiles.temporalConfirmationErrors(config).length,
    'selecting a deep preset must not silently widen confirmation');
  const depth = config.process.detection.track_before_detect.max_cpis ?? 8;
  config.process.tracker.initiate.N = 1 + depth * (config.process.tracker.initiate.M - 1);
  config.process.tracker.delete = Math.max(config.process.tracker.delete, depth - 1);
};

for (const profile of Object.keys(profiles.trackingProfiles)) {
  const policies = ['cpu', 'gpu', 'auto', 'gpu-resident'].map(acceleration => {
    const config = configurationForReceiver('Usrp');
    config.process.performance.acceleration = acceleration;
    profiles.applyTrackingProfile(config, profile);
    return {initiate: config.process.tracker.initiate, delete: config.process.tracker.delete,
      pfa: config.process.detection.pfa, minDoppler: config.process.detection.minDoppler};
  });
  for (const policy of policies) assert.deepEqual(policy, policies[0],
    `${profile} must select one tracker/detector policy across every backend`);
  if (profile === 'conservative') assert.equal(policies[0].initiate.acceleration_model, 'hypothesis_bank');
}

for (const type of ['Kraken', 'Usrp', 'RspDuo', 'HackRF'])
  for (const acceleration of ['cpu', 'gpu', 'auto', 'gpu-resident'])
    for (const depth of [4, 8]) {
      const config = configurationForReceiver(type);
      if (type === 'HackRF') config.capture.device.serial = ['0001', '0002'];
      config.process.performance.acceleration = acceleration;
      profiles.applyWeakTargetMode(config, depth === 4 ? 'four' : 'eight');
      Object.assign(config.process.tracker.initiate, {M: 4, N: 1 + depth * 3});
      config.process.tracker.delete = depth - 1;
      assert.equal(config.process.tracker.initiate.min_snr_db, 5,
        `${type} ${acceleration} depth-${depth} balanced temporal birth threshold`);
      const backend = {stages: {resident: {selectable: acceleration === 'gpu-resident'}}};
      const check = expected => {
        const available = processingControlCapabilities(config, backend);
        const admission = validateConfig(config);
        assert.equal(admission.valid, expected, admission.errors.join('; '));
      };
      check(true);
      config.process.tracker.initiate.N--;
      check(false);
      config.process.tracker.initiate.N++;
      config.process.tracker.delete--;
      check(false);
    }

for (const filename of ['config.yml', 'HackRF', 'Kraken',
  'RspDuo', 'Usrp']) {
  const shipped = filename === 'config.yml' ? setupDefaults() : configurationForReceiver(filename);
  assert.equal(shipped.process.tracker.profile, 'balanced', `${filename} tracker profile`);
  assert.deepEqual([shipped.process.tracker.initiate.M, shipped.process.tracker.initiate.N],
    [3, 6], `${filename} balanced confirmation`);
  assert.equal(shipped.process.tracker.initiate.min_snr_db, 5,
    `${filename} balanced tracker birth threshold`);
}

{
  const config = configured();
  profiles.applyGainMode(config, 'automatic');
  assert.equal(config.capture.device.heimdall.gain_control, 'measured_per_channel');
  profiles.applyGainMode(config, 'manual');
  assert.equal(config.capture.device.heimdall.gain_control, 'fixed');
}
{
  const config = configured();
  profiles.applyClutterMode(config, 'automatic');
  assert.deepEqual([config.process.clutter.enable, config.process.clutter.followAmbiguity], [true, true]);
  // Transitioning Automatic -> Custom must preserve inclusive ambiguity.delayMax (+1 exclusive endpoint).
  config.process.clutter.delayMax = config.process.ambiguity.delayMax;
  profiles.applyClutterRangeMode(config, 'custom');
  assert.equal(config.process.clutter.followAmbiguity, false);
  assert.deepEqual([config.process.clutter.delayMin, config.process.clutter.delayMax],
    [config.process.ambiguity.delayMin, config.process.ambiguity.delayMax + 1]);
  profiles.applyClutterMode(config, 'off'); assert.equal(config.process.clutter.enable, false);
  profiles.applyClutterMode(config, 'custom');
  assert.deepEqual([config.process.clutter.enable, config.process.clutter.followAmbiguity], [true, false]);
  config.process.clutter.delayMin = config.process.ambiguity.delayMin;
  config.process.clutter.delayMax = config.process.ambiguity.delayMax;
  assert.equal(profiles.clutterMode(config), 'custom', 'legacy half-open bounds remain explicit custom intent');
  assert.deepEqual([config.process.clutter.delayMin, config.process.clutter.delayMax],
    [config.process.ambiguity.delayMin, config.process.ambiguity.delayMax]);
  // Explicit Off / ECA / Sliding ECA algorithm selector.
  profiles.applyClutterAlgorithm(config, 'sliding_eca');
  assert.equal(profiles.clutterAlgorithm(config), 'sliding_eca');
  assert.equal(config.process.clutter.enable, true);
  assert.equal(config.process.clutter.sliding_eca.enable, true);
  profiles.applyClutterAlgorithm(config, 'eca');
  assert.equal(profiles.clutterAlgorithm(config), 'eca');
  assert.equal(config.process.clutter.enable, true);
  assert.equal(config.process.clutter.sliding_eca.enable, false);
  profiles.applyClutterAlgorithm(config, 'off');
  assert.equal(profiles.clutterAlgorithm(config), 'off');
  assert.equal(config.process.clutter.enable, false);
  assert.equal(config.process.clutter.sliding_eca.enable, false);
}
{
  const config = configured();
  config.process.detection.track_before_detect.enable = true;
  config.process.surveillance_fusion.mode = 'coherent_beam_bank';
  profiles.applyTrackingProfile(config, 'balanced');
  assert.deepEqual({profile: config.process.tracker.profile,
    pfa: config.process.detection.pfa, minDoppler: config.process.detection.minDoppler,
    M: config.process.tracker.initiate.M, N: config.process.tracker.initiate.N,
    minSnrDb: config.process.tracker.initiate.min_snr_db,
    deleteAfter: config.process.tracker.delete,
    acceleration: config.process.tracker.initiate.acceleration_model,
    tbd: config.process.detection.track_before_detect.enable},
  {profile: 'balanced', pfa: .00001, minDoppler: 15, M: 3, N: 6,
    minSnrDb: 5, deleteAfter: 10, acceleration: 'adaptive_gate', tbd: true});
  qualifyTemporalFixture(config);
  assert.equal(validateConfig(config).valid, true, validateConfig(config).errors.join('; '));
  profiles.applyTrackingProfile(config, 'permissive');
  assert.deepEqual([config.process.detection.pfa, config.process.detection.minDoppler,
    config.process.tracker.initiate.M, config.process.tracker.initiate.N,
    config.process.tracker.initiate.min_snr_db, config.process.tracker.delete],
  [.0001, 5, 2, 5, 4, 5]);
  profiles.applyTrackingProfile(config, 'conservative');
  assert.deepEqual([config.process.detection.pfa, config.process.detection.minDoppler,
    config.process.tracker.initiate.M, config.process.tracker.initiate.N,
    config.process.tracker.initiate.min_snr_db, config.process.tracker.delete],
  [.000001, 20, 4, 8, 7, 3]);
  qualifyTemporalFixture(config);
  assert.equal(validateConfig(config).valid, true, validateConfig(config).errors.join('; '));
}
{
  const config = configured();
  profiles.applyDetectionSensitivity(config, 'sensitive');
  assert.equal(config.process.detection.pfa, .0001);
  assert.equal(profiles.detectionSensitivity(config), 'sensitive');
  profiles.applyDetectionSensitivity(config, 'research');
  assert.equal(config.process.detection.pfa, .005);
  assert.equal(profiles.detectionSensitivity(config), 'research');
  profiles.applyWeakTargetMode(config, 'four');
  assert.equal(config.process.detection.track_before_detect.enable, true);
  assert.equal(config.process.detection.track_before_detect.max_cpis, 4);
  assert.equal(config.process.performance.acceleration, 'gpu-resident');
  assert.equal(config.process.surveillance_fusion.mode, source.process.surveillance_fusion.mode,
    'Power recovery preserves the selected fusion contract');
  qualifyTemporalFixture(config);
  assert.equal(validateConfig(config).valid, true, validateConfig(config).errors.join('; '));
}
{
  const config = configured();
  profiles.applyWeakTargetMode(config, 'eight');
  qualifyTemporalFixture(config);
  config.process.bearing.enable = true;
  config.process.bearing.method = 'coherent_beam_bank';
  config.process.bearing.scan_beams = 48;
  config.process.surveillance_fusion.mode = 'noise_whitened_beam_bank';
  config.process.tracker.initiate.acceleration_model = 'adaptive_gate';
  profiles.applyProcessingMode(config, 'cpu');
  assert.equal(config.process.performance.acceleration, 'cpu');
  assert.deepEqual({integration: config.process.detection.integration_cpis,
    motion: config.process.detection.integration_motion_bins,
    tbd: config.process.detection.track_before_detect.enable,
    bearing: config.process.bearing.enable,
    stationary: config.process.tracker.initiate.stationary_clutter.enable,
    acceleration: config.process.tracker.initiate.acceleration_model,
    fusion: config.process.surveillance_fusion.mode},
  {integration: 2, motion: 0, tbd: true, bearing: true,
    stationary: true, acceleration: 'adaptive_gate',
    fusion: 'noise_whitened_beam_bank'});
  assert.equal(validateConfig(config).valid, false, 'CPU cannot silently substitute the configured bearing/fusion statistic');
}

{
  const config = configured();
  profiles.applyWeakTargetMode(config, 'eight');
  qualifyTemporalFixture(config);
  config.process.tracker.beam_tolerance = 1;
  const temporal = JSON.parse(JSON.stringify(config.process.detection));
  profiles.applyProcessingMode(config, 'cpu');
  assert.equal(config.process.performance.acceleration, 'cpu');
  assert.equal(config.process.tracker.beam_tolerance, 1,
    'CPU transition preserves the explicit association gate');
  assert.deepEqual(config.process.detection, temporal,
    'Changing acceleration backend preserves the complete temporal detector');
  assert.equal(validateConfig(config).valid, false, 'unsupported beam gate must be refused');
}

{
  const config=configured();
  config.process.multi_illuminator.enabled=true;
  config.process.bearing.enable=true;
  config.process.detection.integration_cpis=2;
  config.process.detection.track_before_detect.enable=false;
  profiles.applyProcessingMode(config,'automatic');
  assert.equal(config.process.performance.acceleration,'gpu-resident',
    'Coherent lane bearing retains the resident requirement; multi-lane mode is not a blanket exception');
}

// Semantic ownership: compare complete drafts outside each action's declared
// intent. New unrelated fields automatically enter this regression contract.
function without(config, paths) {
  const result = clone(config);
  for (const path of paths) {
    const keys = path.split('.'), leaf = keys.pop();
    const parent = keys.reduce((value, key) => value?.[key], result);
    if (parent) delete parent[leaf];
  }
  return result;
}
const protectedIntent = configured();
protectedIntent.process.bearing.enable = true;
protectedIntent.process.bearing.manifold_file = '/calibration/explicit.json';
protectedIntent.process.surveillance_fusion.mode = 'noise_whitened_beam_bank';
protectedIntent.process.surveillance_fusion.manifold_file = '/calibration/detection.json';
protectedIntent.process.tracker.beam_tolerance = 1;
protectedIntent.process.detection.track_before_detect.fractional_delay = true;
for (const mode of ['cpu', 'automatic']) {
  const config = clone(protectedIntent), declared = ['process.performance.acceleration'];
  profiles.applyProcessingMode(config, mode);
  assert.deepEqual(without(config, declared), without(protectedIntent, declared),
    `${mode}: backend selection has execution intent only`);
}
for (const mode of ['off', 'two', 'two_motion', 'four', 'eight']) {
  const config = clone(protectedIntent), declared = ['process.detection.integration_cpis',
    'process.detection.integration_motion_bins', 'process.detection.track_before_detect.enable',
    'process.detection.track_before_detect.max_cpis', 'process.detection.track_before_detect.fractional_delay'];
  profiles.applyWeakTargetMode(config, mode);
  assert.deepEqual(without(config, declared), without(protectedIntent, declared),
    `${mode}: temporal intent cannot alter geometry, calibration, fusion, tracker or backend`);
}
for (const profile of getDeviceProfiles()) {
  const config = clone(protectedIntent);
  profiles.applyReceiverProfile(config, profile);
  assert.deepEqual(config.process, protectedIntent.process,
    `${profile.type}: physical receiver facts cannot rewrite radar math`);
}
{
  const krakenProfile = getDeviceProfiles().find(profile => profile.type === 'Kraken');
  const coherent = clone(protectedIntent);
  coherent.process.surveillance_fusion = {mode: 'noise_whitened_beam_bank'};
  profiles.applyReceiverProfile(coherent, krakenProfile, true);
  assert.equal(coherent.process.surveillance_fusion.mode, 'noise_whitened_beam_bank',
    'Re-applying Kraken profile preserves existing coherent beam-bank fusion mode');
  assert.equal(coherent.process.surveillance_fusion.beams, 12,
    'Missing Kraken fusion defaults are still populated');
}
for (const preset of ['pentagon5', 'square4']) {
  const config = clone(protectedIntent);
  geometry.applyPreset(config, preset);
  assert.deepEqual(without(config.process, ['reference_synthesis']),
    without(protectedIntent.process, ['reference_synthesis']),
    `${preset}: physical geometry cannot disable a configured algorithm`);
}

// Disabled-feature dependent cleanup and applyWeakTargetMode phase_coherent/dyadic cleanup.
{
  const detDisabled = configured();
  Object.assign(detDisabled.process.detection, {enable: false});
  Object.assign(detDisabled.process.detection.track_before_detect, {
    enable: true, max_cpis: 8, fractional_delay: true, phase_coherent: true, dyadic_expiry_observation: true
  });
  Object.assign(detDisabled.process.tracker, {enable: true});
  detDisabled.process.tracker.initiate.doppler_ridge_clutter = {enable: true};
  detDisabled.process.bearing.enable = true;
  detDisabled.process.bearing.manifold_recorder = {enabled: 'on'};
  detDisabled.process.evidence = {causal_funnel: {enabled: true}};
  profiles.cleanupDisabledFeatureDependents(detDisabled.process);
  assert.equal(detDisabled.process.tracker.enable, false);
  assert.equal(detDisabled.process.bearing.manifold_recorder.enabled, 'off');
  assert.equal(detDisabled.process.detection.track_before_detect.enable, false,
    'Disabling detection clears track_before_detect.enable so candidate passes validateConfig');
  assert.equal(detDisabled.process.tracker.initiate.stationary_clutter.enable, false);
  assert.equal(detDisabled.process.tracker.initiate.doppler_ridge_clutter.enable, false);
  assert.equal(detDisabled.process.bearing.enable, false);
  assert.equal(detDisabled.process.evidence.causal_funnel.enabled, false);
  assert.equal(detDisabled.process.detection.track_before_detect.phase_coherent, false);
  assert.equal(detDisabled.process.detection.track_before_detect.dyadic_expiry_observation, false);

  const detWithSub = configured();
  detWithSub.process.detection.enable = false;
  Object.assign(detWithSub.process.detection.track_before_detect, {enable: true, fractional_delay: true});
  profiles.cleanupDisabledFeatureDependents(detWithSub.process);
  assert.equal(detWithSub.process.detection.track_before_detect.enable, false);
  assert.equal(detWithSub.process.detection.track_before_detect.fractional_delay, false);

  const replayTbd = configured();
  replayTbd.process.tracker.enable = false;
  Object.assign(replayTbd.process.detection.track_before_detect, {
    enable: true, max_cpis: 8, phase_coherent: true, dyadic_expiry_observation: true
  });
  profiles.cleanupDisabledFeatureDependents(replayTbd.process, {replay: true});
  assert.equal(replayTbd.process.detection.track_before_detect.phase_coherent, true,
    'Replay keeps phase_coherent when TBD remains enabled');
  assert.equal(replayTbd.process.detection.track_before_detect.dyadic_expiry_observation, false);

  const maxCpis4 = configured();
  Object.assign(maxCpis4.process.detection.track_before_detect, {
    enable: true, max_cpis: 4, phase_coherent: true, dyadic_expiry_observation: true,
    phase_coherent_policy: 'coherent_causal_measured_prior_hybrid_research_v2'
  });
  maxCpis4.process.bearing.enable = true;
  profiles.cleanupDisabledFeatureDependents(maxCpis4.process);
  assert.equal(maxCpis4.process.detection.track_before_detect.dyadic_expiry_observation, false);
  assert.equal(maxCpis4.process.bearing.enable, true, '4-CPI TBD keeps bearing enabled');

  const policyMismatch = configured();
  Object.assign(policyMismatch.process.detection.track_before_detect, {
    enable: true, max_cpis: 8, phase_coherent: true, dyadic_expiry_observation: true,
    phase_coherent_policy: 'other_policy'
  });
  profiles.cleanupDisabledFeatureDependents(policyMismatch.process);
  assert.equal(policyMismatch.process.detection.track_before_detect.dyadic_expiry_observation, false);

  const residentRidge = configured();
  Object.assign(residentRidge.process.detection.track_before_detect, {enable: true, max_cpis: 8});
  residentRidge.process.surveillance_fusion.mode = 'noise_whitened_beam_bank';
  residentRidge.process.tracker.initiate.doppler_ridge_clutter = {enable: true};
  profiles.cleanupDisabledFeatureDependents(residentRidge.process, {replay: true});
  assert.equal(residentRidge.process.tracker.initiate.doppler_ridge_clutter.enable, false,
    'Replay canonical-resident clears doppler_ridge_clutter');

  const liveNonCanonicalRidge = configured();
  Object.assign(liveNonCanonicalRidge.process.detection.track_before_detect, {enable: true, max_cpis: 8});
  liveNonCanonicalRidge.process.surveillance_fusion.mode = 'coherent_beam_bank';
  liveNonCanonicalRidge.process.bearing.enable = true;
  liveNonCanonicalRidge.process.tracker.initiate.doppler_ridge_clutter = {enable: true};
  profiles.cleanupDisabledFeatureDependents(liveNonCanonicalRidge.process, {replay: false});
  assert.equal(liveNonCanonicalRidge.process.tracker.initiate.doppler_ridge_clutter.enable, false,
    'Resident non-canonical bearing clears doppler_ridge_clutter');

  const cpuRidge = configured();
  cpuRidge.process.performance.acceleration = 'cpu';
  cpuRidge.process.detection.track_before_detect.enable = false;
  cpuRidge.process.tracker.initiate.doppler_ridge_clutter = {enable: true};
  profiles.cleanupDisabledFeatureDependents(cpuRidge.process, {replay: false});
  assert.equal(cpuRidge.process.tracker.initiate.doppler_ridge_clutter.enable, true,
    'CPU path keeps host doppler_ridge_clutter enabled when detection and tracker are active');

  const weak = configured();
  Object.assign(weak.process.detection.track_before_detect, {
    enable: true, max_cpis: 8, phase_coherent: true, dyadic_expiry_observation: true
  });
  profiles.applyWeakTargetMode(weak, 'four');
  assert.equal(weak.process.detection.track_before_detect.phase_coherent, true);
  assert.equal(weak.process.detection.track_before_detect.dyadic_expiry_observation, false,
    'Switching from eight to four clears dyadic_expiry_observation');
  profiles.applyWeakTargetMode(weak, 'two');
  assert.equal(weak.process.detection.track_before_detect.phase_coherent, false,
    'Switching off TBD clears phase_coherent when previously true');

  // beam_tolerance & integration_motion_bins cleanup pass real validateConfig() across every transition.
  const residentArrayBase = () => {
    const cfg = configured();
    cfg.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
      tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
    cfg.process.reference_synthesis = {...cfg.process.reference_synthesis,
      mode: 'array_eigenbeam', channels: [0, 1, 2, 3, 4]};
    cfg.capture.device.reference_channel = 0;
    cfg.capture.device.surveillance_channels = [0, 1, 2, 3, 4];
    cfg.process.surveillance_fusion = {...cfg.process.surveillance_fusion, mode: 'coherent_beam_bank', beams: 12};
    profiles.applyWeakTargetMode(cfg, 'eight');
    qualifyTemporalFixture(cfg);
    cfg.process.tracker.beam_tolerance = 1;
    assert.equal(validateConfig(cfg).valid, true, validateConfig(cfg).errors.join('; '));
    return cfg;
  };
  {
    const cfg = residentArrayBase();
    cfg.process.tracker.enable = false;
    profiles.cleanupDisabledFeatureDependents(cfg.process);
    assert.equal('beam_tolerance' in cfg.process.tracker, false);
    assert.equal(validateConfig(cfg).valid, true, validateConfig(cfg).errors.join('; '));
  }
  {
    const cfg = residentArrayBase();
    cfg.process.detection.enable = false;
    profiles.cleanupDisabledFeatureDependents(cfg.process);
    assert.equal('beam_tolerance' in cfg.process.tracker, false);
    assert.equal(validateConfig(cfg).valid, true, validateConfig(cfg).errors.join('; '));
  }
  {
    const cfg = residentArrayBase();
    cfg.process.detection.track_before_detect.enable = false;
    profiles.cleanupDisabledFeatureDependents(cfg.process);
    assert.equal('beam_tolerance' in cfg.process.tracker, false);
    assert.equal(validateConfig(cfg).valid, true, validateConfig(cfg).errors.join('; '));
  }
  {
    const cfg = residentArrayBase();
    profiles.applyWeakTargetMode(cfg, 'four');
    profiles.cleanupDisabledFeatureDependents(cfg.process);
    assert.equal(cfg.process.tracker.beam_tolerance, 1, '4-CPI resident preserves valid beam_tolerance');
    assert.equal(validateConfig(cfg).valid, true, validateConfig(cfg).errors.join('; '));
    profiles.applyWeakTargetMode(cfg, 'off');
    profiles.cleanupDisabledFeatureDependents(cfg.process);
    assert.equal('beam_tolerance' in cfg.process.tracker, false);
    assert.equal(validateConfig(cfg).valid, true, validateConfig(cfg).errors.join('; '));
  }
  {
    const motionCfg = residentArrayBase();
    profiles.applyWeakTargetMode(motionCfg, 'two_motion');
    profiles.cleanupDisabledFeatureDependents(motionCfg.process);
    assert.equal(motionCfg.process.detection.integration_cpis, 2);
    assert.equal(motionCfg.process.detection.integration_motion_bins, 1);
    motionCfg.process.detection.integration_cpis = 1;
    profiles.cleanupDisabledFeatureDependents(motionCfg.process);
    assert.equal(motionCfg.process.detection.integration_motion_bins, 0,
      'Non-2-CPI resets orphaned integration_motion_bins');
    assert.equal(validateConfig(motionCfg).valid, true, validateConfig(motionCfg).errors.join('; '));
  }
}

// Coherent policy parity: gpu-resident canonical 8-CPI refuses silent substitution
// of causalContinuationV2 with fixedHypothesisPublicationV1, permits explicit
// fixedHypothesisPublicationV1 in live/replay only on the canonical resident route,
// and keeps live fixedHypothesisPublicationV1 forbidden on CPU and non-canonical routes.
{
  const {effectiveRadarPlan} = require('./config-manager');
  const {experimentalSettingSupport} = require('../html/js/processing_capabilities');
  const coherentBase = (acceleration, replayState, policy, maxCpis = 8) => {
    const cfg = configurationForReceiver('Usrp');
    cfg.process.performance = {...cfg.process.performance, acceleration};
    cfg.capture.replay = {...cfg.capture.replay, state: replayState};
    if (replayState) {
      cfg.capture.replay.file = '/tmp/synthetic.vwr';
      cfg.capture.replay.format = 'blah2';
    }
    cfg.process.detection.track_before_detect = {
      ...cfg.process.detection.track_before_detect,
      enable: true,
      max_cpis: maxCpis,
      phase_coherent: true,
      phase_coherent_policy: policy,
      dyadic_expiry_observation: false
    };
    cfg.process.tracker.gpu_capacity = 4096;
    cfg.process.tracker.initiate.M = 3;
    cfg.process.tracker.initiate.N = 1 + maxCpis * 2;
    cfg.process.tracker.delete = Math.max(7, maxCpis);
    return cfg;
  };

  for (const replayState of [false, true]) {
    const mismatched = coherentBase('gpu-resident', replayState,
      'coherent_causal_measured_prior_hybrid_research_v2', 8);
    const check = validateConfig(mismatched);
    assert.equal(check.valid, false,
      `gpu-resident canonical must reject causalContinuationV2 (replay=${replayState})`);
    assert.ok(check.errors.some(err => err.includes('cannot execute coherent_causal_measured_prior_hybrid_research_v2')),
      `missing explicit policy mismatch error: ${check.errors.join('; ')}`);
    assert.throws(() => effectiveRadarPlan(mismatched),
      /cannot execute coherent_causal_measured_prior_hybrid_research_v2/);
    assert.equal(experimentalSettingSupport(mismatched).canonicalResident, false,
      'canonicalResident must be false for causalContinuationV2');

    const fixedResident = coherentBase('gpu-resident', replayState,
      'coherent_fixed_hypothesis_publication_research_v1', 8);
    const fixedCheck = validateConfig(fixedResident);
    assert.equal(fixedCheck.valid, true,
      `gpu-resident canonical must accept fixedHypothesisPublicationV1 (replay=${replayState}): ${fixedCheck.errors.join('; ')}`);
    assert.doesNotThrow(() => effectiveRadarPlan(fixedResident));
    assert.equal(experimentalSettingSupport(fixedResident).canonicalResident, !replayState,
      'canonicalResident must be true for live gpu-resident fixedHypothesisPublicationV1');
  }

  // Non-canonical live gpu-resident (max_cpis=4 or omitted gpu_capacity) cannot admit fixed-hypothesis in live mode.
  const nonCanonicalFixed = coherentBase('gpu-resident', false,
    'coherent_fixed_hypothesis_publication_research_v1', 4);
  assert.equal(validateConfig(nonCanonicalFixed).valid, false,
    'Live non-canonical gpu-resident (4-CPI) must reject replay-only fixedHypothesisPublicationV1');
  assert.throws(() => effectiveRadarPlan(nonCanonicalFixed), /live capture is forbidden/);

  const noCapacityFixed = coherentBase('gpu-resident', false,
    'coherent_fixed_hypothesis_publication_research_v1', 8);
  delete noCapacityFixed.process.tracker.gpu_capacity;
  assert.equal(validateConfig(noCapacityFixed).valid, false,
    'Live gpu-resident without tracker.gpu_capacity must reject fixedHypothesisPublicationV1');
  assert.equal(experimentalSettingSupport(noCapacityFixed).canonicalResident, false,
    'liveCanonicalResident must be false when tracker.gpu_capacity is omitted');

  // Manifold recorder ('on') excludes canonical resident: live fixed-hypothesis rejected, causal allowed.
  const manifoldOnFixed = configured();
  manifoldOnFixed.process.surveillance_fusion = {
    ...manifoldOnFixed.process.surveillance_fusion, mode: 'coherent_beam_bank', beams: 12
  };
  manifoldOnFixed.process.detection.track_before_detect = {
    ...manifoldOnFixed.process.detection.track_before_detect,
    enable: true, max_cpis: 8, phase_coherent: true,
    phase_coherent_policy: 'coherent_fixed_hypothesis_publication_research_v1',
    dyadic_expiry_observation: false
  };
  manifoldOnFixed.process.tracker.initiate.M = 3;
  manifoldOnFixed.process.tracker.initiate.N = 17;
  manifoldOnFixed.process.tracker.delete = 7;
  manifoldOnFixed.truth = {...manifoldOnFixed.truth, adsb: {...manifoldOnFixed.truth.adsb, enabled: true}};
  manifoldOnFixed.process.bearing.manifold_recorder = {
    ...manifoldOnFixed.process.bearing.manifold_recorder, enabled: 'on'
  };
  assert.equal(validateConfig(manifoldOnFixed).valid, false,
    'Live gpu-resident with manifold_recorder=on must reject fixedHypothesisPublicationV1');
  assert.throws(() => effectiveRadarPlan(manifoldOnFixed), /live capture is forbidden/);
  assert.equal(experimentalSettingSupport(manifoldOnFixed).canonicalResident, false);

  const manifoldOnCausal = clone(manifoldOnFixed);
  manifoldOnCausal.process.detection.track_before_detect.phase_coherent_policy =
    'coherent_causal_measured_prior_hybrid_research_v2';
  assert.equal(validateConfig(manifoldOnCausal).valid, true,
    `manifold_recorder=on excludes canonical resident so causalContinuationV2 stays valid: ${validateConfig(manifoldOnCausal).errors.join('; ')}`);
  assert.doesNotThrow(() => effectiveRadarPlan(manifoldOnCausal));

  // Replay primary_parity excludes canonical resident so causalContinuationV2 stays valid in effectiveRadarPlan.
  const {residentCanonicalFixedShape} = require('../html/js/processing_capabilities');
  const parityCausal = coherentBase('gpu-resident', true,
    'coherent_causal_measured_prior_hybrid_research_v2', 8);
  parityCausal.capture.replay.primary_parity = true;
  assert.equal(residentCanonicalFixedShape(parityCausal), false,
    'primary_parity excludes canonical resident');
  assert.doesNotThrow(() => effectiveRadarPlan(parityCausal));

  // auto + residentRouteRequired (noise_whitened_beam_bank) requires the resident GPU route:
  // it must admit live fixedHypothesisPublicationV1 (including Doppler ridge birth filtering)
  // and fail closed on causalContinuationV2 with the explicit policy mismatch error.
  const autoWhitenedFixed = configured();
  autoWhitenedFixed.process.performance.acceleration = 'auto';
  autoWhitenedFixed.process.surveillance_fusion = {
    ...autoWhitenedFixed.process.surveillance_fusion, mode: 'noise_whitened_beam_bank', beams: 12
  };
  autoWhitenedFixed.process.detection.track_before_detect = {
    ...autoWhitenedFixed.process.detection.track_before_detect,
    enable: true, max_cpis: 8, phase_coherent: true,
    phase_coherent_policy: 'coherent_fixed_hypothesis_publication_research_v1',
    dyadic_expiry_observation: false
  };
  autoWhitenedFixed.process.tracker.initiate.M = 3;
  autoWhitenedFixed.process.tracker.initiate.N = 17;
  autoWhitenedFixed.process.tracker.delete = 7;
  autoWhitenedFixed.process.tracker.initiate.doppler_ridge_clutter = {
    enable: true, persistence_cpis: 12, doppler_tolerance_hz: 3, minimum_delay_separation_km: 1.5
  };
  assert.equal(experimentalSettingSupport(autoWhitenedFixed).canonicalResident, true,
    'auto + residentRouteRequired must select canonicalResident for fixedHypothesisPublicationV1');
  assert.equal(validateConfig(autoWhitenedFixed).valid, true,
    `Live auto + noise_whitened_beam_bank + fixedHypothesisPublicationV1 must be valid: ${validateConfig(autoWhitenedFixed).errors.join('; ')}`);
  assert.doesNotThrow(() => effectiveRadarPlan(autoWhitenedFixed));

  // auto + noise_whitened_beam_bank + causalContinuationV2 is admitted on the
  // resident whitened GPU frontend + canonical host products route (without
  // Doppler ridge birth filtering), while explicit gpu-resident still fails closed.
  const autoWhitenedCausal = clone(autoWhitenedFixed);
  autoWhitenedCausal.process.detection.track_before_detect.phase_coherent_policy =
    'coherent_causal_measured_prior_hybrid_research_v2';
  autoWhitenedCausal.process.tracker.initiate.doppler_ridge_clutter = {enable: false};
  assert.equal(experimentalSettingSupport(autoWhitenedCausal).canonicalResident, false,
    'auto + noise_whitened_beam_bank + causalContinuationV2 uses hybrid host products, not canonicalResident');
  const autoWhitenedCausalCheck = validateConfig(autoWhitenedCausal);
  assert.equal(autoWhitenedCausalCheck.valid, true,
    `Live auto + noise_whitened_beam_bank + causalContinuationV2 must be valid: ${autoWhitenedCausalCheck.errors.join('; ')}`);
  assert.doesNotThrow(() => effectiveRadarPlan(autoWhitenedCausal));

  const autoWhitenedCausalRidge = clone(autoWhitenedCausal);
  autoWhitenedCausalRidge.process.tracker.initiate.doppler_ridge_clutter = {
    enable: true, persistence_cpis: 12, doppler_tolerance_hz: 3, minimum_delay_separation_km: 1.5
  };
  assert.equal(validateConfig(autoWhitenedCausalRidge).valid, false,
    'Live auto + noise_whitened_beam_bank + causalContinuationV2 must still reject Doppler ridge birth filter');
  const cleanedHybrid = clone(autoWhitenedCausalRidge);
  profiles.cleanupDisabledFeatureDependents(cleanedHybrid.process, {replay: false});
  assert.equal(cleanedHybrid.process.tracker.initiate.doppler_ridge_clutter.enable, false,
    'cleanupDisabledFeatureDependents must clear doppler_ridge_clutter on causal hybrid route');
  const appliedHybrid = clone(autoWhitenedCausal);
  delete appliedHybrid.process.tracker.gpu_capacity;
  profiles.applyProcessingMode(appliedHybrid, 'automatic');
  assert.equal(appliedHybrid.process.performance.acceleration, 'auto',
    'applyProcessingMode(automatic) must preserve auto for noise_whitened_beam_bank + causalContinuationV2');
  assert.equal(appliedHybrid.process.tracker.gpu_capacity, 256,
    'applyProcessingMode(automatic) must still initialize tracker.gpu_capacity for causal hybrid route');
  assert.equal(validateConfig(appliedHybrid).valid, true,
    `applyProcessingMode result for causal hybrid must validate: ${validateConfig(appliedHybrid).errors.join('; ')}`);

  const gpuResidentWhitenedCausal = clone(autoWhitenedCausal);
  gpuResidentWhitenedCausal.process.performance.acceleration = 'gpu-resident';
  const gpuResidentWhitenedCausalCheck = validateConfig(gpuResidentWhitenedCausal);
  assert.equal(gpuResidentWhitenedCausalCheck.valid, false,
    'Explicit gpu-resident + noise_whitened_beam_bank must still reject causalContinuationV2');
  assert.ok(gpuResidentWhitenedCausalCheck.errors.some(err => err.includes('cannot execute coherent_causal_measured_prior_hybrid_research_v2')),
    `missing explicit resident policy mismatch error: ${gpuResidentWhitenedCausalCheck.errors.join('; ')}`);
  assert.throws(() => effectiveRadarPlan(gpuResidentWhitenedCausal),
    /cannot execute coherent_causal_measured_prior_hybrid_research_v2/);

  // Plain auto (without residentRouteRequired) + fixedHypothesisPublicationV1 remains forbidden live.
  const autoNoncoherentFixed = coherentBase('auto', false,
    'coherent_fixed_hypothesis_publication_research_v1', 8);
  assert.equal(experimentalSettingSupport(autoNoncoherentFixed).canonicalResident, false,
    'plain auto must not claim canonicalResident for live fixedHypothesisPublicationV1');
  assert.equal(validateConfig(autoNoncoherentFixed).valid, false,
    'Live plain auto + fixedHypothesisPublicationV1 must be rejected');

  // CPU live permits causalContinuationV2 and rejects fixedHypothesisPublicationV1.
  const cpuCausal = coherentBase('cpu', false,
    'coherent_causal_measured_prior_hybrid_research_v2', 8);
  assert.equal(validateConfig(cpuCausal).valid, true, validateConfig(cpuCausal).errors.join('; '));
  const cpuFixed = coherentBase('cpu', false,
    'coherent_fixed_hypothesis_publication_research_v1', 8);
  assert.equal(validateConfig(cpuFixed).valid, false,
    'Live CPU must still reject fixedHypothesisPublicationV1');

  // Auto live with causalContinuationV2 stays valid without selecting liveCanonicalResident.
  const autoCausal = coherentBase('auto', false,
    'coherent_causal_measured_prior_hybrid_research_v2', 8);
  assert.equal(validateConfig(autoCausal).valid, true, validateConfig(autoCausal).errors.join('; '));
  assert.equal(experimentalSettingSupport(autoCausal).canonicalResident, false,
    'auto + causalContinuationV2 must not silently enter canonical resident fixed-hypothesis route');
}

console.log('Composite settings preserve radar intent; incompatible execution choices are refused.');
