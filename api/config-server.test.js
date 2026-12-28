'use strict';

const assert = require('assert');
const fs = require('fs');
const http = require('http');
const net = require('net');
const os = require('os');
const path = require('path');
const {spawn} = require('child_process');
const yaml = require('js-yaml');
const {encodeId} = require('./recording-library');

const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'blah2-api-test-'));
const filename = path.join(directory, 'config.yml');
const restartMarker = path.join(directory, 'restart-called');
const config = require('./config-store').configurationForReceiver('Kraken');
// Generic API validation does not exercise the separately covered automatic-
// gain transaction; keep this fixture fixed so unrelated validation failures
// are returned before any receiver lifecycle work.
config.capture.device.heimdall.gain_control = 'fixed';
const basePort = 20000 + (process.pid % 10000);
const truthPort = basePort + 20;
const suitePort = basePort + 21;
const suiteState = {settings: {center_freq: config.capture.fc, sample_rate: config.capture.fs},
  num_channels: config.capture.device.channel_count, max_elements: 8,
  operating_mode: 'coherent', reconfiguring: false, recovering: false};
// Every production live Kraken save observes Suite. Keep this generic API
// fixture entirely on loopback; never use the default real control endpoint.
const suiteFixture = net.createServer(socket => {
  socket.write(`${JSON.stringify(suiteState)}\n`);
  socket.setEncoding('utf8');
  let buffer = '';
  socket.on('data', chunk => {
    buffer += chunk;
    const lines = buffer.split('\n'); buffer = lines.pop();
    for (const line of lines.filter(Boolean)) {
      const command = JSON.parse(line);
      if (command.command === 'set_frequency') {
        suiteState.settings.center_freq = command.frequency;
        socket.write(`${JSON.stringify({status: 'success', frequency: command.frequency})}\n`);
      } else if (command.command === 'set_num_elements') {
        suiteState.num_channels = command.num_elements;
        socket.write(`${JSON.stringify({status: 'success', num_elements: command.num_elements})}\n`);
      } else throw new Error('Unexpected simulated Suite command');
      socket.write(`${JSON.stringify(suiteState)}\n`);
    }
  });
});
suiteFixture.listen(suitePort, '127.0.0.1');
config.capture.device.heimdall.host = '127.0.0.1';
config.capture.device.heimdall.control_port = suitePort;
config.save.path = `${path.join(directory, 'recordings')}/`;
// The fixture validates import semantics, not the developer workstation's
// current free-space reserve.
config.save.retention.minimum_free_gb = 0;
fs.mkdirSync(config.save.path, {recursive: true});
const truthRequests = [];
const truthFixture = http.createServer((req, res) => {
  truthRequests.push(req.url);
  const url = new URL(req.url, 'http://fixture.invalid');
  res.setHeader('Content-Type', 'application/json');
  if (url.pathname === '/receiver/data/aircraft.json') {
    // The configured four-CPI hold exists so a delayed feeder observation can
    // arrive for the original request epoch. Model that delay here instead of
    // returning a future observation that the <=1 s association contract must
    // correctly reject.
    const lagSeconds = (config.truth.adsb.association_lag_cpis || 0) * config.process.data.cpi;
    return res.end(JSON.stringify({now: Date.now() / 1000 - lagSeconds,
      aircraft: [{hex: 'abc123', flight: 'TEST', lat: 1, lon: 2,
        alt_geom: 1000, gs: 120, track: 90, seen_pos: 0}]}));
  }
  res.writeHead(404); res.end('{}');
});
truthFixture.listen(truthPort, '127.0.0.1');
config.truth.adsb = {enabled: true, tar1090: `127.0.0.1:${truthPort}/receiver`};
config.network.ip = '127.0.0.1';
Object.keys(config.network.ports).forEach((key, index) => {
  config.network.ports[key] = basePort + index;
});
fs.writeFileSync(filename, yaml.dump(config));
const pendingReceiverReceipt = {schemaVersion: 1, receiverType: 'Kraken',
  status: 'partial', configPersisted: false, operations: [{operation: 'set_frequency',
    commandSent: true, commandOutcome: 'unknown'}]};
fs.writeFileSync(`${filename}.receiver-state.json`, JSON.stringify({schemaVersion: 1,
  state: 'unknown', reconciliationRequired: true, applicationVerified: false,
  receipt: pendingReceiverReceipt}) + '\n');

const child = spawn(process.execPath, [path.join(__dirname, 'server.js'), filename], {
  env: {...process.env, BLAH2_RECEIVER_ORIGINS: 'http://127.0.0.1:49153',
    BLAH2_CONFIG_RESTART_COMMAND: JSON.stringify([
    process.execPath, '-e',
    `const fs=require('fs');fs.writeFileSync(${JSON.stringify(restartMarker)}, 'ok');if(fs.readFileSync(${JSON.stringify(filename)},'utf8').includes('RESTART_FAIL')){console.error('The fixed restart request was refused by the mock broker.');process.exit(23)}`
  ]), BLAH2_RECEIVER_TYPES: 'Kraken'},
  stdio: ['ignore', 'ignore', 'pipe']
});
let childError = '';
let revision = null;
child.stderr.on('data', chunk => { childError += chunk; });

function requestOnce(method, pathname, body, headers = {}) {
  return new Promise((resolve, reject) => {
    const payload = body === undefined ? null : JSON.stringify(body);
    const req = http.request({
      hostname: '127.0.0.1',
      port: config.network.ports.api,
      path: pathname,
      method,
      headers: {
        ...(method === 'PUT' ? {'X-VectorWarp-Receiver-Sync': 'synchronize-v1',
          'X-VectorWarp-Intent': 'config-write-v1'} : {}),
        ...(['PUT', 'POST'].includes(method) ? {Origin: `http://127.0.0.1:${config.network.ports.api}`} : {}),
        ...(revision ? {'If-Match': `"${revision}"`} : {}),
        ...(payload ? {'Content-Type': 'application/json',
          'Content-Length': Buffer.byteLength(payload)} : {}),
        ...headers
      }
    }, response => {
      let text = '';
      response.setEncoding('utf8');
      response.on('data', chunk => { text += chunk; });
      response.on('end', () => {
        let body = text;
        try { body = text ? JSON.parse(text) : null; } catch (_) { /* A 404 may be HTML. */ }
        resolve({status: response.statusCode, headers: response.headers, body});
      });
    });
    req.on('error', reject);
    if (payload) req.write(payload);
    req.end();
  });
}

function requestBinary(pathname, data, headers = {}) {
  return new Promise((resolve, reject) => {
    const req = http.request({hostname: '127.0.0.1', port: config.network.ports.api,
      path: pathname, method: 'POST', headers: {Origin: `http://127.0.0.1:${config.network.ports.api}`,
        'Content-Type': 'application/octet-stream', 'Content-Length': data.length,
        'X-VectorWarp-Intent': 'recording-import-v1', ...headers}}, response => {
      let text = ''; response.setEncoding('utf8'); response.on('data', chunk => { text += chunk; });
      response.on('end', () => {
        let body = text; try { body = text ? JSON.parse(text) : null; } catch (_) {}
        resolve({status: response.statusCode, body});
      });
    });
    req.on('error', reject); req.end(data);
  });
}

