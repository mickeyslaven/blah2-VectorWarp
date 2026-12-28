const assert = require('node:assert/strict');
const test = require('node:test');
const {JSDOM} = require('./jsdom');
const {render, recordingEstimate, searchWindow, searchWindowLimits, gpuActive, receiverHardwareReady,
  wizardChecks, ambiguityNeedsAdaptation} = require('../../html/js/setup_assistant.js');
const {configurationForReceiver, setupDefaults} = require('../../api/config-store');
const {getDeviceProfiles, validateConfig} = require('../../api/config-manager');

test('recording estimates distinguish compact Kraken clips from portable recordings', () => {
  const config = {capture: {fs: 2_400_000, device: {type: 'Kraken', channel_count: 5,
    heimdall: {host:'127.0.0.1',port:5000}},
    aircraft_clips: {pre_seconds: 2, post_seconds: 2}}};
  const estimate = recordingEstimate(config);
  assert.equal(estimate.manualPerSecond, 96_000_000);
  assert.equal(estimate.manualHour, 345_600_000_000);
  assert.equal(estimate.clipPerSecond, 24_000_000);
  assert.equal(estimate.clip, 96_000_000);
  assert.equal(estimate.clipLabel, 'Compact native 8-bit Kraken IQ');
});

test('recorded topology overrides live setup, channel count and clip format', () => {
  for (const type of ['Kraken', 'Usrp', 'RspDuo', 'HackRF']) {
    const config = configurationForReceiver(type);
    config.capture.replay = {...config.capture.replay,state:true,channel_count:5,
      reference_mode:'array_eigenbeam',reference_channel:0,
      reference_channels:[0,1,2,3,4],surveillance_channels:[0,1,2,3,4]};
    const before = JSON.stringify(config), dom = new JSDOM('<div id="assistant"></div>');
    const target = dom.window.document.getElementById('assistant');
    const profiles = [{type,liveAvailable:false}];
    assert.equal(wizardChecks(config,profiles)[0].complete,true);
    assert.equal(recordingEstimate(config).manualPerSecond,config.capture.fs*5*8);
    assert.equal(recordingEstimate(config).clipLabel,'Portable float32 IQ');
    render(target,{getConfig:()=>config,receiverProfiles:()=>profiles,
      discoverReceivers(){throw new Error('Replay must not discover or select live hardware');}});
    assert.match(target.textContent,/Recorded input · 5 channels/);
    assert.match(target.textContent,/unavailable during replay/);
    assert.equal(target.querySelector('[data-start-setup]'),null);
    assert.equal(JSON.stringify(config),before);
    dom.window.close();
  }
});

test('automatic search window conservatively covers range and target speed', () => {
  const result = searchWindow({capture: {fs: 2_400_000, fc: 509_000_000}}, 50, 300);
  assert.equal(result.delayMax, 801);
  assert.equal(result.dopplerMax, 1020);
  assert.ok(Math.abs(result.kmPerBin - 0.124913524) < 1e-9);
});

test('automatic search window rejects incomplete setup', () => {
  assert.equal(searchWindow({capture: {}}, 50, 300), null);
});

test('GPU status recognizes both staged and fully resident Vulkan processing', () => {
  assert.equal(gpuActive({active: 'vulkan', state: 'ready'}), true);
  assert.equal(gpuActive({active: 'vulkan-resident', state: 'ready'}), true);
  assert.equal(gpuActive({active: 'cpu', state: 'ready'}), false);
});

test('assistant recognizes every supported SDR profile and refuses unavailable software', () => {
  for (const profile of getDeviceProfiles()) {
    if (profile.type === 'Unconfigured') continue;
    const config = configurationForReceiver(profile.type);
    if (profile.type === 'HackRF') config.capture.device.serial = ['abc123', 'def456'];
    config.location.rx = {name: 'Receiver', latitude: 1, longitude: 1, altitude: 1};
    config.location.tx = {name: 'Transmitter', latitude: 2, longitude: 2, altitude: 2};
    const readyProfile = {...profile, liveAvailable: true};
    assert.equal(wizardChecks(config, [readyProfile])[0].complete, true, profile.type);
    assert.equal(wizardChecks(config, [{...profile, liveAvailable: false}])[0].complete, false,
      `${profile.type} cannot finish when its live adapter is unavailable`);
  }
});

test('assistant identifies receiver-specific hardware requirements', () => {
  assert.equal(receiverHardwareReady({type: 'Kraken', heimdall: {
    host: '127.0.0.1', port: 8091, control_port: 8092}}), true);
  assert.equal(receiverHardwareReady({type: 'RspDuo', serial: ''}), true,
    'RSPduo may use the first discovered receiver');
  assert.equal(receiverHardwareReady({type: 'Usrp', address: 'type=b200', subdev: 'A:A A:B'}), true);
  assert.equal(receiverHardwareReady({type: 'HackRF', serial: ['abc123', 'def456']}), true);
  assert.equal(receiverHardwareReady({type: 'HackRF', serial: [
    'REFERENCE_DEVICE_SERIAL_NUMBER', 'SURVEILLANCE_DEVICE_SERIAL_NUMBER']}), false);
});

