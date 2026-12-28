#!/usr/bin/node
'use strict';

const fs = require('fs');
const http = require('http');
const {execFileSync} = require('child_process');
const path = require('path');
// Source checkout: ../api. Installed stable helpers: ../current/api.
const apiRoot = path.join(__dirname, fs.existsSync(path.join(__dirname, '../current/api/config-store.js')) ? '../current/api' : '../api');
const {readConfig} = require(path.join(apiRoot, 'config-store'));
const {createReceiverJournal} = require(path.join(apiRoot, 'receiver-journal'));
const {createReceiverSynchronizer} = require(path.join(apiRoot, 'receiver-sync'));
const {evaluateFrameLiveness} = require(path.join(apiRoot, 'frame-liveness'));

const API = 'vectorwarp-api.service';
const PROCESSOR = 'vectorwarp-processor.service';
const HEIMDALL = 'vectorwarp-heimdall.service';
const API_STALE_MS = 30000;
const RESTART_WINDOW_MS = 15 * 60 * 1000;
const MAX_RESTART_ATTEMPTS = 2;
const FRAME_RECOVERY_TIMEOUT_MS = 300000;
const RECEIVER_READINESS_TIMEOUT_MS = 60000;
const wait = ms => new Promise(resolve => setTimeout(resolve, ms));

function systemctl(...args) {
  return execFileSync('/usr/bin/systemctl', args, {encoding: 'utf8', timeout: 200000}).trim();
}

function active(unit) {
  try { return systemctl('is-active', '--quiet', unit) === ''; }
  catch (_) { return false; }
}

function pid(unit) {
  try { return Number(systemctl('show', '--property=MainPID', '--value', unit)) || 0; }
  catch (_) { return 0; }
}

function unitState(unit) {
  try {
    const out = systemctl('show', '--property=ActiveState', '--property=Result', unit);
    const props = Object.fromEntries(out.split(/\r?\n/).filter(l => l.includes('=')).map(l => {
      const i = l.indexOf('=');
      return [l.slice(0, i), l.slice(i + 1)];
    }));
    return {activeState: props.ActiveState || null, result: props.Result || null};
  } catch (_) {
    return {activeState: null, result: null};
  }
}

function apiIntentionallyStopped(apiState) {
  return apiState.activeState === 'inactive' && apiState.result === 'success';
}

function resetFailed(...units) {
  const names = units.filter(Boolean);
  if (!names.length) return;
  try { systemctl('reset-failed', ...names); } catch (_) {}
}

function isLocalKraken(config) {
  return config?.capture?.device?.type === 'Kraken' &&
    config.capture.device.heimdall?.host === '127.0.0.1';
}

async function restartHeimdall() {
  resetFailed(HEIMDALL, PROCESSOR);
  try {
    systemctl('restart', HEIMDALL);
  } catch (_) {
    await wait(3000);
    resetFailed(HEIMDALL, PROCESSOR);
    systemctl('restart', HEIMDALL);
  }
}

function processorProgress(processorPid, readFile = fs.readFileSync) {
  if (!Number.isInteger(processorPid) || processorPid <= 0) return null;
  try {
    const stat = readFile(`/proc/${processorPid}/stat`, 'utf8');
    const endName = stat.lastIndexOf(') ');
    if (!stat.startsWith(`${processorPid} (`) || endName < 0) return null;
    const fields = stat.slice(endName + 2).trim().split(/\s+/);
    const cpuFields = [fields[11], fields[12]];
    if (!cpuFields.every(value => /^\d+$/.test(value))) return null;
    const ticks = cpuFields.reduce((sum, value) => sum + Number(value), 0);
    return Number.isSafeInteger(ticks) ? ticks : null;
  } catch (_) { return null; }
}

function readState(filename) {
  try {
    const info = fs.lstatSync(filename);
    if (!info.isFile() || info.size > 131072) throw new Error('invalid state file');
    return JSON.parse(fs.readFileSync(filename, 'utf8'));
  } catch (error) {
    if (error.code === 'ENOENT') return {schema: 'vectorwarp-frame-watchdog-v1', attempts: [], history: []};
    throw error;
  }
}

