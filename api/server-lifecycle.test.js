'use strict';

const assert = require('assert');
const fs = require('fs');
const http = require('http');
const net = require('net');
const os = require('os');
const path = require('path');
const {spawn, spawnSync} = require('child_process');
const yaml = require('js-yaml');
const {configurationForReceiver} = require('./config-store');

function findFreePorts(count) {
  return new Promise((resolve, reject) => {
    const servers = [];
    const ports = [];
    function next() {
      if (ports.length === count) {
        Promise.all(servers.map(s => new Promise(r => s.close(r))))
          .then(() => resolve(ports))
          .catch(reject);
        return;
      }
      const s = net.createServer();
      s.on('error', reject);
      s.listen(0, '127.0.0.1', () => {
        ports.push(s.address().port);
        servers.push(s);
        next();
      });
    }
    next();
  });
}

function makeConfig(ports, receiverType = 'Usrp') {
  const cfg = configurationForReceiver(receiverType);
  cfg.network.ip = '127.0.0.1';
  const keys = ['api', 'map', 'detection', 'track', 'illuminator', 'bearing',
    'manifold', 'causal_funnel', 'timestamp', 'timing', 'iqdata'];
  keys.forEach((k, idx) => { cfg.network.ports[k] = ports[idx]; });
  return cfg;
}

function requestJson(port, method, urlPath, body, headers = {}) {
  return new Promise((resolve, reject) => {
    const payload = body === undefined ? null : JSON.stringify(body);
    const req = http.request({
      host: '127.0.0.1', port, path: urlPath, method, timeout: 2000,
      headers: {
        ...(payload ? {'Content-Type': 'application/json', 'Content-Length': Buffer.byteLength(payload)} : {}),
        ...headers
      }
    }, res => {
      let raw = '';
      res.setEncoding('utf8');
      res.on('data', chunk => { raw += chunk; });
      res.on('end', () => resolve({status: res.statusCode, headers: res.headers, body: raw ? JSON.parse(raw) : null}));
    });
    req.on('error', reject);
    if (payload) req.write(payload);
    req.end();
  });
}

function getJson(port, urlPath) {
  return requestJson(port, 'GET', urlPath);
}

function waitReady(port, timeoutMs = 8000) {
  const deadline = Date.now() + timeoutMs;
  return new Promise((resolve, reject) => {
    function attempt() {
      const req = http.get({host: '127.0.0.1', port, path: '/api/system/status', timeout: 500}, res => {
        res.resume();
        if (res.statusCode === 200) return resolve();
        if (Date.now() > deadline) return reject(new Error(`Unexpected HTTP ${res.statusCode}`));
        setTimeout(attempt, 100);
      });
      req.on('error', () => {
        if (Date.now() > deadline) return reject(new Error('API did not become ready'));
        setTimeout(attempt, 100);
      });
    }
    attempt();
  });
}

async function testFailFastOnPortBindConflict() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-srv-eaddr-'));
  const ports = await findFreePorts(11);
  const blocker = net.createServer();
  await new Promise((resolve, reject) => blocker.listen(ports[0], '127.0.0.1', resolve).on('error', reject));
  try {
    const cfgFile = path.join(dir, 'config.yml');
    fs.writeFileSync(cfgFile, yaml.dump(makeConfig(ports)));
    const child = spawn(process.execPath, [path.join(__dirname, 'server.js'), cfgFile], {
      env: {...process.env, BLAH2_SETUP_HOST: '127.0.0.1'},
      stdio: ['ignore', 'pipe', 'pipe']
    });
    let stderr = '';
    child.stderr.on('data', d => { stderr += d.toString(); });
    const started = Date.now();
    const code = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => { child.kill('SIGKILL'); reject(new Error('server did not exit on EADDRINUSE')); }, 6000);
      child.on('exit', c => { clearTimeout(timer); resolve(c); });
    });
    assert.equal(code, 1, `Expected exit code 1 on EADDRINUSE, got ${code}; stderr=${stderr}`);
    assert.match(stderr, /EADDRINUSE/, 'stderr must explain EADDRINUSE');
    assert.ok(Date.now() - started < 5000, 'fail-fast exit must occur quickly');
  } finally {
    await new Promise(r => blocker.close(r));
    fs.rmSync(dir, {recursive: true, force: true});
  }
}