async function request(method, pathname, body, headers = {}) {
  try {
    return await requestOnce(method, pathname, body, headers);
  } catch (error) {
    if (error.code !== 'ECONNRESET') throw error;
    await new Promise(resolve => setTimeout(resolve, 40));
    return requestOnce(method, pathname, body, headers);
  }
}

async function waitForServer() {
  for (let attempt = 0; attempt < 50; attempt += 1) {
    try {
      const response = await request('GET', '/api/config/capabilities');
      if (response.status === 200) return response;
    } catch (_) {
      await new Promise(resolve => setTimeout(resolve, 40));
    }
  }
  throw new Error(`API did not start: ${childError}`);
}

async function waitForSystemStatus(predicate, message) {
  for (let attempt = 0; attempt < 50; attempt += 1) {
    const status = (await request('GET', '/api/system/status')).body;
    if (predicate(status)) return status;
    await new Promise(resolve => setTimeout(resolve, 10));
  }
  throw new Error(message);
}

function closeSocket(socket) {
  return new Promise(resolve => { socket.once('close', resolve); socket.end(); });
}

function connect(port) {
  return new Promise((resolve, reject) => {
    const socket = net.createConnection({host: '127.0.0.1', port}, () => resolve(socket));
    socket.once('error', reject);
  });
}

