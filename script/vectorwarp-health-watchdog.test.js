'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const {EventEmitter} = require('events');
const {main: watchdogMain, receiverSettlement, requested, sameSettings, synchronizeAfterRestart, applicationInterlock,
  processorProgress, evidenceFailure, FRAME_RECOVERY_TIMEOUT_MS, RECEIVER_READINESS_TIMEOUT_MS} =
  require('./vectorwarp-health-watchdog');
const {evaluateFrameLiveness} = require('../api/frame-liveness');

const stat = '42 (worker (resident)) S 1 2 3 4 5 6 7 8 9 10 123 456 999 888 0 0 1 0 45678';
assert.equal(processorProgress(42, filename => {
  assert.equal(filename, '/proc/42/stat');
  return stat;
}), 579, 'count only exact parent user/system ticks, not child ticks');
assert.equal(processorProgress(43, () => stat), null, 'wrong process identity fails closed');
for (const value of [stat.replace('123', '-1'), stat.replace('456', '1e3'),
  stat.replace('123', '9007199254740992'), '42 malformed', '42 (worker) S'])
  assert.equal(processorProgress(42, () => value), null);
assert.equal(processorProgress(42, () => { throw new Error('process exited'); }), null);
assert.equal(processorProgress(0, () => { throw new Error('must not read'); }), null);
assert.equal(evidenceFailure({evidenceHealth: {status: 'healthy'}}), null);
assert.deepEqual(evidenceFailure({evidenceHealth: {status: 'degraded', channels: [
  {id: 'primary', errors: ['EACCES: evidence ledger is not writable']}]}}),
['EACCES: evidence ledger is not writable'],
'A persistence failure must prevent an otherwise live processor from reporting healthy');

// The installed oneshot must not truncate its own receiver/frame wait budget.
const unit = fs.readFileSync(path.join(__dirname,
  '../contrib/systemd/vectorwarp-health-watchdog.service.in'), 'utf8');
const unitTimeoutMs = Number(/^TimeoutStartSec=(\d+)$/m.exec(unit)?.[1]) * 1000;
assert(Number.isFinite(unitTimeoutMs));
assert(unitTimeoutMs >= FRAME_RECOVERY_TIMEOUT_MS + RECEIVER_READINESS_TIMEOUT_MS + 120000,
  'packaged watchdog allows frame/receiver deadlines plus bounded service-transition headroom');
assert(unitTimeoutMs <= 600000, 'the watchdog oneshot retains an explicit hard upper bound');
const restartUnit = fs.readFileSync(path.join(__dirname,
  '../contrib/systemd/vectorwarp-restart.service.in'), 'utf8');
const restartTimeoutSec = Number(/^TimeoutStartSec=(\d+)$/m.exec(restartUnit)?.[1]);
assert(Number.isFinite(restartTimeoutSec) && restartTimeoutSec >= 480,
  'vectorwarp-restart.service.in TimeoutStartSec covers stop + wait-api + 180s processor start/retries');
const heimdallUnit = fs.readFileSync(path.join(__dirname,
  '../contrib/systemd/vectorwarp-heimdall.service.in'), 'utf8');
const heimdallTimeoutSec = Number(/^TimeoutStartSec=(\d+)$/m.exec(heimdallUnit)?.[1]);
assert(Number.isFinite(heimdallTimeoutSec) && heimdallTimeoutSec >= 120,
  'vectorwarp-heimdall.service.in TimeoutStartSec covers read_capture(15s x 3) plus 60s Heimdall startup');

const config = {capture: {fc: 563000000, fs: 2400000, device: {type: 'Kraken',
  channel_count: 5, heimdall: {gain: 2, channel_gains: [19.7, 25.4, 20.7, 25.4, 22.9]}}}};
const wanted = requested(config);
assert.deepEqual(wanted, {frequency: 563000000, sampleRate: 2400000, channelCount: 5,
  gain: 2, channelGains: [19.7, 25.4, 20.7, 25.4, 22.9]});