async function testCleanSignalShutdown(sigName) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), `vw-srv-${sigName}-`));
  const ports = await findFreePorts(11);
  let dataClient = null;
  try {
    const cfgFile = path.join(dir, 'config.yml');
    fs.writeFileSync(cfgFile, yaml.dump(makeConfig(ports)));
    const child = spawn(process.execPath, [path.join(__dirname, 'server.js'), cfgFile], {
      env: {...process.env, BLAH2_SETUP_HOST: '127.0.0.1'},
      stdio: ['ignore', 'pipe', 'pipe']
    });
    let stderr = '';
    child.stderr.on('data', d => { stderr += d.toString(); });
    await waitReady(ports[0]);
    // Open an active data-port client (map) to prove shutdown never hangs on open sockets.
    dataClient = net.createConnection({host: '127.0.0.1', port: ports[1]});
    dataClient.on('error', () => {});
    await new Promise(r => dataClient.once('connect', r));

    const t0 = Date.now();
    child.kill(sigName);
    // Duplicate signal tests shuttingDown idempotency.
    setTimeout(() => { try { child.kill(sigName); } catch (_) {} }, 25);
    const code = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => { child.kill('SIGKILL'); reject(new Error(`server hung on ${sigName}`)); }, 6000);
      child.on('exit', c => { clearTimeout(timer); resolve(c); });
    });
    assert.equal(code, 0, `Expected clean exit 0 on ${sigName}, got ${code}; stderr=${stderr}`);
    assert.ok(Date.now() - t0 < 4000, `${sigName} shutdown took too long`);
    assert.doesNotMatch(stderr, /Shutdown timed out/, 'must not hit 10s force-exit timeout');
  } finally {
    try { dataClient?.destroy(); } catch (_) {}
    fs.rmSync(dir, {recursive: true, force: true});
  }
}