test('assistant opens a guided tabbed wizard, saves each step and applies helpers', async () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const config = {capture: {fc: 509_000_000, fs: 2_400_000,
    device: {type: 'Kraken', channel_count: 5, heimdall: {
      host: '127.0.0.1', port: 8091, control_port: 8092, gain_control: 'fixed'}},
    aircraft_clips: {pre_seconds: 2, post_seconds: 2}},
  process: {data: {cpi: .5}, detection: {enable: true}, tracker: {enable: true},
    ambiguity: {delayMin: 0, delayMax: 100, dopplerMin: -100, dopplerMax: 100},
    clutter: {followAmbiguity: false}}, truth: {adsb: {}},
  location: {rx: {name: 'Receiver', latitude: 1, longitude: 1, altitude: 1},
    tx: {name: 'Transmitter', latitude: 2, longitude: 2, altitude: 2}}};
  const writes = [], modes = [], target = dom.window.document.getElementById('assistant');
  const api = {getConfig: () => config, mode: () => 'simple', setMode: value => modes.push(value),
    set: (path, value) => { writes.push([path.join('.'), value]);
      let cursor = config; for (const key of path.slice(0, -1)) cursor = cursor[key]; cursor[path.at(-1)] = value; },
    receiverProfiles: () => [{type: 'Kraken', label: 'KrakenSDR'}], switchReceiver() {},
    discoverReceivers: async () => [],
    saveStep: async () => true, save: async () => true,
    refresh: () => render(target, api), refreshEditor: () => render(target, api)};
  render(target, api);
  assert.equal(target.querySelectorAll('.setup-card').length, 0,
    'The assistant no longer duplicates settings as a card wall');
  assert.match(target.textContent, /setup steps ready/i);
  assert.equal(target.querySelectorAll('[data-mode]').length, 0);
  assert.deepEqual(modes, []);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.ok(target.querySelector('.setup-wizard'), 'Start setup opens a modal wizard');
  assert.equal(target.querySelectorAll('[data-wizard-step]').length, 6);
  target.querySelector('[data-wizard-step="0"]').click();
  assert.equal(target.querySelectorAll('[data-receiver-field]').length, 0,
    'Beginner setup must not expose receiver host, port, serial, or subdevice overrides');
  assert.match(target.querySelector('[data-wizard-receiver]').title,
    /detected receivers are selected automatically/i);
  assert.doesNotMatch(target.querySelector('.setup-wizard-content').textContent,
    /detected receivers are selected automatically/i,
    'Receiver setup help is available without a permanent explanation paragraph');
  assert.equal(target.querySelector('[data-wizard-step="0"]').disabled, false,
    'A completed receiver step remains directly selectable');
  assert.equal(target.querySelector('[data-wizard-step="1"]').disabled, false,
    'A completed tuning step remains directly selectable');
  assert.equal(target.querySelector('[data-wizard-step="3"]').disabled, false,
    'A completed radar step remains directly selectable even when an earlier site step is active');
  assert.equal(target.querySelector('[data-wizard-step="4"]').disabled, false,
    'The next incomplete step is directly selectable once earlier sections are ready');
  target.querySelector('[data-wizard-step="3"]').click();
  assert.match(target.querySelector('.setup-wizard-content').textContent, /radar search/i);
  assert.equal(target.querySelector('[data-wizard-range]').value, '6.2');
  assert.equal(target.querySelector('[data-wizard-speed]').value, '28');
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(config.process.ambiguity.delayMax, 100, 'Untouched valid Step 3 preserves ambiguity without drift');
  target.querySelector('[data-wizard-back]').click();
  target.querySelector('[data-wizard-range]').value = '50';
  target.querySelector('[data-wizard-speed]').value = '300';
  target.querySelector('[data-wizard-range]').dispatchEvent(new dom.window.Event('input'));
  target.querySelector('[data-wizard-next]').click();
  assert.ok(writes.some(([path, value]) => path === 'process.ambiguity.delayMax' && value === 801));
  assert.ok(target.querySelector('.setup-wizard'), 'The next guided step remains in the wizard');
  await new Promise(resolve => setImmediate(resolve));
  assert.match(target.querySelector('.setup-wizard-content').textContent, /review storage/i);
  assert.equal(target.querySelectorAll('[data-wizard-automatic]').length, 0,
    'Recommended automatic choices are kept on the final page');
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  const automatic = [...target.querySelectorAll('[data-wizard-automatic]')];
  assert.equal(automatic.length, 4);
  assert.ok(automatic.every(input => input.checked), 'Every automatic feature defaults on');
  assert.equal(target.querySelectorAll('.setup-wizard-options .setup-recommended').length, 4,
    'Every automatic feature is labeled RECOMMENDED');
  assert.equal(target.querySelector('.setup-wizard-automatic').open, false,
    'Automatic features use a compact final-page dropdown');
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  for (const path of ['process.detection.enable', 'process.tracker.enable',
    'truth.adsb.enabled', 'capture.aircraft_clips.enabled'])
    assert.ok(writes.some(([written, value]) => written === path && value === true),
      `${path} is applied from the recommended defaults`);
});

test('failed setup shows the concrete save recovery action inside the modal', async () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  const config = configurationForReceiver('Usrp');
  config.location = {rx: {name: 'Fixture receiver', latitude: 1, longitude: 2, altitude: 10},
    tx: {name: 'Fixture transmitter', latitude: 1.2, longitude: 2.1, altitude: 100}};
  const api = {getConfig: () => config, receiverProfiles: getDeviceProfiles, set() {},
    discoverReceivers: async () => [], save: async () => false,
    saveError: () => 'Receiver disconnected. Reconnect the USB cable, then save again.',
    refresh: () => render(target, api)};
  render(target, api); target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  target.querySelector('[data-wizard-step="5"]').click();
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.match(target.querySelector('.setup-wizard-error').textContent, /Reconnect the USB cable/);
  assert.equal(dom.window.document.activeElement, target.querySelector('.setup-wizard-error'),
    'Failed saves bring the recovery message into keyboard focus');
  assert.equal(target.querySelector('[data-wizard-next]').disabled, false, 'Failure can be retried');
  target.querySelector('[data-wizard-close]').click();
  assert.equal(dom.window.document.activeElement, target.querySelector('[data-start-setup]'));
  dom.window.close();
});

test('assistant automatically selects one discovered supported receiver', async () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  const config = configurationForReceiver('Usrp');
  config.capture.device.type = 'Unconfigured';
  let selected = null;
  const profiles = getDeviceProfiles().map(profile => ({...profile, liveAvailable: true}));
  const api = {getConfig: () => config, mode: () => 'simple', setMode() {}, set() {},
    receiverProfiles: () => profiles, discoverReceivers: async () => [
      {type: 'Usrp', label: 'Ettus USRP'}],
    switchReceiver: type => { selected = type; Object.assign(config,
      configurationForReceiver(type)); }, saveStep: async () => true, save: async () => true,
    refresh: () => render(target, api)};
  render(target, api);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(selected, 'Usrp');
  assert.equal(config.capture.device.type, 'Usrp');
  assert.match(target.textContent, /detected and selected automatically/i);
  target.querySelector('[data-wizard-close]').click();
  dom.window.close();
});

test('a delayed B210 scan cannot replace a manual Network IQ selection', async () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  const config = setupDefaults();
  const profiles = getDeviceProfiles().map(profile => ({...profile, liveAvailable:true}));
  let resolveScan, scans = 0;
  const switches = [];
  const api = {getConfig: () => config, receiverProfiles: () => profiles,
    discoverReceivers: () => { scans++; return new Promise(resolve => { resolveScan = resolve; }); },
    switchReceiver: type => { switches.push(type); Object.assign(config,configurationForReceiver(type)); },
    refresh: () => render(target, api)};
  api.refresh();
  target.querySelector('[data-start-setup]').click();
  assert.equal(scans,1);
  Object.assign(config,configurationForReceiver('NetworkIQ'));
  config.capture.device.endpoint = 'gnuradio://127.0.0.1:6400';
  resolveScan([{type:'Usrp',label:'B210'}]);
  await new Promise(resolve => setImmediate(resolve));
  assert.deepEqual(switches,[]);
  assert.equal(config.capture.device.type,'NetworkIQ');
  assert.equal(target.querySelector('dialog'),null);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(scans,1,'An existing network input skips USB discovery');
  target.querySelector('[data-wizard-step="0"]').click();
  assert.equal(target.querySelector('[data-receiver-field="endpoint"]').value,config.capture.device.endpoint);
  assert.match(target.querySelector('dialog').textContent,/no gain settings.*manual channel roles/);
  target.querySelector('[data-wizard-close]').click();
  dom.window.close();
});

test('Review setup opens the unlocked final page when essentials are ready', async () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  const config = configurationForReceiver('Kraken');
  config.location.rx = {name: 'Receiver', latitude: 1, longitude: 1, altitude: 1};
  config.location.tx = {name: 'Transmitter', latitude: 2, longitude: 2, altitude: 2};
  const api = {getConfig: () => config, mode: () => 'simple', setMode() {}, set() {},
    receiverProfiles: () => [{type: 'Kraken', label: 'KrakenSDR', liveAvailable: true}],
    discoverReceivers: async () => [], switchReceiver() {}, saveStep: async () => true,
    save: async () => true, refresh: () => render(target, api)};
  render(target, api);
  assert.equal(target.querySelector('[data-start-setup]').textContent, 'Review setup');
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.match(target.querySelector('.setup-wizard-content').textContent, /Review setup/);
  assert.equal(target.querySelector('[data-wizard-step="5"]').disabled, false);
  assert.equal(target.querySelectorAll('[data-wizard-automatic]:checked').length, 2,
    'Review setup preserves Kraken saved defaults (detection & tracker on, ADS-B & clips off)');
});

