'use strict';
const assert = require('assert');
const fs = require('fs');
const os = require('os');
const path = require('path');
const {RecordingLibrary, encodeId, decodeId} = require('./recording-library');
const {RecordingTimeline} = require('./recording-timeline');

const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-recordings-'));
const now = Date.UTC(2026, 9, 28, 12);
const config = {save: {path: directory, retention: {automatic_cleanup: true,
  low_space_policy: 'stop_recording',
  maximum_age_days: 1, maximum_total_gb: 0, minimum_free_gb: 0}}};
const automatic = path.join(directory, 'aircraft.mchq');
fs.writeFileSync(automatic, Buffer.alloc(256));
fs.writeFileSync(`${automatic}.json`, JSON.stringify({schema: 'vectorwarp-kraken-iq-clip-v1',
  createdAt: now - 2 * 86400000, channels: 5, sampleRate: 2000000,
  frequency: 509000000, samplesPerChannel: 8000000, receiver: 'Kraken',
  eventIds: ['eligibility:one']}));
fs.writeFileSync(`${automatic}.admission.json`, JSON.stringify({state: 'admitted', captures: {
  one: {pass_id: 'pass-one', icao: 'a1b2c3', truth_samples: [{slant_range_km: 12.5,
    elevation_deg: 4.2, bearing_deg_true: 90}]}}, events: [
      {pass_id: 'pass-one', icao: 'a1b2c3', flight: 'TEST123'}]}));
const old = new Date(now - 2 * 86400000);
for (const filename of [automatic, `${automatic}.json`, `${automatic}.admission.json`])
  fs.utimesSync(filename, old, old);
const manual = path.join(directory, 'manual.blah2iq');
fs.writeFileSync(manual, Buffer.alloc(128));
fs.writeFileSync(`${manual}.json`, JSON.stringify({schema: 'vectorwarp-recording-provenance-v2',
  complete: true, createdAt: now - 1000, channels: 2, sampleRate: 1000000,
  frequency: 100000000, samples: 2000000, receiver: 'Usrp'}));
fs.writeFileSync(`${manual}.replay.json`, JSON.stringify({schema: 'vectorwarp-replay-profile-v2'}));