assert(sameSettings(wanted, {...wanted}));
assert(!sameSettings(wanted, {...wanted, frequency: 527000000}));
assert(!sameSettings(wanted, {...wanted, channelGains: [19.7, 25.4, 20.7, 25.4, 21.9]}));
const receipt = {status: 'synchronized', requested: wanted, operations: []};
assert.deepEqual(receiverSettlement('revision-a', wanted, receipt, 42), {
  state: 'synchronized', completedAt: 42, receipt, configRevision: 'revision-a',
  applicationVerified: true, reconciliationRequired: false});
assert.throws(() => receiverSettlement('revision-b', wanted,
  {...receipt, requested: {...wanted, frequency: 527000000}}), /exact configuration/);
assert.throws(() => receiverSettlement('revision-b', wanted,
  {...receipt, status: 'pending'}), /settle/);

const document = {revision: 'revision-a'};
assert.equal(applicationInterlock(document, {configRevision: 'revision-a',
  loadedRevision: 'revision-a', gainCheckPending: false, restart: {state: 'idle'}}), null);
assert.equal(applicationInterlock(document, {configRevision: 'revision-a',
  loadedRevision: 'revision-old', gainCheckPending: true, restart: {state: 'failed'}}),
  'configuration-restart-failed');
assert.equal(applicationInterlock(document, {configRevision: 'revision-a',
  loadedRevision: 'revision-old', gainCheckPending: true, restart: {state: 'running'}}),
  'configuration-restart-pending');
assert.equal(applicationInterlock(document, {configRevision: 'revision-a',
  loadedRevision: 'revision-a', gainCheckPending: false, restart: {state: 'scheduled'}}),
  'configuration-restart-pending');

const verifiedReceiver = {applicationVerified: true, reconciliationRequired: false,
  configRevision: 'revision-a'};
const skippedAfterGain = {configRevision: 'revision-a', loadedRevision: 'revision-a',
  gainCheckPending: true, restart: {state: 'idle'}, receiverSynchronization: verifiedReceiver};
assert.equal(applicationInterlock(document, skippedAfterGain, {processorActive: false}), null,
  'an inactive processor must be allowed to finish an exact verified gain restart');
assert.equal(applicationInterlock(document, skippedAfterGain, {processorActive: true}),
  'configuration-restart-pending', 'an active processor must finish gain verification normally');
assert.equal(applicationInterlock(document, {...skippedAfterGain,
  receiverSynchronization: {...verifiedReceiver, applicationVerified: false}},
{processorActive: false}), 'configuration-restart-pending',
'an unverified receiver must not bypass the gain restart interlock');
assert.equal(applicationInterlock(document, {...skippedAfterGain,
  receiverSynchronization: {...verifiedReceiver, configRevision: 'revision-old'}},
{processorActive: false}), 'configuration-restart-pending',
'a stale receiver receipt must not start the processor');
assert.equal(applicationInterlock(document, {...skippedAfterGain, restart: {state: 'running'}},
{processorActive: false}), 'configuration-restart-pending',
'an active configuration restart must retain the interlock');
assert.equal(applicationInterlock(document, {...skippedAfterGain, restart: {state: 'failed'}},
{processorActive: false}), 'configuration-restart-failed',
'a failed configuration restart must require repair');

let skippedState = evaluateFrameLiveness({now: 0, processorActive: false,
  processorPid: 0, lastFrameAt: null}, {}, {staleAfterMs: 1000}).state;
const skippedDecision = evaluateFrameLiveness({now: 1001, processorActive: false,
  processorPid: 0, lastFrameAt: null}, skippedState, {staleAfterMs: 1000});
assert.equal(applicationInterlock(document, skippedAfterGain, {processorActive: false}), null);
assert.equal(skippedDecision.action, 'start-processor',
  'a processor skipped during gain verification must be retriggered after exact receipt verification');