test('assistant uses one compact summary without a second settings mode', () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  render(target, {getConfig: () => ({capture: {device: {type: 'Kraken'}}}),
    mode: () => 'advanced', setMode() {}, openTab() {}, set() {}, refresh() {}, refreshEditor() {},
    receiverProfiles: () => [], discoverReceivers: async () => [],
    switchReceiver() {}, saveStep() {}, save() {}});
  assert.equal(target.querySelectorAll('.setup-card').length, 0);
  assert.equal(target.querySelectorAll('[data-mode]').length, 0);
  assert.ok(target.querySelector('.setup-assistant-summary'));
});

test('Cancel restores pre-wizard draft and receiver conflicts offer one-click adaptation', async () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  let config = configurationForReceiver('Usrp');
  config.capture.fs = 30_720_000;
  config.capture.fc = 550_000_000;
  config.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
    tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
  config.process.multi_illuminator = {enabled: true, illuminators: [{
    id: 'lane-1', enabled: true, frequency_hz: 551_000_000,
    occupied_bandwidth_hz: 5_380_000, output_sample_rate_hz: 6_144_000, filter_taps_per_phase: 64
  }]};
  const profiles = getDeviceProfiles().map(p => ({...p, liveAvailable: true}));
  let restored = null;
  const api = {
    getConfig: () => config,
    receiverProfiles: () => profiles,
    set: (path, value) => {
      let cur = config;
      for (const key of path.slice(0, -1)) cur = cur[key];
      cur[path.at(-1)] = value;
    },
    switchReceiver: type => {
      const p = profiles.find(item => item.type === type);
      config.capture.device = JSON.parse(JSON.stringify(p.device));
      config.capture.fs = p.sampleRate;
      render(target, api);
    },
    restoreDraft: snapshot => { restored = snapshot; config = JSON.parse(JSON.stringify(snapshot)); render(target, api); },
    discoverReceivers: async () => [],
    saveStep: async () => true, save: async () => true,
    refresh: () => render(target, api)
  };
  render(target, api);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  target.querySelector('[data-wizard-step="0"]').click();
  const select = target.querySelector('[data-wizard-receiver]');
  select.value = 'Kraken';
  select.dispatchEvent(new dom.window.Event('change'));
  assert.ok(target.querySelector('[data-wizard-adapt-receiver]'),
    'Incompatible wideband lanes after switching to Kraken offer one-click adaptation');
  target.querySelector('[data-wizard-adapt-receiver]').click();
  assert.equal(config.process.multi_illuminator.enabled, false,
    'Adapting receiver settings disables incompatible wideband lanes cleanly');
  target.querySelector('[data-wizard-close]').click();
  assert.ok(restored, 'Cancel invokes restoreDraft');
  assert.equal(config.capture.device.type, 'Usrp', 'Cancel restores original receiver');
  assert.equal(config.process.multi_illuminator.enabled, true, 'Cancel restores original multi-illuminator state');
  dom.window.close();
});

test('high-carrier S-band B210 Step 3 defaults to feasible km range, validates cleanly and preserves draft on error', async () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  const config = configurationForReceiver('Usrp');
  config.capture.fc = 2_330_210_000;
  config.capture.fs = 2_000_000;
  config.process.data.cpi = 0.75;
  config.process.ambiguity = {delayMin: -500, delayMax: 801, dopplerMin: -4670, dopplerMax: 4670};
  config.process.detection.minDelay = 400;
  config.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
    tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
  const limits = searchWindowLimits(config, 300, 0.75);
  assert.equal(limits.valid, true);
  assert.equal(limits.dopplerMax, 4670);
  // Overlapped batch-CAF unblocks S-band beyond H-1 (213) up to the 64800-point FFT ceiling.
  assert.ok(limits.maxDelayBins > 60000, `expected overlapped maxDelayBins > 60000, got ${limits.maxDelayBins}`);
  assert.equal(ambiguityNeedsAdaptation(config), false, 'Valid overlapped S-band config must not flag adaptation');
  const profiles = getDeviceProfiles().map(p => ({...p, liveAvailable: true}));
  const api = {
    getConfig: () => config,
    receiverProfiles: () => profiles,
    set: (path, value) => {
      let cur = config;
      for (const key of path.slice(0, -1)) cur = cur[key];
      cur[path.at(-1)] = value;
    },
    switchReceiver() {},
    discoverReceivers: async () => [],
    saveStep: async () => validateConfig(config).valid,
    saveError: () => validateConfig(config).errors.join('; '),
    save: async () => true,
    refresh: () => render(target, api)
  };
  render(target, api);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  target.querySelector('[data-wizard-step="3"]').click();
  const rangeInput = target.querySelector('[data-wizard-range]');
  const speedInput = target.querySelector('[data-wizard-speed]');
  assert.equal(rangeInput.max, String(limits.maxRangeKm));
  rangeInput.value = String(limits.maxRangeKm + 500);
  rangeInput.dispatchEvent(new dom.window.Event('input'));
  assert.ok(target.querySelector('[data-wizard-search-hint]').classList.contains('warning'));
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.match(target.querySelector('.setup-wizard-error').textContent, /sample\) limit/);
  assert.equal(target.querySelector('[data-wizard-range]').value, String(limits.maxRangeKm + 500),
    'Validation failure must preserve user input instead of resetting to defaults');
  target.querySelector('[data-wizard-range]').value = '50';
  target.querySelector('[data-wizard-speed]').value = '300';
  target.querySelector('[data-wizard-range]').dispatchEvent(new dom.window.Event('input'));
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  const checked = validateConfig(config);
  assert.equal(checked.valid, true, checked.errors.join('; '));
  assert.ok(config.process.ambiguity.delayMax > 213, '50 km S-band overlapped delayMax must exceed H-1');
  assert.equal(ambiguityNeedsAdaptation(config), false, 'Reopened overlapped config stays valid without adaptation');
  assert.ok(config.process.detection.minDelay <= config.process.ambiguity.delayMax);
  assert.match(target.querySelector('.setup-wizard-content').textContent, /review storage/i);
  dom.window.close();
});