(async () => {
  try {
    const capabilities = await waitForServer();
    revision = capabilities.body.configRevision;
    assert.equal(capabilities.body.editable, true);
    assert.equal(capabilities.body.restartAvailable, true);
    const compactStatus = await request('GET', '/api/system/status?summary=1');
    assert.equal(compactStatus.status, 200);
    assert.equal(compactStatus.body.radar, 'no-data');
    assert.equal(compactStatus.body.build, undefined,
      'The continuously polled header status must omit full build/setup data');
    const plotlyHeaders = await request('HEAD', '/lib/plotly-2.20.0.min.js');
    assert.match(plotlyHeaders.headers['cache-control'] || '', /immutable/,
      'The large versioned plotting library must be reusable across pages');
    const compressedPlotly = await request('HEAD', '/lib/plotly-2.20.0.min.js', undefined,
      {'Accept-Encoding': 'gzip'});
    assert.equal(compressedPlotly.headers['content-encoding'], 'gzip');
    assert.ok(Number(compressedPlotly.headers['content-length']) < 1_500_000,
      'Plotting-library first load should be compressed for mobile browsers');
    // Query parsing is exposed by every HTTP route. These hostile-looking
    // inputs must stay data, never poison objects or take the API down.
    for (const query of [
      '?__proto__[polluted]=yes',
      '?constructor[prototype][polluted]=yes',
      `?${'deep'.repeat(200)}[value]=1`
    ]) {
      const response = await request('GET', `/api/system/status${query}`);
      assert.equal(response.status, 200, `Query must not break status: ${query.slice(0, 40)}`);
    }
    assert.equal({}.polluted, undefined);
    const busy = JSON.parse(JSON.stringify(config));
    busy.network.ports.map = truthPort;
    for (const method of ['POST', 'PUT']) {
      const rejected = await request(method, method === 'POST' ? '/api/config/validate' : '/api/config?restart=true', busy);
      assert.equal(rejected.status, 422);
      assert.ok(rejected.body.errors.some(error => error.includes('network.ports.map is already in use')));
    }
    assert.equal(fs.existsSync(restartMarker), false, 'Busy ports must not trigger a restart');
    const fileMode = fs.statSync(filename).mode & 0o777;
    fs.chmodSync(filename, 0o444);
    try {
      assert.equal((await request('GET', '/api/config/capabilities')).body.editable, false);
      assert.equal((await request('PUT', '/api/config?restart=true', config)).status, 503);
    } finally { fs.chmodSync(filename, fileMode); }
    assert.deepEqual(capabilities.body.deviceProfiles.map(item => item.type).sort(),
      ['Cr8', 'HackRF', 'Kraken', 'RspDuo', 'Usrp']);
    assert.deepEqual(capabilities.body.compiledLiveTypes, ['Kraken']);
    assert.equal(capabilities.body.deviceProfiles.find(item => item.type === 'Kraken').liveAvailable, true);
    assert.equal(capabilities.body.deviceProfiles.find(item => item.type === 'Cr8').description,
      'Dragon Labs CR-8 (8 channels) — experimental support. Please contact the VectorWarp developers if you encounter any issues.');
    for (const type of ['Cr8', 'RspDuo', 'Usrp', 'HackRF'])
      assert.equal(capabilities.body.deviceProfiles.find(item => item.type === type).liveAvailable, false);
    const folders = await request('GET', '/api/recordings/directories');
    assert.equal(folders.status, 200);
    assert.ok(folders.body.directories.some(item => item.path === config.save.path));
    const createdFolder = await request('POST', '/api/recordings/directories', {name: 'portable/session-a'},
      {'X-VectorWarp-Intent': 'recording-directory-v1'});
    assert.equal(createdFolder.status, 200);
    assert.ok(fs.statSync(createdFolder.body.path).isDirectory());
    const imported = await requestBinary('/api/recordings/import?filename=portable.blah2iq',
      Buffer.from('portable-recording-fixture'));
    assert.equal(imported.status, 201);
    assert.equal(fs.readFileSync(path.join(config.save.path, imported.body.filename), 'utf8'),
      'portable-recording-fixture');
    const removedImport = await request('DELETE', `/api/recordings/${encodeId(imported.body.filename)}`,
      undefined, {Origin: `http://127.0.0.1:${config.network.ports.api}`,
        'X-VectorWarp-Intent': 'recording-delete-v1'});
    assert.equal(removedImport.status, 200);
    assert.equal(fs.existsSync(path.join(config.save.path, imported.body.filename)), false);
    const aircraft = await request('GET', '/api/adsb');
    assert.equal(aircraft.status, 200);
    assert.equal(aircraft.body.aircraft[0].hex, 'abc123');
    const dd = await request('GET', '/api/adsb/delay-doppler');
    assert.equal(dd.status, 200);
    assert.deepEqual(dd.body, {}, 'One raw position is motion warmup');
    const alignedDd = await request('GET',
      '/api/adsb/delay-doppler?presentation=aligned&frame_timestamp=123456');
    assert.equal(alignedDd.status, 200);
    assert.equal(alignedDd.headers['x-vectorwarp-presentation-timestamp'], '123456',
      'ADS-B exposes the exact radar frame used for projection');
    const legacyLink = await request('GET', '/api/adsb2dd');
    assert.equal(legacyLink.body.url, '/api/adsb/delay-doppler');
    const feeds = await request('GET', '/api/adsb/status');
    assert.equal(feeds.body.online, true);
    const presentation = await request('GET', '/api/presentation/status');
    assert.equal(presentation.status, 200);
    assert.equal(presentation.body.presentation_delay_cpis, 0);
    assert.equal(presentation.body.expected_frame_interval_ms, config.process.data.cpi * 1000);
    assert.equal(presentation.body.relative_alignment_ms, null,
      'No radar frame must not impersonate an aligned presentation epoch');
    assert.equal((await request('GET', '/api/system/status')).body.adsbEnabled, true);
    assert.ok(truthRequests.some(url => url === '/receiver/data/aircraft.json'));

    const replayStatus = {input: 'replay', receiver: 'Kraken', state: 'playing',
      replayControlsAvailable: true,
      error: '', file: '/tmp/pass.mchq', sampleRate: 2400000, frequency: 527000000,
      positionSamples: 12, totalSamples: 24, loops: 0, trailingSamples: 0,
      recording: false, recordingFile: '', recordingError: '', recordedSamples: 0};
    assert.equal((await request('POST', '/api/processor/status', replayStatus)).status, 204);
    const replayControlHeaders = {Origin: `http://127.0.0.1:${config.network.ports.api}`,
      'X-VectorWarp-Intent': 'replay-control-v1'};
    let replayControl = await request('GET', '/api/replay/status');
    assert.equal(replayControl.body.active, true);
    assert.equal(replayControl.body.position_samples, 12);
    replayControl = await request('POST', '/api/replay/control', {action: 'pause'},
      replayControlHeaders);
    assert.equal(replayControl.status, 200); assert.equal(replayControl.body.paused, true);
    replayControl = await request('POST', '/api/replay/control', {action: 'skip', seconds: 1},
      replayControlHeaders);
    assert.equal(replayControl.body.seekSample, 24, 'Skip is bounded to the recording end');
    replayControl = await request('POST', '/api/replay/control', {action: 'seek', seconds: 0.0000025},
      replayControlHeaders);
    assert.equal(replayControl.body.seekSample, 6);
    assert.equal((await request('POST', '/api/replay/control', {action: 'seek', seconds: 'bad'},
      replayControlHeaders)).status, 400);
    await request('POST', '/api/processor/status', {...replayStatus, state: 'complete'});
    assert.equal((await request('GET', '/api/replay/status')).body.controlsAvailable, true);
    replayControl = await request('POST', '/api/replay/control', {action: 'play'}, replayControlHeaders);
    assert.equal(replayControl.status, 200);
    assert.equal(replayControl.body.seekSample, 0, 'Play at idle EOF must publish a rewind command');
    for (const terminal of [
      {...replayStatus, state: 'complete', replayControlsAvailable: false},
      {...replayStatus, state: 'error', error: 'Replay input failed'},
      {...replayStatus, state: 'stopped'}]) {
      await request('POST', '/api/processor/status', terminal);
      assert.equal((await request('GET', '/api/replay/status')).body.controlsAvailable, false);
      assert.equal((await request('POST', '/api/replay/control', {action: 'seek', seconds: 0},
        replayControlHeaders)).status, 409);
    }
    await request('POST', '/api/processor/status', replayStatus);
    assert.equal((await request('POST', '/api/replay/control', {action: 'play'},
      {Origin: 'https://unrelated.example', 'X-VectorWarp-Intent': 'replay-control-v1'})).status, 403);
    const truthRequestsBeforeReplay = truthRequests.length;
    for (const route of ['/api/adsb', '/api/adsb/delay-doppler', '/api/adsb2dd', '/api/adsb/status']) {
      const disabled = await request('GET', route);
      assert.equal(disabled.status, 200);
      assert.equal(disabled.body.disabledForReplay, true, `${route} must disclose replay suppression`);
      assert.equal(disabled.body.enabled, false);
    }
    assert.equal(truthRequests.length, truthRequestsBeforeReplay,
      'Replay must not fetch live aircraft or delay–Doppler truth');
    let system = (await request('GET', '/api/system/status')).body;
    assert.equal(system.processorFresh, true);
    assert.deepEqual(system.processor.input, 'replay');
    assert.equal(system.processor.state, 'playing');
    assert.equal(system.acceleration, null);
    assert.equal(system.clutterAcceleration, null, 'No timing must not imply a selected clutter backend');
    assert.equal((await request('POST', '/api/processor/status', {
      ...replayStatus, state: 'complete', positionSamples: 24
    })).status, 204);
    system = (await request('GET', '/api/system/status')).body;
    assert.equal(system.processorFresh, true, 'EOF status stays visible while telemetry is fresh');
    assert.equal(system.processor.state, 'complete');
    assert.equal((await request('POST', '/api/processor/status', {
      ...replayStatus, state: 'error', error: 'Recording truncated\nat packet 7'
    })).status, 204);
    system = (await request('GET', '/api/system/status')).body;
    assert.equal(system.processor.state, 'error');
    assert.equal(system.processor.error, 'Recording truncated at packet 7');
    assert.equal((await request('POST', '/api/processor/status',
      {...replayStatus, state: 'error', error: ''})).status, 422);
    assert.equal((await request('POST', '/api/processor/status', replayStatus,
      {Origin: 'https://unrelated.example'})).status, 403);
    assert.equal((await request('GET', '/capture/status')).body.supported, false,
      'Recording must be disabled while replay telemetry is fresh');
    assert.equal((await request('POST', '/api/processor/status', {
      ...replayStatus, input: 'live', state: 'live', file: ''
    })).status, 204);
    assert.equal((await request('GET', '/api/replay/status')).body.active, false);
    assert.equal((await request('POST', '/api/replay/control', {action: 'play'},
      replayControlHeaders)).status, 409);
    const restoredTruth = await request('GET', '/api/adsb');
    assert.equal(restoredTruth.status, 200);
    assert.equal(restoredTruth.body.aircraft[0].hex, 'abc123');
    assert.ok(truthRequests.length > truthRequestsBeforeReplay,
      'Live truth resumes only after live processor telemetry');

    const idleCapture = await request('GET', '/capture/status');
    assert.equal(idleCapture.status, 200);
    assert.equal(idleCapture.body.recording, false);
    assert.equal(idleCapture.body.elapsedSeconds, 0);
    assert.equal(idleCapture.body.available, false);
    assert.equal(idleCapture.body.clip.clipRevision, 0);
    assert.equal(idleCapture.body.clip.queuedClips, 0);
    const compactCapture = (await request('GET', '/capture/status?summary=1')).body;
    assert.equal(compactCapture.recording, false);
    assert.equal('clip' in compactCapture, false,
      'The global header status must not transfer the automatic-clip event ledger');
    const idleRequest = (await request('GET', '/capture/request')).body;
    assert.equal(idleRequest.recording, false); assert.equal(idleRequest.revision, 0);
    assert.equal(idleRequest.clip.clipRevision, 0);
    assert.equal(idleRequest.clip.pending, false);
    assert.equal((await request('POST', '/capture/toggle', undefined,
      {Origin: `http://127.0.0.1:${config.network.ports.api}`,
        'X-VectorWarp-Intent': 'recording-toggle-v1'})).status, 409);
    // Histories update from their own stream, even before the separate frame
    // marker arrives. Exercise real TCP -> stash -> HTTP in this isolated API.
    for (const [stream, endpoint, frame] of [
      ['map', '/stash/map', {timestamp: 1000, nRows: 1, delay: [1], doppler: [2], data: [[3]]}],
      ['detection', '/stash/detection', {timestamp: 1000, delay: [1], doppler: [2], snr: [3]}],
      ['iqdata', '/stash/iqdata', {timestamp: 1000, frequency: [100], spectrum: [3]}],
      ['timing', '/stash/timing', {timestamp: 1000, cpi: 10,
        captureBacklogSamples: [2400, 4800]}]
    ]) {
      await new Promise((resolve, reject) => {
        const socket = net.createConnection({host: '127.0.0.1', port: config.network.ports[stream]},
          () => socket.end(JSON.stringify(frame)));
        socket.on('close', resolve);
        socket.on('error', reject);
      });
      const history = (await request('GET', endpoint)).body;
      assert.equal(history.frameTimestamp ?? history.timestamp, 1000, `${stream} must update without a polling timer`);
    }
    const backlogTimingSocket = await new Promise((resolve, reject) => {
      const socket = net.createConnection({host: '127.0.0.1', port: config.network.ports.timing},
        () => {
          socket.write(JSON.stringify({timestamp: 1001, cpi: 10,
            captureBacklogSamples: [2400, 4800]}));
          setTimeout(() => resolve(socket), 20);
        });
      socket.on('error', reject);
    });
    const timingFrame = (await request('GET', '/api/timing')).body;
    backlogTimingSocket.end();
    assert.equal(timingFrame.capture_backlog_samples, 4800);
    assert.equal(timingFrame.capture_backlog_ms, 4800 / config.capture.fs * 1000,
      'Timing converts the largest per-channel queue from samples to milliseconds');
    assert.equal(timingFrame.presentation_delay_ms, 0);
    assert.equal(timingFrame.frame_excess_age_ms, timingFrame.frame_age_ms,
      'Unaligned timing reports the complete frame age as excess age');
    const exactEvidenceBeforeTerminal = (await request('GET', '/api/live-scorecard')).body
      .data_quality.event_time_rejections;
    const provisionalEvidenceBeforeTerminal =
      (await request('GET', '/api/live-scorecard/provisional')).body
        .data_quality.event_time_rejections;
    const terminalTimestamp = 1002;
    const terminalTimingSocket = await new Promise((resolve, reject) => {
      const socket = net.createConnection({host: '127.0.0.1', port: config.network.ports.timing},
        () => {
          socket.write(JSON.stringify({timestamp: terminalTimestamp, cpi: 10,
            captureTerminal: true, captureBacklogSamples: [1200, 2400]}));
          setTimeout(() => resolve(socket), 20);
        });
      socket.on('error', reject);
    });
    const terminalTiming = (await request('GET', '/api/timing')).body;
    assert.equal(terminalTiming.captureTerminal, true,
      'Terminal capture accounting remains the latest health snapshot');
    assert.equal((await request('GET',
      `/api/timing?presentation=aligned&frame_timestamp=${terminalTimestamp}`)).body, null,
    'Terminal capture accounting is not inserted into presentation history');
    assert.equal((await request('GET', '/api/live-scorecard')).body
      .data_quality.event_time_rejections, exactEvidenceBeforeTerminal,
    'Terminal capture accounting does not create an exact-timing rejection');
    assert.equal((await request('GET', '/api/live-scorecard/provisional')).body
      .data_quality.event_time_rejections, provisionalEvidenceBeforeTerminal,
    'Terminal capture accounting does not create a provisional evidence frame');
    terminalTimingSocket.end();
    const ambiguityBackend = {requested: 'auto', active: 'vulkan', state: 'ready',
      device: 'simulated GPU', reason: '', cpuMs: 8, gpuMs: 2};
    for (const [index, clutterBackend] of [
      {...ambiguityBackend, cpuMs: 14, gpuMs: 4, gpuExecuted: true, cpuExecuted: false},
      {...ambiguityBackend, active: 'cpu', state: 'fallback', reason: 'simulated clutter-only fallback',
        gpuExecuted: false, cpuExecuted: true},
      null
    ].entries()) {
      const frame = {timestamp: 1001 + index, cpi: 10, acceleration: ambiguityBackend,
        ...(clutterBackend ? {clutterAcceleration: clutterBackend} : {})};
      const socket = await new Promise((resolve, reject) => {
        const connection = net.createConnection({host: '127.0.0.1', port: config.network.ports.timing}, () => {
          connection.write(JSON.stringify(frame)); resolve(connection);
        });
        connection.on('error', reject);
      });
      const reported = await waitForSystemStatus(status => status.acceleration?.active === 'vulkan',
        'Timing frame was not observed while its socket remained connected');
      assert.deepEqual(reported.acceleration, ambiguityBackend, 'Existing ambiguity telemetry is unchanged');
      assert.deepEqual(reported.clutterAcceleration, clutterBackend,
        'Clutter state and execution flags propagate independently; older timing frames clear the field');
      const timingProbe = await connect(config.network.ports.timing);
      assert.deepEqual((await request('GET', '/api/system/status')).body.acceleration, ambiguityBackend,
        'An empty probe must not steal the active timing stream');
      await closeSocket(timingProbe);
      assert.deepEqual((await request('GET', '/api/system/status')).body.acceleration, ambiguityBackend,
        'Closing a non-owner must not clear active timing telemetry');
      await closeSocket(socket);
      assert.equal((await request('GET', '/api/system/status')).body.acceleration, null,
        'A closed timing stream must not leave GPU qualification telemetry current');
    }
    const reconnectedTimingSocket = await new Promise((resolve, reject) => {
      const socket = net.createConnection({host: '127.0.0.1', port: config.network.ports.timing}, () => resolve(socket));
      socket.on('error', reject);
    });
    assert.equal((await request('GET', '/api/system/status')).body.acceleration, null,
      'A new timing connection cannot reuse telemetry from the previous generation');
    await closeSocket(reconnectedTimingSocket);
    // Test-only frame marker; never touches a physical receiver.
    const timestampOne = Date.now();
    const timestampTwo = timestampOne + 1;
    const timestampSocket = await new Promise((resolve, reject) => {
      const socket = net.createConnection({host: '127.0.0.1', port: config.network.ports.timestamp}, () => {
        const first = JSON.stringify({timestamp: timestampOne});
        const second = JSON.stringify({timestamp: timestampTwo});
        socket.write(first.slice(0, 7));
        socket.write(first.slice(7) + second);
        resolve(socket);
      });
      socket.on('error', reject);
    });
    await waitForSystemStatus(status => status.lastFrameAt !== null,
      'Timestamp frame was not observed while its socket remained connected');
    assert.equal((await request('GET', '/api/timestamp')).body, timestampTwo,
      'Fragmented/coalesced timestamp frames did not preserve the newest complete value');
    const timestampProbe = await connect(config.network.ports.timestamp);
    assert.notEqual((await request('GET', '/api/system/status')).body.lastFrameAt, null,
      'An empty probe must not steal the active timestamp stream');
    await closeSocket(timestampProbe);
    assert.notEqual((await request('GET', '/api/system/status')).body.lastFrameAt, null,
      'Closing a non-owner must not clear the live frame marker');
    const startedCapture = await request('POST', '/capture/toggle', undefined,
      {Origin: `http://127.0.0.1:${config.network.ports.api}`,
        'X-VectorWarp-Intent': 'recording-toggle-v1'});
    assert.equal(startedCapture.body.requested, true);
    assert.equal(startedCapture.body.recording, false);
    assert.equal(startedCapture.body.revision, 1);
    const manualRequest = (await request('GET', '/capture/request')).body;
    assert.equal(manualRequest.recording, true); assert.equal(manualRequest.revision, 1);
    assert.equal(manualRequest.clip.clipRevision, 0,
      'Manual recording remains independent of ADS-B clip requests');
    assert.ok(Number.isFinite(startedCapture.body.startedAt));
    const processorCaptureFlag = await request('GET', '/capture');
    assert.equal(processorCaptureFlag.body, true,
      'Legacy processor polling contract must remain a JSON boolean');
    const liveRecording = {...replayStatus, input: 'live', state: 'live', file: '',
      recording: true, recordingRequestId: 1, recordingFile: '/tmp/new.blah2', recordedSamples: 128};
    assert.equal((await request('POST', '/api/processor/status', liveRecording)).status, 204);
    const activeCapture = await request('GET', '/capture/status');
    assert.equal(activeCapture.body.recording, true);
    assert.equal(activeCapture.body.requested, true);
    assert.equal(activeCapture.body.acknowledged, true);
    assert.equal(activeCapture.body.recordingFile, '/tmp/new.blah2');
    assert.equal(activeCapture.body.recordedSamples, 128);
    const pausedCapture = await request('POST', '/capture/pause', {paused: true},
      {Origin: `http://127.0.0.1:${config.network.ports.api}`,
        'X-VectorWarp-Intent': 'recording-pause-v1'});
    assert.equal(pausedCapture.body.requested, false);
    assert.equal(pausedCapture.body.paused, true);
    assert.equal(pausedCapture.body.segmented, true);
    assert.equal(pausedCapture.body.revision, 2);
    const pausingCapture = (await request('GET', '/capture/status?summary=1')).body;
    assert.equal(pausingCapture.pendingStop, true);
    assert.equal(pausingCapture.processorFresh, true);
    assert.equal(pausingCapture.acknowledged, false);
    assert.equal((await request('POST', '/api/processor/status', {
      ...liveRecording, recording: false, recordingRequestId: 2, recordingFile: ''
    })).status, 204);
    assert.equal((await request('GET', '/capture/status')).body.paused, true);
    const resumedCapture = await request('POST', '/capture/pause', {paused: false},
      {Origin: `http://127.0.0.1:${config.network.ports.api}`,
        'X-VectorWarp-Intent': 'recording-pause-v1'});
    assert.equal(resumedCapture.body.requested, true);
    assert.equal(resumedCapture.body.paused, false);
    assert.equal(resumedCapture.body.revision, 3);
    assert.equal((await request('POST', '/api/processor/status', {
      ...liveRecording, recording: true, recordingRequestId: 3,
      recordingFile: '/tmp/new-segment.blah2'
    })).status, 204);
    const stoppedCapture = await request('POST', '/capture/toggle', undefined,
      {Origin: `http://127.0.0.1:${config.network.ports.api}`,
        'X-VectorWarp-Intent': 'recording-toggle-v1'});
    assert.equal(stoppedCapture.body.requested, false);
    assert.equal(stoppedCapture.body.revision, 4);
    assert.equal(stoppedCapture.body.recording, true);
    assert.equal(stoppedCapture.body.startedAt, null);
    const closingCapture = (await request('GET', '/capture/status?summary=1')).body;
    assert.equal(closingCapture.pendingStop, true);
    assert.equal(closingCapture.processorFresh, true);
    assert.equal(closingCapture.acknowledged, false);
    await new Promise(resolve => setTimeout(resolve, 5100));
    const staleClosingCapture = (await request('GET', '/capture/status?summary=1')).body;
    assert.equal(staleClosingCapture.pendingStop, true);
    assert.equal(staleClosingCapture.processorFresh, false,
      'Slow finalization cannot extend processor telemetry freshness');
    assert.equal(staleClosingCapture.recording, true,
      'An expired receipt must not present an unacknowledged stop as idle');
    assert.equal(staleClosingCapture.recordingFile, '/tmp/new-segment.blah2');
    assert.equal(staleClosingCapture.recordedSamples, 128);
    assert.equal(staleClosingCapture.acknowledged, false);
    assert.equal((await request('GET', '/api/system/status')).body.processor, null,
      'Retained recording observations cannot make a stale processor healthy');
    assert.equal((await request('POST', '/api/processor/status', {
      ...liveRecording, recording: false, recordingRequestId: 4, recordingFile: ''
    })).status, 204);
    const finalizedCapture = (await request('GET', '/capture/status')).body;
    assert.equal(finalizedCapture.acknowledged, true);
    assert.equal(finalizedCapture.pendingStop, false);
    assert.equal(finalizedCapture.processorFresh, true);
    assert.equal(finalizedCapture.recording, false);
    assert.equal((await request('GET', '/capture/toggle')).status, 404);
    assert.equal((await request('POST', '/capture/toggle', undefined,
      {Origin: 'https://unrelated.example', 'X-VectorWarp-Intent': 'recording-toggle-v1'})).status, 403);
    assert.equal((await request('POST', '/capture/toggle', undefined,
      {Origin: '', 'X-VectorWarp-Intent': 'recording-toggle-v1'})).status, 403);
    assert.equal((await request('POST', '/capture/toggle', undefined,
      {Origin: `http://127.0.0.1:${config.network.ports.api}`})).status, 403);
    assert.equal((await request('POST', '/capture/toggle', undefined,
      {Origin: `http://127.0.0.1:${config.network.ports.api}`,
        'X-VectorWarp-Intent': 'recording-toggle-v1'})).body.requested, true);
    assert.equal((await request('POST', '/api/processor/status', {
      ...liveRecording, recording: false, recordingRequestId: 5, recordingError: 'Disk full\nrecording stopped'
    })).status, 204);
    const failedCapture = await request('GET', '/capture/status');
    assert.equal(failedCapture.body.requested, false,
      'A writer failure must clear the request instead of leaving Starting recording forever');
    assert.equal(failedCapture.body.recordingError, 'Disk full recording stopped');
    await closeSocket(timestampSocket);
    assert.equal((await request('GET', '/api/system/status')).body.lastFrameAt, null,
      'A closed timestamp stream must not leave a frame current');
    const reconnectedTimestampSocket = await new Promise((resolve, reject) => {
      const socket = net.createConnection({host: '127.0.0.1', port: config.network.ports.timestamp}, () => resolve(socket));
      socket.on('error', reject);
    });
    assert.equal((await request('GET', '/api/system/status')).body.lastFrameAt, null,
      'A new timestamp connection cannot reuse a frame from the previous generation');
    await closeSocket(reconnectedTimestampSocket);

    const foreign = await request('PUT', '/api/config?restart=true', config, {
      Origin: 'https://unrelated.example'
    });
    assert.equal(foreign.status, 403);
    assert.equal((await request('PUT', '/api/config?restart=true', config,
      {Origin: ''})).status, 403);
    assert.equal((await request('PUT', '/api/config?restart=true', config,
      {Origin: `https://127.0.0.1:${config.network.ports.api}`})).status, 403);
    assert.equal((await request('PUT', '/api/config?restart=true', config,
      {Host: 'rebound.invalid:3000', Origin: 'http://rebound.invalid:3000'})).status, 403);
    assert.equal((await request('PUT', '/api/config?restart=true', config,
      {'X-VectorWarp-Intent': 'wrong'})).status, 403);

    const invalid = JSON.parse(JSON.stringify(config));
    invalid.unexpected = true;
    const validationRejected = await request(
      'POST', '/api/config/validate', invalid);
    assert.equal(validationRejected.status, 422);
    assert.equal(validationRejected.body.valid, false);
    const rejected = await request('PUT', '/api/config?restart=true', invalid);
    assert.equal(rejected.status, 422);

    const validationAccepted = await request(
      'POST', '/api/config/validate', config);
    assert.equal(validationAccepted.status, 200);
    assert.equal(validationAccepted.body.valid, true);

    const beforeDisplay = (await request('GET', '/api/runtime/config')).body;
    const displayOnly = (await request('GET', '/api/config')).body;
    displayOnly.display.max_hold_decay_db_per_second = .001;
    const displaySaved = await request('PUT', '/api/config?restart=false', displayOnly,
      {'X-VectorWarp-Receiver-Sync': ''});
    assert.equal(displaySaved.status, 200, JSON.stringify(displaySaved.body));
    assert.equal(displaySaved.body.displayApplied, true);
    assert.equal(displaySaved.body.restarting, false);
    assert.deepEqual(displaySaved.body.receiverSync, pendingReceiverReceipt,
      'Display changes preserve unresolved receiver receipts');
    assert.equal(fs.existsSync(restartMarker), false, 'Display changes cannot restart radar');
    assert.deepEqual((await request('GET', '/api/runtime/config')).body,
      {...beforeDisplay, display: displayOnly.display}, 'Only display preferences update live');
    assert.equal((await request('GET', '/api/runtime/plan')).body.restartRequired, false);
    revision = displaySaved.body.revision;

    const adsbOnly = (await request('GET', '/api/config')).body;
    adsbOnly.truth.adsb.association_lag_cpis = 1;
    const runtimeLagBeforeSave = (await request('GET', '/api/adsb/status')).body.association_lag_cpis;
    const adsbSaved = await request('PUT', '/api/config?restart=false', adsbOnly,
      {'X-VectorWarp-Receiver-Sync': ''});
    assert.equal(adsbSaved.status, 200, JSON.stringify(adsbSaved.body));
    assert.equal(adsbSaved.body.restarting, false);
    assert.deepEqual(adsbSaved.body.receiverSync, pendingReceiverReceipt,
      'ADS-B persistence must not replace an unresolved receiver receipt');
    assert.equal(fs.existsSync(restartMarker), false,
      'ADS-B-only settings must not invoke the restart helper');
    assert.equal(yaml.load(fs.readFileSync(filename, 'utf8')).truth.adsb.association_lag_cpis, 1);
    assert.equal((await request('GET', '/api/adsb/status')).body.association_lag_cpis,
      runtimeLagBeforeSave, 'Saved ADS-B lag must not be claimed as live before API restart');
    revision = adsbSaved.body.revision;

    const mixedAdsbAndReceiver = JSON.parse(JSON.stringify(adsbOnly));
    mixedAdsbAndReceiver.capture.fc += 1000;
    const mixedRejected = await request('PUT', '/api/config?restart=false', mixedAdsbAndReceiver,
      {'X-VectorWarp-Receiver-Sync': ''});
    assert.equal(mixedRejected.status, 428,
      'An ADS-B edit must not bypass synchronization for a receiver change');
    assert.equal(yaml.load(fs.readFileSync(filename, 'utf8')).capture.fc, adsbOnly.capture.fc);

    const adsbApply = JSON.parse(JSON.stringify(adsbOnly));
    adsbApply.truth.adsb.poll_interval = 2;
    const adsbRestart = await request('PUT', '/api/config?restart=true', adsbApply,
      {'X-VectorWarp-Receiver-Sync': ''});
    assert.equal(adsbRestart.status, 409, JSON.stringify(adsbRestart.body));
    assert.equal(adsbRestart.body.code, 'RECEIVER_RECONCILIATION_REQUIRED');
    assert.deepEqual(adsbRestart.body.receiverSync, pendingReceiverReceipt);
    assert.equal(fs.existsSync(restartMarker), false,
      'An unresolved receiver transaction must block ADS-B Apply without restart');

    const updated = JSON.parse(JSON.stringify(config));
    updated.process.data.cpi = 0.25;
    updated.display.max_hold_decay_db_per_second = 0;
    updated.process.performance.fft_threads = 0;
    const liveTimingSocket = await new Promise((resolve, reject) => {
      const socket = net.createConnection({host: '127.0.0.1', port: config.network.ports.timing}, () => {
        socket.write(JSON.stringify({timestamp: 2001, cpi: 10, acceleration: ambiguityBackend})); resolve(socket);
      });
      socket.on('error', reject);
    });
    const liveTimestampSocket = await new Promise((resolve, reject) => {
      const socket = net.createConnection({host: '127.0.0.1', port: config.network.ports.timestamp}, () => {
        socket.write(JSON.stringify({timestamp: Date.now()})); resolve(socket);
      });
      socket.on('error', reject);
    });
    const liveStatus = await waitForSystemStatus(status => status.acceleration?.active === 'vulkan' &&
      status.lastFrameAt !== null, 'Live timing and timestamp streams were not observed before restart');
    assert.deepEqual(liveStatus.acceleration, ambiguityBackend,
      'Live streams make their own current telemetry visible before a restart');
    assert.equal((await request('PUT', '/api/config?restart=true', updated, {
      Origin: 'http://127.0.0.1:49152'
    })).status, 403);
    const preflight = await request('OPTIONS', '/api/config', undefined,
      {Origin: 'http://127.0.0.1:49153', 'Access-Control-Request-Method': 'PUT',
        'Access-Control-Request-Headers': 'content-type,if-match,x-vectorwarp-intent'});
    assert.equal(preflight.status, 204);
    assert.equal(preflight.headers['access-control-allow-origin'], 'http://127.0.0.1:49153');
    assert.match(preflight.headers['access-control-allow-headers'], /X-VectorWarp-Intent/);
    const accepted = await request('PUT', '/api/config?restart=true', updated,
      {Origin: 'http://127.0.0.1:49153'});
    assert.equal(accepted.headers['access-control-allow-origin'], 'http://127.0.0.1:49153');
    assert.equal(accepted.status, 200);
    assert.equal(accepted.body.restarting, true);
    revision = accepted.body.revision;
    for (let attempt = 0;
      attempt < 25 && !fs.existsSync(restartMarker); attempt += 1)
      await new Promise(resolve => setTimeout(resolve, 20));
    assert.ok(fs.existsSync(restartMarker),
      'Configured restart command was not executed');
    const afterRestart = (await request('GET', '/api/system/status')).body;
    assert.equal(afterRestart.lastFrameAt, null,
      'Restart invalidates the old timestamp generation before a new connection reports frames');
    assert.equal(afterRestart.acceleration, null,
      'Restart invalidates the old timing generation before it can qualify GPU setup');
    await Promise.all([closeSocket(liveTimingSocket), closeSocket(liveTimestampSocket)]);
    assert.equal(yaml.load(fs.readFileSync(filename, 'utf8')).process.data.cpi,
      0.25);
    assert.equal((await request('GET', '/api/runtime/config')).body.process.data.cpi,
      config.process.data.cpi, 'Saved timing must not impersonate the still-running configuration');
    assert.equal((await request('GET', '/api/runtime/config')).body.display.max_hold_decay_db_per_second,
      0, 'Saved display preferences apply without relabeling runtime processing');
    const plans = (await request('GET', '/api/runtime/plan')).body;
    assert.equal(plans.loaded.qualification, 'unpinned');
    assert.equal(plans.observation.schema, 'vectorwarp-runtime-plan-observation-v1');
    assert.equal(plans.execution.qualification, 'rejected', 'Unpinned runtime cannot attest promoted execution');
    assert.notEqual(plans.loaded.semantic_sha256, plans.saved.semantic_sha256);
    assert.equal(plans.restartRequired, true, 'Saved intent cannot attest the loaded plan');
    assert.equal((await request('GET', '/api/config')).body.process.data.cpi, 0.25);
    assert.ok(fs.existsSync(`${filename}.bak`));
    assert.equal(yaml.load(fs.readFileSync(filename, 'utf8')).process.performance.fft_threads, 0);

    const stale = await request('PUT', '/api/config?restart=false', updated, {'If-Match': '"stale"'});
    assert.equal(stale.status, 409);
    assert.equal(yaml.load(fs.readFileSync(filename, 'utf8')).process.data.cpi, 0.25);

    let previous = updated;
    for (const profile of capabilities.body.deviceProfiles) {
      const switched = JSON.parse(JSON.stringify(previous));
      switched.capture.fs = profile.sampleRate;
      switched.capture.device = profile.device;
      if (profile.type === 'Kraken') switched.capture.device.heimdall = {...profile.device.heimdall,
        host: '127.0.0.1', control_port: suitePort, gain_control: 'fixed'};
      switched.capture.replay.state = profile.liveAvailable === false;
      if (profile.type === 'HackRF') switched.capture.device.serial = ['0001', '0002'];
      for (const key of ['performance', 'reference_synthesis']) {
        if (profile.process?.[key] !== undefined)
          switched.process[key] = profile.process[key];
        else
          delete switched.process[key];
      }
      const deviceAccepted = await request(
        'PUT', '/api/config?restart=false', switched);
      assert.equal(deviceAccepted.status, 200, `${profile.type}: ${JSON.stringify(deviceAccepted.body)}`);
      revision = deviceAccepted.body.revision;
      assert.equal(yaml.load(fs.readFileSync(filename, 'utf8'))
        .capture.device.type, profile.type);
      previous = switched;
    }
    // Display-only save after a settled receiver save must keep the receiver
    // journal revision aligned so vectorwarp-config-guard never stops the processor.
    const settledDisplay = (await request('GET', '/api/config')).body;
    settledDisplay.display = {...(settledDisplay.display || {}), max_hold_decay_db_per_second: 0.05};
    const settledDisplayRes = await request('PUT', '/api/config?restart=false', settledDisplay,
      {'X-VectorWarp-Receiver-Sync': ''});
    assert.equal(settledDisplayRes.status, 200, JSON.stringify(settledDisplayRes.body));
    assert.equal(settledDisplayRes.body.displayApplied, true);
    revision = settledDisplayRes.body.revision;
    const {evaluateConfigRevision} = require('./config-revision-guard');
    const {createReceiverJournal} = require('./receiver-journal');
    const {readConfig: readDiskConfig} = require('./config-store');
    assert.equal(evaluateConfigRevision(readDiskConfig(filename),
      createReceiverJournal(filename).load()).quiesce, false,
      'Display-only save on a settled config must keep config-guard from stopping the processor');
    const unsupportedLive = JSON.parse(JSON.stringify(previous));
    unsupportedLive.capture.replay.state = false;
    const liveRejected = await request('PUT', '/api/config?restart=false', unsupportedLive);
    assert.equal(liveRejected.status, 422);
    assert.match(liveRejected.body.errors.join(' '), /unavailable for live capture/);
    const onDisk = yaml.load(fs.readFileSync(filename, 'utf8'));
    onDisk.location.rx.name = 'Edited outside browser';
    fs.writeFileSync(filename, yaml.dump(onDisk));
    const external = await request('GET', '/api/config');
    assert.equal(external.body.location.rx.name, 'Edited outside browser');
    assert.notEqual(external.headers.etag, `"${revision}"`);
    const conflict = await request('PUT', '/api/config?restart=false', previous);
    assert.equal(conflict.status, 409);
    revision = external.headers.etag.replace(/^"|"$/g, '');
    onDisk.location.tx.name = 'RESTART_FAIL';
    const failedRestart = await request('PUT', '/api/config?restart=true', onDisk);
    assert.equal(failedRestart.status, 200);
    let status;
    for (let i = 0; i < 60; i++) {
      status = (await request('GET', '/api/system/status')).body;
      if (status.restart.state === 'failed') break;
      await new Promise(resolve => setTimeout(resolve, 25));
    }
    assert.equal(status.restart.state, 'failed');
    assert.match(status.restart.message, /exit 23/);
    assert.match(status.restart.message, /fixed restart request was refused/);
    assert.equal((await request('GET', '/api/config')).status, 200,
      'Failed restart must not make saved settings inaccessible');

    // Verify a durable 'failed' restart receipt survives an API restart and is returned in status.restart.
    const restartReceiptFile = path.join(directory, 'restart-status.json');
    fs.writeFileSync(restartReceiptFile, JSON.stringify({
      schema: 1, state: 'failed', phase: 'start-processor',
      message: 'Processor remained inactive after receiver preparation; restart is incomplete. (exit 78).',
      exitCode: 78, updatedAt: Date.now()
    }));
    child.kill('SIGTERM');
    await new Promise(resolve => child.once('exit', resolve));
    const restartedChild = spawn(process.execPath, [path.join(__dirname, 'server.js'), filename], {
      env: {...process.env, BLAH2_RECEIVER_ORIGINS: 'http://127.0.0.1:49153',
        BLAH2_CONFIG_RESTART_COMMAND: JSON.stringify([process.execPath, '-e', 'process.exit(0)']),
        BLAH2_RECEIVER_TYPES: 'Kraken,NetworkIQ',
        VECTORWARP_RESTART_STATUS_FILE: restartReceiptFile},
      stdio: ['ignore', 'ignore', 'pipe']
    });
    try {
      await waitForServer();
      const postRestartStatus = (await request('GET', '/api/system/status')).body;
      assert.equal(postRestartStatus.restart.state, 'failed');
      assert.equal(postRestartStatus.restart.phase, 'start-processor');
      assert.equal(postRestartStatus.restart.exitCode, 78);
      assert.match(postRestartStatus.restart.message, /restart is incomplete/);

      // While a durable restart is actively 'running' after an API bounce, concurrent
      // PUT /api/config?restart=true must be rejected with 409.
      fs.writeFileSync(restartReceiptFile, JSON.stringify({
        schema: 1, state: 'running', phase: 'start-processor',
        message: 'Starting radar processing service.', exitCode: null, updatedAt: Date.now()
      }));
      const currentCfg = await request('GET', '/api/config');
      revision = currentCfg.headers.etag.replace(/^"|"$/g, '');
      const concurrent = await request('PUT', '/api/config?restart=true', {
        ...currentCfg.body,
        location: {...currentCfg.body.location, tx: {...currentCfg.body.location.tx, name: 'Blocked'}}
      });
      assert.equal(concurrent.status, 409, 'concurrent save+restart during durable running must return 409');
      assert.match(concurrent.body.errors.join(' '), /already in progress/);

      // Once durable receipt is terminal ('succeeded'), PUT /api/config?restart=true succeeds and
      // enters 'command-complete'; if the helper then fails pre-restart-api, status.restart surfaces 'failed'.
      fs.writeFileSync(restartReceiptFile, JSON.stringify({
        schema: 1, state: 'succeeded', phase: 'complete',
        message: 'Restart completed successfully.', exitCode: 0, updatedAt: Date.now()
      }));
      const started = await request('PUT', '/api/config?restart=true', {
        ...currentCfg.body,
        location: {...currentCfg.body.location, tx: {...currentCfg.body.location.tx, name: 'PreRestartApiFail'}}
      });
      assert.equal(started.status, 200);
      let commandCompleteSeen = false;
      for (let i = 0; i < 40; i++) {
        const cur = (await request('GET', '/api/system/status')).body;
        if (cur.restart.state === 'command-complete') { commandCompleteSeen = true; break; }
        await new Promise(resolve => setTimeout(resolve, 25));
      }
      assert.equal(commandCompleteSeen, true, 'non-blocking restart helper should reach command-complete');
      fs.writeFileSync(restartReceiptFile, JSON.stringify({
        schema: 1, state: 'failed', phase: 'stop-processor',
        message: 'Stopping radar processing service. (exit 1).', exitCode: 1, updatedAt: Date.now() + 10
      }));
      const preBounceFailed = (await request('GET', '/api/system/status')).body;
      assert.equal(preBounceFailed.restart.state, 'failed');
      assert.equal(preBounceFailed.restart.phase, 'stop-processor');
      assert.equal(preBounceFailed.restart.exitCode, 1);
      const preBounceSummary = (await request('GET', '/api/system/status?summary=1')).body;
      assert.equal(preBounceSummary.restart.state, 'failed');
      assert.equal(preBounceSummary.restart.phase, 'stop-processor');

      // Actual HTTP API entry point (/api/config/validate & PUT /api/config) for legacy
      // and explicit Kraken/6 replay admission vs live Kraken/6 refusal.
      const krakenBase = require('./config-store').configurationForReceiver('Kraken');
      krakenBase.network = JSON.parse(JSON.stringify(currentCfg.body.network));
      krakenBase.save = JSON.parse(JSON.stringify(currentCfg.body.save));
      krakenBase.capture.replay = {
        ...krakenBase.capture.replay, state: true, file: '/tmp/legacy-kraken6.blah2iq'
      };
      krakenBase.capture.device.channel_count = 6;
      krakenBase.capture.device.reference_channel = 0;
      krakenBase.capture.device.surveillance_channels = [0, 1, 2, 3, 4, 5];
      krakenBase.process.reference_synthesis = {
        ...krakenBase.process.reference_synthesis, mode: 'array_eigenbeam', channels: [0, 1, 2, 3, 4, 5]
      };
      const valLegacy = await request('POST', '/api/config/validate', krakenBase);
      assert.equal(valLegacy.status, 200, `Legacy Kraken/6 replay HTTP validate failed: ${JSON.stringify(valLegacy.body)}`);
      const krakenExplicit = JSON.parse(JSON.stringify(krakenBase));
      krakenExplicit.capture.device.channel_count = 5;
      krakenExplicit.capture.device.surveillance_channels = [0, 1, 2, 3, 4];
      krakenExplicit.capture.replay.channel_count = 6;
      krakenExplicit.capture.replay.reference_mode = 'array_eigenbeam';
      krakenExplicit.capture.replay.reference_channels = [0, 1, 2, 3, 4, 5];
      krakenExplicit.capture.replay.surveillance_channels = [0, 1, 2, 3, 4, 5];
      const valExplicit = await request('POST', '/api/config/validate', krakenExplicit);
      assert.equal(valExplicit.status, 200, `Explicit Kraken/6 replay HTTP validate failed: ${JSON.stringify(valExplicit.body)}`);
      const krakenLive6 = JSON.parse(JSON.stringify(krakenBase));
      krakenLive6.capture.replay.state = false;
      const valLive6 = await request('POST', '/api/config/validate', krakenLive6);
      assert.equal(valLive6.status, 422, 'Live Kraken/6 must fail HTTP validation');
      assert.ok(valLive6.body.errors.some(e => e.includes('capture.device.channel_count must be at most 5')));
      // Save legacy Kraken/6 replay config cleanly through PUT /api/config (pending save) and read back.
      const latestCfg = await request('GET', '/api/config');
      revision = latestCfg.headers.etag.replace(/^"|"$/g, '');
      const savedLegacy6 = await request('PUT', '/api/config?restart=false', krakenBase);
      assert.equal(savedLegacy6.status, 200, `Legacy Kraken/6 replay PUT save failed: ${JSON.stringify(savedLegacy6.body)}`);
      const readBack6 = await request('GET', '/api/config');
      assert.equal(readBack6.status, 200);
      assert.equal(readBack6.body.capture.replay.state, true);
      assert.equal(readBack6.body.capture.device.channel_count, 6);

      // PUT /api/config?restart=true with NetworkIQ executes restart helper and returns external-source acceptance.
      const netCfg = require('./config-store').configurationForReceiver('NetworkIQ');
      netCfg.network = JSON.parse(JSON.stringify(currentCfg.body.network));
      netCfg.save = JSON.parse(JSON.stringify(currentCfg.body.save));
      netCfg.capture.device = {type: 'NetworkIQ', endpoint: 'gnuradio://127.0.0.1:5655'};
      const preNetCfg = await request('GET', '/api/config');
      revision = preNetCfg.headers.etag.replace(/^"|"$/g, '');
      const savedNetRestart = await request('PUT', '/api/config?restart=true', netCfg);
      assert.equal(savedNetRestart.status, 200, `NetworkIQ restart=true failed: ${JSON.stringify(savedNetRestart.body)}`);
      assert.equal(savedNetRestart.body.restarting, true);
      assert.equal(savedNetRestart.body.receiverSync.receiverType, 'NetworkIQ');
      assert.equal(savedNetRestart.body.receiverSync.acceptance.configurationAuthority, 'External acquisition source');
      assert.equal(savedNetRestart.body.receiverSync.acceptance.hardwareReadback, false);
      let netRestartComplete = false;
      for (let i = 0; i < 200; i++) {
        const cur = (await request('GET', '/api/system/status')).body;
        if (cur.restart.state === 'command-complete') { netRestartComplete = true; break; }
        await new Promise(resolve => setTimeout(resolve, 25));
      }
      assert.equal(netRestartComplete, true, 'NetworkIQ restart=true should execute restart command to completion');
    } finally {
      restartedChild.kill('SIGTERM');
      await new Promise(resolve => restartedChild.once('exit', resolve));
    }
    console.log('Configuration API integration tests passed.');
  } finally {
    child.kill('SIGTERM');
    truthFixture.close();
    suiteFixture.close();
    fs.rmSync(directory, {recursive: true});
  }
})().catch(error => {
  console.error(error);
  if (childError) console.error(childError);
  process.exitCode = 1;
});
