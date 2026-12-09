'use strict';

const assert = require('assert');
const fs = require('fs');
const http = require('http');
const net = require('net');
const os = require('os');
const path = require('path');
const {spawn} = require('child_process');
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

function makeConfig(ports) {
  const cfg = configurationForReceiver('Usrp');
  cfg.network.ip = '127.0.0.1';
  const keys = ['api', 'map', 'detection', 'track', 'illuminator', 'bearing',
    'manifold', 'causal_funnel', 'timestamp', 'timing', 'iqdata'];
  keys.forEach((k, idx) => { cfg.network.ports[k] = ports[idx]; });
  return cfg;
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

(async () => {
  await testFailFastOnPortBindConflict();
  await testCleanSignalShutdown('SIGINT');
  await testCleanSignalShutdown('SIGTERM');
  console.log('server-lifecycle tests passed');
})().catch(err => { console.error(err); process.exitCode = 1; });
