'use strict';

const assert = require('assert/strict');
const fs = require('fs');
const os = require('os');
const path = require('path');
const {PassThrough} = require('stream');
const {descriptor, streamPackage, extractPackage, MAGIC} = require('./recording-package');
const {RecordingTimeline} = require('./recording-timeline');
const {RecordingLibrary} = require('./recording-library');

async function main() {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-package-'));
  const source = path.join(root, 'source'); const destination = path.join(root, 'destination');
  fs.mkdirSync(source); fs.mkdirSync(destination);
  const recording = path.join(source, 'TEST123.mchq');
  fs.writeFileSync(recording, Buffer.from([0, 1, 2, 3, 4, 5]));
  fs.writeFileSync(`${recording}.json`, JSON.stringify({channels: 5, sampleRate: 2400000}));
  const replayProfile = {schema: 'vectorwarp-replay-profile-v2', configuration_complete: true,
    multi_illuminator: {enabled: true, illuminators: [
      {id: 'fm-a', frequency_hz: 90100000, output_sample_rate_hz: 300000,
        transmitter: {latitude: 40.1, longitude: -79.9}}],
    timeline_semantics: 'per-illuminator-truth-derived-products-v3',
    map_storage: 'regenerated-from-full-passband-iq'}};
  fs.writeFileSync(`${recording}.replay.json`, JSON.stringify(replayProfile));
  const laneTimeline = {schema: 'vectorwarp-recording-timeline-v2', frames: [{timestamp_ms: 1000,
    illuminator: 'fm-a', truth: {aircraft: {abc:{hex:'abc'}},
      delay_doppler: {abc:{delay:1,doppler:2}}},
    products: {map:{timestamp:1000},detections:{timestamp:1000},tracks:{timestamp:1000}}}]};
  fs.writeFileSync(`${recording}.timeline.json`, JSON.stringify(laneTimeline));
  const value = await descriptor(recording);
  assert.deepEqual(value.entries.map(entry => entry.name),
    ['TEST123.mchq', 'TEST123.mchq.timeline.json', 'TEST123.mchq.replay.json', 'TEST123.mchq.json']);
  assert.equal(value.downloadName, 'TEST123.mchq.vwr');
  const output = path.join(root, 'shared.vwr');
  const writable = fs.createWriteStream(output);
  await streamPackage(value, writable);
  await new Promise(resolve => writable.once('close', resolve));
  assert.equal(fs.statSync(output).size, value.size, 'descriptor provides the exact streaming content length');
  const imported = await extractPackage(output, destination);
  assert.equal(imported.filename, 'TEST123.mchq');
  assert.deepEqual(imported.files,
    ['TEST123.mchq', 'TEST123.mchq.timeline.json', 'TEST123.mchq.replay.json', 'TEST123.mchq.json']);
  assert.deepEqual(fs.readFileSync(path.join(destination, imported.filename)), fs.readFileSync(recording));
  assert.deepEqual(JSON.parse(fs.readFileSync(path.join(destination, `${imported.filename}.replay.json`))),
    replayProfile, 'portable package preserves the complete multi-illuminator replay profile');
  assert.deepEqual(JSON.parse(fs.readFileSync(path.join(destination, `${imported.filename}.timeline.json`))),
    laneTimeline, 'portable package preserves per-lane truth and product timelines');
  fs.writeFileSync(path.join(destination, 'TEST123-1.mchq.json'), 'orphan must not be overwritten');
  const duplicate = await extractPackage(output, destination);
  assert.equal(duplicate.filename, 'TEST123-2.mchq',
    'imports never overwrite an existing recording or orphaned sidecar');
  assert.equal(fs.readFileSync(path.join(destination, 'TEST123-1.mchq.json'), 'utf8'),
    'orphan must not be overwritten');

  const bad = path.join(root, 'bad.vwr');
  const header = Buffer.from(JSON.stringify({name: '../escape.mchq', size: 1}));
  const prefix = Buffer.alloc(4); prefix.writeUInt32BE(header.length);
  fs.writeFileSync(bad, Buffer.concat([MAGIC, prefix, header, Buffer.from([1]), Buffer.alloc(4)]));
  await assert.rejects(extractPackage(bad, destination), /unsafe/);
  assert.equal(fs.existsSync(path.join(root, 'escape.mchq')), false);

  const truncated = path.join(root, 'truncated.vwr');
  fs.writeFileSync(truncated, fs.readFileSync(output).subarray(0, value.size - 3));
  await assert.rejects(extractPackage(truncated, destination), /truncated|trailing/);

  // Round-trip a clip produced by RecordingTimeline (standalone primary) with .radar-summary.json
  const primarySrc = path.join(source, 'PRIMARY1.mchq');
  fs.writeFileSync(primarySrc, Buffer.from([10, 11, 12, 13]));
  fs.writeFileSync(`${primarySrc}.json`, JSON.stringify({channels: 5, sampleRate: 2400000, receiver: 'Kraken'}));
  const tl = new RecordingTimeline();
  const lineage = {available: true, captureEpochExact: '3', firstInputSampleExact: '0', endInputSampleExact: '1200000'};
  tl.acceptPrimaryProduct('map', {
    timestamp: 5000, nRows: 64, nCols: 64, noisePower: -44, maxPower: 22,
    delay: [0, 10, 20], doppler: [-40, 0, 40], data: [[99, 99]], input_lineage: lineage
  }, {receiver: 'Kraken', now: 5000});
  tl.acceptPrimaryProduct('detection', {
    timestamp: 5000, delay: [10.0], doppler: [18.5], snr: [19.2], input_lineage: lineage
  }, {receiver: 'Kraken', now: 5000});
  tl.acceptPrimaryProduct('tracker', {
    timestamp: 5000, n: 1, nActive: 1,
    data: [{id: 'TRK-1', state: 'active', measured: true, source: 'detector',
      delay: 10.0, doppler: 18.5, acceleration: 0.1, n: 3, snr: 19.2,
      associated_delay: [9.8, 9.9, 10.0]}],
    input_lineage: lineage
  }, {receiver: 'Kraken', now: 5000});
  await tl.write(primarySrc, 4500, 5500, {receiver: 'Kraken', sample_rate_hz: 2400000});
  const primaryDesc = await descriptor(primarySrc);
  assert.ok(primaryDesc.entries.some(e => e.name === 'PRIMARY1.mchq.radar-summary.json'),
    'package descriptor includes .radar-summary.json when present');
  const primaryVwr = path.join(root, 'primary.vwr');
  const primaryStream = fs.createWriteStream(primaryVwr);
  await streamPackage(primaryDesc, primaryStream);
  await new Promise(resolve => primaryStream.once('close', resolve));
  const primaryImportDest = path.join(root, 'primary-import');
  const importedPrimary = await extractPackage(primaryVwr, primaryImportDest);
  assert.ok(importedPrimary.files.includes('PRIMARY1.mchq.radar-summary.json'));
  const importedSummary = JSON.parse(fs.readFileSync(
    path.join(primaryImportDest, `${importedPrimary.filename}.radar-summary.json`), 'utf8'));
  const originalSummary = JSON.parse(fs.readFileSync(`${primarySrc}.radar-summary.json`, 'utf8'));
  assert.deepEqual(importedSummary, originalSummary, '.vwr round-trip preserves exact radar_summary');
  assert.equal(importedSummary.measured_moving_tracks, 1);
  assert.equal(importedSummary.matched_detections, 1);
  const importedTimelineText = fs.readFileSync(
    path.join(primaryImportDest, `${importedPrimary.filename}.timeline.json`), 'utf8');
  assert.equal(importedTimelineText.includes('associated_delay'), false);
  assert.equal(JSON.parse(importedTimelineText).frames[0].products.map, null);

  // Older .vwr import without .radar-summary.json and without radar products imports cleanly as unavailable
  const legacySrc = path.join(source, 'LEGACY1.mchq');
  fs.writeFileSync(legacySrc, Buffer.from([1, 2, 3, 4]));
  fs.writeFileSync(`${legacySrc}.json`, JSON.stringify({channels: 5, sampleRate: 2400000, receiver: 'Kraken'}));
  fs.writeFileSync(`${legacySrc}.timeline.json`, JSON.stringify({
    schema: 'vectorwarp-recording-timeline-v1', start_ms: 1000,
    frames: [{timestamp_ms: 1000, aircraft: {a: {hex: 'AAA'}}, delay_doppler: {}}]
  }));
  const legacyDesc = await descriptor(legacySrc);
  assert.equal(legacyDesc.entries.some(e => e.name.endsWith('.radar-summary.json')), false);
  const legacyVwr = path.join(root, 'legacy.vwr');
  const legacyStream = fs.createWriteStream(legacyVwr);
  await streamPackage(legacyDesc, legacyStream);
  await new Promise(resolve => legacyStream.once('close', resolve));
  const legacyImportDest = path.join(root, 'legacy-import');
  const importedLegacy = await extractPackage(legacyVwr, legacyImportDest);
  assert.equal(importedLegacy.filename, 'LEGACY1.mchq');
  const legacyLib = new RecordingLibrary(() => ({save: {path: legacyImportDest}}));
  const legacyList = await legacyLib.list();
  assert.equal(legacyList.recordings.length, 1);
  assert.equal(legacyList.recordings[0].radar_summary.status, 'unavailable');
  assert.equal(legacyList.recordings[0].radar_summary.reason, 'no_saved_radar_products');
  assert.equal(legacyList.recordings[0].radar_summary.measured_moving_tracks, null);

  // Unreadable recording files must fail descriptor() with 403 BEFORE streaming HTTP 200 OK
  if (!process.getuid || process.getuid() !== 0) {
    const locked = path.join(source, 'LOCKED.blah2iq');
    fs.writeFileSync(locked, Buffer.from([1, 2, 3, 4]));
    fs.chmodSync(locked, 0o000);
    try {
      await assert.rejects(() => descriptor(locked), error => error.status === 403);
    } finally {
      fs.chmodSync(locked, 0o600);
    }
  }

  fs.rmSync(root, {recursive: true, force: true});
  console.log('Recording package streaming, complete replay import and traversal rejection passed.');
}

main().catch(error => { console.error(error); process.exitCode = 1; });
