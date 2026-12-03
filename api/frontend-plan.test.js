'use strict';
// API/native parity and extraction negative controls; native executable is
// supplied by CTest, never synthesized from the API's expected identity.
const assert = require('node:assert/strict');
const {test} = require('node:test');
const {spawnSync} = require('node:child_process');
const {configurationForReceiver} = require('./config-store');
const {effectiveRadarPlan, radarPlanErrors, validateConfig, assessResolvedRadarPlans} = require('./config-manager');
const clone = value => JSON.parse(JSON.stringify(value));
function configured(channelized) {
  const config = configurationForReceiver('Usrp');
  config.capture.fs = channelized ? 24000000 : 2000000;
  config.capture.fc = channelized ? 650000000 : 100000000;
  config.process.multi_illuminator = {enabled: channelized, illuminators: channelized ? [{
    enabled: true, id: 'tv', standard: 'DVB-T2', frequency_hz: 652000000,
    occupied_bandwidth_hz: 7000000, output_sample_rate_hz: 8000000, filter_taps_per_phase: 64,
    atsc_reference_mode: 'raw'}] : []};
  return config;
}
function pin(report) {
  return {schema: 'vectorwarp-radar-plan-requirements-v1', semantic_sha256: report.semantic_sha256,
    frontend_sha256: report.frontend_sha256, required_features: {detection: true}};
}
test('frontend independently binds extraction while downstream semantic identity stays stable', () => {
  const config = configured(true), original = effectiveRadarPlan(config);
  for (const change of [c => { c.capture.fs *= 2; }, c => { c.capture.fc += 1000000; },
    c => { c.process.multi_illuminator.illuminators[0].occupied_bandwidth_hz = 1000000; },
    c => { c.process.multi_illuminator.illuminators[0].filter_taps_per_phase = 4; },
    c => { c.process.multi_illuminator.illuminators[0].standard = 'DVB-T'; }]) {
    const candidate = clone(config); change(candidate);
    const report = effectiveRadarPlan(candidate);
    assert.equal(report.semantic_sha256, original.semantic_sha256);
    assert.notEqual(report.frontend_sha256, original.frontend_sha256);
    assert.ok(radarPlanErrors(report, pin(original)).some(message => /frontend/.test(message)));
  }
  const oldPin = pin(original); delete oldPin.frontend_sha256;
  assert.ok(radarPlanErrors(original, oldPin).some(message => /review/.test(message)));
  const direct = configured(false), channelized = clone(direct);
  channelized.process.multi_illuminator = {enabled: true, illuminators: [{enabled: true,
    id: 'primary', standard: 'FM', frequency_hz: direct.capture.fc,
    occupied_bandwidth_hz: 200000, output_sample_rate_hz: direct.capture.fs}]};
  assert.equal(effectiveRadarPlan(direct).semantic_sha256, effectiveRadarPlan(channelized).semantic_sha256);
  assert.notEqual(effectiveRadarPlan(direct).frontend_sha256, effectiveRadarPlan(channelized).frontend_sha256);
});
test('live/replay and backend select one frontend contract; recording metadata remains bound', () => {
  for (const channelized of [false, true]) {
    const live = configured(channelized), expected = effectiveRadarPlan(live);
    for (const backend of ['cpu', 'gpu', 'gpu-resident', 'auto']) {
      const replay = clone(live);
      Object.assign(replay.capture.replay, {state: true, sample_rate_hz: live.capture.fs,
        frequency_hz: live.capture.fc, channel_count: 2, reference_channel: 0,
        reference_mode: 'dedicated', reference_channels: [0], surveillance_channels: [1]});
      replay.process.performance.acceleration = backend;
      assert.equal(effectiveRadarPlan(replay).frontend_sha256, expected.frontend_sha256);
      replay.capture.replay.frequency_hz += 1000000;
      assert.notEqual(effectiveRadarPlan(replay).frontend_sha256, expected.frontend_sha256);
      assert.ok(radarPlanErrors(effectiveRadarPlan(replay), pin(expected)).length);
    }
    const remapped = clone(live);
    Object.assign(remapped.capture.replay, {state: true, channel_count: 2,
      reference_channel: 1, reference_channels: [1], reference_mode: 'dedicated', surveillance_channels: [0]});
    assert.notEqual(effectiveRadarPlan(remapped).frontend_sha256, expected.frontend_sha256);
  }
});
if (process.env.VECTORWARP_FRONTEND_PLAN_TEST) test('native serialization and publication match API plans byte for byte', () => {
  const native = spawnSync(process.env.VECTORWARP_FRONTEND_PLAN_TEST, [], {encoding: 'utf8', timeout: 5000});
  assert.equal(native.status, 0, native.stderr);
  const frames = native.stdout.trim().split('\n').map(line => JSON.parse(line));
  assert.equal(frames.length, 3);
  const configs = [configured(false), configured(true), configured(true)];
  configs[2].process.multi_illuminator.illuminators[0].filter_taps_per_phase = 5;
  frames.forEach((frame, index) => {
    assert.equal(frame.resolved_frontend_plan, JSON.stringify(effectiveRadarPlan(configs[index]).lanes[0].frontend));
    assert.equal(frame.input_lineage.firstInputSampleExact, '9007199254740993');
  });
});

