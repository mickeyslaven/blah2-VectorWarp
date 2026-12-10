'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {JSDOM} = require('./jsdom');
const {configurationForReceiver} = require('../../api/config-store');
const {getDeviceProfiles, FIELD_RULES, validateConfig} = require('../../api/config-manager');
const {experimentalSettingCapability} = require('../../html/js/config_ui');
const causalPolicy = 'coherent_causal_measured_prior_hybrid_research_v2';

async function check(receiver, platform) {
  const config = configurationForReceiver(receiver);
  const dom = new JSDOM('<div id="configuration"></div>', {
    url: 'http://fixture/display/configuration/', runScripts: 'outside-only'});
  const w = dom.window;
  w.liveApiUrl = value => value;
  w.fetchStatusResource = (url, options) => w.fetch(url, options);
  w.rememberApiPort = () => {}; w.setInterval = () => 0;
  w.fetch = async (url, options = {}) => {
    assert.ok(!options.method || options.method === 'GET');
    return {ok: true, status: 200, headers: {get: () => null}, json: async () =>
      url === '/api/config' ? structuredClone(config) : url === '/api/config/capabilities' ? {
        editable: true, restartAvailable: false, platform, fieldRules: FIELD_RULES,
        deviceProfiles: getDeviceProfiles()} : {}};
  };
  try {
    for (const name of ['processing_capabilities', 'config_profiles', 'kraken_geometry', 'config_ui'])
      w.eval(fs.readFileSync(path.join(__dirname, '../../html/js', `${name}.js`), 'utf8'));
    await w.renderConfiguration();
    for (const key of ['save.complex_cutout.state',
      'process.tracker.initiate.doppler_ridge_clutter.enable']) {
      const field = w.document.querySelector(`[data-path="${key}"]`);
      assert.ok(field?.closest('.experimental-settings'), `${platform}/${receiver}: ${key} visible in Experimental`);
      const control = field.querySelector('input, select');
      assert.equal(control.disabled, !experimentalSettingCapability(key, config).available);
    }
    assert.equal(config.save.complex_cutout.state, false);
    assert.equal(config.process.tracker.initiate.doppler_ridge_clutter.enable, false);
    for (const key of ['phase_coherent', 'phase_coherent_policy']) {
      const path = `process.detection.track_before_detect.${key}`;
      const field = w.document.querySelector(`[data-path="${path}"]`);
      assert.ok(field, `${platform}/${receiver}: coherent research control present`);
      assert.equal(field.querySelector('input, select').disabled, true, 'Live/default research control disabled');
      const draft = structuredClone(config);
      draft.process.detection.track_before_detect.enable = true;
      assert.equal(experimentalSettingCapability(path, draft, FIELD_RULES).available,
        key === 'phase_coherent_policy', 'Live policy can be selected before enabling coherent integration');
      draft.capture.replay.state = true;
      assert.equal(experimentalSettingCapability(path, draft, FIELD_RULES).available, true);
      draft.capture.replay.state = false;
      draft.process.detection.track_before_detect.phase_coherent_policy = causalPolicy;
      assert.equal(experimentalSettingCapability(path, draft, FIELD_RULES).available, true);
      draft.process.tracker.enable = false;
      assert.equal(experimentalSettingCapability(path, draft, FIELD_RULES).available,
        key === 'phase_coherent_policy', 'Live continuation requires enabled tracking');
      draft.process.tracker.enable = true;
      draft.process.detection.track_before_detect.phase_coherent_policy =
        config.process.detection.track_before_detect.phase_coherent_policy;
      if (key === 'phase_coherent') {
        draft.capture.replay.state = false;
        draft.process.detection.track_before_detect.phase_coherent = true;
        assert.equal(experimentalSettingCapability(path, draft, FIELD_RULES).available, true,
          'Invalid imported live configuration remains switch-off recoverable');
        draft.process.detection.track_before_detect.phase_coherent = false;
        assert.equal(experimentalSettingCapability(path, draft, FIELD_RULES).available, false);
      }
      assert.match(FIELD_RULES[path].presentation.join(' '), /research|replay/i);
    }
    const dyadicPath = 'process.detection.track_before_detect.dyadic_expiry_observation';
    const dyadicField = w.document.querySelector(`[data-path="${dyadicPath}"]`);
    assert.ok(dyadicField?.closest('.experimental-settings'),
      `${platform}/${receiver}: dyadic observer visible in Experimental`);
    const dyadicDraft = structuredClone(config);
    Object.assign(dyadicDraft.process.detection.track_before_detect, {enable: true, max_cpis: 8,
      phase_coherent: true, phase_coherent_policy: causalPolicy});
    assert.equal(experimentalSettingCapability(dyadicPath, dyadicDraft, FIELD_RULES).available, true);
    for (const invalidate of [
      () => { dyadicDraft.process.detection.track_before_detect.max_cpis = 4; },
      () => { dyadicDraft.process.detection.track_before_detect.phase_coherent = false; },
      () => { dyadicDraft.process.tracker.enable = false; }]) {
      invalidate();
      assert.equal(experimentalSettingCapability(dyadicPath, dyadicDraft, FIELD_RULES).available, false);
      Object.assign(dyadicDraft.process.detection.track_before_detect, {max_cpis: 8,
        phase_coherent: true});
      dyadicDraft.process.tracker.enable = true;
    }
    assert.equal(config.process.detection.track_before_detect.phase_coherent, false);
    for (const acceleration of ['cpu', 'gpu', 'auto', 'gpu-resident']) {
      const draft = structuredClone(config);
      draft.capture.replay.state = true;
      draft.process.performance.acceleration = acceleration;
      assert.equal(experimentalSettingCapability('save.complex_cutout.state', draft).available,
        acceleration === 'cpu' || acceleration === 'gpu');
    }
    for (const key of ['doppler_window', 'input_phase_correction']) {
      assert.equal(FIELD_RULES[`process.multi_illuminator.${key}`], undefined,
        `${key} is a retired fixed implementation detail, not a setting`);
      const draft = structuredClone(config);
      draft.process.multi_illuminator[key] =
        key === 'doppler_window' ? 'hann' : 'automatic';
      assert.equal(validateConfig(draft).valid, false);
    }
    // Imported invalid live research remains recoverable with a real DOM click.
    config.process.detection.track_before_detect.enable = true;
    config.process.detection.track_before_detect.phase_coherent = true;
    await w.renderConfiguration();
    const recovery = w.document.querySelector(
      '[data-path="process.detection.track_before_detect.phase_coherent"] input');
    assert.equal(recovery.disabled, false);
    assert.equal(recovery.checked, true);
    recovery.click();
    assert.equal(recovery.checked, false);
    assert.equal(recovery.disabled, true, 'Replay-only policy cannot be re-enabled live after recovery');
    const policyControl = w.document.querySelector(
      '[data-path="process.detection.track_before_detect.phase_coherent_policy"] select');
    assert.equal(policyControl.disabled, false, 'Recovery can explicitly select the live continuation policy');
    for (const option of policyControl.options)
      assert.equal(option.disabled, option.value !== causalPolicy, 'Only causal continuation is selectable live');
    policyControl.value = causalPolicy;
    policyControl.dispatchEvent(new w.Event('change', {bubbles: true}));
    assert.equal(recovery.disabled, false, 'Selecting the live policy enables its toggle');
    recovery.click();
    assert.equal(recovery.checked, true);
    assert.equal(policyControl.value, causalPolicy, 'Enabling preserves the explicit policy');
    const recoverySelect = w.document.querySelector('[data-processing-control="recovery-mode"]');
    assert.match(recoverySelect.selectedOptions[0].textContent, /phase-coherent active/i,
      'Radar tab clearly shows phase-coherent accumulation is active');
    assert.ok(w.document.querySelector('[data-coherent-accumulation-status="active"]'),
      'Radar tab shows active phase-coherent accumulation indicator');

    // Switch-off recovery for doppler_ridge_clutter and dyadic_expiry_observation, plus parent disable cascade.
    const savedTrackerEnable = config.process.tracker.enable;
    config.process.tracker.enable = false;
    config.process.tracker.initiate.doppler_ridge_clutter.enable = true;
    Object.assign(config.process.detection.track_before_detect, {
      enable: true, max_cpis: 4, phase_coherent: true, phase_coherent_policy: causalPolicy,
      dyadic_expiry_observation: true
    });
    await w.renderConfiguration();
    const ridgeControl = w.document.querySelector(
      '[data-path="process.tracker.initiate.doppler_ridge_clutter.enable"] input');
    const dyadicControl = w.document.querySelector(
      '[data-path="process.detection.track_before_detect.dyadic_expiry_observation"] input');
    assert.equal(ridgeControl.disabled, false, 'Imported enabled doppler_ridge_clutter stays switch-off recoverable');
    assert.equal(dyadicControl.disabled, false, 'Imported enabled dyadic_expiry_observation stays switch-off recoverable');
    ridgeControl.click();
    assert.equal(ridgeControl.checked, false);
    assert.equal(ridgeControl.disabled, true, 'Unavailable doppler_ridge_clutter locks disabled after switch-off');
    dyadicControl.click();
    assert.equal(dyadicControl.checked, false);
    assert.equal(dyadicControl.disabled, true, 'Unavailable dyadic_expiry_observation locks disabled after switch-off');

    // Enabling and disabling parent tracker.enable cascades cleanup into Experimental toggles without rebuilding.
    config.process.tracker.enable = true;
    config.process.tracker.initiate.doppler_ridge_clutter.enable = true;
    config.process.detection.track_before_detect.max_cpis = 8;
    config.process.detection.track_before_detect.dyadic_expiry_observation = true;
    await w.renderConfiguration();
    const trackerToggle = w.document.querySelector('[data-path="process.tracker.enable"] input');
    const ridgeAfterReload = w.document.querySelector(
      '[data-path="process.tracker.initiate.doppler_ridge_clutter.enable"] input');
    const dyadicAfterReload = w.document.querySelector(
      '[data-path="process.detection.track_before_detect.dyadic_expiry_observation"] input');
    const phaseAfterReload = w.document.querySelector(
      '[data-path="process.detection.track_before_detect.phase_coherent"] input');
    assert.equal(ridgeAfterReload.checked, true);
    assert.equal(dyadicAfterReload.checked, true);
    trackerToggle.click();
    assert.equal(trackerToggle.checked, false);
    assert.equal(ridgeAfterReload.checked, false, 'Disabling tracker clears doppler_ridge_clutter in-place');
    assert.equal(dyadicAfterReload.checked, false, 'Disabling tracker clears dyadic_expiry_observation in-place');
    assert.equal(phaseAfterReload.checked, false, 'Disabling tracker live clears phase_coherent in-place');
    assert.equal(w.document.querySelector('[data-coherent-accumulation-status="active"]'), null,
      'Coherent status note clears in-place when phase_coherent flips off');
    assert.equal(phaseAfterReload.disabled, true);
    assert.equal(ridgeAfterReload.disabled, true);
    assert.equal(dyadicAfterReload.disabled, true);
    config.process.tracker.enable = savedTrackerEnable;
  } finally { w.close(); }
}
(async () => {
  for (const platform of ['linux', 'darwin'])
    for (const receiver of ['Kraken', 'Usrp', 'HackRF', 'RspDuo']) await check(receiver, platform);
  console.log('Experimental controls: all four receiver profiles × Linux/macOS UI, defaults and route rejection passed (source/DOM evidence only).');
})().catch(error => { console.error(error); process.exitCode = 1; });