function writeState(filename, value) {
  const output = {...value, schema: 'vectorwarp-frame-watchdog-v1', updatedAt: Date.now(),
    history: (value.history || []).slice(-32)};
  fs.mkdirSync(path.dirname(filename), {recursive: true, mode: 0o750});
  const temporary = `${filename}.${process.pid}.tmp`;
  fs.writeFileSync(temporary, `${JSON.stringify(output, null, 2)}\n`, {mode: 0o640, flag: 'wx'});
  fs.renameSync(temporary, filename);
}

function apiStatus(config, timeoutMs = 5000) {
  const rawHost = config.network?.ip;
  const host = rawHost === '0.0.0.0' ? '127.0.0.1' : rawHost === '::' ? '::1' : rawHost;
  const port = config.network?.ports?.api;
  return new Promise((resolve, reject) => {
    const request = http.get({host, port, path: '/api/system/status', timeout: timeoutMs}, response => {
      let body = '';
      response.setEncoding('utf8');
      response.on('data', chunk => {
        body += chunk;
        if (body.length > 262144) request.destroy(new Error('status response is oversized'));
      });
      response.on('end', () => {
        if (response.statusCode !== 200) return reject(new Error(`status HTTP ${response.statusCode}`));
        try { resolve(JSON.parse(body)); } catch (error) { reject(error); }
      });
    });
    request.on('timeout', () => request.destroy(new Error('status timeout')));
    request.on('error', reject);
  });
}

function requested(config) {
  const heimdall = config.capture.device.heimdall || {};
  return {frequency: config.capture.fc, sampleRate: config.capture.fs,
    channelCount: config.capture.device.channel_count,
    ...(heimdall.gain === undefined || heimdall.gain === 'keep' ? {} : {gain: heimdall.gain}),
    ...(heimdall.channel_gains === undefined ? {} : {channelGains: [...heimdall.channel_gains]})};
}

function sameSettings(left, right) {
  return JSON.stringify(left) === JSON.stringify(right);
}

// A saved configuration that the running API has not loaded is an application
// lifecycle fault, not a receiver/frame fault. Restarting only the processor in
// this state can never publish frames because the API deliberately rejects the
// new revision. Leave the receiver alone and surface the failed/pending restart.
function receiverApplicationVerified(document, status) {
  const receiver = status?.receiverSynchronization;
  return receiver?.applicationVerified === true &&
    receiver.reconciliationRequired === false &&
    receiver.configRevision === document?.revision;
}

function evidenceFailure(status) {
  const health = status?.evidenceHealth || status?.featureDiagnostics?.evidenceStatistics;
  if (health?.status !== 'degraded') return null;
  return (health.channels || []).flatMap(channel => channel.errors || [])
    .filter(Boolean).slice(0, 4);
}

function applicationInterlock(document, status, {processorActive = true} = {}) {
  if (!status || typeof document?.revision !== 'string') return null;
  const revisionMismatch = status.configRevision !== document.revision ||
    status.loadedRevision !== document.revision;
  const restartState = status.restart?.state;
  if (revisionMismatch)
    return restartState === 'failed' ? 'configuration-restart-failed' :
      'configuration-restart-pending';
  if (['scheduled', 'running'].includes(restartState)) return 'configuration-restart-pending';
  if (status.gainCheckPending === true) {
    if (restartState === 'failed') return 'configuration-restart-failed';
    // Automatic gain publication needs fresh processor telemetry to complete.
    // If the processor's ExecCondition skipped its first start while receiver
    // reconciliation was still running, treating this publication gate as an
    // absolute liveness interlock deadlocks recovery.  Permit only a bounded
    // processor start after the exact loaded revision has an application-
    // verified receiver receipt.  The processor ExecCondition independently
    // rechecks the receiver and still fails closed if anything changed.
    if (processorActive || !receiverApplicationVerified(document, status))
      return 'configuration-restart-pending';
  }
  return null;
}

function receiverSettlement(configRevision, wanted, receipt, now = Date.now()) {
  if (typeof configRevision !== 'string' || !configRevision ||
      !sameSettings(receipt?.requested, wanted) ||
      !['synchronized', 'already-matched'].includes(receipt?.status))
    throw new Error('receiver receipt does not settle the current exact configuration');
  return {state: receipt.status, completedAt: now, receipt, configRevision,
    applicationVerified: true, reconciliationRequired: false};
}

