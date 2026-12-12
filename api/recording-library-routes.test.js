'use strict';

const assert = require('assert');
const {installRecordingLibraryRoutes, cleanupReplayProfileDependents} = require('./recording-library-routes');

const routes = new Map();
const app = {get: (route, handler) => routes.set(`GET ${route}`, handler),
  post: (route, handler) => routes.set(`POST ${route}`, handler),
  delete: (route, handler) => routes.set(`DELETE ${route}`, handler)};
let processor = {recording: true, recordingFile: '/recordings/active.mchq'};
let listOptions;
installRecordingLibraryRoutes(app, {
  recordingLibrary: {list: async options => { listOptions = options; return {recordings: [
    {path: '/recordings/active.mchq', filename: 'active.mchq', aircraft: []}]}; },
  directories: async () => ({}), resolve: () => null, createDirectory: async () => ({}),
  remove: async () => ({}), prepareForRecording: async () => ({}), directory: () => '/recordings'},
  recordingTimeline: {load: () => null, loadReplayProfile: () => null},
  recordingPasses: () => [{pass_id: 'pass-1'}], activeRecordingFile: value => value?.recordingFile || '',
  currentProcessor: () => processor, configWriteOriginAllowed: () => false
});

assert.equal(routes.size, 11, 'all recording-library endpoints are installed together');
const response = () => ({statusCode: 200, body: null, status(code) { this.statusCode = code; return this; },
  json(value) { this.body = value; return this; }});