async function testDurableRestartReceiptAcrossApiRestart() {
  for (const receiverType of ['Usrp', 'Kraken', 'RspDuo']) {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), `vw-srv-receipt-${receiverType}-`));
    const ports = await findFreePorts(11);
    const receiptFile = path.join(dir, 'restart-status.json');
    let child = null;
    let tsSock = null;
    try {
      const cfgFile = path.join(dir, 'config.yml');
      fs.writeFileSync(cfgFile, yaml.dump(makeConfig(ports, receiverType)));
      const receiptAt = Date.now();
      fs.writeFileSync(receiptFile, JSON.stringify({
        schema: 1, state: 'failed', phase: 'start-processor',
        message: `${receiverType} processor remained inactive (exit 78).`,
        exitCode: 78, updatedAt: receiptAt
      }));
      child = spawn(process.execPath, [path.join(__dirname, 'server.js'), cfgFile], {
        env: {...process.env, BLAH2_SETUP_HOST: '127.0.0.1',
          BLAH2_RECEIVER_TYPES: receiverType,
          BLAH2_CONFIG_RESTART_COMMAND: JSON.stringify([process.execPath, '-e', 'process.exit(0)']),
          VECTORWARP_RESTART_STATUS_FILE: receiptFile},
        stdio: ['ignore', 'pipe', 'pipe']
      });
      await waitReady(ports[0]);
      const full = await getJson(ports[0], '/api/system/status');
      assert.equal(full.body.restart.state, 'failed', `${receiverType}: failed receipt survives API restart`);
      assert.equal(full.body.restart.phase, 'start-processor');
      assert.equal(full.body.restart.exitCode, 78);
      assert.match(full.body.restart.message, /inactive/);
      const summary = await getJson(ports[0], '/api/system/status?summary=1');
      assert.equal(summary.body.restart.state, 'failed', `${receiverType}: summary reflects durable failure`);

      // Running receipt also surfaces while fresh.
      fs.writeFileSync(receiptFile, JSON.stringify({
        schema: 1, state: 'running', phase: 'start-processor',
        message: 'Starting radar processing service.', exitCode: null, updatedAt: Date.now()
      }));
      const running = await getJson(ports[0], '/api/system/status');
      assert.equal(running.body.restart.state, 'running');

      // Once a fresh timestamp frame arrives after updatedAt, receipt clears and stays cleared.
      fs.writeFileSync(receiptFile, JSON.stringify({
        schema: 1, state: 'failed', phase: 'start-processor',
        message: 'Earlier failure before frame.', exitCode: 78, updatedAt: Date.now() - 200
      }));
      tsSock = net.createConnection({host: '127.0.0.1', port: ports[8]});
      await new Promise((resolve, reject) => {
        tsSock.once('connect', resolve);
        tsSock.once('error', reject);
      });
      tsSock.write(`${JSON.stringify({timestamp: Date.now()})}\n`);
      for (let i = 0; i < 30; i++) {
        const afterFrame = await getJson(ports[0], '/api/system/status');
        if (afterFrame.body.restart.state === 'idle') break;
        await new Promise(r => setTimeout(r, 20));
      }
      assert.equal((await getJson(ports[0], '/api/system/status')).body.restart.state, 'idle',
        `${receiverType}: fresh frame clears stale durable failure`);
      await new Promise(r => { tsSock.once('close', r); tsSock.end(); });
      tsSock = null;
      assert.equal((await getJson(ports[0], '/api/system/status')).body.restart.state, 'idle',
        `${receiverType}: cleared receipt must not reappear on timestamp disconnect`);

      // Stale receipt older than 10 minutes is ignored.
      fs.writeFileSync(receiptFile, JSON.stringify({
        schema: 1, state: 'failed', phase: 'start-processor',
        message: 'Expired failure.', exitCode: 78, updatedAt: Date.now() - 11 * 60 * 1000
      }));
      assert.equal((await getJson(ports[0], '/api/system/status')).body.restart.state, 'idle');

      // Concurrent PUT /api/config?restart=true is blocked (409) when durable receipt says running after API bounce.
      const cfgResp = await requestJson(ports[0], 'GET', '/api/config');
      const etag = cfgResp.headers.etag;
      fs.writeFileSync(receiptFile, JSON.stringify({
        schema: 1, state: 'running', phase: 'wait-api',
        message: 'Waiting for VectorWarp API service to become ready.', exitCode: null, updatedAt: Date.now()
      }));
      const blockedPut = await requestJson(ports[0], 'PUT', '/api/config?restart=true',
        {...cfgResp.body, location: {...cfgResp.body.location, tx: {...cfgResp.body.location.tx, name: 'Concurrent'}}},
        {
          Origin: `http://127.0.0.1:${ports[0]}`,
          'If-Match': etag,
          'X-VectorWarp-Intent': 'config-write-v1',
          ...(receiverType === 'RspDuo' ? {'X-VectorWarp-Receiver-Sync': 'synchronize-v1'} : {})
        });
      assert.equal(blockedPut.status, 409, `${receiverType}: concurrent PUT during durable running must fail with 409`);
      assert.match(blockedPut.body.errors.join(' '), /already in progress/);
    } finally {
      try { tsSock?.destroy(); } catch (_) {}
      if (child && child.exitCode === null) {
        child.kill('SIGTERM');
        await new Promise(resolve => child.once('exit', resolve));
      }
      fs.rmSync(dir, {recursive: true, force: true});
    }
  }
}

