const assert = require('node:assert/strict');
const test = require('node:test');
const {JSDOM} = require('./jsdom');
const {render, recordingEstimate, searchWindow, searchWindowLimits, gpuActive, receiverHardwareReady,
  wizardChecks} = require('../../html/js/setup_assistant.js');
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
  assert.equal(target.querySelectorAll('[data-wizard-automatic]:checked').length, 4);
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
  config.process.ambiguity.delayMin = -500;
  config.process.detection.minDelay = 400;
  config.location = {rx: {name: 'Rx', latitude: 40.4, longitude: -80.0, altitude: 300},
    tx: {name: 'Tx', latitude: 40.5, longitude: -80.1, altitude: 350}};
  const limits = searchWindowLimits(config, 300, 0.75);
  assert.equal(limits.valid, true);
  assert.equal(limits.dopplerMax, 4670);
  assert.equal(limits.maxDelayBins, 213);
  assert.equal(limits.maxRangeKm, 15);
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
  assert.equal(rangeInput.value, '15', 'S-band Step 3 must default to a feasible km range instead of invalid 50 km');
  assert.equal(rangeInput.max, '15');
  assert.match(target.querySelector('[data-wizard-search-hint]').textContent, /Max 15 km \(213 samples\)/);
  rangeInput.value = '50';
  rangeInput.dispatchEvent(new dom.window.Event('input'));
  assert.ok(target.querySelector('[data-wizard-search-hint]').classList.contains('warning'));
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  assert.match(target.querySelector('.setup-wizard-error').textContent, /15 km \(213-sample\) limit/);
  assert.equal(target.querySelector('[data-wizard-range]').value, '50',
    'Validation failure must preserve user input instead of resetting to defaults');
  const liveSpeedInput = target.querySelector('[data-wizard-speed]');
  liveSpeedInput.value = '100';
  liveSpeedInput.dispatchEvent(new dom.window.Event('input'));
  assert.ok(Number(target.querySelector('[data-wizard-range]').max) > 15,
    'Lowering max speed dynamically expands feasible range');
  target.querySelector('[data-wizard-range]').value = '15';
  target.querySelector('[data-wizard-speed]').value = '300';
  target.querySelector('[data-wizard-range]').dispatchEvent(new dom.window.Event('input'));
  target.querySelector('[data-wizard-next]').click();
  await new Promise(resolve => setImmediate(resolve));
  const checked = validateConfig(config);
  assert.equal(checked.valid, true, checked.errors.join('; '));
  assert.ok(config.process.ambiguity.delayMax <= 213);
  assert.ok(config.process.ambiguity.delayMin > -214);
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
