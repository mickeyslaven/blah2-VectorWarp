#!/usr/bin/env node
// Run a research worker from a site profile without changing an installed service.
'use strict';
const fs = require('node:fs');
const path = require('node:path');
const {spawn, execFileSync} = require('node:child_process');
const {once} = require('node:events');
const {setTimeout: sleep} = require('node:timers/promises');
const yaml = require('../api/node_modules/js-yaml');
const {validateConfig} = require('../api/config-manager');
const [source, id, directory, portText] = process.argv.slice(2);
const apiPort = Number(portText);
const processor = path.resolve(__dirname, '../bin/blah2');
const children = [];
let stopping = false;

async function stop() {
  if (stopping) return;
  stopping = true;
  for (const child of children.reverse()) {
    if (!child.pid || child.exitCode !== null || child.signalCode) continue;
    const timer = setTimeout(() => child.kill('SIGKILL'), 15000);
    const exited = once(child, 'exit');
    child.kill('SIGTERM');
    try { await exited; } finally { clearTimeout(timer); }
  }
}
function start(program, args, env) {
  const child = spawn(program, args, {env, cwd: env.HOME, detached: true, stdio: 'inherit'});
  children.push(child);
  child.on('error', fail);
  child.on('exit', (code, signal) => {
    if (!stopping) fail(new Error(path.basename(program) + ' ended with ' + (signal || code)));
  });
  return child;
}
function fail(error) {
  process.exitCode = 1;
  console.error(error.message);
  void stop();
}

function isolateWorker(cfg, dir, apiPort) {
  cfg.network.ip = '127.0.0.1';
  const keys = ['api', ...Object.keys(cfg.network.ports).filter(k=>k !== 'api')];
  keys.forEach((k,i) => { cfg.network.ports[k] = apiPort+i; });
  if (cfg.network.tracker_forward) cfg.network.tracker_forward.enabled = false;
  cfg.truth.adsb.enabled = false;
  if (cfg.truth.remote_id) cfg.truth.remote_id.enabled = false;
  cfg.save.path = path.join(dir, 'recordings') + '/';
  if (cfg.save.retention) cfg.save.retention.automatic_cleanup = false;
  if (cfg.save.complex_cutout) cfg.save.complex_cutout.state = false;
  if (cfg.capture.aircraft_clips) cfg.capture.aircraft_clips.enabled = false;
  cfg.capture.replay.file = cfg.save.path + 'recording.blah2iq';
  // Only redirect outputs. Site calibration and cue files are processor inputs.
  const funnel = cfg.process.evidence?.causal_funnel;
  if (funnel) funnel.path = path.join(dir, 'evidence', 'causal-funnel');
  const recorder = cfg.process.bearing?.manifold_recorder;
  if (recorder) {
    recorder.enabled = false;
    recorder.path = path.join(dir, 'evidence', 'manifold-samples.jsonl');
  }
}

async function run() {
  if (process.argv.length !== 6 || !/^[a-z0-9][a-z0-9_-]{0,30}$/.test(id) ||
      !Number.isInteger(apiPort) || apiPort < 1024 || apiPort > 65500)
    throw new Error('Usage: node script/network-iq-worker.cjs site.yml node-id NEW-DIRECTORY api-port');
  const cfg = yaml.load(fs.readFileSync(source, 'utf8'));
  const device = cfg.capture.device;
  if (cfg.capture.replay.state || !(device.type === 'NetworkIQ' ||
      (device.type === 'Kraken' && device.heimdall.host === '127.0.0.1')))
    throw new Error('Choose a live Network IQ or loopback HeIMDALL V2 profile');
  const receivers = JSON.parse(execFileSync(processor, ['--receiver-status'], {encoding:'utf8'})).receivers;
  if (!receivers.some(r => r.receiver === device.type && r.moduleLoadable))
    throw new Error('Selected receiver module is unavailable');
  const dir = path.resolve(directory);
  const file = path.join(dir, 'config.yml');
  const env = {HOME: dir, PATH: process.env.PATH, TMPDIR: dir, XDG_CACHE_HOME: dir,
    VECTORWARP_NODE_ID: id, VECTORWARP_NODE_ROLE: 'radar',
    VECTORWARP_NODE_REGISTRY: path.join(dir, 'nodes.json'),
    VECTORWARP_RESTART_STATUS_FILE: path.join(dir, 'restart.json'),
    VECTORWARP_CYCLE_LEDGER_DIR: path.join(dir, 'cycles'),
    BLAH2_RECEIVER_STATUS_EXECUTABLE: processor,
    BLAH2_RECEIVER_TYPES: receivers.filter(r=>r.compiled).map(r=>r.receiver).join(',')};
  isolateWorker(cfg, dir, apiPort);
  const result = validateConfig(cfg);
  if (!result.valid) throw new Error(result.errors.join('\n'));
  process.umask(0o077);
  fs.mkdirSync(dir);
  for (const name of ['cycles','evidence','recordings']) fs.mkdirSync(path.join(dir,name));
  fs.writeFileSync(file, yaml.dump(cfg, {noRefs:true, lineWidth: -1}), {flag:'wx'});
  process.on('SIGINT', stop);
  process.on('SIGTERM', stop);
  const api = start(process.execPath, [path.resolve(__dirname,'../api/server.js'),file], env);
  const url = 'http://127.0.0.1:' + apiPort;
  for (let i=0; !stopping && i<75; i++) {
    await sleep(200);
    let status;
    try {
      const response = await fetch(url+'/api/system/status', {signal:AbortSignal.timeout(800)});
      status = await response.json();
    } catch { continue; }
    if (!String(status.serverId).startsWith(api.pid+'-')) throw new Error('API port is already in use');
    if (!stopping) start(processor, ['--config',file], env);
    return;
  }
  if (!stopping) throw new Error('Worker API did not start');
}
if (require.main === module) run().catch(fail);
module.exports = {isolateWorker};
