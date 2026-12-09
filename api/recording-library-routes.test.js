'use strict';

const assert = require('assert');
const {installRecordingLibraryRoutes} = require('./recording-library-routes');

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