test('Step 3 limits respect capture.fs when delay_reference_sample_rate_hz differs and reject blank/tiny inputs', async () => {
  for (const [label, receiver, fc, fs, cpi] of [
    ['RSPduo 0.5 MS/s L-band', 'RspDuo', 1_990_000_000, 500_000, 0.5],
    ['B210 30.72 MS/s VHF FFT ceiling', 'Usrp', 204_640_000, 30_720_000, 0.5],
    ['B210 6 MS/s S-band', 'Usrp', 2_330_210_000, 6_000_000, 0.5]
  ]) {
    const config = configurationForReceiver(receiver);
    config.capture.fc = fc;
    config.capture.fs = fs;
    config.process.delay_reference_sample_rate_hz = 2_000_000;
    config.process.data.cpi = cpi;
    config.process.ambiguity.delayMin = 0;
    config.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
      tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
    const limits = searchWindowLimits(config, 300, cpi);
    assert.equal(limits.valid, true, label);
    assert.equal(limits.captureRate, fs, label);
    const chosenRange = Math.min(200, limits.maxRangeKm);
    const win = searchWindow(config, chosenRange, 300);
    assert.ok(win.delayMax <= limits.maxDelayBins, `${label}: ${win.delayMax} <= ${limits.maxDelayBins}`);
    config.process.ambiguity.delayMax = win.delayMax;
    config.process.ambiguity.dopplerMin = -win.dopplerMax;
    config.process.ambiguity.dopplerMax = win.dopplerMax;
    config.process.detection.minDelay = Math.min(config.process.detection.minDelay, win.delayMax);
    config.process.detection.minDoppler = Math.min(config.process.detection.minDoppler, win.dopplerMax);
    const checked = validateConfig(config);
    assert.equal(checked.valid, true, `${label}: ${checked.errors.join('; ')}`);
  }
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  const cfg = configurationForReceiver('Usrp');
  cfg.capture.fc = 2_330_210_000;
  cfg.capture.fs = 6_000_000;
  cfg.process.delay_reference_sample_rate_hz = 2_000_000;
  cfg.process.data.cpi = 0.5;
  cfg.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
    tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
  const api = {
    getConfig: () => cfg,
    receiverProfiles: () => getDeviceProfiles().map(p => ({...p, liveAvailable: true})),
    set: (p, v) => { let cur = cfg; for (const k of p.slice(0, -1)) cur = cur[k]; cur[p.at(-1)] = v; },
    switchReceiver() {}, discoverReceivers: async () => [],
    saveStep: async () => validateConfig(cfg).valid, save: async () => true,
    refresh: () => render(target, api)
  };
  render(target, api);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  target.querySelector('[data-wizard-step="3"]').click();
  assert.match(target.querySelector('[data-wizard-search-hint]').textContent, /6\.00 MS\/s/,
    'Step 3 hint must display capture.fs rather than delay_reference_sample_rate_hz');
  target.querySelector('[data-wizard-range]').value = '';
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.match(target.querySelector('.setup-wizard-error').textContent, /positive maximum range/i);
  dom.window.close();
});

test('all-SDR wizard transitions detect conflicts and Adapt produces backend-valid configs', async () => {
  const profiles = getDeviceProfiles().map(p => ({...p, liveAvailable: true}));
  const runTransition = async (startType, mutateStart, targetType) => {
    const dom = new JSDOM('<div id="assistant"></div>');
    const target = dom.window.document.getElementById('assistant');
    let config = configurationForReceiver(startType);
    config.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
      tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
    mutateStart(config);
    const api = {
      getConfig: () => config,
      receiverProfiles: () => profiles,
      set: (p, v) => {
        let cur = config;
        for (const k of p.slice(0, -1)) { if (!cur[k]) cur[k] = {}; cur = cur[k]; }
        cur[p.at(-1)] = v;
      },
      switchReceiver: type => {
        const p = profiles.find(item => item.type === type);
        config.capture.device = JSON.parse(JSON.stringify(p.device));
        config.capture.fs = p.sampleRate;
        render(target, api);
      },
      discoverReceivers: async () => [],
      saveStep: async () => validateConfig(config).valid,
      saveError: () => validateConfig(config).errors.join('; '),
      save: async () => true,
      refresh: () => render(target, api)
    };
    render(target, api);
    target.querySelector('[data-start-setup]').click();
    await new Promise(resolve => setImmediate(resolve));
    target.querySelector('[data-wizard-step="0"]').click();
    const select = target.querySelector('[data-wizard-receiver]');
    select.value = targetType;
    select.dispatchEvent(new dom.window.Event('change'));
    const adapt = target.querySelector('[data-wizard-adapt-receiver]');
    assert.ok(adapt, `${startType} -> ${targetType} must offer one-click Adapt`);
    adapt.click();
    const checked = validateConfig(config);
    assert.equal(checked.valid, true, `${startType} -> ${targetType} after Adapt: ${checked.errors.join('; ')}`);
    target.querySelector('[data-wizard-next]').click();
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(target.querySelector('.setup-wizard-error').hidden, true,
      `${startType} -> ${targetType} Step 0 save must succeed cleanly`);
    dom.window.close();
  };

  await runTransition('Kraken', cfg => {
    cfg.process.reference_synthesis = {...cfg.process.reference_synthesis, mode: 'array_eigenbeam', channels: [0, 1, 2, 3, 4]};
    cfg.process.surveillance_fusion = {...cfg.process.surveillance_fusion, mode: 'coherent_beam_bank', beams: 16, effective_beam_trials: 16};
    cfg.process.bearing = {...cfg.process.bearing, enable: true, method: 'covariance_mvdr', reference_anchor: 'fixed_site_projected'};
  }, 'Usrp');

  await runTransition('Usrp', cfg => {
    cfg.capture.fc = 2_330_210_000;
    cfg.capture.fs = 30_720_000;
    cfg.process.ambiguity.delayMax = 1000;
    cfg.process.ambiguity.dopplerMin = -4670;
    cfg.process.ambiguity.dopplerMax = 4670;
  }, 'RspDuo');

  await runTransition('Usrp', cfg => {
    delete cfg.process.reference_synthesis;
    delete cfg.process.surveillance_fusion;
  }, 'Kraken');

  await runTransition('Kraken', cfg => {
    cfg.process.reference_synthesis = {...cfg.process.reference_synthesis, mode: 'array_eigenbeam', channels: [0, 1, 2, 3, 4]};
    cfg.process.surveillance_fusion = {...cfg.process.surveillance_fusion, mode: 'coherent_beam_bank', beams: 16, effective_beam_trials: 16};
    cfg.process.bearing = {...cfg.process.bearing, enable: true, method: 'covariance_mvdr', reference_anchor: 'fixed_site_projected'};
  }, 'NetworkIQ');

  await runTransition('NetworkIQ', cfg => {
    delete cfg.process.reference_synthesis;
    delete cfg.process.surveillance_fusion;
  }, 'Kraken');
});

test('Step 5 unchecking detection automatically unchecks tracker and Step 0 disables Next on placeholder', async () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  const config = setupDefaults();
  const profiles = getDeviceProfiles().filter(p => p.type !== 'Unconfigured').map(p => ({...p, liveAvailable: true}));
  const api = {
    getConfig: () => config, receiverProfiles: () => profiles,
    set: (p, v) => { let cur = config; for (const k of p.slice(0, -1)) cur = cur[k]; cur[p.at(-1)] = v; },
    switchReceiver: type => {
      const p = profiles.find(item => item.type === type);
      Object.assign(config, configurationForReceiver(type));
      render(target, api);
    },
    discoverReceivers: async () => [], saveStep: async () => true, save: async () => true,
    refresh: () => render(target, api)
  };
  render(target, api);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(target.querySelector('[data-wizard-next]').disabled, true,
    'Next must stay disabled while placeholder Choose a receiver is selected');
  api.switchReceiver('Usrp');
  config.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
    tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
  render(target, api);
  target.querySelector('[data-wizard-step="5"]').click();
  const det = target.querySelector('[data-wizard-automatic="detection"]');
  const trk = target.querySelector('[data-wizard-automatic="tracker"]');
  det.checked = false;
  det.dispatchEvent(new dom.window.Event('change'));
  assert.equal(trk.checked, false, 'Disabling detection on Step 5 must also disable tracker');
  dom.window.close();
});