async function synchronizeAfterRestart(config, options = {}) {
  const factory = options.factory || createReceiverSynchronizer;
  const now = options.now || Date.now;
  const sleep = options.sleep || wait;
  const timeoutMs = options.timeoutMs ?? RECEIVER_READINESS_TIMEOUT_MS;
  let receipt = null, lastConnectionError = null;
  const receiverDeadline = now() + timeoutMs;
  while (!receipt && now() < receiverDeadline) {
    try {
      receipt = await factory().synchronize(config, config, {force: true});
    } catch (error) {
      if (!['KRAKEN_CONNECTION_FAILED', 'KRAKEN_CONNECTION_CLOSED'].includes(error?.code))
        throw error;
      lastConnectionError = error;
      await sleep(250);
    }
  }
  if (!receipt)
    throw new Error(`receiver control did not become ready after restart: ${lastConnectionError?.message || 'timeout'}`);
  return receipt;
}

async function recover(configFile, baselineFrame) {
  const before = readConfig(configFile);
  if (!before.exists || before.readError || !before.validation.valid)
    throw new Error('active configuration is not valid');
  if (before.config.capture?.replay?.state === true)
    throw new Error('automatic receiver recovery is limited to live input');
  // Ignore PartOf= propagation so stopping a stalled processor during recovery
  // never disarms vectorwarp-health-watchdog.timer before retry attempt #2.
  systemctl('--job-mode=ignore-dependencies', 'stop', PROCESSOR);
  // SDK receivers reopen their own capture device at processor startup. Only
  // the externally owned Kraken ingress requires separate receiver recovery.
  if (before.config.capture?.device?.type !== 'Kraken')
    return startProcessor(configFile, baselineFrame, before.revision);
  const wanted = requested(before.config);
  if (isLocalKraken(before.config)) {
    await restartHeimdall();
  }
  // systemctl reports the native process as started before its control socket
  // is listening. Retry only transport readiness; receiver/protocol failures
  // still fail closed immediately.
  const receipt = await synchronizeAfterRestart(before.config);
  const afterSync = readConfig(configFile);
  if (afterSync.revision !== before.revision)
    throw new Error('configuration revision changed during recovery; processor remains stopped');
  if (!sameSettings(receipt.requested, wanted) || !sameSettings(requested(afterSync.config), wanted))
    throw new Error('receiver recovery did not preserve the exact requested RF settings');
  createReceiverJournal(configFile).write(
    receiverSettlement(before.revision, wanted, receipt));

  const recovered = await startProcessor(configFile, baselineFrame, before.revision);
  return {...recovered, requested: wanted, receiverStatus: receipt.status, operations: receipt.operations};
}

const NETWORK_IQ_IDLE_REASONS = new Set([
  '',
  'Waiting for a single sender',
  'Sender disconnected',
  'No IQ for two seconds',
  'Checking incoming IQ rate'
]);
const NETWORK_IQ_RECONNECT_GRACE_COOLDOWN_MS = 5 * 60 * 1000;

function networkIqEndpointSpec(endpoint) {
  if (typeof endpoint !== 'string') return {format: null, station: ''};
  const match = /^(?:(gnuradio|pairs):\/\/127\.0\.0\.1:\d+|(vwiq):\/\/127\.0\.0\.1:\d+\/([a-z0-9_-]{1,31}))$/.exec(endpoint);
  return match ? {format: match[1] || match[2], station: match[3] || ''} : {format: null, station: ''};
}

function networkIqInputWarning(health) {
  if (!health) return false;
  if (health.rateMismatch === true) return true;
  const reason = typeof health.reason === 'string' ? health.reason.trim() : '';
  return Boolean(reason && !NETWORK_IQ_IDLE_REASONS.has(reason));
}

function isNetworkIqWaiting(config, status) {
  if (config?.capture?.replay?.state === true || config?.capture?.device?.type !== 'NetworkIQ')
    return false;
  const processor = status?.processor;
  const health = processor?.receiverHealth;
  if (status?.processorFresh !== true || !processor || !health) return false;
  if (processor.input !== 'live' || processor.receiver !== 'NetworkIQ' || processor.state !== 'live')
    return false;
  if (health.receiver !== 'NetworkIQ' || health.receiving !== false) return false;
  if (processor.sampleRate !== config.capture.fs || processor.frequency !== config.capture.fc)
    return false;
  const expected = networkIqEndpointSpec(config.capture.device.endpoint);
  if (!expected.format || health.format !== expected.format) return false;
  if (expected.format === 'vwiq' && health.station !== expected.station) return false;
  return true;
}

