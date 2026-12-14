'use strict';

// Hardware-free loopback contract. Runs on Linux and macOS through the same
// production ingestion/status routes consumed by the common browser status.
const assert = require('assert/strict');
const fs = require('fs');
const net = require('net');
const os = require('os');
const path = require('path');
const {spawn} = require('child_process');
const yaml = require('js-yaml');

const delay = ms => new Promise(resolve => setTimeout(resolve, ms));
const idle = {active: false, detectedCount: 0, correctedCount: 0,
  lastDetectedAt: 0, lastCorrectedAt: 0};
const health = {schema: 1, receiver: 'RspDuo', monitoring: true,
  overload: {A: {...idle}, B: {...idle}}, ackFailures: 0};
const live = {input: 'live', receiver: 'RspDuo', state: 'live', error: '', file: '',
  sampleRate: 2000000, frequency: 551000000, positionSamples: 0, totalSamples: 0,
  loops: 0, trailingSamples: 0, recording: false, recordingFile: '',
  recordingError: '', recordedSamples: 0, recordingRequestId: 0};

async function reservePorts(count) {
  const listeners = await Promise.all(Array.from({length: count}, () => new Promise((resolve, reject) => {
    const listener = net.createServer();
    listener.once('error', reject);
    listener.listen(0, '127.0.0.1', () => resolve(listener));
  })));
  const ports = listeners.map(listener => listener.address().port);
  await Promise.all(listeners.map(listener => new Promise(resolve => listener.close(resolve))));
  return ports;
}