test('Review setup preserves disabled automatic flags without expanding dropdown and cleans disabled dependents on Finish', async () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  const config = configurationForReceiver('Kraken');
  config.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
    tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
  config.process.detection.enable = false;
  config.process.tracker.enable = false;
  Object.assign(config.process.tracker.initiate.stationary_clutter, {enable: true, persistence_cpis: 12, max_doppler_hz: 5});
  Object.assign(config.process.tracker.initiate.doppler_ridge_clutter, {enable: true});
  Object.assign(config.process.detection.track_before_detect, {
    enable: true, max_cpis: 8, fractional_delay: true, phase_coherent: true,
    phase_coherent_policy: 'coherent_causal_measured_prior_hybrid_research_v2',
    dyadic_expiry_observation: true
  });
  config.process.tracker.initiate.N = 1 + 8 * (config.process.tracker.initiate.M - 1);
  config.process.tracker.delete = Math.max(config.process.tracker.delete, 7);
  config.process.bearing.enable = true;
  Object.assign(config.process.bearing.manifold_recorder, {enabled: 'on'});
  config.process.tracker.beam_tolerance = 1;
  config.process.detection.integration_cpis = 1;
  config.process.detection.integration_motion_bins = 1;
  config.truth.adsb.enabled = false;
  config.capture.aircraft_clips.enabled = false;
  let refreshes = 0, saves = 0;
  const api = {
    getConfig: () => config,
    receiverProfiles: () => getDeviceProfiles().map(p => ({...p, liveAvailable: true})),
    set: (p, v) => {
      let cur = config;
      for (const k of p.slice(0, -1)) { if (!cur[k]) cur[k] = {}; cur = cur[k]; }
      cur[p.at(-1)] = v;
    },
    switchReceiver() {}, discoverReceivers: async () => [],
    saveStep: async () => true,
    save: async () => { saves++; return true; },
    refresh: () => { refreshes++; render(target, api); }
  };
  render(target, api);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  const autoBox = target.querySelector('.setup-wizard-automatic');
  assert.equal(autoBox.open, false);
  for (const key of ['detection', 'tracker', 'adsb', 'clips']) {
    assert.equal(target.querySelector(`[data-wizard-automatic="${key}"]`).checked, false, `${key} stays disabled`);
  }
  const beforeFinishRefresh = refreshes;
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(saves, 1);
  assert.ok(refreshes > beforeFinishRefresh, 'Finish calls api.refresh() after closing wizard');
  assert.equal(config.process.detection.enable, false);
  assert.equal(config.process.tracker.enable, false);
  assert.equal(config.truth.adsb.enabled, false);
  assert.equal(config.capture.aircraft_clips.enabled, false);
  assert.equal(config.process.detection.track_before_detect.enable, false);
  assert.equal(config.process.detection.track_before_detect.fractional_delay, false);
  assert.equal(config.process.detection.track_before_detect.phase_coherent, false);
  assert.equal(config.process.detection.track_before_detect.dyadic_expiry_observation, false);
  assert.equal(config.process.tracker.initiate.stationary_clutter.enable, false);
  assert.equal(config.process.tracker.initiate.doppler_ridge_clutter.enable, false);
  assert.equal(config.process.bearing.enable, false);
  assert.equal(config.process.bearing.manifold_recorder.enabled, 'off');
  assert.equal('beam_tolerance' in config.process.tracker, false,
    'Finish removes deleted beam_tolerance via syncDiffs');
  assert.equal(config.process.detection.integration_motion_bins, 0);
  const finishedCheck = validateConfig(config);
  assert.equal(finishedCheck.valid, true, finishedCheck.errors.join('; '));

  // When detection stays enabled but tracker is disabled, Finish keeps TBD while cleaning tracker dependents & beam_tolerance.
  config.process.detection.enable = true;
  config.process.tracker.enable = false;
  config.process.tracker.beam_tolerance = 1;
  Object.assign(config.process.detection.track_before_detect, {
    enable: true, max_cpis: 8, phase_coherent: true, dyadic_expiry_observation: true
  });
  config.process.tracker.initiate.stationary_clutter.enable = true;
  config.process.tracker.initiate.doppler_ridge_clutter.enable = true;
  config.process.bearing.enable = true;
  render(target, api);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(config.process.detection.enable, true);
  assert.equal(config.process.tracker.enable, false);
  assert.equal(config.process.detection.track_before_detect.enable, true);
  assert.equal(config.process.detection.track_before_detect.phase_coherent, false);
  assert.equal(config.process.detection.track_before_detect.dyadic_expiry_observation, false);
  assert.equal(config.process.tracker.initiate.stationary_clutter.enable, false);
  assert.equal(config.process.tracker.initiate.doppler_ridge_clutter.enable, false);
  assert.equal(config.process.bearing.enable, false);
  assert.equal('beam_tolerance' in config.process.tracker, false);
  assert.equal(validateConfig(config).valid, true, validateConfig(config).errors.join('; '));
  dom.window.close();
});