(async () => {
  // Exercise the real recovery/controller code with inert service/HTTP ports.
  // No test may stop or restart a host service.
  for (const receiver of ['Usrp', 'RspDuo', 'HackRF']) {
    const operations = [];
    let clock = 100000, active = true, revision = 'original', changeOnStop = false;
    let replay = false, publish = true, changeOnResponse = false;
    const sandbox = {__dirname, module: {exports: {}}, console,
      Date: class extends Date {static now() {return clock;}}, process,
      setTimeout(callback, delay) {clock += delay; queueMicrotask(callback);}};
    sandbox.require = name => {
      if (name.endsWith('/config-store')) return {readConfig: () => ({exists: true,
        validation: {valid: true}, revision, config: {capture: {device: {type: receiver},
          replay: {state: replay}}, network: {ip: '127.0.0.1', ports: {api: 1}}}})};
      if (name === 'child_process') return {execFileSync: (_file, args) => {
        operations.push(args.join(' '));
        if (args[0] === 'stop') {active = false; if (changeOnStop) revision = 'changed';}
        if (args[0] === 'start') active = true;
        if (args[0] === 'is-active' && !active) throw new Error('inactive');
        return args[0] === 'show' ? '42' : '';
      }};
      if (name === 'http') return {get: (_options, callback) => {
        const request = new EventEmitter(), response = new EventEmitter();
        response.statusCode = 200; response.setEncoding = () => {};
        queueMicrotask(() => {callback(response);
          if (changeOnResponse) revision = 'changed-during-response';
          response.emit('data', JSON.stringify({lastFrameAt: publish ? clock : 1}));
          response.emit('end');});
        return request;
      }};
      return require(name);
    };
    vm.runInNewContext(fs.readFileSync(path.join(__dirname, 'vectorwarp-health-watchdog.js'), 'utf8'), sandbox);
    const {recover} = sandbox.module.exports;
    const result = await recover('/inert/config', 1);
    assert.equal(result.configRevision, 'original');
    assert.equal(result.firstRecoveredFrameAt, clock);
    assert.deepEqual(operations.slice(0, 3), [
      'stop vectorwarp-processor.service',
      'reset-failed vectorwarp-processor.service',
      'start vectorwarp-processor.service'
    ]);
    assert(!operations.some(value => value.includes('heimdall')), 'SDK capture must not operate Kraken ingress');
    changeOnResponse = true;
    await assert.rejects(recover('/inert/config', 1), /configuration revision changed/);
    changeOnResponse = false; revision = 'original';
    operations.length = 0; changeOnStop = true;
    await assert.rejects(recover('/inert/config', 1), /configuration revision changed/);
    assert.deepEqual(operations, ['stop vectorwarp-processor.service']);
    operations.length = 0; replay = true;
    await assert.rejects(recover('/inert/config', 1), /limited to live input/);
    assert.deepEqual(operations, []);
    replay = false; changeOnStop = false; publish = false;
    const began = clock;
    await assert.rejects(recover('/inert/config', 1), /frames did not advance/);
    assert(clock - began <= FRAME_RECOVERY_TIMEOUT_MS, 'frame recovery stays bounded');
  }
  let attempts = 0, clock = 0;
  const recovered = await synchronizeAfterRestart(config, {
    factory: () => ({synchronize: async () => {
      attempts += 1;
      if (attempts < 3) {
        const error = new Error('socket not listening');
        error.code = 'KRAKEN_CONNECTION_FAILED';
        throw error;
      }
      return receipt;
    }}),
    now: () => clock,
    sleep: async milliseconds => { clock += milliseconds; },
    timeoutMs: 1000
  });
  assert.equal(attempts, 3);
  assert.deepEqual(recovered, receipt);

  attempts = 0;
  await assert.rejects(() => synchronizeAfterRestart(config, {
    factory: () => ({synchronize: async () => {
      attempts += 1;
      const error = new Error('receiver rejected settings');
      error.code = 'KRAKEN_REJECTED';
      throw error;
    }}),
    now: () => 0,
    sleep: async () => {},
    timeoutMs: 1000
  }), /receiver rejected settings/);
  assert.equal(attempts, 1);
  // Watchdog must exit cleanly without burning recovery attempts on Unconfigured or Replay configs.
  const yaml = require('js-yaml');
  const {configurationForReceiver} = require('../api/config-store');
  const tmpDir = fs.mkdtempSync(path.join(require('os').tmpdir(), 'vw-watchdog-idle-'));
  try {
    for (const [mode, mutate] of [
      ['setup-required', cfg => { cfg.capture.device = {type: 'Unconfigured'}; }],
      ['replay-active', cfg => { cfg.capture.replay = {...cfg.capture.replay, state: true, file: '/tmp/test.blah2iq'}; }]
    ]) {
      const cfgPath = path.join(tmpDir, `${mode}.yml`);
      const stPath = path.join(tmpDir, `${mode}.state.json`);
      const cfg = configurationForReceiver('Usrp');
      mutate(cfg);
      fs.writeFileSync(cfgPath, yaml.dump(cfg));
      process.exitCode = 0;
      await watchdogMain([cfgPath, stPath]);
      assert.equal(process.exitCode, 0, `${mode} must exit 0`);
      const st = JSON.parse(fs.readFileSync(stPath, 'utf8'));
      assert.equal(st.status, 'idle');
      assert.equal(st.lastProbeReason, mode);
    }
  } finally {
    fs.rmSync(tmpDir, {recursive: true, force: true});
  }
  // Watchdog must restart vectorwarp-api.service (not processor) when API is unreachable for >= 30s,
  // and evidence-degraded must alert loudly without blinding frame-liveness recovery.
  {
    const operations = [];
    let clock = 500000, apiReachable = false, evidenceStatus = 'healthy', frameAt = 1;
    let processorActive = true;
    const stateStore = new Map();
    const sandbox = {__dirname, module: {exports: {}}, console: {error() {}, log() {}},
      Date: class extends Date {static now() {return clock;}},
      process: {argv: [], exitCode: 0},
      setTimeout(callback, delay) {clock += delay; queueMicrotask(callback);}};
    sandbox.require = name => {
      if (name === 'fs') return {
        existsSync: fs.existsSync,
        lstatSync: p => {
          if (stateStore.has(p)) return {isFile: () => true, size: stateStore.get(p).length};
          const e = new Error('ENOENT'); e.code = 'ENOENT'; throw e;
        },
        readFileSync: p => stateStore.get(p),
        mkdirSync: () => {},
        writeFileSync: (p, v) => stateStore.set(p, v),
        renameSync: (a, b) => { stateStore.set(b, stateStore.get(a)); stateStore.delete(a); }
      };
      if (name.endsWith('/config-store')) return {readConfig: () => ({exists: true,
        validation: {valid: true}, revision: 'rev-1', config: {capture: {device: {type: 'Usrp'},
          replay: {state: false}}, network: {ip: '127.0.0.1', ports: {api: 1}}}})};
      if (name === 'child_process') return {execFileSync: (_file, args) => {
        operations.push(args.join(' '));
        if (args[0] === 'stop' && args[1] === 'vectorwarp-processor.service') processorActive = false;
        if (args[0] === 'start' && args[1] === 'vectorwarp-processor.service') { processorActive = true; frameAt = clock; }
        if (args[0] === 'restart' && args[1] === 'vectorwarp-api.service') apiReachable = true;
        if (args[0] === 'is-active' && !processorActive) throw new Error('inactive');
        return args[0] === 'show' ? '42' : '';
      }};
      if (name === 'http') return {get: (_options, callback) => {
        const request = new EventEmitter();
        if (!apiReachable) {
          queueMicrotask(() => request.emit('error', new Error('ECONNREFUSED')));
          return request;
        }
        const response = new EventEmitter();
        response.statusCode = 200; response.setEncoding = () => {};
        queueMicrotask(() => {
          callback(response);
          response.emit('data', JSON.stringify({
            configRevision: 'rev-1', loadedRevision: 'rev-1', gainCheckPending: false,
            restart: {state: 'idle'}, lastFrameAt: frameAt,
            featureDiagnostics: {
              replay: {active: false, paused: false},
              evidenceStatistics: evidenceStatus === 'degraded'
                ? {status: 'degraded', channels: [{id: 'primary', errors: ['ENOSPC']}]}
                : {status: 'healthy', channels: []}
            }
          }));
          response.emit('end');
        });
        return request;
      }};
      return require(name);
    };
    vm.runInNewContext(fs.readFileSync(path.join(__dirname, 'vectorwarp-health-watchdog.js'), 'utf8'), sandbox);
    const {main: mockMain} = sandbox.module.exports;
    // 1) First API failure records api-degraded without restarting yet.
    await mockMain(['/inert/config', '/inert/state.json']);
    assert.equal(operations.filter(o => o.startsWith('restart')).length, 0);
    assert.equal(JSON.parse(stateStore.get('/inert/state.json')).status, 'api-degraded');
    // 2) Sustained API failure (>= 30s) restarts vectorwarp-api.service (never processor directly).
    clock += 35000;
    await mockMain(['/inert/config', '/inert/state.json']);
    assert(operations.includes('restart vectorwarp-api.service'), 'unreachable API must restart vectorwarp-api.service');
    assert(!operations.includes('stop vectorwarp-processor.service'), 'unreachable API must not misdiagnose processor');
    assert.equal(JSON.parse(stateStore.get('/inert/state.json')).status, 'api-recovered');
    // 3) Evidence degradation alerts (exitCode=1) without blinding frame-liveness recovery.
    operations.length = 0; evidenceStatus = 'degraded'; frameAt = 1;
    clock += 130000;
    await mockMain(['/inert/config', '/inert/state.json']);
    assert.equal(sandbox.process.exitCode, 1);
    clock += 100000;
    await mockMain(['/inert/config', '/inert/state.json']);
    clock += 35000;
    await mockMain(['/inert/config', '/inert/state.json']);
    assert(operations.includes('stop vectorwarp-processor.service'),
      'evidence degradation must not blind stale-frame processor recovery');
  }
  // Kraken HEIMDALL inactive / start-limit-hit recovery + reset-failed + 10s start retry pacing.
  {
    const operations = [];
    const sleeps = [];
    let clock = 800000;
    let heimdallActive = false;
    let heimdallStartLimitHit = true;
    let heimdallRestartFailures = 1;
    let processorActive = false;
    let processorStartLimitHit = true;
    let processorStartFailures = 1;
    let resetFailedThrows = false;
    const krakenConfig = {
      capture: {
        fc: 563000000, fs: 2400000, replay: {state: false},
        device: {type: 'Kraken', channel_count: 5, heimdall: {host: '127.0.0.1', port: 5000, control_port: 8092, gain: 2}}
      },
      network: {ip: '127.0.0.1', ports: {api: 1}}
    };
    const sandbox = {__dirname, module: {exports: {}}, console: {error() {}, log() {}},
      Date: class extends Date {static now() {return clock;}}, process,
      setTimeout(callback, delay) {sleeps.push(delay); clock += delay; queueMicrotask(callback);}};
    sandbox.require = name => {
      if (name.endsWith('/config-store')) return {readConfig: () => ({exists: true,
        validation: {valid: true}, revision: 'kraken-rev-1', config: krakenConfig})};
      if (name.endsWith('/receiver-journal')) return {createReceiverJournal: () => ({write() {}})};
      if (name.endsWith('/receiver-sync')) return {createReceiverSynchronizer: () => ({
        synchronize: async () => ({status: 'synchronized', requested: requested(krakenConfig), operations: []})
      })};
      if (name === 'child_process') return {execFileSync: (_file, args) => {
        operations.push(args.join(' '));
        if (args[0] === 'reset-failed') {
          if (resetFailedThrows) throw new Error('unit not failed');
          if (args.includes('vectorwarp-heimdall.service')) heimdallStartLimitHit = false;
          if (args.includes('vectorwarp-processor.service')) processorStartLimitHit = false;
          return '';
        }
        if (args[0] === 'restart' && args[1] === 'vectorwarp-heimdall.service') {
          if (heimdallStartLimitHit) throw new Error('start-limit-hit');
          if (heimdallRestartFailures > 0) { heimdallRestartFailures -= 1; throw new Error('transient USB'); }
          heimdallActive = true;
          return '';
        }
        if (args[0] === 'stop' && args[1] === 'vectorwarp-processor.service') {
          processorActive = false;
          return '';
        }
        if (args[0] === 'start' && args[1] === 'vectorwarp-processor.service') {
          if (processorStartLimitHit || !heimdallActive) throw new Error('start-limit-hit');
          if (processorStartFailures > 0) { processorStartFailures -= 1; return ''; }
          processorActive = true;
          return '';
        }
        if (args[0] === 'is-active') {
          const unit = args[2];
          if (unit === 'vectorwarp-heimdall.service' && !heimdallActive) throw new Error('inactive');
          if (unit === 'vectorwarp-processor.service' && !processorActive) throw new Error('inactive');
          return '';
        }
        return args[0] === 'show' ? '77' : '';
      }};
      if (name === 'http') return {get: (_options, callback) => {
        const request = new EventEmitter(), response = new EventEmitter();
        response.statusCode = 200; response.setEncoding = () => {};
        queueMicrotask(() => {
          callback(response);
          response.emit('data', JSON.stringify({lastFrameAt: clock}));
          response.emit('end');
        });
        return request;
      }};
      return require(name);
    };
    vm.runInNewContext(fs.readFileSync(path.join(__dirname, 'vectorwarp-health-watchdog.js'), 'utf8'), sandbox);
    const {startProcessor: mockStartProcessor, recover: mockRecover, resetFailed: mockResetFailed} = sandbox.module.exports;

    // 1) startProcessor recovers inactive/start-limit-hit HEIMDALL first and uses 10s retry pacing.
    const startResult = await mockStartProcessor('/inert/config', 1);
    assert.equal(startResult.processorPid, 77);
    assert.equal(heimdallActive, true);
    assert.deepEqual(operations.slice(0, 6), [
      'is-active --quiet vectorwarp-heimdall.service',
      'reset-failed vectorwarp-heimdall.service vectorwarp-processor.service',
      'restart vectorwarp-heimdall.service',
      'reset-failed vectorwarp-heimdall.service vectorwarp-processor.service',
      'restart vectorwarp-heimdall.service',
      'reset-failed vectorwarp-processor.service vectorwarp-heimdall.service'
    ]);
    assert(sleeps.includes(3000), 'transient HEIMDALL restart failure retries after 3000ms');
    assert(sleeps.includes(10000), 'processor start retry waits 10000ms to stay under StartLimitBurst=5');
    assert(!sleeps.includes(5000), 'old 5000ms retry wait must not be used');

    // 2) recover() resets both HEIMDALL and PROCESSOR and retries transient HEIMDALL restart once.
    operations.length = 0; sleeps.length = 0;
    heimdallActive = false; heimdallStartLimitHit = true; heimdallRestartFailures = 1;
    processorActive = true; processorStartLimitHit = false; processorStartFailures = 0;
    const recResult = await mockRecover('/inert/config', 1);
    assert.equal(recResult.receiverStatus, 'synchronized');
    assert.equal(operations[0], 'stop vectorwarp-processor.service');
    assert.equal(operations[1], 'reset-failed vectorwarp-heimdall.service vectorwarp-processor.service');
    assert.equal(operations[2], 'restart vectorwarp-heimdall.service');
    assert.equal(operations[3], 'reset-failed vectorwarp-heimdall.service vectorwarp-processor.service');
    assert.equal(operations[4], 'restart vectorwarp-heimdall.service');
    assert(sleeps.includes(3000));

    // 3) resetFailed is non-fatal when systemctl reset-failed errors.
    resetFailedThrows = true;
    assert.doesNotThrow(() => mockResetFailed('vectorwarp-processor.service', 'vectorwarp-heimdall.service'));
  }
  console.log('PASS exact RF preservation and bounded receiver-readiness retry');
})().catch(error => { console.error(error); process.exitCode = 1; });
