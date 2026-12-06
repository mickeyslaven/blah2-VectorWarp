#!/usr/bin/env node
'use strict';
const {spawn} = require('node:child_process');
const os = require('node:os');

const args = process.argv.slice(2);
const commands = args.flatMap(item => item.split(/\s+&&\s+/)).map(item => item.trim()).filter(Boolean);
if (!commands.length) {
  console.error('run-node-suite: at least one test command is required');
  process.exit(2);
}

const requested = Number.parseInt(process.env.VECTORWARP_TEST_JOBS || '', 10);
const maxJobs = Math.max(1, Math.min(
  Number.isFinite(requested) && requested > 0 ? requested : Math.min(4, Math.max(2, os.cpus().length)),
  commands.length
));

const started = Date.now();
const results = new Array(commands.length);
let nextIndex = 0;
let active = 0;

function launchNext(done) {
  while (active < maxJobs && nextIndex < commands.length) {
    const index = nextIndex++;
    const command = commands[index];
    active++;
    const itemStart = Date.now();
    const childEnv = {...process.env, VECTORWARP_TEST_JOBS: '1'};
    const child = spawn('/bin/sh', ['-c', command], {stdio: ['ignore', 'pipe', 'pipe'], env: childEnv});
    const chunks = [];
    child.stdout.on('data', chunk => chunks.push(chunk));
    child.stderr.on('data', chunk => chunks.push(chunk));
    child.on('error', error => {
      results[index] = {command, code: 1, output: String(error.stack || error), ms: Date.now() - itemStart};
      active--;
      if (nextIndex < commands.length) launchNext(done);
      else if (active === 0) done();
    });
    child.on('close', (code, signal) => {
      results[index] = {
        command,
        code: code === 0 && !signal ? 0 : (code || 1),
        signal,
        output: Buffer.concat(chunks).toString('utf8'),
        ms: Date.now() - itemStart
      };
      active--;
      if (nextIndex < commands.length) launchNext(done);
      else if (active === 0) done();
    });
  }
}

launchNext(() => {
  const failures = results.filter(item => item.code !== 0);
  const verbose = process.env.VECTORWARP_TEST_VERBOSE === '1';
  if (verbose) {
    for (const item of results) {
      process.stdout.write(`=== ${item.command} (${(item.ms / 1000).toFixed(2)}s, exit=${item.code}) ===\n`);
      if (item.output) process.stdout.write(item.output);
    }
  }
  for (const item of failures) {
    process.stderr.write(`\n--- FAILED (${item.signal || `exit ${item.code}`}): ${item.command} ---\n`);
    if (item.output) process.stderr.write(item.output);
  }
  const elapsed = ((Date.now() - started) / 1000).toFixed(2);
  console.log(`run-node-suite: ${results.length - failures.length}/${results.length} passed in ${elapsed}s (jobs=${maxJobs})`);
  if (failures.length) {
    console.error(`FAILED (${failures.length}):\n` + failures.map(item => `  - ${item.command}`).join('\n'));
    process.exit(1);
  }
});
