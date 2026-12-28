'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const {EventEmitter} = require('events');
const {main: watchdogMain, receiverSettlement, requested, sameSettings, synchronizeAfterRestart, applicationInterlock,
  processorProgress, evidenceFailure, isNetworkIqWaiting, FRAME_RECOVERY_TIMEOUT_MS, RECEIVER_READINESS_TIMEOUT_MS} =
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
const unitStopTimeoutSec = Number(/^TimeoutStopSec=(\d+)$/m.exec(unit)?.[1]);
assert(Number.isFinite(unitStopTimeoutSec) && unitStopTimeoutSec > 0 && unitStopTimeoutSec <= 15,
  'the watchdog oneshot declares a bounded TimeoutStopSec <= 15s');
const timerUnit = fs.readFileSync(path.join(__dirname,
  '../contrib/systemd/vectorwarp-health-watchdog.timer'), 'utf8');
assert(/^PartOf=vectorwarp-api\.service$/m.test(timerUnit),
  'vectorwarp-health-watchdog.timer must stop when vectorwarp-api.service is stopped');
assert(/^PartOf=vectorwarp-processor\.service$/m.test(timerUnit),
  'vectorwarp-health-watchdog.timer must stop when vectorwarp-processor.service is stopped');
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
        if (args.includes('stop')) {active = false; if (changeOnStop) revision = 'changed';}
        if (args[0] === 'start') active = true;
        if (args[0] === 'is-active' && !active) throw new Error('inactive');
        if (args[0] === 'show' && args.includes('--property=Result'))
          return 'ActiveState=active\nResult=success\n';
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
      '--job-mode=ignore-dependencies stop vectorwarp-processor.service',
      'show --property=ActiveState --property=Result vectorwarp-api.service',
      'reset-failed vectorwarp-processor.service'
    ]);
    assert(operations.includes('start vectorwarp-processor.service'));
    assert(!operations.some(value => value.includes('heimdall')), 'SDK capture must not operate Kraken ingress');
    changeOnResponse = true;
    await assert.rejects(recover('/inert/config', 1), /configuration revision changed/);
    changeOnResponse = false; revision = 'original';
    operations.length = 0; changeOnStop = true;
    await assert.rejects(recover('/inert/config', 1), /configuration revision changed/);
    assert.deepEqual(operations, ['--job-mode=ignore-dependencies stop vectorwarp-processor.service']);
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
        if (args.includes('stop') && args.includes('vectorwarp-processor.service')) processorActive = false;
        if (args[0] === 'start' && args[1] === 'vectorwarp-processor.service') { processorActive = true; frameAt = clock; }
        if (args[0] === 'restart' && args[1] === 'vectorwarp-api.service') apiReachable = true;
        if (args[0] === 'is-active' && !processorActive) throw new Error('inactive');
        if (args[0] === 'show' && args.includes('--property=Result'))
          return 'ActiveState=active\nResult=success\n';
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
    assert(!operations.includes('--job-mode=ignore-dependencies stop vectorwarp-processor.service'), 'unreachable API must not misdiagnose processor');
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
    assert(operations.includes('--job-mode=ignore-dependencies stop vectorwarp-processor.service'),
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
        if (args.includes('stop') && args.includes('vectorwarp-processor.service')) {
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
        if (args[0] === 'show' && args.includes('--property=Result'))
          return 'ActiveState=active\nResult=success\n';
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
    assert.deepEqual(operations.slice(0, 8), [
      'is-active --quiet vectorwarp-heimdall.service',
      'show --property=ActiveState --property=Result vectorwarp-api.service',
      'reset-failed vectorwarp-heimdall.service vectorwarp-processor.service',
      'restart vectorwarp-heimdall.service',
      'reset-failed vectorwarp-heimdall.service vectorwarp-processor.service',
      'restart vectorwarp-heimdall.service',
      'show --property=ActiveState --property=Result vectorwarp-api.service',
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
    assert.equal(operations[0], '--job-mode=ignore-dependencies stop vectorwarp-processor.service');
    assert.equal(operations[1], 'reset-failed vectorwarp-heimdall.service vectorwarp-processor.service');
    assert.equal(operations[2], 'restart vectorwarp-heimdall.service');
    assert.equal(operations[3], 'reset-failed vectorwarp-heimdall.service vectorwarp-processor.service');
    assert.equal(operations[4], 'restart vectorwarp-heimdall.service');
    assert(sleeps.includes(3000));

    // 3) resetFailed is non-fatal when systemctl reset-failed errors.
    resetFailedThrows = true;
    assert.doesNotThrow(() => mockResetFailed('vectorwarp-processor.service', 'vectorwarp-heimdall.service'));
  }
  // Intentionally stopped/stopping stack vs crashed/hung API matrix + PartOf=/Wants= retry attempt #2.
  {
    const operations = [];
    const stateStore = new Map();
    let clock = 900000;
    let apiActiveState = 'inactive';
    let apiResult = 'success';
    let processorActive = false;
    let timerActive = true;
    let unitStateThrows = false;
    let apiReachable = false;
    let frameAt = 1;
    let failProcessorStart = false;
    const sandbox = {__dirname, module: {exports: {}}, console: {error() {}, log() {}},
      Date: class extends Date {static now() {return clock;}}, process: {...process, exitCode: 0},
      setTimeout(callback, delay = 0) {clock += delay; queueMicrotask(callback);}};
    sandbox.require = name => {
      if (name === 'fs') return {
        existsSync: fs.existsSync, mkdirSync() {},
        lstatSync(p) {
          if (!stateStore.has(p)) { const e = new Error('ENOENT'); e.code = 'ENOENT'; throw e; }
          return {isFile: () => true, size: stateStore.get(p).length};
        },
        readFileSync: p => stateStore.get(p),
        writeFileSync(p, data) { stateStore.set(p, data); },
        renameSync(from, to) { stateStore.set(to, stateStore.get(from)); stateStore.delete(from); }
      };
      if (name.endsWith('/config-store')) return {readConfig: () => ({exists: true,
        validation: {valid: true}, setupRequired: false, revision: 'rev-stop',
        config: {capture: {device: {type: 'Usrp'}, replay: {state: false}},
          network: {ip: '127.0.0.1', ports: {api: 3000}}}})};
      if (name.endsWith('/receiver-journal')) return {createReceiverJournal: () => ({write() {}})};
      if (name.endsWith('/receiver-sync')) return {createReceiverSynchronizer: () => ({synchronize: async () => ({})})};
      if (name === 'child_process') return {execFileSync: (_file, args) => {
        operations.push(args.join(' '));
        if (args[0] === 'stop' && args[1] === 'vectorwarp-processor.service') {
          processorActive = false;
          timerActive = false; // Models PartOf=vectorwarp-processor.service on plain stop.
          return '';
        }
        if (args[0] === '--job-mode=ignore-dependencies' && args[1] === 'stop' && args[2] === 'vectorwarp-processor.service') {
          processorActive = false; // Does NOT propagate PartOf= to watchdog timer.
          return '';
        }
        if (args[0] === 'start' && args[1] === 'vectorwarp-processor.service') {
          if (failProcessorStart) throw new Error('transient start failure');
          processorActive = true;
          timerActive = true;
          frameAt = clock;
          return '';
        }
        if (args[0] === 'is-active') {
          if (args[2] === 'vectorwarp-processor.service' && !processorActive) throw new Error('inactive');
          return '';
        }
        if (args[0] === 'show' && args.includes('--property=Result')) {
          if (unitStateThrows) throw new Error('dbus unavailable');
          return `ActiveState=${apiActiveState}\nResult=${apiResult}\n`;
        }
        return args[0] === 'show' ? (processorActive ? '42' : '0') : '';
      }};
      if (name === 'http') return {get: (_options, callback) => {
        const req = new EventEmitter();
        if (!apiReachable) {
          queueMicrotask(() => req.emit('error', new Error('ECONNREFUSED')));
          return req;
        }
        const res = new EventEmitter();
        res.statusCode = 200; res.setEncoding = () => {};
        queueMicrotask(() => {
          callback(res);
          res.emit('data', JSON.stringify({
            configRevision: 'rev-stop', loadedRevision: 'rev-stop', gainCheckPending: false,
            restart: {state: 'idle'}, lastFrameAt: frameAt
          }));
          res.emit('end');
        });
        return req;
      }};
      return require(name);
    };
    vm.runInNewContext(fs.readFileSync(path.join(__dirname, 'vectorwarp-health-watchdog.js'), 'utf8'), sandbox);
    const {main: mockMain, startProcessor: mockStartProcessor} = sandbox.module.exports;

    // 1) Cleanly stopped API/processor stays idle and clears lastProbeError.
    await mockMain(['/inert/config', '/inert/state.json']);
    clock += 60000;
    await mockMain(['/inert/config', '/inert/state.json']);
    assert(!operations.some(op => op.startsWith('restart ') || op.startsWith('start ')),
      'cleanly stopped API/processor must never be restarted by watchdog');
    let st = JSON.parse(stateStore.get('/inert/state.json'));
    assert.equal(st.lastProbeReason, 'api-stopped');
    assert.equal(st.lastProbeError, undefined);

    // 2) api-degraded -> deactivating defers without restarting or clearing apiUnhealthySince, then api-stopped clears it.
    apiActiveState = 'active'; apiResult = 'success';
    await mockMain(['/inert/config', '/inert/state.json']);
    const degradedSince = JSON.parse(stateStore.get('/inert/state.json')).apiUnhealthySince;
    assert(Number.isFinite(degradedSince));
    apiActiveState = 'deactivating'; clock += 40000;
    await mockMain(['/inert/config', '/inert/state.json']);
    assert(!operations.includes('restart vectorwarp-api.service'),
      'deactivating API must defer without restarting even past API_STALE_MS');
    st = JSON.parse(stateStore.get('/inert/state.json'));
    assert.equal(st.lastProbeReason, 'api-stopping');
    assert.equal(st.apiUnhealthySince, degradedSince);
    apiActiveState = 'inactive'; apiResult = 'success';
    await mockMain(['/inert/config', '/inert/state.json']);
    assert.equal(JSON.parse(stateStore.get('/inert/state.json')).apiUnhealthySince, null);

    // 3) Hung API (active/success + processor inactive), crashed API (failed/exit-code and inactive/exit-code),
    //    inactive/success with processorActive=true, and unitState() error MUST still recover after 30s.
    for (const [label, setup] of [
      ['hung-api', () => { apiActiveState = 'active'; apiResult = 'success'; processorActive = false; unitStateThrows = false; }],
      ['failed-api', () => { apiActiveState = 'failed'; apiResult = 'exit-code'; processorActive = false; unitStateThrows = false; }],
      ['inactive-exit-code', () => { apiActiveState = 'inactive'; apiResult = 'exit-code'; processorActive = false; unitStateThrows = false; }],
      ['inactive-with-live-processor', () => { apiActiveState = 'inactive'; apiResult = 'success'; processorActive = true; unitStateThrows = false; }],
      ['unit-state-error', () => { processorActive = false; unitStateThrows = true; }]
    ]) {
      operations.length = 0; stateStore.clear(); setup();
      await mockMain(['/inert/config', '/inert/state.json']);
      clock += 35000;
      await mockMain(['/inert/config', '/inert/state.json']);
      assert(operations.includes('restart vectorwarp-api.service'), `${label} must restart API after 30s`);
    }

    // 4) startProcessor() aborts without starting PROCESSOR if API is stopped or stopping.
    unitStateThrows = false; processorActive = false;
    for (const stVal of ['inactive', 'deactivating']) {
      operations.length = 0; apiActiveState = stVal; apiResult = 'success';
      await assert.rejects(mockStartProcessor('/inert/config', 1), /API service is stopping or stopped/);
      assert(!operations.includes('start vectorwarp-processor.service'),
        `startProcessor must not start processor when API is ${stVal}`);
    }

    // 5) Failed recover() attempt #1 keeps timer armed via --job-mode=ignore-dependencies so attempt #2 succeeds.
    operations.length = 0; stateStore.clear();
    apiActiveState = 'active'; apiResult = 'success'; apiReachable = true;
    processorActive = true; timerActive = true; frameAt = 1; failProcessorStart = true;
    await mockMain(['/inert/config', '/inert/state.json']);
    clock += 130000;
    await mockMain(['/inert/config', '/inert/state.json']);
    clock += 35000;
    await mockMain(['/inert/config', '/inert/state.json']);
    st = JSON.parse(stateStore.get('/inert/state.json'));
    assert.equal(st.status, 'recovery-failed');
    assert.equal(st.attempts.length, 1);
    assert.equal(timerActive, true, 'failed recover() must NOT disarm vectorwarp-health-watchdog.timer');
    failProcessorStart = false;
    clock += 15000;
    await mockMain(['/inert/config', '/inert/state.json']);
    st = JSON.parse(stateStore.get('/inert/state.json'));
    assert.equal(st.status, 'recovered');
    assert.equal(st.attempts.length, 2);
    assert.equal(processorActive, true);
  }
  // Issue #248: Watchdog must not restart an active NetworkIQ processor waiting for an external
  // GNU Radio / IQ sender, while still recovering crashed, stale-telemetry, or stalled-receiving processors.
  {
    const netCfg = {capture: {fc: 551000000, fs: 2000000, replay: {state: false},
      device: {type: 'NetworkIQ', endpoint: 'gnuradio://127.0.0.1:5555'}}};
    const waitingStatus = {processorFresh: true, processor: {input: 'live', receiver: 'NetworkIQ',
      state: 'live', sampleRate: 2000000, frequency: 551000000, receivedAt: 900000,
      receiverHealth: {receiver: 'NetworkIQ', format: 'gnuradio', station: '', receiving: false, reason: 'Waiting for a single sender'}}};
    assert.equal(isNetworkIqWaiting(netCfg, waitingStatus), true);
    assert.equal(isNetworkIqWaiting(netCfg, {...waitingStatus, processorFresh: false}), false);
    assert.equal(isNetworkIqWaiting(netCfg, {...waitingStatus, processor: {...waitingStatus.processor, state: 'error'}}), false);
    assert.equal(isNetworkIqWaiting(netCfg, {...waitingStatus, processor: {...waitingStatus.processor, input: 'replay'}}), false);
    assert.equal(isNetworkIqWaiting(netCfg, {...waitingStatus, processor: {...waitingStatus.processor, receiver: 'Usrp'}}), false);
    assert.equal(isNetworkIqWaiting(netCfg, {...waitingStatus, processor: {...waitingStatus.processor, sampleRate: 2400000}}), false);
    assert.equal(isNetworkIqWaiting(netCfg, {...waitingStatus, processor: {...waitingStatus.processor, frequency: 527000000}}), false);
    assert.equal(isNetworkIqWaiting(netCfg, {...waitingStatus, processor: {...waitingStatus.processor,
      receiverHealth: {...waitingStatus.processor.receiverHealth, receiver: 'Usrp'}}}), false);
    assert.equal(isNetworkIqWaiting(netCfg, {...waitingStatus, processor: {...waitingStatus.processor,
      receiverHealth: {...waitingStatus.processor.receiverHealth, receiving: true}}}), false);
    assert.equal(isNetworkIqWaiting(netCfg, {...waitingStatus, processor: {...waitingStatus.processor,
      receiverHealth: {...waitingStatus.processor.receiverHealth, format: 'vwiq'}}}), false);
    assert.equal(isNetworkIqWaiting({...netCfg, capture: {...netCfg.capture, replay: {state: true}}}, waitingStatus), false);
    const vwiqCfg = {capture: {fc: 551000000, fs: 2000000, replay: {state: false},
      device: {type: 'NetworkIQ', endpoint: 'vwiq://127.0.0.1:5555/station-a'}}};
    const vwiqStatus = {...waitingStatus, processor: {...waitingStatus.processor,
      receiverHealth: {...waitingStatus.processor.receiverHealth, format: 'vwiq', station: 'station-a'}}};
    assert.equal(isNetworkIqWaiting(vwiqCfg, vwiqStatus), true);
    assert.equal(isNetworkIqWaiting(vwiqCfg, {...vwiqStatus, processor: {...vwiqStatus.processor,
      receiverHealth: {...vwiqStatus.processor.receiverHealth, station: 'station-b'}}}), false);

    const operations = [];
    let clock = 800000, processorActive = true, processorPidNum = 77, receiving = false, frameAt = null;
    let processorFresh = true, receivedAt = 800000, rateMismatch = false, healthReason = 'Waiting for a single sender';
    let evidenceStatus = 'healthy', staleBeforeAdvance = false;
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
        validation: {valid: true}, revision: 'rev-net', config: {...netCfg, network: {ip: '127.0.0.1', ports: {api: 1}}}})};
      if (name === 'child_process') return {execFileSync: (_file, args) => {
        operations.push(args.join(' '));
        if (args.includes('stop') && args.includes('vectorwarp-processor.service')) processorActive = false;
        if (args[0] === 'start' && args[1] === 'vectorwarp-processor.service') {
          processorActive = true;
          processorPidNum += 1;
          if (!staleBeforeAdvance) receivedAt = clock + 1;
        }
        if (args[0] === 'is-active' && !processorActive) throw new Error('inactive');
        if (args[0] === 'show' && args.includes('--property=Result'))
          return 'ActiveState=active\nResult=success\n';
        return args[0] === 'show' ? (processorActive ? String(processorPidNum) : '0') : '';
      }};
      if (name === 'http') return {get: (_options, callback) => {
        const req = new EventEmitter(), res = new EventEmitter();
        res.statusCode = 200; res.setEncoding = () => {};
        queueMicrotask(() => {
          callback(res);
          res.emit('data', JSON.stringify({
            configRevision: 'rev-net', loadedRevision: 'rev-net', gainCheckPending: false,
            restart: {state: 'idle'}, lastFrameAt: frameAt, processorFresh,
            featureDiagnostics: {
              evidenceStatistics: evidenceStatus === 'degraded'
                ? {status: 'degraded', channels: [{id: 'primary', errors: ['ENOSPC']}]}
                : {status: 'healthy', channels: []}
            },
            processor: processorFresh ? {
              input: 'live', receiver: 'NetworkIQ', state: 'live',
              sampleRate: 2000000, frequency: 551000000, receivedAt,
              receiverHealth: {receiver: 'NetworkIQ', format: 'gnuradio', station: '', receiving,
                rateMismatch, reason: receiving ? '' : healthReason}
            } : null
          }));
          res.emit('end');
        });
        return req;
      }};
      return require(name);
    };
    vm.runInNewContext(fs.readFileSync(path.join(__dirname, 'vectorwarp-health-watchdog.js'), 'utf8'), sandbox);
    const {main: netMain, startProcessor: netStartProcessor} = sandbox.module.exports;

    // 1) Idle waiting past startupGraceMs + staleAfterMs never stops or restarts processor.
    await netMain(['/inert/config', '/inert/state.json']);
    clock += 180000; receivedAt = clock;
    await netMain(['/inert/config', '/inert/state.json']);
    assert(!operations.some(op => op.includes('stop ') || op.startsWith('start ')),
      'watchdog must not cycle an active NetworkIQ processor waiting for a GNU Radio sender');
    let netSt = JSON.parse(stateStore.get('/inert/state.json'));
    assert.equal(netSt.status, 'waiting-for-sender');
    assert.equal(netSt.lastProbeReason, 'network-iq-waiting-for-sender');
    assert.equal(netSt.processorPid, 77);

    // 2) External rate mismatch / framing error is surfaced as input-degraded (not hidden as waiting-for-sender).
    rateMismatch = true; healthReason = 'Incoming IQ rate unstable or different from configured rate';
    await netMain(['/inert/config', '/inert/state.json']);
    netSt = JSON.parse(stateStore.get('/inert/state.json'));
    assert.equal(netSt.status, 'input-degraded');
    assert.equal(netSt.lastProbeReason, 'network-iq-input-degraded');
    assert.match(netSt.inputWarningReason, /Incoming IQ rate unstable/);
    rateMismatch = false; healthReason = 'Waiting for a single sender';

    // 3) Evidence persistence degradation still alerts loudly even while NetworkIQ is waiting.
    evidenceStatus = 'degraded'; sandbox.process.exitCode = 0;
    await netMain(['/inert/config', '/inert/state.json']);
    netSt = JSON.parse(stateStore.get('/inert/state.json'));
    assert.equal(netSt.status, 'evidence-degraded');
    assert.equal(netSt.lastProbeReason, 'evidence-statistics-unavailable');
    assert.equal(sandbox.process.exitCode, 1);
    evidenceStatus = 'healthy'; sandbox.process.exitCode = 0;

    // 4) After sender disconnects, waiting again clears unhealthySince + grants bounded reconnect grace,
    //    and a second rapid flap within the 5-minute cooldown does NOT reset processorSeenAt again.
    receiving = true; frameAt = clock;
    await netMain(['/inert/config', '/inert/state.json']);
    receiving = false; clock += 120000; receivedAt = clock;
    await netMain(['/inert/config', '/inert/state.json']);
    assert(!operations.some(op => op.includes('stop ') || op.startsWith('start ')),
      'sender disconnect must return to waiting-for-sender without killing processor');
    netSt = JSON.parse(stateStore.get('/inert/state.json'));
    assert.equal(netSt.status, 'waiting-for-sender');
    assert.equal(netSt.processorHasFrame, false);
    assert.equal(netSt.lastFrameAt, null);
    const firstGraceAt = netSt.lastWaitingGraceAt;
    receiving = true; frameAt = clock; clock += 20000;
    await netMain(['/inert/config', '/inert/state.json']);
    receiving = false; clock += 20000; receivedAt = clock;
    await netMain(['/inert/config', '/inert/state.json']);
    netSt = JSON.parse(stateStore.get('/inert/state.json'));
    assert.equal(netSt.lastWaitingGraceAt, firstGraceAt,
      'rapid flapping within 5-minute cooldown must not repeatedly reset reconnect startup grace');

    // 5) startProcessor() must reject stale pre-stop processorStatus (receivedAt <= startRequestedAt).
    operations.length = 0;
    processorActive = false; frameAt = null; staleBeforeAdvance = true;
    receivedAt = clock - 1000;
    await assert.rejects(netStartProcessor('/inert/config', null, 'rev-net'), /frames did not advance/);
    staleBeforeAdvance = false;

    // 6) Crashed/inactive NetworkIQ processor is restarted and settles into waiting-for-sender once fresh heartbeat arrives.
    operations.length = 0; stateStore.clear();
    processorActive = false; frameAt = null;
    await netMain(['/inert/config', '/inert/state.json']);
    clock += 35000;
    await netMain(['/inert/config', '/inert/state.json']);
    assert(operations.includes('start vectorwarp-processor.service'),
      'inactive NetworkIQ processor must still be started by watchdog');
    netSt = JSON.parse(stateStore.get('/inert/state.json'));
    assert.equal(netSt.status, 'waiting-for-sender');
    assert.equal(netSt.processorPid, processorPidNum);
    assert.equal(netSt.progressSeenAt, null);

    // 7) Active NetworkIQ processor that IS receiving IQ but stops advancing frames MUST still invoke recover().
    operations.length = 0; stateStore.clear();
    processorActive = true; receiving = true; processorFresh = true; frameAt = clock;
    await netMain(['/inert/config', '/inert/state.json']);
    clock += 40000;
    await netMain(['/inert/config', '/inert/state.json']);
    clock += 35000;
    const beforeRecover = clock;
    await netMain(['/inert/config', '/inert/state.json']);
    assert(operations.includes('--job-mode=ignore-dependencies stop vectorwarp-processor.service'),
      'stalled frames while receiving=true must still invoke recover()');
    assert(clock - beforeRecover <= FRAME_RECOVERY_TIMEOUT_MS);
    netSt = JSON.parse(stateStore.get('/inert/state.json'));
    assert.equal(netSt.status, 'recovery-failed');
    assert.equal(sandbox.process.exitCode, 1);
  }
  console.log('PASS exact RF preservation and bounded receiver-readiness retry');
})().catch(error => { console.error(error); process.exitCode = 1; });