(async () => {
  const list = response();
  await routes.get('GET /api/recordings')({query: {offset: '2', limit: '5'}}, list, assert.fail);
  assert.equal(list.statusCode, 200);
  assert.equal(listOptions.activeFile, '/recordings/active.mchq', 'reads live processor state');
  assert.deepEqual(listOptions.passes, [{pass_id: 'pass-1'}]);
  assert.equal(listOptions.offset, 2); assert.equal(listOptions.limit, 5);
  assert.equal(list.body.recordings[0].replay_file, '/recordings/active.mchq');
  assert.equal(list.body.recordings[0].path, undefined);

  processor = null;
  const refreshed = response();
  await routes.get('GET /api/recordings')({query: {}}, refreshed, assert.fail);
  assert.equal(listOptions.activeFile, '', 'does not retain stale processor state');

  const denied = response();
  await routes.get('POST /api/recordings/import')({query: {filename: 'clip.mchq'},
    get: () => 'recording-import-v1'}, denied, assert.fail);
  assert.equal(denied.statusCode, 403);
  assert.match(denied.body.error, /trusted VectorWarp origin/);

  // Legacy sidecarless 2-channel .blah2iq and .replay.json with retired keys must validate cleanly.
  const fs = require('fs');
  const os = require('os');
  const path = require('path');
  const {validateConfig} = require('./config-manager');
  const {configurationForReceiver} = require('./config-store');
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-replay-profile-'));
  try {
    const legacyIq = path.join(tmpDir, 'legacy-2ch.blah2iq');
    const hdr = Buffer.alloc(64);
    Buffer.from('BLAH2IQ\0').copy(hdr, 0);
    hdr.writeUInt32LE(1, 8); hdr.writeUInt32LE(64, 12); hdr.writeUInt32LE(2, 16);
    hdr.writeUInt32LE(2000000, 20); hdr.writeUInt32LE(539000000, 24); hdr.writeUInt32LE(1, 28);
    hdr.writeBigUInt64LE(40000n, 40); hdr.writeBigUInt64LE(1n, 48);
    fs.writeFileSync(legacyIq, hdr);
    const legacyRoutes = new Map();
    installRecordingLibraryRoutes(
      {get: (r, h) => legacyRoutes.set(`GET ${r}`, h), post: () => {}, delete: () => {}},
      {recordingLibrary: {resolve: id => id === 'legacy' ? legacyIq : null},
       recordingTimeline: {load: () => null, loadReplayProfile: () => ({
         configuration_complete: true,
         capture: {reference_channel: 0, surveillance_channels: [1]},
         process: {...configurationForReceiver('Usrp').process,
           tracker: {...configurationForReceiver('Usrp').process.tracker, track_guided_shadow: {enable: true}}}
       })},
       recordingPasses: () => [], activeRecordingFile: () => '',
       currentProcessor: () => null, configWriteOriginAllowed: () => true});
    const res = response();
    await legacyRoutes.get('GET /api/recordings/:id/replay-profile')({params: {id: 'legacy'}}, res, assert.fail);
    assert.equal(res.statusCode, 200);
    assert.deepEqual(res.body.reference_channels, [0]);
    assert.deepEqual(res.body.surveillance_channels, [1]);
    assert.equal(res.body.channel_count, 2);
    assert.equal(res.body.sample_rate_hz, 2000000);
    assert.equal(res.body.profile.process.tracker.track_guided_shadow, undefined);
    const merged = configurationForReceiver('Kraken');
    merged.process = res.body.profile.process;
    merged.capture.replay = {...merged.capture.replay, state: true, file: legacyIq,
      sample_rate_hz: res.body.sample_rate_hz, frequency_hz: res.body.frequency_hz,
      channel_count: res.body.channel_count, reference_channel: res.body.reference_channel,
      reference_mode: res.body.reference_mode, reference_channels: res.body.reference_channels,
      surveillance_channels: res.body.surveillance_channels};
    const checked = validateConfig(merged);
    assert.equal(checked.valid, true, checked.errors.join('; '));

    // GET /api/recordings/:id/radar-evidence for legacy clip (no timeline)
    const missingEvidenceRes = response();
    await legacyRoutes.get('GET /api/recordings/:id/radar-evidence')({params: {id: 'unknown'}}, missingEvidenceRes, assert.fail);
    assert.equal(missingEvidenceRes.statusCode, 404);

    const legacyEvidenceRes = response();
    await legacyRoutes.get('GET /api/recordings/:id/radar-evidence')({params: {id: 'legacy'}}, legacyEvidenceRes, assert.fail);
    assert.equal(legacyEvidenceRes.statusCode, 200);
    assert.equal(legacyEvidenceRes.body.timeline_available, false);
    assert.equal(legacyEvidenceRes.body.radar_summary.status, 'unavailable');
    assert.equal(legacyEvidenceRes.body.radar_summary.reason, 'no_saved_radar_products');
    assert.equal(legacyEvidenceRes.body.frames_count, 0);
    assert.deepEqual(legacyEvidenceRes.body.frames, []);

    // Archived replay profiles with live canonical doppler_ridge_clutter.enable: true or
    // disabled parents (tracker.enable: false / tbd.enable: false / detection.enable: false)
    // must clean dependent settings so validateConfig() passes in replay mode.
    const canonicalKraken = configurationForReceiver('Kraken');
    canonicalKraken.capture.device.heimdall.gain_control = 'fixed';
    canonicalKraken.capture.device.heimdall.gain = 20;
    canonicalKraken.capture.device.array_geometry = {
      shape: 'regular_polygon', units: 'm', coordinate_frame: 'array_xy_right_handed',
      mapping_confirmed: true, geometry_confirmed: true, orientation_confirmed: true,
      x_axis_bearing_deg_true: 0,
      bearing_channels: [0, 1, 2, 3, 4],
      elements: Array.from({length: 5}, (_, i) => ({
        id: `channel-${i}`, daq_channel: i, receiver_serial: String(1000 + i),
        position: [Math.cos(2 * Math.PI * i / 5) * 0.2, Math.sin(2 * Math.PI * i / 5) * 0.2, 0]
      }))
    };
    const buildReplayMerged = profileProcess => {
      const cfg = JSON.parse(JSON.stringify(canonicalKraken));
      cfg.process = JSON.parse(JSON.stringify(profileProcess));
      cfg.capture.replay = {
        ...cfg.capture.replay, state: true, file: legacyIq,
        sample_rate_hz: 2400000, frequency_hz: 527000000, channel_count: 5,
        reference_mode: 'array_eigenbeam', reference_channels: [0, 1, 2, 3, 4],
        surveillance_channels: [0, 1, 2, 3, 4], provenance: 'decision-grade'
      };
      return cfg;
    };

    const canonicalRidgeProcess = JSON.parse(JSON.stringify(canonicalKraken.process));
    canonicalRidgeProcess.surveillance_fusion = {mode: 'coherent_beam_bank', beams: 12, effective_beam_trials: 12, direct_path_null_db: 0};
    canonicalRidgeProcess.detection.track_before_detect = {
      enable: true, max_cpis: 8, motion_bins: 1, fractional_delay: true,
      phase_coherent: true, phase_coherent_policy: 'coherent_fixed_hypothesis_publication_research_v1',
      dyadic_expiry_observation: false
    };
    canonicalRidgeProcess.tracker.initiate.M = 3;
    canonicalRidgeProcess.tracker.initiate.N = 17;
    canonicalRidgeProcess.tracker.delete = 7;
    canonicalRidgeProcess.tracker.gpu_capacity = 256;
    canonicalRidgeProcess.tracker.beam_tolerance = 1;
    canonicalRidgeProcess.tracker.initiate.doppler_ridge_clutter = {
      enable: true, persistence_cpis: 4, doppler_tolerance_hz: 1.5, minimum_delay_separation_km: 1.5
    };

    const trackerOffProcess = JSON.parse(JSON.stringify(canonicalRidgeProcess));
    trackerOffProcess.tracker.enable = false;
    trackerOffProcess.tracker.initiate.stationary_clutter = {enable: true, persistence_cpis: 4};
    trackerOffProcess.bearing = {...trackerOffProcess.bearing, enable: true, reference_anchor: 'fixed_site_projected'};
    trackerOffProcess.evidence = {causal_funnel: {enabled: true, epoch_id: 'test-epoch-1', path: '/tmp/cf', max_candidates: 32, max_queue: 8, max_queue_mb: 16, max_file_mb: 8, max_files: 4}};

    const tbdOffProcess = JSON.parse(JSON.stringify(canonicalRidgeProcess));
    tbdOffProcess.detection.track_before_detect.enable = false;
    tbdOffProcess.detection.integration_cpis = 1;
    tbdOffProcess.detection.integration_motion_bins = 1;
    tbdOffProcess.bearing = {...tbdOffProcess.bearing, enable: true};

    const detectionOffProcess = JSON.parse(JSON.stringify(canonicalRidgeProcess));
    detectionOffProcess.detection.enable = false;
    detectionOffProcess.detection.integration_motion_bins = 1;

    const targetProtectionProcess = JSON.parse(JSON.stringify(canonicalRidgeProcess));
    targetProtectionProcess.performance = {acceleration: 'gpu'};
    targetProtectionProcess.reference_synthesis = {
      ...targetProtectionProcess.reference_synthesis,
      target_protection_enabled: true, target_protection_beams: 24, target_protection_beam_index: 3
    };

    for (const [label, rawProc] of [
      ['canonical-coherent-ridge', canonicalRidgeProcess],
      ['tracker-disabled', trackerOffProcess],
      ['tbd-disabled', tbdOffProcess],
      ['detection-disabled', detectionOffProcess],
      ['target-protection-replay', targetProtectionProcess]
    ]) {
      const replayRoutes = new Map();
      installRecordingLibraryRoutes(
        {get: (r, h) => replayRoutes.set(`GET ${r}`, h), post: () => {}, delete: () => {}},
        {recordingLibrary: {resolve: id => id === 'archived' ? legacyIq : null},
         recordingTimeline: {load: () => null, loadReplayProfile: () => ({
           configuration_complete: true,
           capture: {reference_mode: 'array_eigenbeam', reference_channels: [0, 1, 2, 3, 4], surveillance_channels: [0, 1, 2, 3, 4]},
           process: rawProc
         })},
         recordingPasses: () => [], activeRecordingFile: () => '',
         currentProcessor: () => null, configWriteOriginAllowed: () => true});
      const r = response();
      await replayRoutes.get('GET /api/recordings/:id/replay-profile')({params: {id: 'archived'}}, r, assert.fail);
      assert.equal(r.statusCode, 200);
      assert.equal(r.body.profile.process.tracker.initiate.doppler_ridge_clutter.enable, false,
        `${label}: doppler_ridge_clutter.enable must be cleared for replay`);
      if (label === 'target-protection-replay') {
        assert.equal(r.body.profile.process.reference_synthesis.target_protection_enabled, false,
          'target_protection_enabled must be cleared for replay');
        // Also simulate recordingReplayProfile() deleting performance before merge
        delete r.body.profile.process.performance;
      }
      const replayMerged = buildReplayMerged(r.body.profile.process);
      const resCheck = validateConfig(replayMerged);
      assert.equal(resCheck.valid, true, `${label}: ${resCheck.errors.join('; ')}`);
    }
    // Direct helper also cleans in-memory profile for recordingReplayProfile(), including injected cleanup hook.
    let hookCalled = false;
    const directCleaned = cleanupReplayProfileDependents({process: JSON.parse(JSON.stringify(targetProtectionProcess))}, {
      cleanupDisabledFeatureDependents: doc => { hookCalled = true; return doc; }
    });
    assert.equal(hookCalled, true);
    assert.equal(directCleaned.process.tracker.initiate.doppler_ridge_clutter.enable, false);
    assert.equal(directCleaned.process.reference_synthesis.target_protection_enabled, false);

    // Live server.js recordingReplayProfile() with Kraken + acceleration: 'gpu' + target_protection_enabled: true ->
    // persisted replay profile validates cleanly when merged in replay mode.
    await (async () => {
      const http = require('http');
      const net = require('net');
      const {spawn} = require('child_process');
      const yaml = require('js-yaml');
      const srvDir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-replay-srv-'));
      const srvPorts = await new Promise((resolve, reject) => {
        const list = [];
        const srvs = [];
        (function next() {
          if (list.length === 11) return Promise.all(srvs.map(s => new Promise(r => s.close(r)))).then(() => resolve(list), reject);
          const s = net.createServer();
          s.on('error', reject);
          s.listen(0, '127.0.0.1', () => { list.push(s.address().port); srvs.push(s); next(); });
        })();
      });
      const srvCfg = JSON.parse(JSON.stringify(canonicalKraken));
      srvCfg.network.ip = '127.0.0.1';
      ['api', 'map', 'detection', 'track', 'illuminator', 'bearing', 'manifold', 'causal_funnel', 'timestamp', 'timing', 'iqdata']
        .forEach((k, idx) => { srvCfg.network.ports[k] = srvPorts[idx]; });
      srvCfg.save.path = `${path.join(srvDir, 'rec')}/`;
      srvCfg.save.retention = {...(srvCfg.save.retention || {}), minimum_free_gb: 0};
      fs.mkdirSync(srvCfg.save.path, {recursive: true});
      const recFile = path.join(srvCfg.save.path, 'kraken-tp.mchq');
      fs.writeFileSync(recFile, Buffer.alloc(64));
      srvCfg.process = JSON.parse(JSON.stringify(targetProtectionProcess));
      srvCfg.process.tracker.initiate.doppler_ridge_clutter.enable = false;
      srvCfg.capture.device.heimdall.gain_control = 'fixed';
      srvCfg.capture.device.heimdall.gain = 20;
      srvCfg.process.performance = {acceleration: 'gpu'};
      const srvCfgFile = path.join(srvDir, 'config.yml');
      fs.writeFileSync(srvCfgFile, yaml.dump(srvCfg));
      const srvProc = spawn(process.execPath, [path.join(__dirname, 'server.js'), srvCfgFile], {
        env: {...process.env, BLAH2_SETUP_HOST: '127.0.0.1'},
        stdio: ['ignore', 'pipe', 'pipe']
      });
      try {
        for (let i = 0; i < 60; i++) {
          try {
            const ok = await new Promise(r => {
              const req = http.get({host: '127.0.0.1', port: srvPorts[0], path: '/api/system/status', timeout: 500}, res => {
                res.resume(); r(res.statusCode === 200);
              });
              req.on('error', () => r(false));
            });
            if (ok) break;
          } catch (_) {}
          await new Promise(r => setTimeout(r, 100));
        }
        const statusBody = JSON.stringify({
          input: 'live', state: 'live', receiver: 'Kraken', error: '', file: '',
          positionSamples: 0, totalSamples: 0, loops: 0, trailingSamples: 0,
          recording: true, recordingFile: recFile, recordingError: '',
          recordedSamples: 2400000, sampleRate: 2400000, frequency: 527000000
        });
        await new Promise((resolve, reject) => {
          const req = http.request({
            host: '127.0.0.1', port: srvPorts[0], path: '/api/processor/status', method: 'POST',
            headers: {Origin: `http://127.0.0.1:${srvPorts[0]}`, 'Content-Type': 'application/json',
              'Content-Length': Buffer.byteLength(statusBody)}
          }, res => { res.resume(); assert.equal(res.statusCode, 204); resolve(); });
          req.on('error', reject);
          req.end(statusBody);
        });
        for (let i = 0; i < 40 && !fs.existsSync(`${recFile}.replay.json`); i++) {
          await new Promise(r => setTimeout(r, 25));
        }
        const {encodeId} = require('./recording-library');
        const rpRes = await new Promise((resolve, reject) => {
          const req = http.get({
            host: '127.0.0.1', port: srvPorts[0],
            path: `/api/recordings/${encodeURIComponent(encodeId(path.basename(recFile)))}/replay-profile`
          }, res => {
            let raw = ''; res.setEncoding('utf8'); res.on('data', c => { raw += c; });
            res.on('end', () => resolve({status: res.statusCode, body: JSON.parse(raw)}));
          });
          req.on('error', reject);
        });
        assert.equal(rpRes.status, 200);
        assert.equal(rpRes.body.configuration_complete, true, 'live server.js must write packaged replay profile');
        assert.equal(rpRes.body.profile.process.reference_synthesis.target_protection_enabled, false);
        const mergedSrvReplay = buildReplayMerged(rpRes.body.profile.process);
        const srvReplayCheck = validateConfig(mergedSrvReplay);
        assert.equal(srvReplayCheck.valid, true, srvReplayCheck.errors.join('; '));
      } finally {
        if (srvProc.exitCode === null) {
          srvProc.kill('SIGTERM');
          await new Promise(r => srvProc.once('exit', r));
        }
        fs.rmSync(srvDir, {recursive: true, force: true});
      }
    })();

    // GET /api/recordings/:id/radar-evidence for clip with saved compact radar products
    const {RecordingTimeline} = require('./recording-timeline');
    const evidenceClip = path.join(tmpDir, 'kraken-evidence.mchq');
    fs.writeFileSync(evidenceClip, Buffer.alloc(16));
    const tl = new RecordingTimeline();
    const lin = {available: true, captureEpochExact: '9', firstInputSampleExact: '0', endInputSampleExact: '2400000'};
    tl.acceptPrimaryProduct('map', {
      timestamp: 8000, nRows: 128, nCols: 64, noisePower: -44, maxPower: 20,
      delay: [0, 10, 20], doppler: [-40, 0, 40], data: [[1, 2]], input_lineage: lin
    }, {receiver: 'Kraken', now: 8000});
    tl.acceptPrimaryProduct('detection', {
      timestamp: 8000, delay: [10], doppler: [22], snr: [17], input_lineage: lin
    }, {receiver: 'Kraken', now: 8000});
    tl.acceptPrimaryProduct('tracker', {
      timestamp: 8000, n: 1, nActive: 1,
      data: [{id: 'K1', state: 'active', measured: true, source: 'detector',
        delay: 10, doppler: 22, acceleration: 0.1, n: 3, snr: 17, associated_delay: [9, 10]}],
      input_lineage: lin
    }, {receiver: 'Kraken', now: 8000});
    await tl.write(evidenceClip, 7500, 8500, {receiver: 'Kraken', sample_rate_hz: 2400000});

    const evRoutes = new Map();
    installRecordingLibraryRoutes(
      {get: (r, h) => evRoutes.set(`GET ${r}`, h), post: () => {}, delete: () => {}},
      {recordingLibrary: {resolve: id => id === 'ev1' ? evidenceClip : null},
       recordingTimeline: tl,
       recordingPasses: () => [], activeRecordingFile: () => '',
       currentProcessor: () => null, configWriteOriginAllowed: () => true});
    const evRes = response();
    await evRoutes.get('GET /api/recordings/:id/radar-evidence')({params: {id: 'ev1'}}, evRes, assert.fail);
    assert.equal(evRes.statusCode, 200);
    assert.equal(evRes.body.file, evidenceClip);
    assert.equal(evRes.body.timeline_available, true);
    assert.equal(evRes.body.schema, 'vectorwarp-recording-timeline-v2');
    assert.equal(evRes.body.receiver, 'Kraken');
    assert.deepEqual(evRes.body.lanes, ['primary']);
    assert.equal(evRes.body.frames_count, 1);
    assert.equal(evRes.body.radar_summary.status, 'available');
    assert.equal(evRes.body.radar_summary.measured_moving_tracks, 1);
    assert.equal(evRes.body.radar_summary.matched_detections, 1);
    assert.equal(evRes.body.frames[0].products.map, null);
    assert.equal(evRes.body.frames[0].products.tracks.data[0].id, 'K1');
    assert.equal(evRes.body.frames[0].products.tracks.data[0].associated_delay, undefined);

    // P2 #2 regression: unexpected errors in radar-evidence route forward to next(error)
    const errRoutes = new Map();
    installRecordingLibraryRoutes(
      {get: (r, h) => errRoutes.set(`GET ${r}`, h), post: () => {}, delete: () => {}},
      {recordingLibrary: {resolve: () => { throw new Error('boom'); }},
       recordingTimeline: tl,
       recordingPasses: () => [], activeRecordingFile: () => '',
       currentProcessor: () => null, configWriteOriginAllowed: () => true});
    let forwarded = null;
    await errRoutes.get('GET /api/recordings/:id/radar-evidence')({params: {id: 'ev1'}}, response(), err => { forwarded = err; });
    assert.equal(forwarded?.message, 'boom', 'radar-evidence forwards unexpected errors to Express next()');
  } finally {
    fs.rmSync(tmpDir, {recursive: true, force: true});
  }
  console.log('recording-library routes passed');
})().catch(error => { console.error(error); process.exitCode = 1; });