const library = new RecordingLibrary(() => config, {now: () => now});
async function main() {
const projectedStorage = library.canRecord({writeBytesPerSecond: 1024, safetySeconds: 15});
assert.equal(projectedStorage.projected_write_bytes, 15360);
assert.equal(projectedStorage.estimated_write_bytes_per_second, 1024);
assert.ok(projectedStorage.required_free_bytes >= 15360);
const originalStatfs = fs.statfsSync;
try {
  fs.statfsSync = () => { throw new Error('filesystem observation unavailable'); };
  const unavailable = library.canRecord({writeBytesPerSecond: 1024, safetySeconds: 15});
  assert.equal(unavailable.allowed, false, 'unknown free space cannot satisfy the recording reserve');
  assert.equal(unavailable.reason, 'storage-unavailable');
  assert.equal(unavailable.free_bytes, null);
} finally {
  fs.statfsSync = originalStatfs;
}
const backgroundLibrary = new RecordingLibrary(() => config, {now: () => now});
const indexing = await backgroundLibrary.list({limit: 1, waitForIndex: false});
assert.equal(indexing.indexing, true);
assert.equal(indexing.total, 0, 'cold browser request returns without waiting for the archive scan');
await backgroundLibrary.scanPromise;
const indexed = await backgroundLibrary.list({limit: 1, waitForIndex: false});
assert.equal(indexed.indexing, false);
assert.equal(indexed.total, 2);
const nonBlockingLibrary = new RecordingLibrary(() => config, {now: () => now});
await nonBlockingLibrary.scan();
let releaseMetadata;
nonBlockingLibrary.metadata = () => new Promise(resolve => { releaseMetadata = resolve; });
const nonBlockingSearch = await Promise.race([
  nonBlockingLibrary.list({search: 'not-present', waitForIndex: false}),
  new Promise((_, reject) => setTimeout(() => reject(new Error('search blocked on metadata index')), 100))
]);
assert.equal(nonBlockingSearch.total, 0);
assert.equal(nonBlockingSearch.metadata_indexing, true);
assert.equal(nonBlockingSearch.search_incomplete, true);
releaseMetadata?.({});
const listed = await library.list({passes: [{pass_id: 'pass-one', hex: 'a1b2c3', flight: 'TEST123'}]});
assert.equal(listed.total, 2);
assert.equal(listed.recordings[0].kind, 'manual');
assert.equal(listed.recordings[1].aircraft[0].flight, 'TEST123');
assert.match(listed.recordings[1].title, /TEST123/);
assert.equal(listed.recordings[1].duration_seconds, 4);
const durable = await library.list();
assert.equal(durable.recordings[1].aircraft[0].flight, 'TEST123',
  'automatic clip labels survive after the live pass ages out');
assert.equal((await library.list({search: 'a1b2c3',
  passes: [{pass_id: 'pass-one', hex: 'a1b2c3', flight: 'TEST123'}]})).total, 1);
assert.equal(decodeId(encodeId('aircraft.mchq')), 'aircraft.mchq');
assert.equal(decodeId(encodeId('../escape.mchq')), null);
assert.equal(library.resolve(encodeId('manual.blah2iq')), manual);
assert.equal((await library.list({kind: 'automatic'})).total, 1);
assert.equal((await library.list({receiver: 'Usrp'})).total, 1);
assert.equal((await library.list({frequency: 509000000})).total, 1);
assert.equal((await library.list({sort: 'oldest'})).recordings[0].filename, 'aircraft.mchq');
const folder = await library.createDirectory('site-a/session-one');
assert.equal(folder.path, `${path.join(directory, 'site-a', 'session-one')}/`);
assert.ok((await library.directories()).directories.some(item => item.path === folder.path));
assert.equal((await library.remove(encodeId('missing.blah2iq'))).reason, 'not-found');
assert.equal((await library.remove(encodeId('manual.blah2iq'), {activeFile: manual})).reason, 'active');

let cleaned = await library.cleanup({activeFile: automatic});
assert.equal(cleaned.deleted.length, 0, 'active recordings are never deleted');
cleaned = await library.cleanup();
assert.deepEqual(cleaned.deleted.map(item => item.filename), ['aircraft.mchq']);
assert.equal(fs.existsSync(automatic), false);
assert.equal(fs.existsSync(`${automatic}.json`), false);
assert.equal(fs.existsSync(manual), true);
assert.equal((await library.remove(encodeId('manual.blah2iq'))).removed, true);
assert.equal(fs.existsSync(manual), false);
assert.equal(fs.existsSync(`${manual}.replay.json`), false);
fs.rmSync(directory, {recursive: true, force: true});

const policyDirectory = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-recording-policy-'));
const policyConfig = {save: {path: policyDirectory, retention: {automatic_cleanup: false,
  low_space_policy: 'stop_recording', maximum_age_days: 0,
  maximum_total_gb: 0, minimum_free_gb: 10000}}};
const policyClip = path.join(policyDirectory, 'old-aircraft.mchq');
const policyBlahClip = path.join(policyDirectory, 'aircraft-1794000000000-1.blah2iq');
const policyManual = path.join(policyDirectory, 'old-manual.blah2iq');
fs.writeFileSync(policyClip, Buffer.alloc(32));
fs.writeFileSync(policyBlahClip, Buffer.alloc(32));
fs.writeFileSync(`${policyClip}.json`, JSON.stringify({createdAt: now - 86400000,
  complete: true, eventIds: ['aircraft:test']}));
fs.writeFileSync(policyManual, Buffer.alloc(32));
fs.writeFileSync(`${policyManual}.json`, JSON.stringify({createdAt: now - 86400000, complete: true}));
for (const filename of [policyClip, `${policyClip}.json`, policyBlahClip, policyManual, `${policyManual}.json`])
  fs.utimesSync(filename, old, old);
const policyLibrary = new RecordingLibrary(() => policyConfig, {now: () => now});
assert.equal((await policyLibrary.cleanup()).deleted.length, 0,
  'stop-recording policy never deletes clips');
policyConfig.save.retention.low_space_policy = 'delete_oldest';
const policyCleanup = await policyLibrary.cleanup();
assert.deepEqual(policyCleanup.deleted.map(item => item.filename).sort(),
  ['aircraft-1794000000000-1.blah2iq', 'old-aircraft.mchq']);
assert.equal(fs.existsSync(policyManual), true, 'low-space cleanup preserves manual recordings');
fs.rmSync(policyDirectory, {recursive: true, force: true});

// Radar summary indexing, on-demand derivation, sidecar deletion, and all 5 radar sort keys
const sortDir = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-radar-sort-'));
try {
  const makeFile = (name, mtimeOffsetMs, meta) => {
    const file = path.join(sortDir, name);
    fs.writeFileSync(file, Buffer.alloc(64));
    fs.writeFileSync(`${file}.json`, JSON.stringify({createdAt: now + mtimeOffsetMs, channels: 5,
      sampleRate: 2400000, receiver: 'Kraken', ...meta}));
    const t = new Date(now + mtimeOffsetMs);
    fs.utimesSync(file, t, t);
    return file;
  };
  // Clip A: strongest_tracks (2 moving tracks) & best continuity (score 1.0), moderate clutter (14 dB)
  const clipA = makeFile('clip-a.mchq', -5000, {eventIds: ['a']});
  const tlA = new RecordingTimeline();
  for (let i = 0; i < 4; ++i) {
    const ts = 10000 + i * 500;
    const lin = {available: true, captureEpochExact: '1', firstInputSampleExact: String(i * 1000), endInputSampleExact: String((i + 1) * 1000)};
    tlA.acceptPrimaryProduct('map', {timestamp: ts, noisePower: -45, maxPower: 14, input_lineage: lin}, {receiver: 'Kraken', now: ts});
    tlA.acceptPrimaryProduct('detection', {timestamp: ts, delay: [10, 20], doppler: [15, -20], snr: [14, 14], input_lineage: lin}, {receiver: 'Kraken', now: ts});
    tlA.acceptPrimaryProduct('tracker', {
      timestamp: ts, n: 2,
      data: [
        {id: 'A1', state: 'active', measured: true, source: 'detector', delay: 10 + i * 0.1, doppler: 15, snr: 14},
        {id: 'A2', state: 'active', measured: true, source: 'detector', delay: 20 - i * 0.1, doppler: -20, snr: 14}
      ],
      input_lineage: lin
    }, {receiver: 'Kraken', now: ts});
  }
  await tlA.write(clipA, 9500, 12500, {receiver: 'Kraken'});
  assert.equal(fs.existsSync(`${clipA}.radar-summary.json`), true);

  // Clip B: most measured_points (12) & strongest clutter_separation (28 dB), NO .radar-summary.json (derived from .timeline.json!)
  const clipB = makeFile('clip-b.mchq', -4000, {eventIds: ['b']});
  const tlB = new RecordingTimeline();
  for (let i = 0; i < 6; ++i) {
    const ts = 20000 + i * 500;
    const measured = i !== 2; // break continuity run so Clip A wins continuity
    const lin = {available: true, captureEpochExact: '1', firstInputSampleExact: String(i * 1000), endInputSampleExact: String((i + 1) * 1000)};
    tlB.addIlluminator({
      timestamp_ms: ts, illuminator: 'fm-a', receiver: 'RspDuo', input_lineage: lin,
      map: {timestamp: ts, noisePower: -50, maxPower: 28},
      detections: {timestamp: ts, delay: [15], doppler: [30], snr: [28]},
      tracks: {
        timestamp: ts, n: 2,
        data: measured ? [
          {id: 'B1', state: 'active', measured: true, source: 'detector', delay: 15 + i * 0.1, doppler: 30, snr: 28},
          {id: 'B-stat', state: 'active', measured: true, source: 'detector', delay: 2, doppler: 0.1, snr: 10},
          {id: 'B-stat2', state: 'active', measured: true, source: 'detector', delay: 3, doppler: 0.2, snr: 10}
        ] : [
          {id: 'B1', state: 'coasting', measured: false, source: 'prediction', delay: 15.2, doppler: 30}
        ]
      }
    }, ts);
  }
  await tlB.write(clipB, 19500, 23500, {receiver: 'RspDuo'});
  fs.unlinkSync(`${clipB}.radar-summary.json`); // force on-demand derivation from .timeline.json!

  // Clip C: most matched_detections (20), manual .timeline.jsonl.gz derived on-demand, low continuity (1/3), unmeasurable clutter
  const clipC = makeFile('clip-c.blah2iq', -3000, {});
  const tlC = new RecordingTimeline();
  tlC.start(clipC, 30000, {receiver: 'Kraken'});
  for (let i = 0; i < 3; ++i) {
    const ts = 30500 + i * 500;
    tlC.acceptPrimaryProduct('map', {timestamp: ts, nRows: 10, nCols: 10}, {receiver: 'Kraken', now: ts});
    tlC.acceptPrimaryProduct('detection', {
      timestamp: ts,
      delay: Array.from({length: i === 0 ? 10 : 5}, (_, j) => j + 1),
      doppler: Array.from({length: i === 0 ? 10 : 5}, () => 0.0),
      snr: Array.from({length: i === 0 ? 10 : 5}, () => 11.0)
    }, {receiver: 'Kraken', now: ts});
    tlC.acceptPrimaryProduct('tracker', {
      timestamp: ts, n: i === 0 ? 1 : 0,
      data: i === 0 ? [{id: 'C1', state: 'active', measured: true, source: 'detector', delay: 5, doppler: 0.1}] : []
    }, {receiver: 'Kraken', now: ts});
  }
  await tlC.stop(clipC, 32000);
  fs.unlinkSync(`${clipC}.radar-summary.json`); // force on-demand derivation from .timeline.jsonl.gz!

  // Clip D: legacy ADS-B-only v1 timeline (unavailable)
  const clipD = makeFile('clip-d.mchq', -2000, {eventIds: ['d']});
  fs.writeFileSync(`${clipD}.timeline.json`, JSON.stringify({
    schema: 'vectorwarp-recording-timeline-v1', start_ms: 1000,
    frames: [{timestamp_ms: 1000, aircraft: {x: {hex: 'X'}}, delay_doppler: {}}]
  }));

  // Clip E: newest timestamp of all, NO timeline at all (unavailable — MUST still sort AFTER A, B, C!)
  makeFile('clip-e.mchq', -100, {eventIds: ['e']});

  const sortLib = new RecordingLibrary(() => ({save: {path: sortDir}}), {now: () => now});
  const names = async sort => (await sortLib.list({sort})).recordings.map(r => r.filename);

  const byTracks = await names('strongest_tracks');
  assert.deepEqual(byTracks.slice(0, 3), ['clip-a.mchq', 'clip-b.mchq', 'clip-c.blah2iq']);
  assert.deepEqual(byTracks.slice(3), ['clip-e.mchq', 'clip-d.mchq'],
    'unavailable clips always appear after clips with saved radar evidence');

  const byPoints = await names('measured_points');
  assert.deepEqual(byPoints.slice(0, 3), ['clip-b.mchq', 'clip-a.mchq', 'clip-c.blah2iq']);
  assert.deepEqual(byPoints.slice(3), ['clip-e.mchq', 'clip-d.mchq']);

  const byDetections = await names('matched_detections');
  assert.deepEqual(byDetections.slice(0, 3), ['clip-c.blah2iq', 'clip-a.mchq', 'clip-b.mchq']);
  assert.deepEqual(byDetections.slice(3), ['clip-e.mchq', 'clip-d.mchq']);

  const byContinuity = await names('continuity');
  assert.deepEqual(byContinuity.slice(0, 3), ['clip-a.mchq', 'clip-b.mchq', 'clip-c.blah2iq']);
  assert.deepEqual(byContinuity.slice(3), ['clip-e.mchq', 'clip-d.mchq']);

  const byClutter = await names('clutter_separation');
  assert.deepEqual(byClutter.slice(0, 3), ['clip-b.mchq', 'clip-a.mchq', 'clip-c.blah2iq']);
  assert.deepEqual(byClutter.slice(3), ['clip-e.mchq', 'clip-d.mchq']);

  // Verify remove() deletes .radar-summary.json too
  assert.equal((await sortLib.remove(encodeId('clip-a.mchq'))).removed, true);
  assert.equal(fs.existsSync(`${clipA}.radar-summary.json`), false);

  // P1 #2 regression: early metadata() poll before sidecars exist must NOT permanently cache 'unavailable'
  const lateClip = makeFile('late-finalized.mchq', -50, {eventIds: ['late']});
  const initialMtime = fs.statSync(lateClip).mtimeMs;
  const lateLib = new RecordingLibrary(() => ({save: {path: sortDir}}), {now: () => now});
  const scannedLate = (await lateLib.scan()).find(item => item.filename === 'late-finalized.mchq');
  const beforeFinal = await lateLib.metadata(scannedLate);
  assert.equal(beforeFinal.radar_summary.status, 'unavailable', 'before finalization sidecars exist, status is unavailable');
  // Now write .radar-summary.json WITHOUT touching the IQ file's mtime!
  const lateTl = new RecordingTimeline();
  const lateLin = {available: true, captureEpochExact: '1', firstInputSampleExact: '0', endInputSampleExact: '1000'};
  lateTl.acceptPrimaryProduct('map', {timestamp: 90000, noisePower: -45, maxPower: 22, input_lineage: lateLin}, {receiver: 'Kraken', now: 90000});
  lateTl.acceptPrimaryProduct('detection', {timestamp: 90000, delay: [10], doppler: [25], snr: [19], input_lineage: lateLin}, {receiver: 'Kraken', now: 90000});
  lateTl.acceptPrimaryProduct('tracker', {timestamp: 90000, n: 1, data: [{id: 'LT1', state: 'active', measured: true, source: 'detector', delay: 10, doppler: 25, snr: 19}], input_lineage: lateLin}, {receiver: 'Kraken', now: 90000});
  await lateTl.write(lateClip, 89500, 90500, {receiver: 'Kraken'});
  assert.equal(fs.statSync(lateClip).mtimeMs, initialMtime, 'IQ file mtime is unchanged');
  const afterFinal = await lateLib.metadata(scannedLate);
  assert.equal(afterFinal.radar_summary.status, 'available',
    'metadata() refreshes immediately when sidecars appear even with unchanged IQ mtime');
  assert.equal(afterFinal.radar_summary.measured_moving_tracks, 1);

  // P2 #3 regression: corrupt/unreadable .timeline.json must NOT fall through to a different .timeline.jsonl.gz
  const mismatchedClip = makeFile('mismatch.mchq', -40, {eventIds: ['m']});
  fs.writeFileSync(`${mismatchedClip}.timeline.json`, '{corrupt-json');
  const gzTl = new RecordingTimeline();
  gzTl.start(mismatchedClip, 95000, {receiver: 'Kraken'});
  gzTl.acceptPrimaryProduct('map', {timestamp: 95500, noisePower: -45, maxPower: 20}, {receiver: 'Kraken', now: 95500});
  gzTl.acceptPrimaryProduct('detection', {timestamp: 95500, delay: [10], doppler: [25], snr: [19]}, {receiver: 'Kraken', now: 95500});
  gzTl.acceptPrimaryProduct('tracker', {timestamp: 95500, n: 1, data: [{id: 'M1', state: 'active', measured: true, source: 'detector', delay: 10, doppler: 25}]}, {receiver: 'Kraken', now: 95500});
  await gzTl.stop(mismatchedClip, 96000);
  fs.unlinkSync(`${mismatchedClip}.radar-summary.json`);
  lateLib.invalidate(mismatchedClip);
  const mismatchItem = (await lateLib.scan()).find(item => item.filename === 'mismatch.mchq');
  const mismatchMeta = await lateLib.metadata(mismatchItem);
  assert.equal(mismatchMeta.radar_summary.status, 'unavailable',
    'when .timeline.json exists and fails to load, deriveRadarSummary does not fall through to .timeline.jsonl.gz');
} finally {
  fs.rmSync(sortDir, {recursive: true, force: true});
}

console.log('Recording library metadata, search, safe paths, radar summary sorting and retention passed.');
}
main().catch(error => { console.error(error); process.exitCode = 1; });