(async () => {
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-health-api-'));
  const filename = path.join(directory, 'config.yml');
  let child;
  let errors = '';
  try {
    const config = require('./config-store').configurationForReceiver('RspDuo');
    config.network.ip = '127.0.0.1';
    const ports = await reservePorts(Object.keys(config.network.ports).length);
    Object.keys(config.network.ports).forEach((name, index) => { config.network.ports[name] = ports[index]; });
    fs.writeFileSync(filename, yaml.dump(config));
    const origin = `http://127.0.0.1:${config.network.ports.api}`;
    child = spawn(process.execPath, [path.join(__dirname, 'server.js'), filename], {
      env: {...process.env, BLAH2_PREVIEW: 'true', BLAH2_RECEIVER_TYPES: 'RspDuo',
        BLAH2_CONFIG_RESTART_COMMAND: '', VECTORWARP_VERSION: '9.8.7',
        VECTORWARP_SOURCE_COMMIT: 'a'.repeat(40), VECTORWARP_PACKAGE: 'test'},
      stdio: ['ignore', 'ignore', 'pipe']});
    child.stderr.on('data', chunk => { errors += chunk; });
    const systemStatus = async () => {
      const response = await fetch(`${origin}/api/system/status`);
      assert.equal(response.status, 200);
      return response.json();
    };
    const post = (payload, headers = {}) => fetch(`${origin}/api/processor/status`, {
      method: 'POST', headers: {'Content-Type': 'application/json', ...headers},
      body: JSON.stringify(payload)});
    let ready = false;
    for (let attempt = 0; attempt < 100; attempt++) {
      try { await systemStatus(); ready = true; break; } catch (_) { await delay(30); }
    }
    assert.equal(ready, true, `API failed to start: ${errors}`);
    // Startup may perform a one-time schema migration. Telemetry must leave
    // the resulting persisted configuration unchanged.
    const persistedAfterStartup = fs.readFileSync(filename);
    let current = await systemStatus();
    assert.deepEqual(current.build, {version: '9.8.7', commit: 'a'.repeat(40), package: 'test'});
    assert.deepEqual(current.system, {os: os.platform(), architecture: os.arch(), kernel: os.release()});
    assert.equal(Number.isSafeInteger(current.uptimeSeconds), true);
    assert.equal(current.processorFresh, false);
    assert.equal(typeof (current.gainMonitor.status || current.gainMonitor.state), 'string');
    assert.equal(current.adsb.enabled, config.truth.adsb.enabled === true);
    assert.equal(current.processor, null);

    assert.equal((await post({...live, receiverHealth: health})).status, 204);
    current = await systemStatus();
    assert.equal(current.processorFresh, true);
    assert.deepEqual(current.processor.receiverHealth, health);
    const firstReceivedAt = current.processor.receivedAt;

    const detectedAt = Date.now();
    const active = {...health, overload: {A: {...idle}, B: {
      ...idle, active: true, detectedCount: 1, lastDetectedAt: detectedAt}}, ackFailures: 1};
    await delay(10);
    assert.equal((await post({...live, receiverHealth: active})).status, 204);
    current = await systemStatus();
    assert.deepEqual(current.processor.receiverHealth, active);
    assert.ok(current.processor.receivedAt > firstReceivedAt, 'Each accepted update refreshes its receipt time');
    assert.equal(current.flightLaw, 'alternate');
    assert.ok(current.degradationReasons.some(r => /RSPduo ADC overload active/.test(r)));
    assert.ok(current.degradationReasons.some(r => /acknowledgement failures \(1\)/.test(r)));

    const corrected = {...active, overload: {...active.overload, B: {...active.overload.B,
      active: false, correctedCount: 1, lastCorrectedAt: Date.now()}}};
    assert.equal((await post({...live, receiverHealth: corrected})).status, 204);
    const afterCorrected = await systemStatus();
    assert.deepEqual(afterCorrected.processor.receiverHealth, corrected);
    assert.equal(afterCorrected.flightLaw, 'alternate',
      'Non-zero ackFailures must keep flightLaw in alternate even after overload clears');
    assert.ok(afterCorrected.degradationReasons.some(r => /acknowledgement failures \(1\)/.test(r)));
    // Also verify native multiIlluminatorLaneHealth flows through timing TCP -> API status (fault -> recovery).
    const openTcp = port => new Promise((resolve, reject) => {
      const sock = net.createConnection({host: '127.0.0.1', port}, () => resolve(sock));
      sock.once('error', reject);
    });
    const tsSock = await openTcp(config.network.ports.timestamp);
    const timingSock = await openTcp(config.network.ports.timing);
    try {
      const nowTs = Date.now();
      tsSock.write(`${JSON.stringify({timestamp: nowTs})}\n`);
      timingSock.write(`${JSON.stringify({
        timestamp: nowTs,
        multiIlluminatorLaneHealth: [
          {id: 'ch-fault', frequencyHz: 500000000, acceptedCpis: 5, rejectedCpis: 3,
           hasLastCpi: true, lastAccepted: false, consecutiveFaults: 3, healthState: 'isolated',
           lastReason: 'lane_runtime_fault: non-finite IQ', recoveryCount: 0,
           lastFaultTimestampMs: nowTs, lastRecoveryTimestampMs: 0, lastRecoveredReason: ''},
          {id: 'ch-ok', frequencyHz: 506000000, acceptedCpis: 8, rejectedCpis: 0,
           hasLastCpi: true, lastAccepted: true, consecutiveFaults: 0, healthState: 'nominal',
           lastReason: '', recoveryCount: 0, lastFaultTimestampMs: 0, lastRecoveryTimestampMs: 0, lastRecoveredReason: ''}
        ]
      })}\n`);
      await delay(50);
      assert.equal((await post({...live, receiverHealth: health})).status, 204);
      const laneDegradedSummary = await (await fetch(`${origin}/api/system/status?summary=1`)).json();
      assert.equal(laneDegradedSummary.radar, 'degraded');
      assert.equal(laneDegradedSummary.flightLaw, 'alternate');
      assert.equal(laneDegradedSummary.laneHealth.length, 2);
      assert.equal(laneDegradedSummary.laneHealth[0].healthState, 'isolated');
      assert.ok(laneDegradedSummary.degradationReasons.some(r =>
        r.includes('ch-fault') && r.includes('isolated') && r.includes('non-finite IQ')));
      const recoveredTs = Date.now();
      tsSock.write(`${JSON.stringify({timestamp: recoveredTs})}\n`);
      timingSock.write(`${JSON.stringify({
        timestamp: recoveredTs,
        multiIlluminatorLaneHealth: [
          {id: 'ch-fault', frequencyHz: 500000000, acceptedCpis: 6, rejectedCpis: 3,
           hasLastCpi: true, lastAccepted: true, consecutiveFaults: 0, healthState: 'nominal',
           lastReason: '', recoveryCount: 1, lastFaultTimestampMs: nowTs,
           lastRecoveryTimestampMs: recoveredTs, lastRecoveredReason: 'lane_runtime_fault: non-finite IQ'},
          {id: 'ch-ok', frequencyHz: 506000000, acceptedCpis: 9, rejectedCpis: 0,
           hasLastCpi: true, lastAccepted: true, consecutiveFaults: 0, healthState: 'nominal',
           lastReason: '', recoveryCount: 0, lastFaultTimestampMs: 0, lastRecoveryTimestampMs: 0, lastRecoveredReason: ''}
        ]
      })}\n`);
      await delay(50);
      const laneRecoveredSummary = await (await fetch(`${origin}/api/system/status?summary=1`)).json();
      assert.equal(laneRecoveredSummary.laneHealth[0].healthState, 'nominal');
      assert.equal(laneRecoveredSummary.laneHealth[0].recoveryCount, 1);
      assert.equal(laneRecoveredSummary.laneHealth[0].lastRecoveryTimestampMs, recoveredTs);
      assert.equal(laneRecoveredSummary.laneHealth[0].lastRecoveredReason, 'lane_runtime_fault: non-finite IQ');
      assert.equal(laneRecoveredSummary.degradationReasons.some(r => r.includes('ch-fault')), false);
      if (laneRecoveredSummary.evidenceHealth?.status === 'healthy') {
        assert.equal(laneRecoveredSummary.radar, 'receiving');
        assert.equal(laneRecoveredSummary.flightLaw, 'normal');
      }
      // Verify auto-requested CPU-only hosts ("No compatible GPU is available; using CPU")
      // stay in normal law rather than false-alarming as GPU fallback degradation,
      // while explicit vulkan requests on CPU-only hosts still report direct fallback.
      timingSock.write(JSON.stringify({
        timestamp: Date.now(),
        acceleration: {
          requested: 'auto', active: 'cpu', state: 'fallback',
          reason: 'primary: No compatible GPU is available; using CPU',
          members: [{laneId: 'primary', state: 'fallback', reason: 'No compatible GPU is available; using CPU'}]
        },
        clutterAcceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
        widebandAcceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
        multiIlluminatorLaneHealth: []
      }) + '\n');
      await delay(100);
      const autoNoGpuSummary = await (await fetch(`${origin}/api/system/status?summary=1`)).json();
      assert.notEqual(autoNoGpuSummary.flightLaw, 'direct');
      assert.equal(autoNoGpuSummary.degradationReasons.some(r => r.includes('No compatible GPU')), false);
      if (autoNoGpuSummary.evidenceHealth?.status === 'healthy') {
        assert.equal(autoNoGpuSummary.flightLaw, 'normal');
        assert.equal(autoNoGpuSummary.radar, 'receiving');
      }

      // Minimal Fedora/Linux hosts without a Vulkan ICD emit VK_ERROR_INCOMPATIBLE_DRIVER (-9);
      // requested=auto must stay out of direct law for all GPU-absent probe reasons,
      // while real driver faults (e.g. -4, OOM, timeout, worker crash) and explicit
      // gpu/gpu-resident requests must trigger direct law.
      const autoNoGpuReasons = [
        'primary: No compatible GPU is available; using CPU',
        'No compatible GPU is available',
        'No Vulkan compute GPU is available; using CPU coherent reduction',
        'primary: GPU driver initialization failed (-9); using CPU',
        'primary: GPU driver initialization failed (-3); using CPU',
        'GPU extension discovery failed (-3); using CPU',
        'GPU device discovery failed (-9); using CPU',
        'GPU worker is unavailable',
        'GPU worker is unavailable; using CPU',
        'GPU module load failed: /opt/vectorwarp/current/bin/blah2-gpu-vulkan.so',
        'Resident lane unavailable: No selectable FP64 resident device',
        'Resident lane unavailable: GPU driver query worker is unavailable'
      ];
      for (const reason of autoNoGpuReasons) {
        const bareReason = reason.replace(/^primary:\s*/, '');
        timingSock.write(JSON.stringify({
          timestamp: Date.now(),
          acceleration: {
            requested: 'auto', active: 'cpu', state: 'fallback',
            reason,
            members: [{laneId: 'primary', state: 'fallback', reason: bareReason}]
          },
          clutterAcceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
          widebandAcceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
          multiIlluminatorLaneHealth: []
        }) + '\n');
        await delay(60);
        const summary = await (await fetch(`${origin}/api/system/status?summary=1`)).json();
        assert.notEqual(summary.flightLaw, 'direct', `auto GPU-absent reason must not trigger direct law: ${reason}`);
        assert.equal(summary.degradationReasons.some(r => r.includes(bareReason)), false,
          `auto GPU-absent reason must not appear in degradationReasons: ${reason}`);
        if (summary.evidenceHealth?.status === 'healthy') {
          assert.equal(summary.flightLaw, 'normal', `expected normal law for: ${reason}`);
          assert.equal(summary.radar, 'receiving', `expected receiving radar for: ${reason}`);
        }
      }

      const realFaultReasons = [
        'primary: GPU driver initialization failed (-4); using CPU',
        'GPU driver initialization failed (-1); using CPU',
        'GPU device discovery failed (-4); using CPU',
        'GPU out of memory; using CPU',
        'GPU execution timeout; using CPU',
        'GPU worker exited (status 1); using CPU',
        'GPU worker is no longer available; using CPU',
        'Resident lane unavailable: Resident lane exceeded its reserved allocation ceiling'
      ];
      for (const reason of realFaultReasons) {
        const bareReason = reason.replace(/^primary:\s*/, '');
        timingSock.write(JSON.stringify({
          timestamp: Date.now(),
          acceleration: {
            requested: 'auto', active: 'cpu', state: 'fallback',
            reason,
            members: [{laneId: 'primary', state: 'fallback', reason: bareReason}]
          },
          clutterAcceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
          widebandAcceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
          multiIlluminatorLaneHealth: []
        }) + '\n');
        await delay(60);
        const summary = await (await fetch(`${origin}/api/system/status?summary=1`)).json();
        assert.equal(summary.flightLaw, 'direct', `runtime GPU fault must trigger direct law: ${reason}`);
        assert.equal(summary.radar, 'degraded', `runtime GPU fault must degrade radar: ${reason}`);
      }

      for (const explicitRequested of ['vulkan', 'gpu', 'gpu-resident']) {
        timingSock.write(JSON.stringify({
          timestamp: Date.now(),
          acceleration: {
            requested: explicitRequested, active: 'cpu', state: 'fallback',
            reason: 'Resident lane unavailable: No selectable FP64 resident device',
            members: [{laneId: 'primary', state: 'fallback', reason: 'No compatible GPU is available; using CPU'}]
          },
          clutterAcceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
          widebandAcceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
          multiIlluminatorLaneHealth: []
        }) + '\n');
        await delay(60);
        const explicitNoGpu = await (await fetch(`${origin}/api/system/status?summary=1`)).json();
        assert.equal(explicitNoGpu.flightLaw, 'direct', `${explicitRequested} without GPU must trigger direct law`);
        assert.equal(explicitNoGpu.radar, 'degraded');
      }

      // Wrapped widebandAcceleration GPU-absent reasons under requested=auto must stay in normal law,
      // while non-exit-2 transport faults, OOM/-4 faults, and explicit gpu requests trigger direct law.
      const widebandAutoNoGpuReasons = [
        'Optional GPU channelizer unavailable: No compatible wideband GPU',
        'Optional GPU channelizer unavailable: Wideband GPU worker spawn failed',
        'Optional GPU channelizer unavailable: Wideband GPU worker transport failed (worker exited 2)',
        'Optional GPU channelizer unavailable: GPU module load failed: /opt/vectorwarp/current/bin/blah2-gpu-wideband-vulkan.so',
        'Optional GPU channelizer unavailable: GPU driver initialization failed (-9); using CPU',
        'Optional GPU channelizer unavailable: GPU driver initialization failed (-3); using CPU'
      ];
      for (const reason of widebandAutoNoGpuReasons) {
        timingSock.write(JSON.stringify({
          timestamp: Date.now(),
          acceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
          clutterAcceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
          widebandAcceleration: {requested: 'auto', active: 'cpu', state: 'fallback', reason},
          multiIlluminatorLaneHealth: []
        }) + '\n');
        await delay(60);
        const summary = await (await fetch(`${origin}/api/system/status?summary=1`)).json();
        assert.notEqual(summary.flightLaw, 'direct', `wrapped wideband GPU-absent reason must not trigger direct law: ${reason}`);
        assert.equal(summary.degradationReasons.some(r => r.includes(reason)), false,
          `wrapped wideband GPU-absent reason must not appear in degradationReasons: ${reason}`);
        if (summary.evidenceHealth?.status === 'healthy') {
          assert.equal(summary.flightLaw, 'normal', `expected normal law for: ${reason}`);
          assert.equal(summary.radar, 'receiving', `expected receiving radar for: ${reason}`);
        }
      }

      for (const [requested, reason] of [
        ['auto', 'Optional GPU channelizer unavailable: Wideband GPU worker transport failed (worker exited 1)'],
        ['auto', 'Optional GPU channelizer unavailable: Wideband GPU worker timed out or failed'],
        ['auto', 'Optional GPU channelizer unavailable: GPU driver initialization failed (-4); using CPU'],
        ['gpu', 'Optional GPU channelizer unavailable: No compatible wideband GPU']
      ]) {
        timingSock.write(JSON.stringify({
          timestamp: Date.now(),
          acceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
          clutterAcceleration: {requested: 'auto', active: 'cpu', state: 'selected', reason: ''},
          widebandAcceleration: {requested, active: 'cpu', state: 'fallback', reason},
          multiIlluminatorLaneHealth: []
        }) + '\n');
        await delay(60);
        const summary = await (await fetch(`${origin}/api/system/status?summary=1`)).json();
        assert.equal(summary.flightLaw, 'direct', `expected direct law for requested=${requested}: ${reason}`);
        assert.equal(summary.radar, 'degraded');
      }

      // Verify clutter fallback reason is not masked by healthy acceleration.reason,
      // and widebandAcceleration fallback also triggers direct flight law.
      timingSock.write(JSON.stringify({
        timestamp: Date.now(),
        acceleration: {requested: 'auto', active: 'vulkan', state: 'ready', reason: 'GPU-resident stages qualified'},
        clutterAcceleration: {requested: 'auto', active: 'cpu', state: 'fallback', reason: 'Clutter Vulkan OOM; using CPU'},
        widebandAcceleration: {requested: 'auto', active: 'cpu', state: 'fallback', reason: 'Wideband GPU fell back to CPU'},
        multiIlluminatorLaneHealth: []
      }) + '\n');
      await delay(100);
      const fallbackSummary = await (await fetch(`${origin}/api/system/status?summary=1`)).json();
      assert.equal(fallbackSummary.flightLaw, 'direct');
      assert.equal(fallbackSummary.radar, 'degraded');
      assert.ok(fallbackSummary.degradationReasons.includes('Clutter Vulkan OOM; using CPU'));
      assert.ok(fallbackSummary.degradationReasons.includes('Wideband GPU fell back to CPU'));
      assert.ok(!fallbackSummary.degradationReasons.includes('GPU-resident stages qualified'));
      // Clear fallback state back to ready before subsequent tests
      timingSock.write(JSON.stringify({
        timestamp: Date.now(),
        acceleration: {requested: 'auto', active: 'vulkan', state: 'ready', reason: ''},
        clutterAcceleration: {requested: 'auto', active: 'vulkan', state: 'ready', reason: ''},
        widebandAcceleration: {requested: 'auto', active: 'vulkan', state: 'ready', reason: ''},
        multiIlluminatorLaneHealth: []
      }) + '\n');
      await delay(100);
    } finally {
      tsSock.destroy();
      timingSock.destroy();
    }
    assert.equal((await post({...live, receiverHealth: corrected})).status, 204);
    const stopped = {...corrected, monitoring: false};
    assert.equal((await post({...live, state: 'stopped', receiverHealth: stopped})).status, 204);
    current = await systemStatus();
    assert.equal(current.processor.state, 'stopped');
    assert.deepEqual(current.processor.receiverHealth, stopped);

    assert.equal((await post(live)).status, 204);
    current = await systemStatus();
    assert.equal(current.processorFresh, true);
    assert.equal(Object.hasOwn(current.processor, 'receiverHealth'), false,
      'A valid old-module update removes the prior health snapshot');
    assert.equal((await post({...live, receiverHealth: health})).status, 204);
    const beforeRejectedOrigin = (await systemStatus()).processor;
    assert.equal((await post({...live, receiverHealth: null}, {Origin: 'https://unrelated.example'})).status, 403);
    assert.deepEqual((await systemStatus()).processor, beforeRejectedOrigin,
      'Untrusted origins cannot invalidate accepted receiver telemetry');

    for (const receiverHealth of [null, {...health, overload: {A: idle}},
      {...health, overload: {A: {...idle, active: true}, B: idle}}]) {
      const rejected = await post({...live, receiverHealth});
      assert.equal(rejected.status, 422);
      assert.ok((await rejected.json()).errors.some(message => message.startsWith('receiverHealth')));
      current = await systemStatus();
      assert.equal(current.processorFresh, false);
      assert.equal(current.processor, null, 'Malformed supplied health must never retain stale healthy state');
      assert.equal((await post({...live, receiverHealth: health})).status, 204);
    }

    const beforeInvalidBase = (await systemStatus()).processor;
    assert.equal((await post({...live, state: 'unknown'})).status, 422);
    assert.deepEqual((await systemStatus()).processor, beforeInvalidBase,
      'Invalid legacy telemetry keeps existing rejection behavior');

    await delay(5100);
    current = await systemStatus();
    assert.equal(current.processorFresh, false);
    assert.equal(current.processor, null, 'Expired telemetry cannot report clear or active overload');
    assert.equal((await post({...live, receiverHealth: active})).status, 204);
    assert.deepEqual((await systemStatus()).processor.receiverHealth, active,
      'Fresh telemetry recovers overload state after an outage');
    assert.deepEqual(fs.readFileSync(filename), persistedAfterStartup,
      'Receiver telemetry must not mutate RF configuration');
    assert.equal((await (await fetch(`${origin}/capture/request`)).json()).recording, false);

    // End-to-end Dragon Labs CR-8 status/receipt publication (live & replay + 422 rejections).
    const cr8Dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-cr8-api-'));
    let cr8Child;
    try {
      const cr8Cfg = require('./config-store').configurationForReceiver('Cr8');
      cr8Cfg.network.ip = '127.0.0.1';
      const cr8Ports = await reservePorts(Object.keys(cr8Cfg.network.ports).length);
      Object.keys(cr8Cfg.network.ports).forEach((name, idx) => { cr8Cfg.network.ports[name] = cr8Ports[idx]; });
      const cr8CfgFile = path.join(cr8Dir, 'config.yml');
      fs.writeFileSync(cr8CfgFile, yaml.dump(cr8Cfg));
      const cr8Origin = `http://127.0.0.1:${cr8Cfg.network.ports.api}`;
      let cr8Err = '';
      cr8Child = spawn(process.execPath, [path.join(__dirname, 'server.js'), cr8CfgFile], {
        env: {...process.env, BLAH2_PREVIEW: 'true', BLAH2_RECEIVER_TYPES: 'Kraken,Usrp,HackRF,Cr8',
          BLAH2_CONFIG_RESTART_COMMAND: '', VECTORWARP_VERSION: '9.8.7',
          VECTORWARP_SOURCE_COMMIT: 'b'.repeat(40), VECTORWARP_PACKAGE: 'test'},
        stdio: ['ignore', 'ignore', 'pipe']});
      cr8Child.stderr.on('data', chunk => { cr8Err += chunk; });
      const cr8Status = async () => {
        const resp = await fetch(`${cr8Origin}/api/system/status`);
        assert.equal(resp.status, 200);
        return resp.json();
      };
      const cr8Post = body => fetch(`${cr8Origin}/api/processor/status`, {
        method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)});
      let cr8Ready = false;
      for (let attempt = 0; attempt < 100; attempt++) {
        try { await cr8Status(); cr8Ready = true; break; } catch (_) { await delay(30); }
      }
      assert.equal(cr8Ready, true, `CR-8 API failed to start: ${cr8Err}`);
      const cr8StartupReceipt = {
        schema: 'vectorwarp-cr8-startup-receipt-v1', receiver: 'Cr8', label: 'Dragon Labs CR-8',
        backend: 'libdlcr',
        notice: 'Dragon Labs CR-8 (8 channels) \u2014 experimental support. Please contact the VectorWarp developers if you encounter any issues.',
        experimental: true, hardwareQualified: false, binding: 'cr8-host-preview',
        serial: 'DLCR00009999', channels: 8, requestedFrequencyHz: 551000000,
        configuredSampleRateHz: 12500000, headerDeclaredSampleRateHz: 12500000,
        sampleRateReadbackAvailable: false, clockSource: 'internal',
        coherentModeRequested: true, calibrationRequested: true, calibrationVerified: false,
        calibrationCaveat: 'libdlcr calibration unverified', continuityAttested: false,
        continuityCaveat: 'libdlcr drops hardcoded to zero', gainReadbackAvailable: false,
        useStageGains: false, gain: 20, callbackBufferSamples: 87040, devInfoAvailable: false};
      const cr8HealthReceipt = {
        schema: 'vectorwarp-cr8-health-v1', receiver: 'Cr8', experimental: true,
        hardwareQualified: false, running: true, callbacksReceived: 4,
        samplesReceivedPerChannel: 348160, samplesPublishedPerChannel: 348160,
        driverReportedDrops: 0, ringOverflows: 0, fifoOverflows: 0,
        malformedCallbacks: 0, callbackExceptions: 0, retuneStaleDropped: 0,
        discontinuities: 0, retunes: 0, resets: 0, currentEpoch: 1,
        continuityAttested: false, calibrationVerified: false};
      const cr8LivePayload = {
        ...live, receiver: 'Cr8', sampleRate: 12500000, frequency: 551000000,
        receiverStartup: cr8StartupReceipt, receiverHealth: cr8HealthReceipt};
      assert.equal((await cr8Post(cr8LivePayload)).status, 204);
      let cr8Cur = await cr8Status();
      assert.equal(cr8Cur.processorFresh, true);
      assert.equal(cr8Cur.processor.receiver, 'Cr8');
      assert.deepEqual(cr8Cur.processor.receiverStartup, cr8StartupReceipt);
      assert.deepEqual(cr8Cur.processor.receiverHealth, cr8HealthReceipt);

      const cr8ReplayPayload = {
        ...live, input: 'replay', receiver: 'Cr8', state: 'playing',
        file: '/tmp/cr8-sim.blah2iq', sampleRate: 12500000, frequency: 551000000};
      assert.equal((await cr8Post(cr8ReplayPayload)).status, 204);
      cr8Cur = await cr8Status();
      assert.equal(cr8Cur.processorFresh, true);
      assert.equal(cr8Cur.processor.input, 'replay');
      assert.equal(cr8Cur.processor.receiver, 'Cr8');
      assert.equal(Object.hasOwn(cr8Cur.processor, 'receiverStartup'), false);
      assert.equal(Object.hasOwn(cr8Cur.processor, 'receiverHealth'), false);

      // Replay with CR-8 receipts or malformed live CR-8 receipts must be rejected with HTTP 422.
      assert.equal((await cr8Post({...cr8ReplayPayload, receiverStartup: cr8StartupReceipt})).status, 422);
      assert.equal((await cr8Post({...cr8LivePayload, receiverStartup: {...cr8StartupReceipt, hardwareQualified: true}})).status, 422);
      assert.equal((await cr8Post({...cr8LivePayload, receiverHealth: {...cr8HealthReceipt, unknownField: 1}})).status, 422);
    } finally {
      if (cr8Child && cr8Child.exitCode === null) {
        cr8Child.kill('SIGTERM');
        await new Promise(resolve => cr8Child.once('exit', resolve));
      }
      fs.rmSync(cr8Dir, {recursive: true, force: true});
    }
    console.log(`Receiver health API ingestion, rejection, freshness and recovery tests passed (${process.platform}).`);
  } finally {
    if (child && child.exitCode === null) {
      child.kill('SIGTERM');
      await new Promise(resolve => child.once('exit', resolve));
    }
    fs.rmSync(directory, {recursive: true, force: true});
  }
})().catch(error => { console.error(error); process.exitCode = 1; });