async function testPreRestartApiFailureFromCommandComplete() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-srv-prebounce-'));
  const ports = await findFreePorts(11);
  const receiptFile = path.join(dir, 'restart-status.json');
  let child = null;
  try {
    const cfgFile = path.join(dir, 'config.yml');
    const cfg = makeConfig(ports, 'Usrp');
    fs.writeFileSync(cfgFile, yaml.dump(cfg));
    child = spawn(process.execPath, [path.join(__dirname, 'server.js'), cfgFile], {
      env: {
        ...process.env,
        BLAH2_SETUP_HOST: '127.0.0.1',
        BLAH2_RECEIVER_TYPES: 'Usrp',
        BLAH2_CONFIG_RESTART_COMMAND: JSON.stringify([process.execPath, '-e', 'process.exit(0)']),
        VECTORWARP_RESTART_STATUS_FILE: receiptFile
      },
      stdio: ['ignore', 'pipe', 'pipe']
    });
    await waitReady(ports[0]);
    const initial = await requestJson(ports[0], 'GET', '/api/config');
    const putRes = await requestJson(ports[0], 'PUT', '/api/config?restart=true',
      {...initial.body, location: {...initial.body.location, tx: {...initial.body.location.tx, name: 'NextTx'}}},
      {
        Origin: `http://127.0.0.1:${ports[0]}`,
        'If-Match': initial.headers.etag,
        'X-VectorWarp-Intent': 'config-write-v1'
      });
    assert.equal(putRes.status, 200);
    for (let i = 0; i < 40; i++) {
      const s = await getJson(ports[0], '/api/system/status');
      if (s.body.restart.state === 'command-complete') break;
      await new Promise(r => setTimeout(r, 25));
    }
    assert.equal((await getJson(ports[0], '/api/system/status')).body.restart.state, 'command-complete');

    // Simulate vectorwarp-restart failing at stop-processor BEFORE restart-api.
    fs.writeFileSync(receiptFile, JSON.stringify({
      schema: 1, state: 'failed', phase: 'stop-processor',
      message: 'Stopping radar processing service. (exit 1).', exitCode: 1, updatedAt: Date.now() + 10
    }));
    const full = await getJson(ports[0], '/api/system/status');
    assert.equal(full.body.restart.state, 'failed');
    assert.equal(full.body.restart.phase, 'stop-processor');
    assert.equal(full.body.restart.exitCode, 1);
    const summary = await getJson(ports[0], '/api/system/status?summary=1');
    assert.equal(summary.body.restart.state, 'failed');
    assert.equal(summary.body.restart.phase, 'stop-processor');
  } finally {
    if (child && child.exitCode === null) {
      child.kill('SIGTERM');
      await new Promise(resolve => child.once('exit', resolve));
    }
    fs.rmSync(dir, {recursive: true, force: true});
  }
}