test('Step 3 hydrates 22 km / 440 m/s cleanly across Back+Continue and Review setup, supports fractional km/speed, clamps clutter and handles multi-illuminator', async () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  const config = configurationForReceiver('Usrp');
  config.capture.fc = 550_000_000;
  config.capture.fs = 2_000_000;
  config.process.data.cpi = 0.5;
  config.process.ambiguity = {delayMin: 0, delayMax: 294, dopplerMin: -1620, dopplerMax: 1620};
  config.process.clutter = {enable: true, followAmbiguity: false, delayMin: -10, delayMax: 500};
  config.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
    tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
  const profiles = getDeviceProfiles().map(p => ({...p, liveAvailable: true}));
  const api = {
    getConfig: () => config,
    receiverProfiles: () => profiles,
    set: (p, v) => { let cur = config; for (const k of p.slice(0, -1)) cur = cur[k]; cur[p.at(-1)] = v; },
    switchReceiver() {}, discoverReceivers: async () => [],
    saveStep: async () => validateConfig(config).valid,
    saveError: () => validateConfig(config).errors.join('; '),
    save: async () => true,
    refresh: () => render(target, api)
  };
  render(target, api);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  target.querySelector('[data-wizard-step="3"]').click();
  assert.match(target.querySelector('[for]')?.textContent || target.querySelector('.setup-wizard-content').textContent,
    /Maximum one-way range \(km\)/);
  assert.match(target.querySelector('.setup-wizard-hint').textContent, /~2× bistatic excess-path/);
  const rangeInput = target.querySelector('[data-wizard-range]');
  const speedInput = target.querySelector('[data-wizard-speed]');
  assert.equal(rangeInput.value, '22', '294 bins at 2 MS/s hydrates to exact 22 km');
  assert.equal(speedInput.value, '440', '±1620 Hz at 550 MHz hydrates to exact 440 m/s');
  assert.equal(speedInput.step, 'any');
  assert.equal(rangeInput.min, '0.1');
  assert.match(target.querySelector('[data-wizard-search-hint]').textContent,
    /22 km one-way \(~44\.1 km excess path, 294 samples\), ±1620 Hz/);
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.deepEqual(config.process.ambiguity, {delayMin: 0, delayMax: 294, dopplerMin: -1620, dopplerMax: 1620});
  target.querySelector('[data-wizard-back]').click();
  assert.equal(target.querySelector('[data-wizard-range]').value, '22');
  assert.equal(target.querySelector('[data-wizard-speed]').value, '440');
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.deepEqual(config.process.ambiguity, {delayMin: 0, delayMax: 294, dopplerMin: -1620, dopplerMax: 1620});
  target.querySelector('[data-wizard-close]').click();

  // Reopen Review setup after reload and verify same clean hydration and persistence across Back+Continue.
  render(target, api);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));
  target.querySelector('[data-wizard-step="3"]').click();
  assert.equal(target.querySelector('[data-wizard-range]').value, '22');
  assert.equal(target.querySelector('[data-wizard-speed]').value, '440');

  // Test fractional km + speed AND manual clutter delay clamping when followAmbiguity === false.
  target.querySelector('[data-wizard-range]').value = '0.5';
  target.querySelector('[data-wizard-speed]').value = '123.5';
  target.querySelector('[data-wizard-range]').dispatchEvent(new dom.window.Event('input'));
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(config.process.ambiguity.delayMax, 7);
  assert.equal(config.process.clutter.delayMin, 0);
  assert.equal(config.process.clutter.delayMax, 8);
  target.querySelector('[data-wizard-back]').click();
  assert.equal(target.querySelector('[data-wizard-range]').value, '0.5');
  assert.equal(target.querySelector('[data-wizard-speed]').value, '123.5');
  // Dispatching only 'change' (without 'input') still marks Step 3 draft dirty so edited values apply.
  target.querySelector('[data-wizard-range]').value = '10';
  target.querySelector('[data-wizard-speed]').value = '250';
  target.querySelector('[data-wizard-speed]').dispatchEvent(new dom.window.Event('change'));
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(config.process.ambiguity.delayMax, 134,
    'Change-only Step 3 edit applies cleanly instead of skipping save as untouchedValid');
  target.querySelector('[data-wizard-close]').click();

  // Overlapped 2 MHz / 0.5s / ±1200 Hz (H=832) admits delayMax=900 cleanly in wizard and on reopen.
  const wide2m = configurationForReceiver('Usrp');
  wide2m.capture.fs = 2_000_000; wide2m.process.delay_reference_sample_rate_hz = 2_000_000;
  wide2m.process.data.cpi = 0.5;
  wide2m.process.ambiguity = {delayMin: -10, delayMax: 900, dopplerMin: -1200, dopplerMax: 1200};
  assert.equal(ambiguityNeedsAdaptation(wide2m), false, 'Valid 2 MHz overlapped ±1200 Hz delayMax=900 must not adapt');
  assert.equal(validateConfig(wide2m).valid, true, validateConfig(wide2m).errors.join('; '));
  // IEEE-754 boundary CPIs: directly verify dopplerBins & correlationSamples match native Ambiguity.
  for (const [cpi, doppler, dMax, wantM, wantH] of [[0.41, 1200, 833, 985, 832], [0.29, 1000, 500, 581, 998]]) {
    const edge = configurationForReceiver('Usrp');
    edge.capture.fc = 500_000_000; edge.capture.fs = 2_000_000;
    edge.process.delay_reference_sample_rate_hz = 2_000_000;
    edge.process.data.cpi = cpi;
    edge.process.ambiguity = {delayMin: -10, delayMax: dMax, dopplerMin: -doppler, dopplerMax: doppler};
    const speedMps = doppler * 299792458 / (2 * edge.capture.fc);
    const lim = searchWindowLimits(edge, speedMps, cpi);
    assert.equal(lim.dopplerBins, wantM, `CPI ${cpi}s dopplerBins`);
    assert.equal(lim.correlationSamples, wantH, `CPI ${cpi}s correlationSamples`);
    assert.equal(ambiguityNeedsAdaptation(edge), false, `CPI ${cpi}s +/-${doppler} Hz must agree with native`);
    assert.equal(validateConfig(edge).valid, true, validateConfig(edge).errors.join('; '));
  }
  // Recovery on Step 1 tuning with unrelated invalid minDoppler must preserve valid ambiguity geometry
  // across overlapped, asymmetric Doppler, and large non-overlapped symmetric delay cases.
  for (const [label, amb, badMinDoppler, wantMinDoppler] of [
    ['overlapped +900', {delayMin: -10, delayMax: 900, dopplerMin: -1200, dopplerMax: 1200}, 1201, 1200],
    ['asymmetric Doppler', {delayMin: -10, delayMax: 900, dopplerMin: -100, dopplerMax: 1200}, 1201, 1200],
    ['non-overlapped ±13000', {delayMin: -13000, delayMax: 13000, dopplerMin: -24, dopplerMax: 24}, 25, 24]
  ]) {
    const recDom = new JSDOM('<div id="assistant"></div>');
    const recTarget = recDom.window.document.getElementById('assistant');
    const recCfg = configurationForReceiver('Usrp');
    recCfg.capture.fc = 500_000_000; recCfg.capture.fs = 2_000_000;
    recCfg.process.delay_reference_sample_rate_hz = 2_000_000;
    recCfg.process.data.cpi = 0.5;
    recCfg.process.ambiguity = {...amb};
    recCfg.process.detection.minDoppler = badMinDoppler;
    recCfg.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
      tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
    const recProfiles = getDeviceProfiles().map(p => ({...p, liveAvailable: true}));
    const recApi = {
      getConfig: () => recCfg, receiverProfiles: () => recProfiles,
      set: (p, v) => { let cur = recCfg; for (const k of p.slice(0, -1)) cur = cur[k]; cur[p.at(-1)] = v; },
      switchReceiver() {}, discoverReceivers: async () => [],
      saveStep: async () => validateConfig(recCfg).valid,
      saveError: () => validateConfig(recCfg).errors.join('; '),
      save: async () => true, refresh: () => render(recTarget, recApi)
    };
    render(recTarget, recApi);
    recTarget.querySelector('[data-start-setup]').click();
    await new Promise(r => setImmediate(r));
    recTarget.querySelector('[data-wizard-step="1"]').click();
    recTarget.querySelector('[data-wizard-next]').click();
    await new Promise(r => setImmediate(r));
    assert.equal(recCfg.process.detection.minDoppler, wantMinDoppler, `${label}: clamps minDoppler`);
    assert.deepEqual(recCfg.process.ambiguity, amb, `${label}: preserves valid ambiguity geometry`);
    assert.equal(validateConfig(recCfg).valid, true, `${label}: ` + validateConfig(recCfg).errors.join('; '));
    recDom.window.close();
  }

  // Exact non-overlapped boundary: 2.4 MS/s, 0.55 s, +/-30 Hz -> M=33, H=40000, delayMin=-13000 -> exact maxDelayBins=24799.
  {
    const nonOv = configurationForReceiver('Usrp');
    nonOv.capture.fc = 500_000_000; nonOv.capture.fs = 2_400_000;
    nonOv.process.delay_reference_sample_rate_hz = 2_400_000;
    nonOv.process.data.cpi = 0.55;
    nonOv.process.ambiguity = {delayMin: -13000, delayMax: 24799, dopplerMin: -30, dopplerMax: 30};
    const lim = searchWindowLimits(nonOv, 30 * 299792458 / (2 * 500_000_000), 0.55);
    assert.equal(lim.valid, true);
    assert.equal(lim.dopplerBins, 33);
    assert.equal(lim.correlationSamples, 40000);
    assert.equal(lim.maxDelayBins, 24799);
    assert.equal(validateConfig(nonOv).valid, true);
    const over = structuredClone(nonOv); over.process.ambiguity.delayMax = 24800;
    assert.equal(validateConfig(over).valid, false, '24800 must be rejected above 64800 FFT ceiling');
  }
  // M5a: INT32_MAX sample count ceiling must reject 100 MS/s * 25 s = 2.5e9 samples.
  {
    const giant = configurationForReceiver('Usrp');
    giant.capture.fc = 500_000_000; giant.capture.fs = 100_000_000;
    giant.process.delay_reference_sample_rate_hz = 100_000_000;
    giant.process.data.cpi = 25;
    const lim = searchWindowLimits(giant, 1000 * 299792458 / (2 * 500_000_000), 25);
    assert.equal(lim.valid, false, 'CPI sample count above INT32_MAX must be rejected');
  }
  // M5b: Guard-window span must include negative lags (delayMin=-3, delayMax=+3, guard=1 -> 7 bins >= 5).
  {
    const narrow = configurationForReceiver('Usrp');
    narrow.capture.fc = 500_000_000; narrow.capture.fs = 2_721_432;
    narrow.process.delay_reference_sample_rate_hz = 2_721_432;
    narrow.process.data.cpi = 0.5;
    narrow.process.detection.nGuard = 1;
    narrow.process.ambiguity = {delayMin: -3, delayMax: 3, dopplerMin: -20, dopplerMax: 20};
    const lim = searchWindowLimits(narrow, 20 * 299792458 / (2 * 500_000_000), 0.5);
    assert.equal(lim.valid, true, 'Symmetric -3..+3 span (7 bins) must satisfy guard=1 (5 bins)');
  }
  // M4: Asymmetric negative delay (-40000..+100 @ 2 MHz, 0.5 s, +/-1000 Hz -> H=999, FFT=41472 <= 64800) must not be silently truncated.
  {
    const asymDom = new JSDOM('<div id="assistant"></div>');
    const asymTarget = asymDom.window.document.getElementById('assistant');
    const asym = configurationForReceiver('Usrp');
    asym.capture.fc = 500_000_000; asym.capture.fs = 2_000_000;
    asym.process.delay_reference_sample_rate_hz = 2_000_000;
    asym.process.data.cpi = 0.5;
    asym.process.ambiguity = {delayMin: -40000, delayMax: 100, dopplerMin: -1000, dopplerMax: 1000};
    asym.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
      tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
    const asymProfiles = getDeviceProfiles().map(p => ({...p, liveAvailable: true}));
    const asymApi = {
      getConfig: () => asym, receiverProfiles: () => asymProfiles,
      set: (pt, v) => { let cur = asym; for (const k of pt.slice(0, -1)) cur = cur[k]; cur[pt.at(-1)] = v; },
      switchReceiver() {}, discoverReceivers: async () => [],
      saveStep: async () => validateConfig(asym).valid,
      saveError: () => validateConfig(asym).errors.join('; '),
      save: async () => true, refresh: () => render(asymTarget, asymApi)
    };
    render(asymTarget, asymApi);
    asymTarget.querySelector('[data-start-setup]').click();
    await new Promise(r => setImmediate(r));
    asymTarget.querySelector('[data-wizard-step="3"]').click();
    const rIn = asymTarget.querySelector('[data-wizard-range]');
    const sIn = asymTarget.querySelector('[data-wizard-speed]');
    rIn.value = '7.5'; rIn.dispatchEvent(new asymDom.window.Event('input', {bubbles: true}));
    sIn.value = '299'; sIn.dispatchEvent(new asymDom.window.Event('input', {bubbles: true}));
    asymTarget.querySelector('[data-wizard-next]').click();
    await new Promise(r => setImmediate(r));
    assert.equal(asym.process.ambiguity.delayMin, -40000, 'Asymmetric negative delay -40000 must be preserved');
    assert.equal(asym.process.ambiguity.delayMax, 101, 'Step 3 input edit actually wrote delayMax');
    assert.equal(validateConfig(asym).valid, true, validateConfig(asym).errors.join('; '));
    asymDom.window.close();
  }
  // M4b: Provisional adaptation on Step 1 rate change (1 MS/s -> 2 MS/s, -40000..24000 -> -40000..23800) preserves negative delay.
  {
    const provDom = new JSDOM('<div id="assistant"></div>');
    const provTarget = provDom.window.document.getElementById('assistant');
    const prov = configurationForReceiver('Usrp');
    prov.capture.fc = 500_000_000; prov.capture.fs = 1_000_000;
    prov.process.delay_reference_sample_rate_hz = 2_000_000;
    prov.process.data.cpi = 0.5;
    prov.process.ambiguity = {delayMin: -40000, delayMax: 24000, dopplerMin: -1000, dopplerMax: 1000};
    prov.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
      tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
    const provProfiles = getDeviceProfiles().map(pr => ({...pr, liveAvailable: true}));
    const provApi = {
      getConfig: () => prov, receiverProfiles: () => provProfiles,
      set: (pt, v) => { let cur = prov; for (const k of pt.slice(0, -1)) cur = cur[k]; cur[pt.at(-1)] = v; },
      switchReceiver() {}, discoverReceivers: async () => [],
      saveStep: async () => validateConfig(prov).valid,
      saveError: () => validateConfig(prov).errors.join('; '),
      save: async () => true, refresh: () => render(provTarget, provApi)
    };
    render(provTarget, provApi);
    provTarget.querySelector('[data-start-setup]').click();
    await new Promise(r => setImmediate(r));
    provTarget.querySelector('[data-wizard-step="1"]').click();
    provTarget.querySelector("[data-wizard-fs]").value = "2";
    provTarget.querySelector('[data-wizard-next]').click();
    await new Promise(r => setImmediate(r));
    assert.equal(prov.process.ambiguity.delayMin, -40000, 'Provisional adaptation must preserve valid asymmetric delayMin -40000');
    assert.equal(prov.process.ambiguity.delayMax, 23800, 'Provisional adaptation must tighten delayMax to 23800');
    assert.equal(validateConfig(prov).valid, true, provApi.saveError());
    provDom.window.close();
  }
  // M5c: Replay sample rate takes precedence in BOTH searchWindowLimits and searchWindow even without delay_reference_sample_rate_hz.
  {
    const rep = configurationForReceiver('Usrp');
    rep.capture.fc = 500_000_000; rep.capture.fs = 2_000_000;
    rep.capture.replay.state = true; rep.capture.replay.sample_rate_hz = 6_000_000;
    delete rep.process.delay_reference_sample_rate_hz;
    const lim = searchWindowLimits(rep, 200, 0.5);
    assert.equal(lim.captureRate, 6_000_000);
    assert.equal(searchWindow(rep, 10, 200).delayMax, 401, 'searchWindow must use replay.sample_rate_hz');
  }
  // M5d: Narrow symmetric -1..+1 (1,425,556 Hz, 0.5 s, +/-10 Hz, guard=0 -> H=64798, FFT=64800, span=3) must be valid.
  {
    const tiny = configurationForReceiver('Usrp');
    tiny.capture.fc = 500_000_000; tiny.capture.fs = 1_425_556;
    tiny.process.delay_reference_sample_rate_hz = 1_425_556;
    tiny.process.data.cpi = 0.5;
    tiny.process.detection.nGuard = 0; tiny.process.detection.minDelay = 0; tiny.process.detection.minDoppler = 0;
    tiny.process.ambiguity = {delayMin: -1, delayMax: 1, dopplerMin: -10, dopplerMax: 10};
    const lim = searchWindowLimits(tiny, 10 * 299792458 / (2 * 500_000_000), 0.5);
    assert.equal(lim.valid, true, 'Valid -1..+1 span with H=64798 must be accepted');
    assert.equal(validateConfig(tiny).valid, true);
  }
  // M4c: Provisional adaptation with guard=1 and -63799..100 preserves -63799 and tightens delayMax to 1 (span=63801>=6).
  {
    const p2Dom = new JSDOM('<div id="assistant"></div>');
    const p2Target = p2Dom.window.document.getElementById('assistant');
    const p2 = configurationForReceiver('Usrp');
    p2.capture.fc = 500_000_000; p2.capture.fs = 1_000_000;
    p2.process.delay_reference_sample_rate_hz = 2_000_000;
    p2.process.data.cpi = 0.5; p2.process.detection.nGuard = 1;
    p2.process.detection.minDelay = 0; p2.process.detection.minDoppler = 0;
    p2.process.ambiguity = {delayMin: -63799, delayMax: 100, dopplerMin: -1000, dopplerMax: 1000};
    p2.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
      tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
    const p2Profiles = getDeviceProfiles().map(pr => ({...pr, liveAvailable: true}));
    const p2Api = {
      getConfig: () => p2, receiverProfiles: () => p2Profiles,
      set: (pt, v) => { let cur = p2; for (const k of pt.slice(0, -1)) cur = cur[k]; cur[pt.at(-1)] = v; },
      switchReceiver() {}, discoverReceivers: async () => [],
      saveStep: async () => validateConfig(p2).valid,
      saveError: () => validateConfig(p2).errors.join('; '),
      save: async () => true, refresh: () => render(p2Target, p2Api)
    };
    render(p2Target, p2Api);
    p2Target.querySelector('[data-start-setup]').click();
    await new Promise(r => setImmediate(r));
    p2Target.querySelector('[data-wizard-step="1"]').click();
    p2Target.querySelector('[data-wizard-fs]').value = '2';
    p2Target.querySelector('[data-wizard-next]').click();
    await new Promise(r => setImmediate(r));
    assert.equal(p2.process.ambiguity.delayMin, -63799);
    assert.equal(p2.process.ambiguity.delayMax, 1);
    assert.equal(validateConfig(p2).valid, true, p2Api.saveError());
    p2Dom.window.close();
  }
  // M5e: Sub-0.1 km valid window (2,721,516 Hz, 0.5 s, 200 MHz, +/-20 Hz, guard=0, -1..1 -> exactKm=0.055) stays valid.
  {
    const sub = configurationForReceiver('Usrp');
    sub.capture.fc = 200_000_000; sub.capture.fs = 2_721_516;
    sub.process.delay_reference_sample_rate_hz = 2_721_516;
    sub.process.data.cpi = 0.5; sub.process.detection.nGuard = 0;
    sub.process.detection.minDelay = 0; sub.process.detection.minDoppler = 0;
    sub.process.ambiguity = {delayMin: -1, delayMax: 1, dopplerMin: -20, dopplerMax: 20};
    const lim = searchWindowLimits(sub, 20 * 299792458 / (2 * 200_000_000), 0.5);
    assert.equal(lim.valid, true);
    assert.ok(lim.maxRangeKm >= 0.05 && lim.maxRangeKm <= 0.056, `expected ~0.055 km, got ${lim.maxRangeKm}`);
    assert.equal(validateConfig(sub).valid, true);
  }
  // Multi-illuminator wide-rate lane tightens physical maxDelayBins (hits 64800 FFT ceiling sooner).
  config.capture.fs = 6_000_000;
  config.process.delay_reference_sample_rate_hz = 2_000_000;
  config.process.multi_illuminator = {enabled: true, illuminators: [{
    id: 'wide-lane', enabled: true, frequency_hz: 550_000_000,
    occupied_bandwidth_hz: 5_380_000, output_sample_rate_hz: 12_000_000, filter_taps_per_phase: 24,
    transmitter: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}
  }]};
  const singleConfig = JSON.parse(JSON.stringify(config));
  singleConfig.process.multi_illuminator.enabled = false;
  const singleLimits = searchWindowLimits(singleConfig, 300, 0.5);
  const multiLimits = searchWindowLimits(config, 300, 0.5);
  assert.ok(multiLimits.valid && singleLimits.valid);
  assert.ok(multiLimits.maxDelayBins < singleLimits.maxDelayBins,
    `Wider lane (12 MS/s) must tighten maxDelayBins (${multiLimits.maxDelayBins} < ${singleLimits.maxDelayBins})`);
  dom.window.close();
});

