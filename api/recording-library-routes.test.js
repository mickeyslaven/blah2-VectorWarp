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

assert.equal(routes.size, 10, 'all recording-library endpoints are installed together');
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
  } finally {
    fs.rmSync(tmpDir, {recursive: true, force: true});
  }
  console.log('recording-library routes passed');
})().catch(error => { console.error(error); process.exitCode = 1; });