async function testTimingSocketCloseDrainOnShutdown() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-srv-timing-drain-'));
  const ports = await findFreePorts(11);
  const ledgerDir = path.join(dir, 'cycle-ledger');
  let timingSock = null;
  try {
    const cfgFile = path.join(dir, 'config.yml');
    fs.writeFileSync(cfgFile, yaml.dump(makeConfig(ports, 'Usrp')));
    const child = spawn(process.execPath, [path.join(__dirname, 'server.js'), cfgFile], {
      env: {...process.env, BLAH2_SETUP_HOST: '127.0.0.1',
        VECTORWARP_CYCLE_LEDGER_DIR: ledgerDir},
      stdio: ['ignore', 'pipe', 'pipe']
    });
    await waitReady(ports[0]);
    timingSock = net.createConnection({host: '127.0.0.1', port: ports[9]});
    await new Promise((resolve, reject) => {
      timingSock.once('connect', resolve);
      timingSock.once('error', reject);
    });
    const makeCapture = (retiredCpis, retiredSamples, acceptedSamples) => ({
      available: true, epoch: '1', discontinuities: '0', requalifications: '0',
      retiredCpis: String(retiredCpis), retiredSamples: String(retiredSamples),
      lanes: [{acceptedSamples: String(acceptedSamples), droppedSamples: '0', discardedSamples: '0'}]
    });
    const makeCycleFrame = (seq, startNs, endNs, outcome) => JSON.stringify({
      timestamp: 1000 + seq,
      cycleEvidenceOnly: true,
      cycleEvidence: {
        schema: 'vectorwarp-processing-cycles-v1',
        anchorMonoNs: '1000', anchorUtcNs: '2000', fault: '',
        records: [{
          sequence: String(seq), startMonoNs: String(startNs), endMonoNs: String(endNs),
          drainBatches: '1', outcome,
          captureBefore: makeCapture(seq - 1, (seq - 1) * 100, (seq - 1) * 100),
          captureAfter: makeCapture(seq, seq * 100, seq * 100)
        }]
      }
    }) + '\n';
    timingSock.write(makeCycleFrame(1, 1000, 2000, 'completed'));
    await new Promise(r => setTimeout(r, 40));

    // Send SIGTERM and write trailing replay cycle frame before closing timing socket ~40ms later.
    child.kill('SIGTERM');
    setTimeout(() => {
      try {
        timingSock.end(makeCycleFrame(2, 2000, 3000, 'final'));
      } catch (_) {}
    }, 40);

    const code = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => { child.kill('SIGKILL'); reject(new Error('server hung on drain')); }, 6000);
      child.on('exit', c => { clearTimeout(timer); resolve(c); });
    });
    assert.equal(code, 0);
    const ledgerStatus = JSON.parse(fs.readFileSync(path.join(ledgerDir, 'status.json'), 'utf8'));
    assert.equal(ledgerStatus.state, 'complete');
    assert.equal(ledgerStatus.records, 2, 'trailing replay cycleEvidence frame must drain before ledger closes');
    const lines = fs.readFileSync(path.join(ledgerDir, 'cycles.jsonl'), 'utf8').trim().split('\n');
    assert.equal(lines.length, 2);
    assert.equal(JSON.parse(lines[1]).outcome, 'final');
  } finally {
    try { timingSock?.destroy(); } catch (_) {}
    fs.rmSync(dir, {recursive: true, force: true});
  }
}

