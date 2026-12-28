'use strict';

// Run with jsdom installed in the test environment, never in the radar process.
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const {JSDOM} = require('./jsdom');
const {getDeviceProfiles, validateConfig, FIELD_RULES} = require('../../api/config-manager');
const {configurationForReceiver} = require('../../api/config-store');
const clone = value => JSON.parse(JSON.stringify(value));
const stylesheet = fs.readFileSync(path.join(__dirname, '../../html/lib/blah2.css'), 'utf8');
assert.match(stylesheet,
  /@media \(max-width:760px\)[\s\S]*?\.config-tabs \{ grid-template-columns:repeat\(3,minmax\(0,1fr\)\); overflow-x:visible;/,
  'Phone settings tabs must be a visible grid, not a hidden horizontal scroller');
assert.match(stylesheet,
  /@media \(max-width:420px\) \{ \.config-tabs \{ grid-template-columns:repeat\(2,minmax\(0,1fr\)\); \} \}/,
  'Very narrow settings tabs must remain readable in two columns');
const dom = new JSDOM('<div id="configuration"></div>', {
  url: 'http://127.0.0.1:3000/display/configuration/', runScripts: 'outside-only'
});
const window = dom.window;
let saved = configurationForReceiver('RspDuo');
let revision = 'initial';
let writes = 0;
let holdValidation = false;
let releaseValidation;
let systemStatusOverride = null;
let setupRequiredOverride = false;
let restartAvailableOverride = false;
let customValidateOverride = null;
window.liveApiUrl = value => value;
window.confirm = () => true;
window.fetchStatusResource = (url, options) => window.fetch(url, options);
window.rememberApiPort = () => {};
const migrationReceipts = [{id: 'settings-migration', changes: [{path: 'process.legacy'}]}];
window.renderConfigMigrationHistory = (target, receipts, evidence) => {
  assert.equal(target.className, 'config-setup-note');
  assert.deepEqual(receipts, migrationReceipts);
  assert.deepEqual(evidence.configMigrations, migrationReceipts);
  window.__migrationHistoryRendered = true;
};
window.VectorWarpSetupAssistant = {render(_target, api) { window.__settingsModeApi = api; }};
window.fetch = async (url, options = {}) => {
  let body;
  let status = 200;
  if (url === '/api/config/validate') {
    body = customValidateOverride ? customValidateOverride(JSON.parse(options.body)) :
      validateConfig(JSON.parse(options.body), saved);
    if (holdValidation) {
      holdValidation = false;
      await new Promise(resolve => { releaseValidation = resolve; });
    }
  } else if (url.startsWith('/api/config?')) {
    assert.equal(options.headers['If-Match'], `"${revision}"`);
    assert.equal(options.headers['X-VectorWarp-Receiver-Sync'], 'synchronize-v1');
    saved = JSON.parse(options.body);
    writes++;
    revision = `save-${writes}`;
    setupRequiredOverride = false;
    body = {ok: true, restarting: restartAvailableOverride, revision,
      message: restartAvailableOverride ? 'Restarting…' : 'Saved; restart manually.'};
  } else if (url === '/api/config') body = saved;
  else if (url === '/api/config/capabilities') body = {
    editable: true, restartAvailable: restartAvailableOverride, setupRequired: setupRequiredOverride,
    configRevision: revision,
    configMigrations: migrationReceipts,
    deviceProfiles: getDeviceProfiles().map(profile => ({...profile,
      liveAvailable: profile.type === 'Kraken'})), fieldRules: FIELD_RULES
  };
  else if (url === '/api/upstream/status') body = {supported: false, matched: false,
    message: 'Hardware is not verified.'};
  else if (url === '/api/system/status') body = systemStatusOverride ?
    (typeof systemStatusOverride === 'function' ? systemStatusOverride() : systemStatusOverride) :
    {serverId: 'test', configRevision: revision, loadedRevision: revision, radar: 'no-data',
      message: 'No radar frames received.', errors: []};
  else throw new Error(`Unexpected URL: ${url}`);
  return {ok: status === 200, status, headers: {get: key => key === 'ETag' ? `"${revision}"` : null},
    json: async () => clone(body)};
};
window.eval(fs.readFileSync(path.join(__dirname, '../../html/js/processing_capabilities.js'), 'utf8'));
window.eval(fs.readFileSync(path.join(__dirname, '../../html/js/config_profiles.js'), 'utf8'));
window.eval(fs.readFileSync(path.join(__dirname, '../../html/js/kraken_geometry.js'), 'utf8'));
window.eval(fs.readFileSync(path.join(__dirname, '../../html/js/config_ui.js'), 'utf8'));
const query = key => window.document.querySelector(`[data-path="${key}"]`);
function change(input, value, event = 'input') {
  input.value = value;
  input.dispatchEvent(new window.Event(event, {bubbles: true}));
}

(async () => {
  try {
    await window.renderConfiguration();
    assert.equal(window.__migrationHistoryRendered, true, 'Settings keeps migration evidence discoverable');
    const aircraftClipSettings = saved.capture.aircraft_clips;
    delete saved.capture.aircraft_clips;
    await window.renderConfiguration();
    assert.doesNotMatch(window.document.body.textContent, /Settings unavailable/,
      'A newer UI must remain usable with a backend predating automatic aircraft clips');
    assert.match(window.document.querySelector('#settings-panel-save').textContent,
      /Automatic aircraft clips require a backend version/);
    saved.capture.aircraft_clips = aircraftClipSettings;
    await window.renderConfiguration();
    let setupScrollBehavior;
    window.matchMedia = () => ({matches: true});
    window.document.getElementById('config-fields').scrollIntoView = options => {
      setupScrollBehavior = options.behavior;
    };
    window.__settingsModeApi.openTab('receiver');
    assert.equal(setupScrollBehavior, 'auto', 'Setup navigation respects reduced-motion preferences');
    await window.validateActiveConfiguration();
    assert.equal(window.document.querySelectorAll('[role=tab]').length, 6,
      'The SDRplay settings surface exposes each applicable task category');
    assert.ok(window.document.querySelector('[data-tab="experimental"]'),
      'Experimental controls have one dedicated category');
    assert.ok(query('capture.device.serial'),
      'Receiver identity remains available under Technical controls');
    const optionalSerial = query('capture.device.serial').querySelector('input');
    assert.equal(optionalSerial.value, '');
    assert.equal(optionalSerial.required, false, 'One unambiguous RSPduo does not require an explicit serial');
    assert.equal(optionalSerial.checkValidity(), true);
    assert.equal(query('capture.device.serial').querySelector('label').textContent, 'RSPduo serial');
    assert.ok(query('capture.device.serial').closest('.settings-technical'));
    const settingsSearch = window.document.querySelector('.settings-search input');
    assert.ok(settingsSearch, 'Settings remain searchable without changing modes');
    change(settingsSearch, 'AGC target');
    assert.equal(query('capture.device.agcSetPoint')?.hidden, false,
      'Search retains the matching expert setting');
    assert.equal(query('capture.fc')?.hidden, true,
      'Search filters unrelated controls without rebuilding the page');
    change(settingsSearch, '');
    window.setValue(['capture', 'fc'], saved.capture.fc + 1000);
    const editedOnly = window.document.querySelector('.settings-edited input');
    editedOnly.checked = true;
    editedOnly.dispatchEvent(new window.Event('change', {bubbles: true}));
    assert.equal(query('capture.fc').hidden, false,
      'Edited-only view retains unsaved controls');
    assert.equal(query('capture.device.agcSetPoint').hidden, true,
      'Edited-only view hides untouched expert controls');
    editedOnly.checked = false;
    editedOnly.dispatchEvent(new window.Event('change', {bubbles: true}));
    window.setValue(['capture', 'fc'], saved.capture.fc);
    await window.validateActiveConfiguration();
    const recordingPanel = window.document.querySelector('#settings-panel-save');
    assert.match(recordingPanel.textContent, /Automatic aircraft IQ clips/,
      'Recording exposes the automatic raw-IQ workflow');
    assert.ok(query('capture.aircraft_clips.enabled'),
      'Automatic aircraft IQ recording remains visible in Recording');
    assert.equal(recordingPanel.querySelector('[data-path="save.map"]'), null,
      'Processed radar-map export is not presented as ordinary recording');
    assert.equal(recordingPanel.querySelector('[data-path="save.detection"]'), null,
      'Detection metadata export is not presented as ordinary recording');
    const diagnosticExports = window.document.querySelector(
      '#settings-panel-experimental [data-config-group="save.diagnostic_exports"]');
    assert.ok(diagnosticExports, 'Advanced users can still reach diagnostic exports');
    assert.match(diagnosticExports.textContent, /not IQ recording/i);
    assert.ok(diagnosticExports.querySelector('[data-path="save.map"]'));
    assert.ok(diagnosticExports.querySelector('[data-path="save.detection"]'));
    assert.deepEqual([...query('process.performance.acceleration').querySelector('select').options]
      .map(option => option.value), ['automatic', 'cpu'],
    'Processing exposes the safe Automatic mode and an explicit CPU-only mode');
    // Startup status may describe only a fresh live instance of this receiver.
    // These fixtures assert UI claims; they do not qualify hardware or SDKs.
    const originalSaved = saved;
    for (const [type, label, heading, sdk, unavailable, accepted, stopped, qualification] of [
      ['RspDuo', 'RSPduo', 'SDRplay startup', 'SDRplay',
        'Startup settings unavailable. Rebuild SDRplay support to see them.',
        'SDRplay accepted settings', 'SDRplay accepted the last startup settings.'],
      ['HackRF', 'HackRF', 'Dual HackRF startup', 'libhackrf',
        'HackRF startup receipt unavailable. Rebuild HackRF support to see it.',
        'Both HackRF startup paths accepted settings', 'The last HackRF startup calls were accepted.',
        ['setterAcceptance', 'HackRF started without qualified setter acceptance.']],
      ['Usrp', 'USRP', 'USRP startup', 'UHD',
        'USRP startup readback unavailable. Rebuild UHD support to see it.',
        'UHD read back both channels', 'UHD read back the last startup settings.',
        ['readbackAvailable', 'USRP started without qualified UHD setting readback.']]
    ]) {
      saved = configurationForReceiver(type);
      await window.renderConfiguration();
      const target = window.document.getElementById('receiver-startup');
      const device = saved.capture.device;
      const receipt = {status: 'accepted', setterAcceptance: true, readbackAvailable: true,
        selected: {}, sdk: {version: null, stages: {}}, requested: {
          ...clone(device), frequency: saved.capture.fc, sampleRate: saved.capture.fs,
          serial: device.serial || '', serials: device.serial, lnaGainDb: device.gain_lna,
          vgaGainDb: device.gain_vga, ampEnabled: device.amp_enable,
          subdevices: device.subdev, antennas: device.antenna, gains: device.gain,
          ifFrequencyKhz: 0, ifBandwidthKhz: 0, decimation: 1, sampleCounterScale: 1}};
      const status = {radar: 'receiving', processorFresh: true, processor: {
        receiver: type, input: 'live', state: 'running', receiverStartup: receipt}};
      const message = () => target.querySelector('[data-receiver-startup-message]').textContent;
      const render = (next, expected) => {
        window.renderReceiverStartup(next, target);
        assert.equal(message(), expected, `${type}: startup message precedence`);
        assert.equal(target.querySelector('h3').textContent, heading);
        assert.equal(target.querySelector('[role=status]').textContent, expected);
      };
      const frames = type === 'HackRF' ? 'provisional paired frames' : 'radar frames';
      const receiving = `${accepted}; receiving ${frames}.`;
      render(status, receiving);
      assert.equal(target.querySelector('[data-receiver-startup-mismatch]'), null);
      const details = target.querySelector('details'), summary = details.querySelector('summary');
      details.open = true; summary.focus();
      render({...status, radar: 'no-data'}, `${accepted}; waiting for ${frames}.`);
      assert.strictEqual(target.querySelector('details'), details, `${type}: details identity survives refresh`);
      assert.strictEqual(target.querySelector('summary'), summary, `${type}: summary identity survives refresh`);
      assert.equal(details.open, true);
      assert.strictEqual(window.document.activeElement, summary, `${type}: refresh preserves focus`);
      render({...status, processor: {...status.processor, state: 'stopped'}}, `Receiver stopped. ${stopped}`);
      if (qualification) {
        render({...status, processor: {...status.processor, state: 'stopped',
          receiverStartup: {...receipt, [qualification[0]]: false}}}, qualification[1]);
      }
      const pending = {...status, processor: {...status.processor, state: 'stopped',
        receiverStartup: {...receipt, status: 'applying', setterAcceptance: false, readbackAvailable: false}}};
      render(pending, `Applying settings through ${sdk}…`);
      const error = `Receiver error: fixture failure${type === 'Usrp' ?
        ' Reconnect the USRP if it was unplugged, then run vectorwarp restart.' : ''}`;
      render({...pending, processor: {...pending.processor, state: 'error', error: 'fixture failure'}}, error);
      assert.ok(target.querySelector('details'), `${type}: a receipt remains inspectable during an error`);
      for (const missing of [undefined, null]) {
        render({...status, processor: {...status.processor, receiverStartup: missing}}, unavailable);
        assert.equal(target.querySelector('details'), null, `${type}: missing receipt removes old details`);
        render({...status, processor: {...status.processor, state: 'error',
          error: 'fixture failure', receiverStartup: missing}}, error);
      }
      for (const absent of [null, {...status, processor: null}, {...status, processorFresh: false},
        {...status, processor: {...status.processor, receiver: 'Other'}},
        {...status, processor: {...status.processor, input: 'replay'}}]) {
        render({...status, processor: {...status.processor,
          receiverStartup: {...receipt, requested: {...receipt.requested, frequency: saved.capture.fc + 1}}}}, receiving);
        assert.ok(target.querySelector('[data-receiver-startup-mismatch]'), `${type}: mismatched settings are visible`);
        render(absent, `No current ${label} status. Saved settings apply at startup.`);
        assert.equal(target.querySelector('details'), null, `${type}: inadmissible status removes old details`);
        assert.equal(target.querySelector('[data-receiver-startup-mismatch]'), null,
          `${type}: inadmissible status removes old mismatch`);
      }
      render(status, receiving);
      assert.ok(target.querySelector('details'), `${type}: accepted receipt recovers after stale status`);
      assert.equal(target.querySelector('details').open, false, `${type}: recreated details start collapsed`);
    }
    {
      // End-to-end Dragon Labs CR-8 simulated startup/health UI status check.
      saved = configurationForReceiver('Cr8');
      await window.renderConfiguration();
      const target = window.document.getElementById('receiver-startup');
      assert.ok(target, 'Cr8: receiver-startup section mounts on live receiver config');
      const cr8Receipt = {
        schema: 'vectorwarp-cr8-startup-receipt-v1', receiver: 'Cr8', label: 'Dragon Labs CR-8',
        backend: 'libdlcr',
        notice: 'Dragon Labs CR-8 (8 channels) \u2014 experimental support. Please contact the VectorWarp developers if you encounter any issues.',
        experimental: true, hardwareQualified: false, binding: 'cr8-host-preview',
        serial: 'DLCR00004242', channels: saved.capture.device.channel_count || 8,
        requestedFrequencyHz: saved.capture.fc, configuredSampleRateHz: saved.capture.fs,
        headerDeclaredSampleRateHz: 12500000, sampleRateReadbackAvailable: false,
        clockSource: saved.capture.device.cr8?.clock_source || 'internal',
        coherentModeRequested: true, calibrationRequested: true, calibrationVerified: false,
        calibrationCaveat: 'libdlcr calibration unverified', continuityAttested: false,
        continuityCaveat: 'libdlcr drops hardcoded to zero', gainReadbackAvailable: false,
        useStageGains: false, gain: saved.capture.device.cr8?.gain ?? 20,
        callbackBufferSamples: 87040, devInfoAvailable: true,
        hardwareVersion: {major: 1, minor: 0}, firmwareVersion: {major: 0, minor: 3, build: 7}};
      const cr8Health = {
        schema: 'vectorwarp-cr8-health-v1', receiver: 'Cr8', experimental: true,
        hardwareQualified: false, running: true, callbacksReceived: 5,
        samplesReceivedPerChannel: 435200, samplesPublishedPerChannel: 435200,
        driverReportedDrops: 0, ringOverflows: 0, fifoOverflows: 0,
        malformedCallbacks: 0, callbackExceptions: 0, retuneStaleDropped: 0,
        discontinuities: 0, retunes: 0, resets: 0, currentEpoch: 1,
        continuityAttested: false, calibrationVerified: false};
      const cr8Status = {radar: 'receiving', processorFresh: true, processor: {
        receiver: 'Cr8', input: 'live', state: 'live',
        receiverStartup: cr8Receipt, receiverHealth: cr8Health}};
      window.renderReceiverStartup(cr8Status, target);
      assert.equal(target.querySelector('h3').textContent, 'Dragon Labs CR-8 startup (experimental)');
      const msg = target.querySelector('[data-receiver-startup-message]').textContent;
      assert.match(msg, /experimental, not hardware-qualified/);
      assert.match(msg, /reported requested settings/);
      assert.doesNotMatch(msg, /\baccepted\b/i);
      assert.match(msg, /receiving radar frames/);
      assert.equal(target.querySelector('[data-receiver-startup-mismatch]'), null);
      const tableText = target.querySelector('[data-receiver-startup-table]').textContent;
      assert.match(tableText, /DLCR00004242/);
      assert.match(tableText, /HW 1\.0 \/ FW 0\.3\.7/);
      assert.match(tableText, /Gain index/);
      assert.match(tableText, /overall index \d+/);
      assert.doesNotMatch(tableText, /\bdB\b/i);
      assert.match(tableText, /callbacks=5/);
      const noteText = target.querySelector('[data-receiver-startup-note]').textContent;
      assert.match(noteText, /Dragon Labs CR-8 \(8 channels\) — experimental support\./);
      assert.match(noteText, /Please contact the VectorWarp developers if you encounter any issues\./);
      // Pre-start status with receiverHealth.running === false and stage gain indices (no dB).
      const cr8StageReceipt = {
        ...cr8Receipt, useStageGains: true, gainLna: 10, gainMixer: 8, gainVga: 6};
      delete cr8StageReceipt.gain;
      const cr8PreStartStatus = {radar: 'no-data', processorFresh: true, processor: {
        receiver: 'Cr8', input: 'live', state: 'live',
        receiverStartup: cr8StageReceipt,
        receiverHealth: {...cr8Health, running: false, callbacksReceived: 0,
          samplesReceivedPerChannel: 0, samplesPublishedPerChannel: 0}}};
      window.renderReceiverStartup(cr8PreStartStatus, target);
      const preStartMsg = target.querySelector('[data-receiver-startup-message]').textContent;
      assert.match(preStartMsg, /reported requested settings \(stream not running\)/);
      assert.match(preStartMsg, /waiting for radar frames/);
      assert.doesNotMatch(preStartMsg, /\baccepted\b/i);
      const preStartTable = target.querySelector('[data-receiver-startup-table]').textContent;
      assert.match(preStartTable, /LNA index 10 \/ Mixer index 8 \/ VGA index 6/);
      assert.doesNotMatch(preStartTable, /\bdB\b/i);
      assert.match(preStartTable, /running=no/);
      // Mismatch detection + absent receipt / replay / error fallback.
      window.renderReceiverStartup({...cr8Status, processor: {...cr8Status.processor,
        receiverStartup: {...cr8Receipt, requestedFrequencyHz: saved.capture.fc + 1000}}}, target);
      assert.ok(target.querySelector('[data-receiver-startup-mismatch]'));
      window.renderReceiverStartup({...cr8Status, processor: {...cr8Status.processor,
        receiverStartup: undefined}}, target);
      assert.match(target.querySelector('[data-receiver-startup-message]').textContent, /experimental support/i);
      assert.equal(target.querySelector('details'), null);
      window.renderReceiverStartup({...cr8Status, processor: {...cr8Status.processor,
        input: 'replay', receiverStartup: undefined}}, target);
      assert.equal(target.querySelector('[data-receiver-startup-message]').textContent,
        'No current Dragon Labs CR-8 status. Saved settings apply at startup.');
    }
    saved = originalSaved;
    await window.renderConfiguration();
    await window.validateActiveConfiguration();
    assert.equal(window.document.querySelector('[role=tab][data-tab=truth] strong').textContent, 'Aircraft');
    assert.equal(query('truth.adsb.enabled').querySelector('label').textContent, 'Show ADS-B');
    window.showMessage('Settings saved. Radar restarted; new frames received.', 'success', '<img src=x> RF not measured.');
    const savedMessage = window.document.getElementById('config-message');
    assert.equal(savedMessage.firstChild.textContent, 'Settings saved. Radar restarted; new frames received.');
    assert.equal(savedMessage.querySelector('summary').textContent, 'Details');
    assert.equal(savedMessage.querySelector('details').open, false, 'Diagnostics start collapsed');
    assert.match(savedMessage.querySelector('details p').textContent, /RF not measured/);
    assert.equal(savedMessage.querySelector('img'), null, 'Diagnostic details cannot inject HTML');
    window.showMessage('Connection lost.', 'error');
    assert.equal(savedMessage.querySelector('details'), null, 'An error clears old success details');
    assert.equal(window.document.getElementById('config-warnings'), null);
    const siteAdvice = window.document.querySelector('.config-advice');
    assert.ok(siteAdvice);
    assert.equal(siteAdvice.closest('[role=tabpanel]').id, 'settings-panel-capture');
    assert.equal(window.document.querySelector('#settings-panel-location'), null);
    assert.ok(!/estimated radar memory|Hardware tuning limits|Saving valid settings/.test(window.document.body.textContent));
    assert.equal(window.document.querySelectorAll('#settings-panel-capture .site-settings select').length, 2);
    assert.equal(window.document.querySelectorAll('.config-group summary b').length, 0);
    window.document.querySelector('[data-site-role=tx][data-site-action=add]').click();
    const siteDialog = window.document.getElementById('site-dialog');
    assert.ok(siteDialog);
    assert.equal(siteDialog.querySelector('h2').textContent, 'Add transmitter location');
    assert.equal(siteDialog.querySelector('[name=latitude]').max, '90');
    const submitSite = () => siteDialog.querySelector('form').dispatchEvent(
      new window.Event('submit', {bubbles: true, cancelable: true}));
    for (const [key, value] of Object.entries({name: 'Test tower', latitude: 91, longitude: 2, altitude: 50}))
      change(siteDialog.querySelector(`[name=${key}]`), String(value));
    submitSite();
    assert.ok(window.document.getElementById('site-dialog'), 'Invalid coordinates must keep the dialog open');
    assert.equal(writes, 0);
    change(siteDialog.querySelector('[name=latitude]'), '1');
    submitSite();
    assert.equal(window.document.getElementById('site-dialog'), null);
    assert.equal(window.document.getElementById('site-select-tx').selectedOptions[0].textContent, 'Test tower');
    assert.equal(saved.location.tx.name, 'Set transmitter site', 'The dialog must not write the server config');
    window.document.querySelector('[data-site-role=rx][data-site-action=add]').click();
    window.document.querySelector('#site-dialog button[type=button]').click();
    assert.equal(window.document.getElementById('site-dialog'), null, 'Cancel closes without assigning a location');
    assert.equal(await window.validateActiveConfiguration(), true);
    assert.equal(window.document.querySelector('.config-advice'), null, 'Resolved site advice must disappear');
    assert.equal(query('process.data.overlap'), null);
    assert.equal(window.document.querySelector('[data-config-group="process.data"]').querySelectorAll('.config-field').length, 1);
    assert.ok(query('process.data.buffer').closest('.settings-technical'));
    const lna = query('capture.device.lnaState').querySelector('select');
    assert.equal(lna.options.length, 10);
    const mhz = query('capture.fc').querySelector('input');
    change(lna, '9', 'change');
    change(mhz, '30');
    assert.equal(lna.value, '9', 'Retuning must not silently replace the selected gain');
    assert.match(lna.selectedOptions[0].textContent, /current value.*review/);
    assert.deepEqual([...lna.options].slice(0, -1).map(option => Number(option.value)), [0,1,2,3,4,5,6]);
    assert.equal(await window.validateActiveConfiguration(), false);
    change(lna, '0', 'change');
    assert.equal(await window.validateActiveConfiguration(), true);
    change(mhz, '1500');
    assert.deepEqual([...lna.options].map(option => Number(option.value)), [0,1,2,3,4,5,6,7,8]);
    change(mhz, '204');
    change(lna, '1', 'change');
    assert.equal(await window.validateActiveConfiguration(), true);
    for (const field of window.document.querySelectorAll('.config-field')) {
      assert.ok(field.querySelector('label').htmlFor, field.dataset.path);
      assert.ok(field.querySelector('small').textContent, field.dataset.path);
    }
    const frequency = query('capture.fc').querySelectorAll('input');
    const windowSize = query('process.tracker.initiate.N').querySelector('input, select');
    change(windowSize, '2', windowSize.tagName === 'SELECT' ? 'change' : 'input');
    assert.equal(await window.validateActiveConfiguration(), false);
    for (const name of ['M', 'N']) {
      const field = query(`process.tracker.initiate.${name}`);
      assert.equal(field.classList.contains('invalid'), true);
      assert.ok(!field.querySelector('.config-field-error').textContent.includes('process.tracker'));
    }
    change(windowSize, '5', windowSize.tagName === 'SELECT' ? 'change' : 'input');
    change(frequency[1], '1000');
    assert.equal(await window.validateActiveConfiguration(), false);
    assert.equal(window.document.getElementById('config-save').disabled, true);
    assert.equal(query('capture.fc').classList.contains('invalid'), true);
    change(frequency[1], '640');
    change(frequency[0], '');
    assert.equal(await window.validateActiveConfiguration(), false);
    change(frequency[0], '205');
    change(frequency[2], '123');
    assert.equal(await window.validateActiveConfiguration(), true);
    await window.saveConfiguration();
    assert.equal(saved.capture.fc, 205640123);
    assert.deepEqual(saved.location.tx, {name: 'Test tower', latitude: 1, longitude: 2, altitude: 50});
    assert.deepEqual(Object.keys(saved.location).sort(), ['rx', 'tx']);
    assert.equal(saved.location.rx.name, 'Set receiver site');
    assert.ok(JSON.parse(window.localStorage.getItem('blah2-recent-sites')).some(site => site.name === 'Test tower'));
    assert.equal(writes, 1);
    assert.equal(window.document.getElementById('config-save').disabled, true);

    // Existing remote endpoints become the first local source. Multiple local
    // receivers and public exchanges edit the authoritative source list.
    const adsb = query('truth.adsb.tar1090');
    let sourceInputs = adsb.querySelectorAll('[data-adsb-source="local"]');
    const sourceEndpoint = sourceInputs[0];
    const remoteEndpoint = saved.truth.adsb.tar1090;
    assert.equal(sourceEndpoint.value, remoteEndpoint);
    adsb.querySelector('.adsb-source-add').click();
    sourceInputs = adsb.querySelectorAll('[data-adsb-source="local"]');
    assert.equal(sourceInputs.length, 2);
    change(sourceInputs[1], 'http://second-receiver.local/tar1090');
    const adsbFi = adsb.querySelector('[data-adsb-exchange="adsb-fi"]');
    change(adsbFi, true, 'change');
    assert.equal(await window.validateActiveConfiguration(), true);
    assert.equal(saved.truth.adsb.tar1090, remoteEndpoint, 'Editing sources must not save automatically');
    window.document.getElementById('config-reset').click();
    assert.equal(query('truth.adsb.tar1090').querySelector('[data-adsb-source="local"]').value, remoteEndpoint);
    assert.equal(query('truth.adsb.tar1090').querySelectorAll('[data-adsb-source="local"]').length, 1);
    assert.equal(query('truth.adsb.tar1090').querySelector('[data-adsb-exchange="adsb-fi"]').checked, false);
    assert.equal(await window.validateActiveConfiguration(), true);

    // A stale valid response must not unlock Save after a newer invalid edit.
    change(frequency[0], '206');
    holdValidation = true;
    const pending = window.validateActiveConfiguration();
    await Promise.resolve();
    change(frequency[0], '');
    releaseValidation();
    assert.equal(await pending, false);
    assert.equal(window.document.getElementById('config-save').disabled, true);
    window.document.getElementById('config-reset').click();
    assert.equal(await window.validateActiveConfiguration(), true);
    assert.equal(query('capture.fc').classList.contains('invalid'), false);

    // Selecting a named location updates the draft; discard restores YAML values.
    const receiverSelect = window.document.getElementById('site-select-rx');
    const tower = [...receiverSelect.options].find(option => option.textContent === 'Test tower');
    change(receiverSelect, tower.value, 'change');
    assert.equal(window.document.getElementById('site-select-rx').selectedOptions[0].textContent, 'Test tower');
    window.document.getElementById('config-reset').click();
    assert.equal(window.document.getElementById('site-select-rx').value, '');
    assert.equal(await window.validateActiveConfiguration(), true);
    window.document.querySelector('[data-site-role=tx][data-site-action=edit]').click();
    const editDialog = window.document.getElementById('site-dialog');
    assert.equal(editDialog.querySelector('[name=name]').value, 'Test tower');
    assert.equal(editDialog.querySelector('[name=latitude]').value, '1');
    change(editDialog.querySelector('[name=altitude]'), '75');
    editDialog.querySelector('form').dispatchEvent(new window.Event('submit', {bubbles: true, cancelable: true}));
    assert.ok(query('location.tx').textContent.includes('75 m'));
    window.document.getElementById('config-reset').click();
    assert.ok(query('location.tx').textContent.includes('50 m'));
    assert.equal(await window.validateActiveConfiguration(), true);

    window.switchDevice('HackRF');
    assert.equal(await window.validateActiveConfiguration(), false,
      'Placeholder serials must not pass validation');
    const serials = query('capture.device.serial').querySelectorAll('input');
    assert.equal(query('capture.device.serial').querySelector('label').textContent, 'HackRF serial numbers');
    change(serials[0], '0001');
    change(serials[1], '0002');
    const amps = query('capture.device.amp_enable').querySelectorAll('select');
    change(amps[0], 'true', 'change');
    change(amps[1], 'true', 'change');
    assert.equal(await window.validateActiveConfiguration(), true);
    await window.saveConfiguration();
    assert.deepEqual(saved.capture.device.serial, ['0001', '0002']);
    assert.deepEqual(saved.capture.device.amp_enable, [true, true]);
    window.switchDevice('Kraken');
    const gainControl = query('capture.device.heimdall.gain_control');
    const gainMode = gainControl.querySelector('select');
    const manualGains = gainControl.querySelector('.config-gain-manual');
    assert.equal(gainMode.value, 'measured_per_channel');
    assert.equal(manualGains.hidden, true);
    change(gainMode, 'fixed', 'change');
    assert.equal(manualGains.hidden, false);
    assert.equal(await window.validateActiveConfiguration(), false,
      'Changing receiver preserves stale radar roles for explicit repair');
    change(gainMode, 'measured_per_channel', 'change');
    assert.equal(manualGains.hidden, true);
    assert.equal(await window.validateActiveConfiguration(), false,
      'Changing gain mode cannot repair incompatible radar intent');
    [...window.document.querySelectorAll('#settings-panel-array button')]
      .find(button => button.textContent === 'Add antenna layout').click();
    const reference = window.document.querySelector('#settings-panel-array .geometry-reference-mode select');
    assert.ok(reference, 'Reference estimation is part of the visual array editor');
    assert.equal(reference.value, '', 'Missing reference intent is not silently invented');
    change(reference, 'array_eigenbeam', 'change');
    // Explicitly choose the complete reference policy for this new array;
    // changing the physical receiver did not supply it implicitly.
    window.setValue(['process', 'reference_synthesis'],
      clone(configurationForReceiver('Kraken').process.reference_synthesis));
    window.renderEditor();
    assert.equal(window.document.querySelectorAll('[data-path="process.reference_synthesis.mode"]').length, 0);
    assert.equal(window.document.getElementById('upstream-status').closest('[role=tabpanel]').id,
      'settings-panel-capture');
    change(query('process.reference_synthesis.analysis_samples').querySelector('input'), '0');
    assert.equal(await window.validateActiveConfiguration(), false);
    assert.equal(window.document.querySelector('[role=tab][data-tab=array]').classList.contains('has-errors'), true);
    assert.equal(window.document.querySelector('[role=tab][data-tab=process]').classList.contains('has-errors'), false);
    change(query('process.reference_synthesis.analysis_samples').querySelector('input'), '32768');
    assert.equal(await window.validateActiveConfiguration(), true,
      'Explicit reference policy repairs the new receiver intent: ' +
      window.document.getElementById('config-message').textContent);
    assert.equal(window.document.querySelectorAll('[data-path="process.reference_synthesis.analysis_samples"]').length,
      1, 'Geometry refresh cannot leave a stale duplicate technical control');
    const compatibilityValues = Object.entries(FIELD_RULES).filter(([, rule]) => rule.readOnly)
      .map(([key]) => [key, key.split('.').reduce((value, part) => value?.[part], saved)]);
    change(query('process.data.cpi').querySelector('input'), '0.25');
    change(window.document.querySelector('.geometry-preset-counts select'), '8', 'change');
    window.document.querySelector('.geometry-preset-grid button').click();
    assert.equal(window.document.querySelectorAll('.geometry-channel-map button').length, 8);
    assert.equal(await window.validateActiveConfiguration(), false,
      'KrakenSDR must reject an 8-channel layout');
    assert.match(window.document.getElementById('config-message').textContent, /at most 5/);
    change(window.document.querySelector('.geometry-preset-counts select'), '4', 'change');
    window.document.querySelector('.geometry-preset-grid button').click();
    assert.equal(window.document.querySelectorAll('.geometry-channel-map button').length, 4);
    assert.equal(await window.validateActiveConfiguration(), true,
      window.document.getElementById('config-message').textContent);
    await window.saveConfiguration();
    assert.equal(saved.capture.device.channel_count, 4);
    assert.equal(saved.process.data.cpi, .25, 'The one frame setting writes the processor CPI');
    change(query('process.performance.fft_threads').querySelector('select'), '2', 'change');
    assert.equal(await window.validateActiveConfiguration(), true);
    await window.saveConfiguration();
    assert.equal(saved.process.performance.fft_threads, 2);
    change(query('process.performance.fft_threads').querySelector('select'), '0', 'change');
    assert.equal(await window.validateActiveConfiguration(), true);
    await window.saveConfiguration();
    assert.equal(saved.process.performance.fft_threads, 0, 'Auto must save numeric zero for the processor');
    for (const [key, value] of compatibilityValues)
      assert.deepEqual(key.split('.').reduce((item, part) => item?.[part], saved), value,
        `Hidden compatibility setting ${key} must survive browser saves`);
    assert.equal(saved.capture.device.heimdall.control_port, 8092);
    const savedKraken = clone(saved);
    window.switchDevice('Cr8');
    change(window.document.querySelector('.geometry-preset-counts select'), '8', 'change');
    window.document.querySelector('.geometry-preset-grid button').click();
    assert.equal(window.document.querySelectorAll('.geometry-channel-map button').length, 8);
    assert.equal(await window.validateActiveConfiguration(), true,
      'Dragon Labs CR-8 accepts 8-channel array layouts: ' +
      window.document.getElementById('config-message').textContent);
    await window.saveConfiguration();
    assert.equal(saved.capture.device.type, 'Cr8');
    assert.equal(saved.capture.device.channel_count, 8);
    saved = savedKraken;
    window.switchDevice('RspDuo');
    assert.equal(query('capture.device.type').querySelector('select').selectedOptions[0].textContent,
      'SDRplay RSPduo');
    assert.match(window.document.getElementById('config-message').textContent,
      /install the SDRplay API.*Receiver setup.*live adapter/i);
    assert.doesNotMatch(window.document.getElementById('config-message').textContent,
      /replay only/i);
    window.switchDevice('Usrp');
    assert.equal(query('capture.device.type').querySelector('select').selectedOptions[0].textContent,
      'Ettus USRP B210');
    assert.match(window.document.getElementById('config-message').textContent,
      /install its receiver software in Receiver setup/i);
    assert.doesNotMatch(window.document.getElementById('config-message').textContent,
      /replay only/i);
    assert.equal(await window.validateActiveConfiguration(), false,
      'The selected array intent remains visible and incompatible on paired input');
    assert.equal(query('capture.device.antenna').querySelectorAll('input').length, 2);
    let restartChecks = 0;
    const ordinaryFetch = window.fetch;
    window.fetch = async url => {
      if (url !== '/api/system/status') return ordinaryFetch(url);
      restartChecks++;
      const state = {serverId: 'before', loadedRevision: 'old', radar: 'receiving',
        lastFrameAt: Date.now() + 100, timestampConnections: 1,
        restart: restartChecks === 1 ? {state: 'command-complete', timestampConnections: 1} :
          {state: 'failed', message: 'Mock restart failed'}};
      return {ok: true, json: async () => state};
    };
    await assert.rejects(window.monitorRadarRestart({serverId: 'before'}), /Mock restart failed/);
    assert.equal(restartChecks, 2, 'Old advancing frames must not be accepted as restart success');
    window.fetch = ordinaryFetch;
    for (const profile of getDeviceProfiles()) {
      window.switchDevice(profile.type);
      assert.equal(window.document.querySelectorAll('.config-group summary b').length, 0,
        `${profile.type}: field-count badges must not return`);
      const fields = [...window.document.querySelectorAll('.config-field')];
      const paths = fields.map(field => field.dataset.path).filter(Boolean);
      for (const key of ['surveillance_workers', 'fft_threads']) {
        const select = query(`process.performance.${key}`).querySelector('select');
        assert.equal([...select.options].find(option => option.value === '0').textContent, 'Auto',
          `${profile.type}: automatic ${key} must be selectable`);
      }
      for (const [key, rule] of Object.entries(FIELD_RULES)) {
        if (rule.readOnly) assert.equal(query(key), null, `${profile.type}: unused ${key} must not appear`);
      }
      assert.equal(window.document.querySelector('[data-config-group="truth.ais"]'), null);
      const duplicates = [...new Set(paths.filter((path, index) => paths.indexOf(path) !== index))];
      assert.deepEqual(duplicates, [], `${profile.type}: duplicate settings ${JSON.stringify(duplicates)}`);
      const ids = [...window.document.querySelectorAll('[id]')].map(element => element.id);
      assert.equal(new Set(ids).size, ids.length, `${profile.type}: controls must have unique labels/IDs`);
      for (const field of fields) {
        const key = field.dataset.path;
        assert.ok(field.querySelector('label')?.htmlFor, `${profile.type}: ${key} needs an associated label`);
        if (FIELD_RULES[key]?.choices)
          assert.ok(field.querySelector('select'), `${profile.type}: ${key} should use a dropdown`);
      }
      for (const key of ['gain', 'gainReduction', 'gain_lna', 'gain_vga', 'serial', 'antenna', 'amp_enable']) {
        const field = query(`capture.device.${key}`);
        if (!field) continue;
        if ((profile.type === 'RspDuo' || profile.type === 'Cr8') && key === 'serial') {
          const serial = field.querySelector('input');
          assert.equal(serial.value, '', `An unselected ${profile.type} has no serial restriction`);
          assert.equal(serial.required, false, `The serial is optional when one ${profile.type} is connected`);
          assert.equal(field.querySelector('.array-inputs'), null,
            `One ${profile.type} serial identifies the receiver unit`);
          continue;
        }
        assert.deepEqual([...field.querySelectorAll('.array-inputs label > span')].map(label => label.textContent),
          [0, 1].map(channel => saved.process.reference_synthesis.channels.includes(channel) ?
            'Reference' : 'Surveillance'), `${profile.type}: ${key} labels preserve the explicit role intent`);
      }
      assert.equal(window.document.querySelectorAll('#settings-panel-capture .site-settings select').length, 2);
      assert.equal(window.document.querySelectorAll('#settings-panel-capture [data-site-action=add]').length, 2);
      if (!['Kraken', 'Cr8'].includes(profile.type)) assert.ok(query('process.reference_synthesis.mode'),
        'Incompatible saved intent remains editable for explicit repair');
    }
      // A background revision check must not recreate a clean editor while an
      // operator is focused in it. The explicit reload button remains the
      // opt-in boundary for applying the remote version.
      window.switchDevice('Kraken');
      const focusedFrequency = query('capture.fc').querySelector('input');
      focusedFrequency.focus();
      saved = clone(saved);
      saved.capture.fc += 1000;
      revision = 'external-change';
      Object.defineProperty(window.document, 'hidden', {configurable: true, value: false});
      await window.syncConfigurationFromServer();
      assert.strictEqual(query('capture.fc').querySelector('input'), focusedFrequency,
        'Config polling must preserve the focused form control');
      assert.strictEqual(window.document.activeElement, focusedFrequency,
        'Config polling must not reset focus');
      const reload = window.document.getElementById('config-reset');
      assert.equal(reload.textContent, 'Reload saved config');
      assert.equal(reload.disabled, false);
      reload.click();
      assert.notStrictEqual(query('capture.fc').querySelector('input'), focusedFrequency,
        'Explicit reload is allowed to rebuild the editor');
    const previousGet = window.Storage.prototype.getItem;
    const previousSet = window.Storage.prototype.setItem;
    try {
      window.Storage.prototype.getItem = () => { throw new Error('Storage disabled'); };
      window.Storage.prototype.setItem = () => { throw new Error('Storage disabled'); };
      window.renderEditor();
      assert.ok(window.document.getElementById('site-select-tx').options.length > 1);
    } finally {
      window.Storage.prototype.getItem = previousGet;
      window.Storage.prototype.setItem = previousSet;
    }
    assert.ok(query('capture.fc'), 'Primary tuning controls remain immediately available');
    assert.ok(query('capture.device.heimdall.host').closest('.settings-technical'),
      'Suite connection internals live under Technical controls');
    assert.ok(query('capture.device.heimdall.control_port').closest('.settings-technical'),
      'The Suite control port lives under Technical controls');
    window.setValue(['capture', 'device', 'heimdall', 'channel_gains'], [7.7, 7.7, 12.5, 3.7, 2.7]);
    window.setValue(['capture', 'device', 'heimdall', 'gain_control'], 'measured_per_channel');
    window.renderEditor();
    assert.equal(query('capture.device.heimdall.gain_control').querySelector('option:checked').textContent,
      'Automatic (7.7, 7.7, 12.5, 3.7, 2.7 dB selected)',
      'Automatic mode keeps its retained policy visible alongside the verified selected gains');
    assert.ok(window.document.querySelector('#settings-panel-array .geometry-reference-mode select'),
      'Array setup exposes the reference choice');
    assert.ok(window.document.querySelector('#settings-panel-array .kraken-geometry'),
      'Array setup has its own page');
    assert.ok(query('process.reference_synthesis.analysis_samples').closest('.settings-technical'));
    assert.ok(query('process.data.buffer').closest('.settings-technical'));
    assert.ok(window.document.querySelector('[role=tab][data-tab=network]'));
    window.switchDevice('Usrp');
    assert.ok(query('capture.device.subdev').closest('.settings-technical'));
    window.switchDevice('HackRF');
    for (const path of ['capture.device.gain_lna', 'capture.device.gain_vga', 'capture.device.amp_enable'])
      assert.equal(query(path).closest('[role=tabpanel]').id, 'settings-panel-capture',
        `Receiver settings contain ${path}`);
    window.switchDevice('Kraken');
    assert.ok(query('capture.device.heimdall.host'));
    assert.ok(query('capture.device.heimdall.control_port'));
    assert.ok(window.document.querySelector('#settings-panel-array .geometry-reference-mode select'));
    assert.equal(window.document.querySelectorAll('[data-path="process.reference_synthesis.mode"]').length, 0,
      'The unified editor must not duplicate reference controls');
    assert.ok(query('process.data.buffer'));
    window.applyComposite(config => window.KrakenGeometry.applyPreset(config, 'pentagon5'));
    window.renderEditor();
    for (const depth of [1, 2, 4, 8]) {
      window.setValue(['process', 'detection', 'integration_cpis'], Math.min(depth, 2));
      window.setValue(['process', 'detection', 'track_before_detect', 'enable'], depth > 2);
      window.setValue(['process', 'detection', 'track_before_detect', 'max_cpis'], Math.max(depth, 4));
      window.setValue(['process', 'tracker', 'initiate', 'M'], 4);
      window.setValue(['process', 'tracker', 'initiate', 'N'], depth === 1 ? 6 : 1 + depth * 3);
      window.setValue(['process', 'tracker', 'delete'], Math.max(1, depth - 1));
      window.renderEditor();
      assert.equal(await window.validateActiveConfiguration(), true, `feasible ${depth}-CPI browser admission: ` +
        window.document.getElementById('config-message').textContent);
      if (depth > 1) {
        window.setValue(['process', 'tracker', 'initiate', 'N'], depth * 3);
        window.renderEditor();
        assert.equal(await window.validateActiveConfiguration(), false, 'browser rejects overlapping-window policy');
        assert.equal(window.document.getElementById('config-save').disabled, true);
        assert.match(window.document.body.textContent,
          /Qualify initiation latency, continuity and false tracks in replay/);
        window.setValue(['process', 'tracker', 'initiate', 'N'], 1 + depth * 3);
        window.setValue(['process', 'tracker', 'delete'], depth - 2);
        window.renderEditor();
        assert.equal(await window.validateActiveConfiguration(), false, 'browser rejects insufficient coast horizon');
      }
    }
    // Regression: degraded live radar (e.g. B210 without antennas) must not trigger
    // a 130s restart hang, false stale banner, hidden GPU status, or ADS-B report hijack.
    const maxHoldHelp = query('display.max_hold_decay_db_per_second').querySelector('.config-field-copy small');
    assert.equal(maxHoldHelp.hidden, false, 'Max-hold decay help text must be visible so users know 0 holds and lower holds longer');
    assert.match(maxHoldHelp.textContent, /0 holds indefinitely/i);
    let capturedManualReport = null;
    window.VectorWarpReports = {
      classify: status => status?.adsb?.enabled && !status.adsb.online ?
        {code: 'ADSB_SOURCE_FAILED', component: 'adsb', stage: 'connect', severity: 'degraded', message: 'offline'} : null,
      classifyFailure: () => null,
      addSettingsEntry: (_target, ctx) => { capturedManualReport = ctx; },
      addContextAction: () => null
    };
    systemStatusOverride = {
      serverId: 'test-2', configRevision: revision, loadedRevision: revision,
      radar: 'degraded', processorFresh: true, timestampConnections: 2,
      lastFrameAt: Date.now() + 5000,
      restart: {state: 'command-complete', timestampConnections: 1},
      acceleration: {active: 'vulkan', device: 'Intel UHD Graphics'},
      clutterAcceleration: {active: 'cpu', reason: 'CPU clutter selected'},
      adsb: {enabled: true, online: false, sources: [{healthy: false, consecutive_failures: 149}]},
      featureDiagnostics: {
        trackingPerformance: {status: 'degraded', reasons: ['primary sustained 34 candidates for 0 operational tracks.']}
      },
      processor: {receiver: 'Usrp', input: 'live', state: 'live',
        receiverStartup: {status: 'accepted', readbackAvailable: true, selected: {}, sdk: {stages: {}}, requested: {}}},
      errors: [], message: null
    };
    await window.renderConfiguration();
    await window.refreshConfigDiagnostics();
    assert.doesNotMatch(window.document.getElementById('config-diagnostics').textContent, /Radar data is stale/i,
      'Degraded live radar must not display a false stale error');
    assert.match(window.document.getElementById('config-diagnostics').textContent,
      /primary sustained 34 candidates.*ADS-B source unavailable\./,
      'Degraded live radar with offline ADS-B must surface both causes so the banner matches Send report');
    assert.equal(capturedManualReport().incident.code, 'MANUAL_REPORT',
      'Settings manual "Report an issue" must not be hijacked into ADSB_SOURCE_FAILED');
    // Also verify browser/server clock skew (server clock 5 minutes behind browser) does not hang 130s.
    systemStatusOverride.lastFrameAt = Date.now() - 300000;
    await window.monitorRadarRestart({serverId: 'test-1', timestampConnections: 1, lastFrameAt: Date.now() - 305000}, revision);
    assert.match(window.document.getElementById('config-restart-label').textContent,
      /Radar restarted; new frames received/,
      'Restart monitor must confirm using server timestamps even under browser/server clock skew');
    systemStatusOverride = null;

    // Fix 4: Radar delay bin helpers render live km conversions on ambiguity & clutter delay bounds.
    saved = configurationForReceiver('Kraken');
    saved.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
      tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
    await window.renderConfiguration();
    const ambMinHelp = query('process.ambiguity.delayMin').querySelector('.config-field-copy small');
    const ambMaxHelp = query('process.ambiguity.delayMax').querySelector('.config-field-copy small');
    const clutterMinHelp = query('process.clutter.delayMin').querySelector('.config-field-copy small');
    const clutterMaxHelp = query('process.clutter.delayMax').querySelector('.config-field-copy small');
    for (const help of [ambMinHelp, ambMaxHelp, clutterMinHelp, clutterMaxHelp]) {
      assert.equal(help.hidden, false);
      assert.match(help.textContent, /bins ≈ .* km bistatic excess path/);
    }
    assert.match(ambMaxHelp.textContent, /km one-way/);
    change(query('process.ambiguity.delayMax').querySelector('input'), '800');
    assert.match(ambMaxHelp.textContent, /800 bins ≈ 119\.9 km bistatic excess path \(~60\.0 km one-way\)/);

    // Fix 5: RF channelizer inputs keep semantic labels instead of "RF channels N"; Gain mode gets explicit aria-label.
    const gainSelect = query('capture.device.heimdall.gain_control').querySelector('select');
    assert.equal(gainSelect.getAttribute('aria-label'), 'Gain mode');
    saved.process.multi_illuminator = {enabled: true, illuminators: [
      {id: 'ch0', enabled: true, standard: 'FM', frequency_hz: 90_500_000,
        occupied_bandwidth_hz: 200_000, output_sample_rate_hz: 300_000, filter_taps_per_phase: 24,
        transmitter: {name: 'FM Tx', latitude: 40.5, longitude: -80.1, altitude: 350}}
    ]};
    await window.renderConfiguration();
    const rfField = query('process.multi_illuminator.illuminators');
    assert.ok(rfField);
    for (const controlEl of rfField.querySelectorAll('input:not([type="hidden"]), select')) {
      const aria = controlEl.getAttribute('aria-label') || '';
      assert.doesNotMatch(aria, /^RF channels/i, `RF control must not fall back to generic label (${aria})`);
      assert.ok(controlEl.closest('label') || aria.length > 0, 'RF control keeps semantic label');
    }

    // Fix 6: matchesErrorPath & displayFieldErrors prevent underscore-sibling collisions while preserving child/indexed paths.
    assert.equal(window.matchesErrorPath('capture.device.gain must be non-negative', 'capture.device.gain'), true);
    assert.equal(window.matchesErrorPath('capture.device.gain must be non-negative', 'capture.device.gain_lna'), false);
    assert.equal(window.matchesErrorPath('capture.device.gain_lna must be finite', 'capture.device.gain'), false);
    assert.equal(window.matchesErrorPath('process.detection.track_before_detect.phase_coherent requires replay',
      'process.detection.track_before_detect.phase_coherent_policy'), false);
    assert.equal(window.matchesErrorPath('process.detection.track_before_detect.phase_coherent_policy invalid',
      'process.detection.track_before_detect.phase_coherent'), false);
    assert.equal(window.matchesErrorPath('process.data.max_queue exceeds bound', 'process.data.max_queue_mb'), false);
    assert.equal(window.matchesErrorPath('process.data.max_queue_mb exceeds bound', 'process.data.max_queue'), false);
    assert.equal(window.matchesErrorPath('truth.adsb.source invalid', 'truth.adsb.source_timeout'), false);
    assert.equal(window.matchesErrorPath('truth.adsb.source_timeout invalid', 'truth.adsb.source'), false);
    assert.equal(window.matchesErrorPath('process.tracker.initiate.N too small', 'process.tracker.initiate'), true);
    assert.equal(window.matchesErrorPath('capture.device.gain[0] invalid', 'capture.device.gain'), true);
    customValidateOverride = () => ({valid: false,
      errors: ['process.detection.track_before_detect.phase_coherent requires replay']});
    assert.equal(await window.validateActiveConfiguration(), false);
    assert.equal(query('process.detection.track_before_detect.phase_coherent').classList.contains('invalid'), true);
    assert.equal(query('process.detection.track_before_detect.phase_coherent_policy').classList.contains('invalid'), false,
      'Sibling phase_coherent_policy must not be highlighted when only phase_coherent fails');
    customValidateOverride = null;

    // Fix 7: Setup required note clears on manual-restart Save while migration history remains intact.
    saved.process.multi_illuminator.enabled = false;
    setupRequiredOverride = true;
    await window.renderConfiguration();
    assert.ok(window.document.querySelector('.config-setup-note [data-setup-required-note]'),
      'Setup required note renders before completion');
    assert.match(window.document.querySelector('.config-setup-note').textContent, /Setup required\./);
    const migDiv = window.document.createElement('div');
    migDiv.id = 'config-migration-history';
    window.document.querySelector('.config-setup-note').appendChild(migDiv);
    assert.equal(await window.validateActiveConfiguration(), true);
    assert.equal(await window.saveConfiguration(), true);
    assert.equal(window.document.querySelectorAll('.config-setup-note [data-setup-required-note]').length, 0,
      'Setup required note is removed once setup completes');
    assert.ok(window.document.getElementById('config-migration-history'),
      'Migration history stays intact inside .config-setup-note');

    // Fix 9: monitorRadarRestart fails fast when /api/system/status reports processor.state === 'error' and re-enables form.
    saved = configurationForReceiver('Usrp');
    saved.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
      tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
    restartAvailableOverride = true;
    await window.renderConfiguration();
    change(query('process.data.cpi').querySelector('input'), '0.6');
    let fastErrorChecks = 0;
    const prevFetch = window.fetch;
    window.fetch = async (url, options = {}) => {
      if (url === '/api/system/status') {
        fastErrorChecks++;
        return {ok: true, status: 200, headers: {get: () => null}, json: async () => (
          fastErrorChecks === 1 ?
            {serverId: 'usrp-fast-fail', radar: 'receiving', processor: {receiver: 'Usrp', state: 'live'}} :
            {serverId: 'usrp-fast-fail', radar: 'no-data',
              processor: {receiver: 'Usrp', state: 'error', message: 'UHD b210 USB transfer failed'}}
        )};
      }
      return prevFetch(url, options);
    };
    assert.equal(await window.saveConfiguration(), true, 'Save write succeeded before restart failed fast');
    assert.equal(fastErrorChecks, 2, 'readRadarState before save + 1 restart check fails fast instead of hanging 130s');
    assert.match(window.document.getElementById('config-message').textContent, /UHD b210 USB transfer failed/);
    assert.equal(query('process.data.cpi').querySelector('input').disabled, false,
      'Form controls re-enable cleanly after fast-fail restart error');
    await assert.rejects(
      window.monitorRadarRestart({serverId: 'usrp-fast-fail', processor: {state: 'error'}}),
      /UHD b210 USB transfer failed/);
    window.fetch = prevFetch;
    restartAvailableOverride = false;

    // Fix 11: addSettingsEntry refreshes lastReportingStatus on demand if still empty before polling runs.
    const freshDom = new JSDOM('<div id="configuration"></div>', {
      url: 'http://127.0.0.1:3000/display/configuration/', runScripts: 'outside-only'
    });
    const fw = freshDom.window;
    let statusRequests = 0;
    let capturedAsyncCtx = null;
    fw.liveApiUrl = value => value;
    fw.fetchStatusResource = (url, options) => fw.fetch(url, options);
    fw.rememberApiPort = () => {};
    fw.setInterval = () => 0;
    fw.VectorWarpSetupAssistant = {render() {}};
    fw.VectorWarpReports = {
      classify: () => null,
      addSettingsEntry: (_target, ctx) => { capturedAsyncCtx = ctx; },
      addContextAction: () => null
    };
    fw.fetch = async url => {
      const body = url === '/api/config' ? clone(saved) :
        url === '/api/config/capabilities' ? {editable: true, restartAvailable: false, fieldRules: FIELD_RULES,
          deviceProfiles: getDeviceProfiles()} :
        url === '/api/system/status' ? (++statusRequests, {
          serverId: 'fresh-usrp', radar: 'receiving',
          processor: {receiver: 'Usrp', state: 'live', sampleRate: 2_000_000}
        }) : {};
      return {ok: true, status: 200, headers: {get: () => null}, json: async () => clone(body)};
    };
    for (const file of ['processing_capabilities', 'config_profiles', 'kraken_geometry', 'config_ui'])
      fw.eval(fs.readFileSync(path.join(__dirname, '../../html/js', `${file}.js`), 'utf8'));
    fw.refreshConfigDiagnostics = async () => {};
    await fw.renderConfiguration();
    assert.equal(statusRequests, 0, 'Precondition: polling has not fetched status yet');
    const resolvedReportCtx = await capturedAsyncCtx();
    assert.equal(statusRequests, 1, 'Opening manual report before status poll fetches /api/system/status');
    assert.equal(resolvedReportCtx.status.serverId, 'fresh-usrp');
    freshDom.window.close();

    // Issue #248: NetworkIQ Save & Restart must confirm once the restarted processor is listening
    // for an external GNU Radio / IQ sender instead of stalling 130s waiting for radar frames.
    const clearBgTimers = () => {
      for (const key of ['blah2ConfigSyncTimer', 'blah2DiagnosticsTimer', 'blah2UpstreamStatusTimer']) {
        if (window[key]) { window.clearInterval(window[key]); window[key] = null; }
      }
    };
    const prevRefreshDiag = window.refreshConfigDiagnostics;
    window.refreshConfigDiagnostics = async () => {};
    saved = configurationForReceiver('NetworkIQ');
    saved.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
      tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
    restartAvailableOverride = true;
    await window.renderConfiguration();
    clearBgTimers();
    change(query('process.data.cpi').querySelector('input'), '0.6');
    let netChecks = 0;
    const prevNetFetch = window.fetch;
    window.fetch = async (url, options = {}) => {
      if (url === '/api/system/status') {
        netChecks++;
        if (netChecks === 1) {
          return {ok: true, status: 200, headers: {get: () => null}, json: async () => ({
            serverId: 'net-before', loadedRevision: revision, radar: 'no-data',
            processorFresh: false, processor: null, lastFrameAt: null, timestampConnections: 0
          })};
        }
        return {ok: true, status: 200, headers: {get: () => null}, json: async () => ({
          serverId: 'net-after', loadedRevision: revision, radar: 'no-data',
          processorFresh: true, lastFrameAt: null, timestampConnections: 0,
          restart: {state: 'idle'},
          processor: {
            input: 'live', receiver: 'NetworkIQ', state: 'live',
            sampleRate: saved.capture.fs, frequency: saved.capture.fc, receivedAt: Date.now(),
            receiverHealth: {
              receiver: 'NetworkIQ', format: 'gnuradio', timing: 'unverified',
              receiving: false, warmingUp: false, rateMismatch: false,
              reason: 'Waiting for a single sender'
            }
          }
        })};
      }
      return prevNetFetch(url, options);
    };
    assert.equal(await window.saveConfiguration(), true, 'NetworkIQ save & restart succeeds while waiting for sender');
    assert.equal(netChecks, 2, 'NetworkIQ confirms listening immediately instead of timing out after 130s');
    assert.match(window.document.getElementById('config-restart-label').textContent,
      /Network IQ is listening \(Waiting for a single sender\)/);
    assert.match(window.document.getElementById('config-message').textContent,
      /Network IQ is listening \(Waiting for a single sender\)\. Start your GNU Radio flowgraph or IQ sender/);
    assert.equal(window.document.getElementById('config-message').className.includes('success'), true);
    // Rate-mismatch or framing/conflict error resolves immediately with warning (never masked as green success).
    for (const [label, health] of [
      ['rate-mismatch', {receiver: 'NetworkIQ', format: 'gnuradio', timing: 'unverified',
        receiving: false, warmingUp: true, rateMismatch: true,
        reason: 'Incoming IQ rate unstable or different from configured rate'}],
      ['framing-error', {receiver: 'NetworkIQ', format: 'gnuradio', timing: 'unverified',
        receiving: false, warmingUp: false, rateMismatch: false,
        reason: 'Check GNU Radio vector length and disable tags'}]
    ]) {
      let warnChecks = 0;
      change(query('process.data.cpi').querySelector('input'), label === 'rate-mismatch' ? '0.5' : '0.6');
      window.fetch = async (url, options = {}) => {
        if (url !== '/api/system/status') return prevNetFetch(url, options);
        warnChecks++;
        return {ok: true, status: 200, headers: {get: () => null}, json: async () => (
          warnChecks === 1 ? {serverId: `before-${label}`, loadedRevision: revision, radar: 'no-data',
            processorFresh: false, processor: null, lastFrameAt: null, timestampConnections: 0} : {
            serverId: `after-${label}`, loadedRevision: revision, radar: 'no-data',
            processorFresh: true, lastFrameAt: null, timestampConnections: 0, restart: {state: 'idle'},
            processor: {
              input: 'live', receiver: 'NetworkIQ', state: 'live',
              sampleRate: saved.capture.fs, frequency: saved.capture.fc, receivedAt: Date.now(),
              receiverHealth: health
            }
          }
        )};
      };
      assert.equal(await window.saveConfiguration(), true, `${label}: save completes without 130s stall`);
      assert.equal(warnChecks, 2, `${label}: resolves immediately`);
      assert.equal(window.document.getElementById('config-message').className.includes('warning'), true,
        `${label}: input degradation must surface as warning, not green success`);
      assert.match(window.document.getElementById('config-message').textContent, /Network IQ input needs attention/);
      assert.match(window.document.getElementById('config-restart-label').textContent, /Network IQ input warning/);
    }
    // In-place command-complete requires matching loadedRevision AND positive startedAt < receivedAt.
    let cmdChecks = 0;
    const baseStarted = Date.now() - 100;
    window.fetch = async (url, options = {}) => {
      if (url !== '/api/system/status') return prevNetFetch(url, options);
      cmdChecks++;
      if (cmdChecks === 1) {
        return {ok: true, status: 200, headers: {get: () => null}, json: async () => ({
          serverId: 'same-api', loadedRevision: 'stale-rev', radar: 'no-data',
          processorFresh: true, lastFrameAt: null, timestampConnections: 0,
          restart: {state: 'command-complete', startedAt: baseStarted},
          processor: {input: 'live', receiver: 'NetworkIQ', state: 'live',
            sampleRate: saved.capture.fs, frequency: saved.capture.fc, receivedAt: baseStarted + 50,
            receiverHealth: {receiver: 'NetworkIQ', format: 'gnuradio', receiving: false, reason: 'Waiting for a single sender'}}
        })};
      }
      if (cmdChecks === 2) {
        return {ok: true, status: 200, headers: {get: () => null}, json: async () => ({
          serverId: 'same-api', loadedRevision: revision, radar: 'no-data',
          processorFresh: true, lastFrameAt: null, timestampConnections: 0,
          restart: {state: 'command-complete', startedAt: 0},
          processor: {input: 'live', receiver: 'NetworkIQ', state: 'live',
            sampleRate: saved.capture.fs, frequency: saved.capture.fc, receivedAt: baseStarted + 60,
            receiverHealth: {receiver: 'NetworkIQ', format: 'gnuradio', receiving: false, reason: 'Waiting for a single sender'}}
        })};
      }
      return {ok: true, status: 200, headers: {get: () => null}, json: async () => ({
        serverId: 'same-api', loadedRevision: revision, radar: 'no-data',
        processorFresh: true, lastFrameAt: null, timestampConnections: 0,
        restart: {state: 'command-complete', startedAt: baseStarted},
        processor: {input: 'live', receiver: 'NetworkIQ', state: 'live',
          sampleRate: saved.capture.fs, frequency: saved.capture.fc, receivedAt: baseStarted + 120,
          receiverHealth: {receiver: 'NetworkIQ', format: 'gnuradio', receiving: false, reason: 'Waiting for a single sender'}}
      })};
    };
    const cmdOutcome = await window.monitorRadarRestart({serverId: 'same-api', processor: {receivedAt: baseStarted - 50}});
    assert.equal(cmdChecks, 3, 'command-complete must reject stale loadedRevision and missing startedAt before accepting fresh post-restart telemetry');
    assert.equal(cmdOutcome?.waitingForSender, true);
    assert.equal(cmdOutcome?.inputWarning, false);
    // Reject mismatched sampleRate, frequency, format, restartActive, processorFresh:false, and fail fast on NetworkIQ error.
    for (const [label, badStatus] of [
      ['bad-fs', {serverId: 'n2', loadedRevision: revision, radar: 'no-data', processorFresh: true, restart: {state: 'idle'},
        processor: {input: 'live', receiver: 'NetworkIQ', state: 'live', sampleRate: saved.capture.fs + 1000, frequency: saved.capture.fc, receivedAt: Date.now(),
          receiverHealth: {receiver: 'NetworkIQ', format: 'gnuradio', receiving: false, reason: 'Waiting for a single sender'}}}],
      ['bad-fc', {serverId: 'n2', loadedRevision: revision, radar: 'no-data', processorFresh: true, restart: {state: 'idle'},
        processor: {input: 'live', receiver: 'NetworkIQ', state: 'live', sampleRate: saved.capture.fs, frequency: saved.capture.fc + 1000, receivedAt: Date.now(),
          receiverHealth: {receiver: 'NetworkIQ', format: 'gnuradio', receiving: false, reason: 'Waiting for a single sender'}}}],
      ['bad-format', {serverId: 'n2', loadedRevision: revision, radar: 'no-data', processorFresh: true, restart: {state: 'idle'},
        processor: {input: 'live', receiver: 'NetworkIQ', state: 'live', sampleRate: saved.capture.fs, frequency: saved.capture.fc, receivedAt: Date.now(),
          receiverHealth: {receiver: 'NetworkIQ', format: 'pairs', receiving: false, reason: 'Waiting for a single sender'}}}],
      ['stale-telemetry', {serverId: 'n2', loadedRevision: revision, radar: 'no-data', processorFresh: false, restart: {state: 'idle'},
        processor: {input: 'live', receiver: 'NetworkIQ', state: 'live', sampleRate: saved.capture.fs, frequency: saved.capture.fc, receivedAt: Date.now(),
          receiverHealth: {receiver: 'NetworkIQ', format: 'gnuradio', receiving: false, reason: 'Waiting for a single sender'}}}],
      ['restart-running', {serverId: 'n2', loadedRevision: revision, radar: 'no-data', processorFresh: true, restart: {state: 'running'},
        processor: {input: 'live', receiver: 'NetworkIQ', state: 'live', sampleRate: saved.capture.fs, frequency: saved.capture.fc, receivedAt: Date.now(),
          receiverHealth: {receiver: 'NetworkIQ', format: 'gnuradio', receiving: false, reason: 'Waiting for a single sender'}}}],
      ['receiving-no-frame', {serverId: 'n2', loadedRevision: revision, radar: 'no-data', processorFresh: true, lastFrameAt: null, restart: {state: 'idle'},
        processor: {input: 'live', receiver: 'NetworkIQ', state: 'live', sampleRate: saved.capture.fs, frequency: saved.capture.fc, receivedAt: Date.now(),
          receiverHealth: {receiver: 'NetworkIQ', format: 'gnuradio', receiving: true, reason: ''}}}]
    ]) {
      let guardChecks = 0;
      window.fetch = async (url, options = {}) => {
        if (url !== '/api/system/status') return prevNetFetch(url, options);
        guardChecks++;
        return {ok: true, status: 200, headers: {get: () => null}, json: async () => (
          guardChecks === 1 ? badStatus : {
            serverId: 'n2', loadedRevision: revision, radar: 'no-data',
            restart: {state: 'failed', message: `rejected:${label}`}
          }
        )};
      };
      await assert.rejects(window.monitorRadarRestart({serverId: 'n1'}), new RegExp(`rejected:${label}`));
      assert.equal(guardChecks, 2, `${label} must not falsely confirm NetworkIQ restart`);
    }
    // NetworkIQ processor error (e.g. ZMQ bind port busy) fails fast.
    window.fetch = async (url, options = {}) => {
      if (url !== '/api/system/status') return prevNetFetch(url, options);
      return {ok: true, status: 200, headers: {get: () => null}, json: async () => ({
        serverId: 'n-err', loadedRevision: revision, radar: 'no-data', processorFresh: true,
        restart: {state: 'idle'},
        processor: {input: 'live', receiver: 'NetworkIQ', state: 'error',
          error: 'Network IQ port busy, select a different loopback port'}
      })};
    };
    await assert.rejects(window.monitorRadarRestart({serverId: 'n1'}), /Network IQ port busy/);
    // vwiq:// enforces station match and replay mode with dormant NetworkIQ must not early-resolve.
    saved.capture.device.endpoint = 'vwiq://127.0.0.1:5555/station-a';
    await window.renderConfiguration();
    clearBgTimers();
    let vwiqChecks = 0;
    window.fetch = async (url, options = {}) => {
      if (url !== '/api/system/status') return prevNetFetch(url, options);
      vwiqChecks++;
      return {ok: true, status: 200, headers: {get: () => null}, json: async () => ({
        serverId: 'n-vwiq', loadedRevision: revision, radar: 'no-data', processorFresh: true, restart: {state: 'idle'},
        processor: {input: 'live', receiver: 'NetworkIQ', state: 'live',
          sampleRate: saved.capture.fs, frequency: saved.capture.fc, receivedAt: Date.now(),
          receiverHealth: {receiver: 'NetworkIQ', format: 'vwiq', station: vwiqChecks === 1 ? 'wrong-station' : 'station-a',
            receiving: false, reason: 'Waiting for a single sender'}}
      })};
    };
    const vwiqOutcome = await window.monitorRadarRestart({serverId: 'n1'});
    assert.equal(vwiqChecks, 2, 'vwiq station mismatch must be rejected before accepting matching station');
    assert.equal(vwiqOutcome?.waitingForSender, true);
    // Replay mode with dormant NetworkIQ device must never early-confirm on waiting status.
    saved.capture.replay = {...saved.capture.replay, state: true, file: '/tmp/test.blah2iq'};
    await window.renderConfiguration();
    clearBgTimers();
    let replayNetChecks = 0;
    window.fetch = async (url, options = {}) => {
      if (url !== '/api/system/status') return prevNetFetch(url, options);
      replayNetChecks++;
      return {ok: true, status: 200, headers: {get: () => null}, json: async () => (
        replayNetChecks === 1 ? {
          serverId: 'n-replay', loadedRevision: revision, radar: 'no-data', processorFresh: true, restart: {state: 'idle'},
          processor: {input: 'live', receiver: 'NetworkIQ', state: 'live',
            sampleRate: saved.capture.fs, frequency: saved.capture.fc, receivedAt: Date.now(),
            receiverHealth: {receiver: 'NetworkIQ', format: 'vwiq', station: 'station-a', receiving: false, reason: 'Waiting for a single sender'}}
        } : {serverId: 'n-replay', loadedRevision: revision, radar: 'no-data', restart: {state: 'failed', message: 'replay-required-frames'}}
      )};
    };
    await assert.rejects(window.monitorRadarRestart({serverId: 'n-vwiq'}), /replay-required-frames/);
    assert.equal(replayNetChecks, 2, 'Replay mode must ignore dormant NetworkIQ waiting status');
    window.fetch = prevNetFetch;
    window.refreshConfigDiagnostics = prevRefreshDiag;
    restartAvailableOverride = false;

    console.log('Browser DOM tests passed: all-device layout, save validation and disjoint temporal admission.');
  } finally { window.close(); }
})().catch(error => { console.error(error); process.exitCode = 1; });
