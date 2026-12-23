const assert = require('assert');
const fs = require('fs');
const os = require('os');
const path = require('path');
const yaml = require('js-yaml');
const {readConfig, saveDisplayOnly, configurationForReceiver} = require('./config-store');
const {validateConfig, effectiveRadarPlan} = require('./config-manager');

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-omission-invariants-'));
try {
  // 1. Omission parity across every receiver profile + Unconfigured replay.
  const minimalLegacy = receiverType => {
    const base = configurationForReceiver(receiverType === 'Unconfigured' ? 'RspDuo' : receiverType);
    const minimal = {
      capture: {
        fs: base.capture.fs,
        fc: base.capture.fc,
        device: receiverType === 'Unconfigured' ? {type: 'Unconfigured'} : JSON.parse(JSON.stringify(base.capture.device)),
        replay: receiverType === 'Unconfigured'
          ? {state: true, loop: false, file: path.join(dir, 'sample.iq'), sample_rate_hz: 2000000, frequency_hz: 539000000}
          : {state: false, loop: false, file: path.join(dir, 'sample.iq')}
      },
      process: {
        data: {cpi: 0.5, buffer: 2},
        ambiguity: {delayMin: -10, delayMax: 400, dopplerMin: -200, dopplerMax: 200},
        clutter: {enable: true, delayMin: -10, delayMax: 20},
        detection: {enable: true, pfa: 0.00001, nGuard: 2, nTrain: 6, minDelay: 5, minDoppler: 15, nCentroid: 6},
        tracker: {enable: true, initiate: {M: 3, N: 6, maxAcc: 10}, delete: 10}
      },
      location: {
        rx: {latitude: 40.1, longitude: -74.2, altitude: 10, name: 'RX'},
        tx: {latitude: 40.2, longitude: -74.3, altitude: 20, name: 'TX'}
      },
      truth: {adsb: {enabled: false, tar1090: 'http://127.0.0.1:8080/data/aircraft.json'}},
      save: {map: false, detection: false, path: `${dir}/`, retention: {automatic_cleanup: true, low_space_policy: 'stop_recording'}},
      network: {ip: '127.0.0.1', ports: {api: 3000, map: 3001, detection: 3002, track: 3003, timestamp: 4000, timing: 4001, iqdata: 4002}}
    };
    if (receiverType === 'Kraken' || receiverType === 'Cr8') {
      minimal.capture.device.surveillance_channels = minimal.capture.device.surveillance_channels.filter(
        c => c !== minimal.capture.device.reference_channel);
      minimal.process.surveillance_fusion = {mode: 'noncoherent', beams: 10};
    }
    return minimal;
  };

  for (const type of ['RspDuo', 'Usrp', 'HackRF', 'Kraken', 'Cr8', 'NetworkIQ', 'Unconfigured']) {
    const file = path.join(dir, `legacy-${type}.yml`);
    const raw = minimalLegacy(type);
    fs.writeFileSync(file, yaml.dump(raw));
    const doc = readConfig(file);
    assert.equal(doc.config.process.clutter.followAmbiguity, false, `${type}: omitted followAmbiguity`);
    assert.equal(doc.config.process.clutter.sliding_eca.enable, false, `${type}: omitted sliding_eca`);
    assert.equal(doc.config.process.bearing.manifold_recorder.enabled, 'off', `${type}: omitted manifold_recorder`);
    assert.equal(doc.config.process.performance.surveillance_workers, 1, `${type}: omitted surveillance_workers`);
    assert.equal(doc.config.process.performance.fft_threads, 1, `${type}: omitted fft_threads`);
    assert.equal(doc.config.save.retention.maximum_age_days, 0, `${type}: omitted retention max age`);
    assert.equal(doc.config.save.retention.maximum_total_gb, 0, `${type}: omitted retention max gb`);
    assert.equal(doc.config.truth.adsb.exchange_poll_interval, 2, `${type}: omitted exchange_poll_interval`);
    assert.equal(doc.config.truth.remote_id.smoothing_window, 10, `${type}: omitted remote_id smoothing`);
    assert.equal(doc.config.truth.remote_id.max_position_age, 30, `${type}: omitted remote_id max age`);
    for (const optPort of ['bearing', 'manifold', 'illuminator', 'causal_funnel'])
      assert.equal(doc.config.network.ports[optPort], undefined, `${type}: unused optional port ${optPort} not injected`);
    if (type === 'Kraken' || type === 'Cr8') {
      assert.equal(doc.config.process.surveillance_fusion.effective_beam_trials, undefined,
        `${type}: omitted effective_beam_trials must not inject 12 over beams=10`);
      assert.equal(doc.validation.valid, true, `${type}: ${doc.validation.errors.join('; ')}`);
    }
  }

  // 2. Legacy port collision regression (api bound to 3004/3005/3007/3008 with optional features omitted).
  for (const port of [3004, 3005, 3007, 3008]) {
    const file = path.join(dir, `port-${port}.yml`);
    const raw = minimalLegacy('RspDuo');
    raw.capture.replay.provenance = 'legacy-unqualified';
    raw.process.clutter.followAmbiguity = false;
    raw.network.ports.api = port;
    fs.writeFileSync(file, yaml.dump(raw));
    const doc = readConfig(file);
    assert.equal(doc.validation.valid, true, `port ${port} must not collide with unused optional ports: ${doc.validation.errors.join('; ')}`);
    assert.equal(doc.setupRequired, false, `port ${port} must not trigger setupRequired`);
  }

  // 3. Display-only save non-materialization: raw YAML outside display stays untouched, plan hash unchanged.
  {
    const file = path.join(dir, 'display-only.yml');
    const raw = minimalLegacy('RspDuo');
    fs.writeFileSync(file, yaml.dump(raw));
    const beforeDoc = readConfig(file);
    const beforePlan = effectiveRadarPlan(beforeDoc.config).semantic_sha256;
    const afterDoc = saveDisplayOnly(file, {max_hold_decay_db_per_second: 0}, beforeDoc.revision);
    const onDisk = yaml.load(fs.readFileSync(file, 'utf8'), {schema: yaml.JSON_SCHEMA});
    assert.deepEqual(onDisk.display, {max_hold_decay_db_per_second: 0});
    assert.equal(onDisk.process.clutter.sliding_eca, undefined, 'display-only save must not materialize sliding_eca');
    assert.equal(onDisk.process.bearing, undefined, 'display-only save must not materialize bearing');
    assert.equal(onDisk.save.retention.maximum_age_days, undefined, 'display-only save must not materialize retention caps');
    assert.equal(effectiveRadarPlan(afterDoc.config).semantic_sha256, beforePlan, 'display-only save preserves radar plan');
    // saveDisplayOnly error cases: stale revision (409), missing file (409), corrupt non-object YAML (422), invalid display (422).
    assert.throws(() => saveDisplayOnly(file, {max_hold_decay_db_per_second: 1}, beforeDoc.revision), err => err.status === 409);
    assert.throws(() => saveDisplayOnly(path.join(dir, 'missing.yml'), {max_hold_decay_db_per_second: 1}, 'x'), err => err.status === 409);
    const badFile = path.join(dir, 'non-object.yml');
    fs.writeFileSync(badFile, '- just-an-array\n');
    const badRev = readConfig(badFile).revision;
    assert.throws(() => saveDisplayOnly(badFile, {max_hold_decay_db_per_second: 1}, badRev), err => err.status === 422);
    assert.equal(fs.readFileSync(badFile, 'utf8'), '- just-an-array\n', 'non-object YAML must not be overwritten');
    assert.throws(() => saveDisplayOnly(file, {max_hold_decay_db_per_second: 99}, afterDoc.revision), err => err.status === 422);
    assert.throws(() => saveDisplayOnly(file, {unknown_key: 1}, afterDoc.revision), err => err.status === 422);
  }

  // 4. Prototype-pollution & malformed-draft fuzzing: validateConfig() never throws.
  const fuzzPayloads = [
    JSON.parse('{"__proto__":{"a":1}}'),
    JSON.parse('{"hasOwnProperty":{"a":1}}'),
    JSON.parse('{"toString":"x","valueOf":1,"constructor":{}}'),
    null, [], 'string', 42, {},
    {capture: null, process: null, location: null, truth: null, save: null, network: null},
    Object.create(null)
  ];
  for (const payload of fuzzPayloads) {
    let result;
    assert.doesNotThrow(() => { result = validateConfig(payload); }, 'validateConfig must never throw on malformed draft');
    assert.equal(result.valid, false);
  }

  // 5. Cross-feature C++ startup-crash validation parity.
  {
    const zeroClip = configurationForReceiver('Usrp');
    zeroClip.capture.aircraft_clips.enabled = true;
    zeroClip.capture.aircraft_clips.pre_seconds = 0;
    zeroClip.capture.aircraft_clips.post_seconds = 0;
    assert.equal(validateConfig(zeroClip).valid, false, 'zero-duration enabled aircraft_clips must fail validation');

    const replayNet = configurationForReceiver('NetworkIQ');
    replayNet.capture.fs = 50000;
    replayNet.capture.replay = {state: true, loop: false, file: path.join(dir, 'iq.bin'), sample_rate_hz: 2000000, frequency_hz: 539000000};
    assert.equal(validateConfig(replayNet).valid, true, `NetworkIQ replay must ignore dormant live fs: ${validateConfig(replayNet).errors.join('; ')}`);

    const replayRsp = configurationForReceiver('RspDuo');
    replayRsp.capture.fc = 50000000;
    replayRsp.capture.device.lnaState = 9;
    replayRsp.capture.replay = {state: true, loop: false, file: path.join(dir, 'iq.bin'), sample_rate_hz: 2000000, frequency_hz: 539000000};
    assert.equal(validateConfig(replayRsp).valid, true, `RspDuo replay must ignore dormant live fc LNA band: ${validateConfig(replayRsp).errors.join('; ')}`);

    const badHost = configurationForReceiver('Usrp');
    badHost.network.tracker_forward = {enabled: true, host: 'bad host:9999\n', port: 4010, annotate_adsb: true};
    assert.equal(validateConfig(badHost).valid, false, 'tracker_forward.host must reject whitespace/invalid hostname');

    const noncohNull = configurationForReceiver('Kraken');
    noncohNull.process.surveillance_fusion.mode = 'noncoherent';
    noncohNull.process.surveillance_fusion.direct_path_null_db = 10;
    const noncohRes = validateConfig(noncohNull);
    assert.equal(noncohRes.valid, false, 'noncoherent fusion with direct_path_null_db > 0 must fail');
    assert.equal(noncohRes.errors.length, new Set(noncohRes.errors).size, 'validation errors must not duplicate');

    const nullLane = configurationForReceiver('Usrp');
    nullLane.process.multi_illuminator = {enabled: true, illuminators: [null]};
    assert.doesNotThrow(() => validateConfig(nullLane), 'null illuminator entry must not crash validateConfig');
    assert.equal(validateConfig(nullLane).valid, false);

    // array_eigenbeam intentionally skips OFDM conditioning in CanonicalRadar.cpp:680,814;
    // it must emit a notice rather than blocking startup even under gpu-resident mode.
    const eigenOfdm = configurationForReceiver('Kraken');
    eigenOfdm.process.performance = {acceleration: 'gpu-resident', surveillance_workers: 2, fft_threads: 1};
    eigenOfdm.process.reference_synthesis = {...eigenOfdm.process.reference_synthesis, mode: 'array_eigenbeam', channels: [0, 1, 2, 3, 4]};
    eigenOfdm.process.clutter.ofdm_reference = {enable: true, occupied_bandwidth_hz: 2200000, block_fft_size: 32768, equalize_reference_for_eca: false};
    const eigenRes = validateConfig(eigenOfdm);
    assert.equal(eigenRes.valid, true, `gpu-resident array_eigenbeam + ofdm_reference must stay valid: ${eigenRes.errors.join('; ')}`);
    assert.ok(eigenRes.notices.some(n => n.field === 'process.clutter.ofdm_reference.enable'), 'array_eigenbeam + ofdm_reference must emit skip notice');

    // Dedicated-reference gpu-resident OFDM must still reject block_fft_size > 16384.
    const dedicatedOfdmBadFft = configurationForReceiver('Usrp');
    dedicatedOfdmBadFft.process.performance = {acceleration: 'gpu-resident'};
    dedicatedOfdmBadFft.process.clutter.ofdm_reference = {enable: true, occupied_bandwidth_hz: 2200000, block_fft_size: 32768};
    assert.equal(validateConfig(dedicatedOfdmBadFft).valid, false, 'dedicated-reference gpu-resident OFDM must reject block_fft_size > 16384');

    // Dedicated-reference multi_illuminator where ALL enabled lanes are ATSC-1.0 conditioned
    // skips ofdmConditioner in CanonicalRadar.cpp:680-681, so block_fft_size 32768 stays valid.
    const atscOnlyOfdm = configurationForReceiver('Usrp');
    atscOnlyOfdm.capture.fs = 6000000;
    atscOnlyOfdm.capture.fc = 539000000;
    atscOnlyOfdm.process.performance = {acceleration: 'gpu-resident'};
    atscOnlyOfdm.process.clutter.ofdm_reference = {enable: true, occupied_bandwidth_hz: 2200000, block_fft_size: 32768};
    atscOnlyOfdm.process.multi_illuminator = {enabled: true, illuminators: [{
      id: 'atsc-1', enabled: true, standard: 'ATSC-1.0', frequency_hz: 539000000,
      occupied_bandwidth_hz: 5380000, output_sample_rate_hz: 6000000,
      transmitter: {name: 'TX1', latitude: 38.9, longitude: -77.0, altitude: 200}
    }]};
    assert.equal(validateConfig(atscOnlyOfdm).valid, true, `ATSC-1.0-only multi_illuminator must skip resident OFDM FFT cap: ${validateConfig(atscOnlyOfdm).errors.join('; ')}`);

    // array_eigenbeam top-level with a per-lane manual role override sets arrayReference=false
    // in CanonicalRadar.cpp:138-150, so non-ATSC lanes must still reject resident block_fft_size > 16384.
    const eigenManualOverride = configurationForReceiver('Kraken');
    eigenManualOverride.capture.fs = 2400000;
    eigenManualOverride.capture.fc = 539000000;
    eigenManualOverride.process.performance = {acceleration: 'gpu-resident', surveillance_workers: 2, fft_threads: 1};
    eigenManualOverride.process.reference_synthesis = {...eigenManualOverride.process.reference_synthesis, mode: 'array_eigenbeam', channels: [0, 1, 2, 3, 4]};
    eigenManualOverride.process.clutter.ofdm_reference = {enable: true, occupied_bandwidth_hz: 2200000, block_fft_size: 32768};
    eigenManualOverride.process.multi_illuminator = {enabled: true, illuminators: [{
      id: 'manual-lane', enabled: true, standard: 'DVB-T', frequency_hz: 539000000,
      occupied_bandwidth_hz: 2000000, output_sample_rate_hz: 2400000,
      reference_channel: 0, surveillance_channels: [1, 2, 3, 4],
      transmitter: {name: 'TX1', latitude: 38.9, longitude: -77.0, altitude: 200}
    }]};
    const overrideRes = validateConfig(eigenManualOverride);
    assert.equal(overrideRes.valid, false, 'array_eigenbeam with manual per-lane roles must reject resident OFDM block_fft_size > 16384');
    assert.equal(overrideRes.notices.some(n => n.field === 'process.clutter.ofdm_reference.enable'), false, 'manual per-lane roles must not emit false OFDM skip notice');
  }

  console.log('Config omission invariants, display-only preservation, fuzz resilience, and C++ parity passed.');
} finally {
  fs.rmSync(dir, {recursive: true, force: true});
}