async function testRestartScriptDurableStatusReceipt() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-restart-receipt-'));
  try {
    const fake = path.join(dir, 'fake');
    const etc = path.join(dir, 'etc');
    const prefix = path.join(dir, 'prefix');
    fs.mkdirSync(fake);
    fs.mkdirSync(etc);
    fs.mkdirSync(path.join(prefix, 'libexec'), {recursive: true});
    fs.mkdirSync(path.join(prefix, 'current/api/node_modules'), {recursive: true});
    fs.writeFileSync(path.join(etc, 'config.yml'), 'capture:\n  device:\n    type: Usrp\n  replay:\n    state: false\n');
    const exe = (name, body) => {
      const p = path.join(fake, name);
      fs.writeFileSync(p, `#!/bin/sh\nset -eu\n${body}`);
      fs.chmodSync(p, 0o755);
      return p;
    };
    const modeFile = path.join(dir, 'mode');
    const observedRunning = path.join(dir, 'running.json');
    const observedStartPhase = path.join(dir, 'running-start.json');
    const statusFile = path.join(dir, 'status-dir/restart-status.json');
    const envCmd = exe('env', 'shift; while [ "$#" -gt 0 ]; do case "$1" in *=*) shift ;; *) break ;; esac; done; exec "$@"\n');
    const nodeCmd = exe('node', `
if [ "$1" = -e ]; then printf configured; exit 0; fi
if [ "$2" = --begin ] && [ -f "${statusFile}" ]; then cp "${statusFile}" "${observedRunning}"; fi
exit 0
`);
    const systemctlCmd = exe('systemctl', `
if [ "$1" = start ] && [ -f "${statusFile}" ]; then cp "${statusFile}" "${observedStartPhase}"; fi
if [ "$(cat "${modeFile}")" = fail-processor ] && [ "$1" = start ]; then exit 19; fi
exit 0
`);
    const sleepCmd = exe('sleep', 'exit 0\n');
    const scriptPath = path.join(dir, 'vectorwarp-restart');
    let rendered = fs.readFileSync(path.join(__dirname, '../script/vectorwarp-restart'), 'utf8')
      .replaceAll('@PREFIX@', prefix)
      .replaceAll('@SYSCONFDIR@', etc)
      .replaceAll('/usr/bin/env', envCmd)
      .replaceAll('/usr/bin/node', nodeCmd)
      .replaceAll('/usr/bin/systemctl', systemctlCmd)
      .replaceAll('/usr/bin/sleep', sleepCmd);
    fs.writeFileSync(scriptPath, rendered, {mode: 0o755});

    // 1) Failure writes failed receipt with phase, message, exitCode.
    fs.writeFileSync(modeFile, 'fail-processor');
    const failRun = spawnSync('/bin/sh', [scriptPath], {
      env: {PATH: '/usr/bin:/bin', LANG: 'C', LC_ALL: 'C', VECTORWARP_RESTART_STATUS_FILE: statusFile},
      encoding: 'utf8'
    });
    assert.equal(failRun.status, 19);
    const runningDoc = JSON.parse(fs.readFileSync(observedRunning, 'utf8'));
    assert.equal(runningDoc.state, 'running');
    assert.equal(runningDoc.phase, 'prepare-begin');
    const startPhaseDoc = JSON.parse(fs.readFileSync(observedStartPhase, 'utf8'));
    assert.equal(startPhaseDoc.state, 'running');
    assert.equal(startPhaseDoc.phase, 'start-processor');
    const failedDoc = JSON.parse(fs.readFileSync(statusFile, 'utf8'));
    assert.equal(failedDoc.state, 'failed');
    assert.equal(failedDoc.phase, 'start-processor');
    assert.equal(failedDoc.exitCode, 19);
    assert.ok(Number.isFinite(failedDoc.updatedAt) && failedDoc.updatedAt > 0);

    // 2) Success overwrites with succeeded receipt.
    fs.writeFileSync(modeFile, 'ok');
    const okRun = spawnSync('/bin/sh', [scriptPath], {
      env: {PATH: '/usr/bin:/bin', LANG: 'C', LC_ALL: 'C', VECTORWARP_RESTART_STATUS_FILE: statusFile},
      encoding: 'utf8'
    });
    assert.equal(okRun.status, 0, okRun.stderr);
    const okDoc = JSON.parse(fs.readFileSync(statusFile, 'utf8'));
    assert.equal(okDoc.state, 'succeeded');
    assert.equal(okDoc.exitCode, 0);

    // 3) Unwritable parent directory is ignored gracefully without failing restart.
    const blockedParent = path.join(dir, 'not-a-dir');
    fs.writeFileSync(blockedParent, 'file');
    const unwritableRun = spawnSync('/bin/sh', [scriptPath], {
      env: {PATH: '/usr/bin:/bin', LANG: 'C', LC_ALL: 'C',
        VECTORWARP_RESTART_STATUS_FILE: path.join(blockedParent, 'restart-status.json')},
      encoding: 'utf8'
    });
    assert.equal(unwritableRun.status, 0, unwritableRun.stderr);
  } finally {
    fs.rmSync(dir, {recursive: true, force: true});
  }
}

(async () => {
  await testFailFastOnPortBindConflict();
  await testCleanSignalShutdown('SIGINT');
  await testCleanSignalShutdown('SIGTERM');
  await testDurableRestartReceiptAcrossApiRestart();
  await testPreRestartApiFailureFromCommandComplete();
  await testRestartScriptDurableStatusReceipt();
  await testTimingSocketCloseDrainOnShutdown();
  console.log('server-lifecycle tests passed');
})().catch(err => { console.error(err); process.exitCode = 1; });