test('Step 1 and Step 2 validation errors report in-place without erasing valid DOM inputs', async () => {
  const dom = new JSDOM('<div id="assistant"></div>');
  const target = dom.window.document.getElementById('assistant');
  const config = configurationForReceiver('Usrp');
  config.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
    tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
  const profiles = getDeviceProfiles().map(p => ({...p, liveAvailable: true}));
  const api = {
    getConfig: () => config, receiverProfiles: () => profiles,
    set: (p, v) => { let cur = config; for (const k of p.slice(0, -1)) cur = cur[k]; cur[p.at(-1)] = v; },
    switchReceiver() {}, discoverReceivers: async () => [],
    saveStep: async () => true, save: async () => true,
    refresh: () => render(target, api)
  };
  render(target, api);
  target.querySelector('[data-start-setup]').click();
  await new Promise(resolve => setImmediate(resolve));

  // Step 1: valid fc, invalid fs='0' -> error in place, fc value intact in DOM.
  target.querySelector('[data-wizard-step="1"]').click();
  const fcInput = target.querySelector('[data-wizard-fc]');
  const fsInput = target.querySelector('[data-wizard-fs]');
  fcInput.value = '205';
  fcInput.dispatchEvent(new dom.window.Event('input'));
  fsInput.value = '0';
  fsInput.dispatchEvent(new dom.window.Event('change'));
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.match(target.querySelector('.setup-wizard-error').textContent, /valid sample rate/i);
  assert.equal(target.querySelector('[data-wizard-fc]').value, '205',
    'Validation failure on fs preserves edited valid fc in DOM');
  assert.equal(target.querySelector('[data-wizard-fs]').value, '0');
  assert.equal(target.querySelector('[data-wizard-next]').disabled, false);

  // Step 2: valid rx & tx fields with blank tx altitude -> error preserves every other edited field.
  target.querySelector('[data-wizard-step="2"]').click();
  const rxName = target.querySelector('[data-site="rx.name"]');
  const txLat = target.querySelector('[data-site="tx.latitude"]');
  const txAlt = target.querySelector('[data-site="tx.altitude"]');
  rxName.value = 'Custom Rx Hill';
  rxName.dispatchEvent(new dom.window.Event('input'));
  txLat.value = '41.25';
  txLat.dispatchEvent(new dom.window.Event('input'));
  txAlt.value = '';
  txAlt.dispatchEvent(new dom.window.Event('input'));
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.match(target.querySelector('.setup-wizard-error').textContent, /numeric altitude for the transmitter site/i);
  assert.equal(target.querySelector('[data-site="rx.name"]').value, 'Custom Rx Hill');
  assert.equal(target.querySelector('[data-site="tx.latitude"]').value, '41.25');
  assert.equal(target.querySelector('[data-site="tx.altitude"]').value, '');
  dom.window.close();
});
