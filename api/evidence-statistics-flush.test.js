'use strict';
const assert = require('assert');
const fs = require('fs');
const os = require('os');
const path = require('path');
const {EvidenceStatistics, StatisticsFlushScheduler, nextPhase} = require('./evidence-statistics');

let clock = 1000, serial = 0, timers = new Map();
const scheduler = new StatisticsFlushScheduler({now: () => clock,
  setTimeoutFn: (fn, delay) => { const id = ++serial; timers.set(id, {fn, at: clock + delay}); return id; },
  clearTimeoutFn: id => timers.delete(id)});
const advance = () => { const [id, item] = [...timers].sort((a, b) => a[1].at - b[1].at)[0];
  timers.delete(id); clock = item.at; item.fn(); };
const calls = [], owners = Array.from({length: 4}, () => ({}));
for (const owner of owners) {
  scheduler.request(owner, () => { calls.push(clock); clock += 20; });
  scheduler.request(owner, () => assert.fail('duplicate queued request'));
}
while (timers.size) advance();
assert.deepEqual(calls, [1000, 1270, 1540, 1810], 'collisions flush in distinct turns with post-write spacing');
scheduler.request(owners[0], () => assert.fail('cancelled write')); scheduler.cancel(owners[0]);
assert.equal(timers.size, 0);
assert.equal(nextPhase(30123, 123), 60123);
assert.equal(nextPhase(91789, 123), 120123, 'late writes do not drift the anchored phase');

const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'statistics-flush-'));
try {
  const filename = path.join(directory, 'ledger.json');
  const config = {}, source = {async get() { return {}; }};
  const live = new EvidenceStatistics(config, source, {filename, now: () => clock, flushScheduler: scheduler});
  live.state.future = {preserved: true};
  live.state.associationDiagnostics = {detection: {}, tracker: {}};
  live.persist();
  assert.equal(fs.readFileSync(filename, 'utf8'), `${JSON.stringify(live.state)}\n`,
    'existing legacy JSON bytes and schema stay unchanged');
  const recovered = new EvidenceStatistics(config, source, {filename, now: () => clock, flushScheduler: scheduler});
  assert.equal(JSON.stringify(recovered.state), JSON.stringify(live.state), 'restart state equivalence');
  assert.deepEqual(recovered.status(), live.status(), 'public status equivalence');
  recovered.close();
  const before = fs.readFileSync(filename, 'utf8');
  live.fs = {...fs, renameSync() { throw new Error('atomic rename rejected'); }};
  live.persist();
  assert.equal(fs.readFileSync(filename, 'utf8'), before, 'failed rename preserves prior durable ledger');
  assert.match(live.state.error, /rename rejected/); live.fs = fs;
  live.state.future = {latest: 3};
  scheduler.request(live, () => assert.fail('shutdown must cancel queued callback'));
  live.close();
  assert.equal(timers.size, 0);
  assert.equal(JSON.parse(fs.readFileSync(filename, 'utf8')).future.latest, 3,
    'close synchronously persists latest state');
  const yielding = new EvidenceStatistics(config, source, {filename: path.join(directory, 'yield.json'),
    now: () => clock, flushScheduler: scheduler});
  const syntheticState = {
    schema: yielding.state.schema,
    passes: [{id: 'p-0'}],
    eligibilityEvents: Array.from({length: 20}, (_, i) => ({id: `ev-${i}`, truth_samples: [{t: i}]})),
    active: Object.fromEntries(Array.from({length: 10}, (_, i) => [`HEX${i}`, {hex: `HEX${i}`, frames: i + 1}])),
    trackPopulation: {siteKey: 'k', tracks: Object.fromEntries(Array.from({length: 40}, (_, i) => [`T${i}`, {id: `T${i}`}]))}
  };
  const expectedSnapshot = `${JSON.stringify(syntheticState)}\n`;
  (async () => {
    try {
      const pending = yielding.stringifyStateYielding(syntheticState);
      // Mutate cross-linked containers mid-yield: move active -> passes, prune events, delete track.
      const moved = syntheticState.active.HEX9;
      delete syntheticState.active.HEX9;
      syntheticState.passes.push(moved);
      syntheticState.eligibilityEvents.splice(0, 5);
      delete syntheticState.trackPopulation.tracks.T39;
      const serialized = await pending;
      assert.equal(serialized, expectedSnapshot,
        'yielding serializer must preserve atomic top-level snapshot across concurrent mutations');
      yielding.close();
      fs.rmSync(directory, {recursive: true, force: true});
      console.log('PASS phase-anchored shared statistics flush, legacy bytes/restart, atomic failure, yielding serializer and synchronous shutdown');
    } catch (err) {
      yielding.close();
      fs.rmSync(directory, {recursive: true, force: true});
      process.exitCode = 1;
      console.error(err);
    }
  })();
} catch (err) { fs.rmSync(directory, {recursive: true, force: true}); throw err; }