test('automatic per-illuminator input_role_mode validates cleanly and admits runtime role selection', () => {
  const manual = configured(true);
  manual.process.multi_illuminator.illuminators[0].transmitter = {
    name: 'TV-1', latitude: 40.4, longitude: -80.0, altitude: 500
  };
  const auto = clone(manual);
  auto.process.multi_illuminator.illuminators[0].input_role_mode = 'automatic';
  const validation = validateConfig(auto);
  assert.deepEqual(validation.errors, []);

  // Manual channel overrides combined with automatic are still rejected.
  const invalidManualMix = clone(auto);
  invalidManualMix.process.multi_illuminator.illuminators[0].reference_channel = 1;
  invalidManualMix.process.multi_illuminator.illuminators[0].surveillance_channels = [0];
  assert.ok(validateConfig(invalidManualMix).errors.some(e => /cannot include manual channel overrides/.test(e)));

  // Automatic mode changes semantic identity vs manual.
  const manualPlan = effectiveRadarPlan(manual);
  const autoPlan = effectiveRadarPlan(auto);
  assert.notEqual(autoPlan.semantic_sha256, manualPlan.semantic_sha256);
  assert.equal(autoPlan.lanes[0].input_role_mode, 'automatic');

  // assessResolvedRadarPlans admits either physical channel chosen at runtime.
  const swappedFrontend = clone(autoPlan.lanes[0].frontend);
  swappedFrontend.reference_channel_ids = [1];
  swappedFrontend.surveillance_channel_ids = [0];
  const crypto = require('node:crypto');
  const nativePlanStr = JSON.stringify({
    schema: 'vectorwarp-resolved-products-v1',
    ...autoPlan.lanes[0].configured_products
  });
  const nativeHash = crypto.createHash('sha256').update(nativePlanStr).digest('hex');
  const configuredReport = {
    ...autoPlan,
    qualification: 'matched',
    errors: [],
    resolved_products: {[autoPlan.lanes[0].configured_sha256]: nativeHash}
  };
  const now = Date.now();
  const makeStage = () => ({
    backend: 'vulkan-resident',
    execution: {
      known: true, frameBound: true, available: true, sampleInterval: 'half-open',
      provenance: 'processor_stage_receipt', gpuExecuted: true,
      captureEpochExact: '1', firstInputSampleExact: '0', endInputSampleExact: '1000'
    }
  });
  const frame = {
    resolved_product_plan: nativePlanStr,
    resolved_frontend_plan: JSON.stringify(swappedFrontend),
    input_lineage: {
      available: true, sampleInterval: 'half-open',
      captureEpochExact: '1', firstInputSampleExact: '0', endInputSampleExact: '1000'
    },
    product_stage_execution: {fusion: makeStage(), detector: makeStage(), tracker: makeStage()}
  };
  const assessment = assessResolvedRadarPlans(configuredReport, {
    schema: 'vectorwarp-runtime-plan-observation-v1',
    generation: 1, observed_at: now, processor_fresh: true, input: 'live',
    products: ['map', 'detection', 'tracker'].map(product => ({
      lane_id: 'tv', product, generation: 1, received_at: now, frame
    }))
  }, {now});
  assert.equal(assessment.qualification, 'matched', JSON.stringify(assessment.errors));
});