async function startProcessor(configFile, baselineFrame, expectedRevision) {
  const document = readConfig(configFile);
  if (!document.exists || document.readError || !document.validation.valid)
    throw new Error('active configuration is not valid');
  if (document.config.capture?.replay?.state === true)
    throw new Error('automatic processor start is limited to live input');
  const revision = document.revision;
  if (expectedRevision !== undefined && revision !== expectedRevision)
    throw new Error('configuration revision changed during recovery; processor remains stopped');
  const checkApiRunning = () => {
    const apiState = unitState(API);
    if (apiState.activeState === 'deactivating' || apiIntentionallyStopped(apiState))
      throw new Error('API service is stopping or stopped; processor remains stopped');
  };
  const localKraken = isLocalKraken(document.config);
  const localHeimdall = localKraken ? [HEIMDALL] : [];
  if (localKraken && !active(HEIMDALL)) {
    checkApiRunning();
    await restartHeimdall();
  }
  const startRequestedAt = Date.now();
  const deadline = startRequestedAt + FRAME_RECOVERY_TIMEOUT_MS;
  let lastError = null;
  while (Date.now() < deadline) {
    const current = readConfig(configFile);
    if (current.revision !== revision)
      throw new Error('configuration revision changed while waiting to start processor');
    checkApiRunning();
    resetFailed(PROCESSOR, ...localHeimdall);
    try { systemctl('start', PROCESSOR); } catch (error) { lastError = error; }
    if (active(PROCESSOR)) break;
    await wait(10000);
  }
  if (!active(PROCESSOR))
    throw new Error(`processor did not start after calibration: ${lastError || 'blocked'}`);
  while (Date.now() < deadline) {
    try {
      const current = readConfig(configFile);
      if (current.revision !== revision)
        throw new Error('configuration revision changed before processor frames resumed');
      const status = await apiStatus(current.config);
      if (isNetworkIqWaiting(current.config, status) &&
          status.configRevision === revision && status.loadedRevision === revision &&
          Number.isFinite(status.processor?.receivedAt) && status.processor.receivedAt > startRequestedAt) {
        if (readConfig(configFile).revision !== revision)
          throw new Error('configuration revision changed before processor frames resumed');
        const health = status.processor.receiverHealth;
        return {ok: true, configRevision: revision, processorPid: pid(PROCESSOR),
          firstRecoveredFrameAt: null, waitingForSender: true,
          inputWarning: networkIqInputWarning(health),
          inputWarningReason: health.reason || ''};
      }
      if (Number.isFinite(status.lastFrameAt) && status.lastFrameAt > (baselineFrame || 0) &&
          Math.abs(Date.now() - status.lastFrameAt) < 30000) {
        if (readConfig(configFile).revision !== revision)
          throw new Error('configuration revision changed before processor frames resumed');
        return {ok: true, configRevision: revision, processorPid: pid(PROCESSOR),
          firstRecoveredFrameAt: status.lastFrameAt};
      }
    } catch (error) { lastError = error; }
    await wait(2000);
  }
  throw new Error(`processor started but frames did not advance: ${lastError || 'timeout'}`);
}

async function main(argv = process.argv.slice(2)) {
  if (argv.length !== 2) throw new Error('usage: vectorwarp-health-watchdog CONFIG STATE');
  const [configFile, stateFile] = argv;
  const document = readConfig(configFile);
  const previous = readState(stateFile);
  const deviceType = document.config?.capture?.device?.type;
  const replayActive = document.config?.capture?.replay?.state === true;
  if (document.setupRequired || document.validation?.valid !== true ||
      deviceType === 'Unconfigured' || replayActive) {
    const reason = replayActive ? 'replay-active' :
      deviceType === 'Unconfigured' || document.setupRequired ? 'setup-required' : 'config-invalid';
    writeState(stateFile, {...previous, status: 'idle', unhealthySince: null,
      configRevision: document.revision || null, lastProbeAt: Date.now(), lastProbeReason: reason});
    return;
  }
  const processorActive = active(PROCESSOR);
  const processorPid = pid(PROCESSOR);
  let status = null;
  try { status = await apiStatus(document.config); delete previous.lastProbeError; }
  catch (error) { previous.lastProbeError = String(error.message).slice(0, 240); }
  if (!status) {
    const now = Date.now();
    const apiState = unitState(API);
    if (apiState.activeState === 'deactivating') {
      writeState(stateFile, {...previous, status: 'api-stopping',
        configRevision: document.revision, lastProbeAt: now, lastProbeReason: 'api-stopping'});
      return;
    }
    if (!active(PROCESSOR) && apiIntentionallyStopped(apiState)) {
      delete previous.lastProbeError;
      writeState(stateFile, {...previous, status: 'idle', apiUnhealthySince: null,
        unhealthySince: null, configRevision: document.revision,
        lastProbeAt: now, lastProbeReason: 'api-stopped'});
      return;
    }
    const apiUnhealthySince = Number.isFinite(previous.apiUnhealthySince) ? previous.apiUnhealthySince : now;
    const recentAttempts = (previous.attempts || []).filter(ts => Number.isFinite(ts) && now - ts < RESTART_WINDOW_MS);
    const next = {...previous, apiUnhealthySince, attempts: recentAttempts,
      configRevision: document.revision, lastProbeAt: now, lastProbeReason: 'api-unreachable'};
    if (now - apiUnhealthySince < API_STALE_MS) {
      next.status = 'api-degraded';
      writeState(stateFile, next);
      return;
    }
    if (recentAttempts.length >= MAX_RESTART_ATTEMPTS) {
      next.status = 'restart-loop-blocked';
      writeState(stateFile, next);
      console.error('VECTORWARP_LIVENESS_ALERT api-unreachable restart-loop-blocked; manual repair required');
      process.exitCode = 1;
      return;
    }
    next.attempts = [...recentAttempts, now];
    const incident = {detectedAt: now, reason: 'api-unreachable', error: previous.lastProbeError || 'probe failed',
      configRevision: document.revision};
    next.history = [...(next.history || []), incident];
    writeState(stateFile, next);
    console.error(`VECTORWARP_LIVENESS_ALERT api-unreachable (${incident.error}); restarting ${API}`);
    try {
      systemctl('restart', API);
      incident.completedAt = Date.now();
      next.status = 'api-recovered';
      next.apiUnhealthySince = null;
    } catch (error) {
      incident.failedAt = Date.now();
      incident.error = String(error.message).slice(0, 500);
      next.status = 'recovery-failed';
      console.error(`VECTORWARP_LIVENESS_ALERT api-recovery-failed: ${incident.error}`);
      process.exitCode = 1;
    }
    writeState(stateFile, next);
    return;
  }
  delete previous.apiUnhealthySince;
  const interlock = applicationInterlock(document, status, {processorActive});
  if (interlock) {
    writeState(stateFile, {...previous, status: 'application-pending',
      configRevision: document.revision, lastProbeAt: Date.now(), lastProbeReason: interlock});
    if (interlock === 'configuration-restart-failed') {
      console.error('VECTORWARP_LIVENESS_ALERT configuration-restart-failed; processor recovery is blocked until the API loads the saved revision');
      process.exitCode = 1;
    }
    return;
  }
  const evidenceErrors = evidenceFailure(status);
  if (evidenceErrors) {
    // Report persistence degradation loudly, but NEVER blind frame-liveness
    // supervision: a stalled processor must still be recovered cleanly.
    console.error(`VECTORWARP_LIVENESS_ALERT evidence-statistics-unavailable: ${evidenceErrors.join('; ') || 'unknown persistence failure'}`);
    process.exitCode = 1;
  }
  if (processorActive && processorPid > 0 && isNetworkIqWaiting(document.config, status)) {
    const now = Date.now();
    const health = status.processor.receiverHealth;
    const inputWarning = networkIqInputWarning(health);
    const pidChanged = processorPid !== previous.processorPid;
    const enteringWaiting = !['waiting-for-sender', 'input-degraded'].includes(previous.status);
    const allowReconnectGrace = pidChanged || (enteringWaiting &&
      (!Number.isFinite(previous.lastWaitingGraceAt) ||
        now - previous.lastWaitingGraceAt >= NETWORK_IQ_RECONNECT_GRACE_COOLDOWN_MS));
    const processorSeenAt = allowReconnectGrace ? now :
      (Number.isFinite(previous.processorSeenAt) ? previous.processorSeenAt : now);
    const next = {
      ...previous,
      processorPid,
      processorSeenAt,
      progressSeenAt: pidChanged ? null :
        (Number.isFinite(previous.progressSeenAt) ? previous.progressSeenAt : null),
      processorProgress: processorProgress(processorPid),
      processorHasFrame: false,
      lastFrameAt: allowReconnectGrace ? null : (status?.lastFrameAt ?? null),
      lastWaitingGraceAt: allowReconnectGrace ? now : previous.lastWaitingGraceAt,
      unhealthySince: null,
      status: evidenceErrors ? 'evidence-degraded' :
        inputWarning ? 'input-degraded' : 'waiting-for-sender',
      configRevision: document.revision,
      lastProbeAt: now,
      lastProbeReason: evidenceErrors ? 'evidence-statistics-unavailable' :
        inputWarning ? 'network-iq-input-degraded' : 'network-iq-waiting-for-sender'
    };
    if (inputWarning) next.inputWarningReason = health.reason || 'rate-mismatch';
    else delete next.inputWarningReason;
    if (evidenceErrors) next.evidenceErrors = evidenceErrors;
    else delete next.evidenceErrors;
    writeState(stateFile, next);
    return;
  }
  const decision = evaluateFrameLiveness({now: Date.now(), processorActive, processorPid,
    processorProgress: processorProgress(processorPid),
    lastFrameAt: status?.lastFrameAt ?? null}, previous);
  const next = {...previous, ...decision.state, configRevision: document.revision,
    lastProbeAt: Date.now(), lastProbeReason: evidenceErrors && !decision.action
      ? 'evidence-statistics-unavailable' : decision.reason};
  if (evidenceErrors) next.evidenceErrors = evidenceErrors;
  else delete next.evidenceErrors;
  if (!['recover', 'start-processor'].includes(decision.action)) {
    if (evidenceErrors && next.status !== 'restart-loop-blocked') next.status = 'evidence-degraded';
    writeState(stateFile, next);
    if (decision.reason === 'restart-loop-blocked') {
      console.error('VECTORWARP_LIVENESS_ALERT restart-loop-blocked; manual repair required');
      process.exitCode = 1;
    }
    return;
  }
  const incident = {detectedAt: Date.now(), reason: decision.reason,
    processorPid, lastFrameAt: status?.lastFrameAt ?? null,
    configRevision: document.revision};
  next.history = [...(next.history || []), incident];
  writeState(stateFile, next);
  console.error(`VECTORWARP_LIVENESS_ALERT ${decision.reason}; starting bounded exact-config recovery`);
  try {
    incident.recovery = decision.action === 'start-processor' ?
      await startProcessor(configFile, status?.lastFrameAt ?? null) :
      await recover(configFile, status?.lastFrameAt ?? null);
    incident.completedAt = Date.now();
    next.status = incident.recovery.waitingForSender ?
      (incident.recovery.inputWarning ? 'input-degraded' : 'waiting-for-sender') : 'recovered';
    next.processorPid = incident.recovery.processorPid;
    next.processorSeenAt = Date.now();
    next.progressSeenAt = null;
    next.lastFrameAt = incident.recovery.firstRecoveredFrameAt;
    next.processorHasFrame = !incident.recovery.waitingForSender &&
      Number.isFinite(incident.recovery.firstRecoveredFrameAt);
    next.unhealthySince = null;
    if (incident.recovery.inputWarning) next.inputWarningReason = incident.recovery.inputWarningReason || 'rate-mismatch';
    else delete next.inputWarningReason;
  } catch (error) {
    incident.failedAt = Date.now(); incident.error = String(error.message).slice(0, 500);
    next.status = 'recovery-failed';
    console.error(`VECTORWARP_LIVENESS_ALERT recovery-failed: ${incident.error}`);
    process.exitCode = 1;
  }
  writeState(stateFile, next);
}

if (require.main === module)
  main().catch(error => { console.error(`VECTORWARP_LIVENESS_ALERT ${error.stack}`); process.exitCode = 1; });

module.exports = {main, recover, receiverSettlement, requested, sameSettings, startProcessor, processorProgress,
  synchronizeAfterRestart, applicationInterlock, receiverApplicationVerified, evidenceFailure,
  isNetworkIqWaiting, resetFailed, FRAME_RECOVERY_TIMEOUT_MS, RECEIVER_READINESS_TIMEOUT_MS};
