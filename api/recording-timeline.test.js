'use strict';
const assert = require('assert/strict');
const fs = require('fs');
const os = require('os');
const path = require('path');
const zlib = require('zlib');
const {RecordingTimeline, eventTruthAt, summarizeTimeline} = require('./recording-timeline');

function makeNativeCpi({ts, epoch = '7', firstSample, endSample, delayKm = 12.5, dopplerHz = 24.0,
    snrDb = 16.5, noisePower = -46.0, maxPower = 21.0, trackId = 'T1', measured = true,
    acceleration = 0.1, extraTracks = []}) {
  const input_lineage = {
    available: true,
    sampleInterval: 'half-open',
    captureEpochExact: String(epoch),
    firstInputSampleExact: String(firstSample),
    endInputSampleExact: String(endSample)
  };
  const map = {
    timestamp: ts,
    nRows: 181,
    nCols: 111,
    noisePower,
    maxPower,
    delay: [0, 10, 20, 30],
    doppler: [-60, 0, 60],
    data: [[1, 2, 3], [4, 5, 6]],
    eventTime: ts,
    input_lineage
  };
  const detections = {
    timestamp: ts,
    delay: [delayKm],
    doppler: [dopplerHz],
    snr: [snrDb],
    evidence_identity: {epoch_exact: String(epoch), sequence_exact: String(ts)},
    evidence: [{bank: 1, cpis: 2}],
    input_lineage
  };
  const primaryTrack = {
    id: trackId,
    state: measured ? 'active' : 'coasting',
    measured,
    source: measured ? 'detector' : 'prediction',
    delay: delayKm,
    doppler: dopplerHz,
    acceleration,
    n: 4,
    snr: snrDb,
    measurement_evidence: measured ? {bank: 1, cpis: 2} : null,
    associated_delay: Array.from({length: 64}, (_, i) => delayKm - i * 0.1),
    associated_doppler: Array.from({length: 64}, () => dopplerHz),
    associated_state: Array.from({length: 64}, () => 'active'),
    associated_measured: Array.from({length: 64}, () => true)
  };
  const tracks = {
    timestamp: ts,
    n: 1 + extraTracks.length,
    nTentative: 2,
    nAssociated: measured ? 1 : 0,
    nActive: measured ? 1 : 0,
    nCoasting: measured ? 0 : 1,
    trackerDiagnostics: {updates: 1, gated: 1},
    data: [primaryTrack, ...extraTracks],
    input_lineage
  };
  return {map, detections, tracks, input_lineage};
}

(async () => {
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'vw-timeline-'));
  try {
    // 1. Existing event-time truth & settlement behavior
    const truthCalls = [];
    const source = {
      getAt(kind, timestamp) { truthCalls.push(['event', kind, timestamp]); return {kind}; },
      get(kind) { truthCalls.push(['current', kind]); return {kind}; }
    };
    assert.deepEqual(await eventTruthAt(source, 'aircraft', 750), {kind: 'aircraft'});
    assert.deepEqual(truthCalls, [['event', 'aircraft', 750]],
      'automatic timeline truth uses delayed event-time association, never immediate presentation truth');

    let releaseTruth;
    const delayedTruth = new Promise(resolve => { releaseTruth = resolve; });
    const tracked = new RecordingTimeline();
    tracked.track(800, delayedTruth.then(() => tracked.add({timestamp_ms: 800, aircraft: {late: true}}, 800)));
    const settled = tracked.settle(700, 900);
    releaseTruth();
    await settled;
    assert.equal(tracked.frames[0].aircraft.late, true,
      'packaging waits for delayed event-time truth inside the clip window');

    // 2. Legacy ADS-B-only timeline -> radar_summary must be unavailable with null metrics
    const legacyFile = path.join(directory, 'clip.mchq');
    const timeline = new RecordingTimeline();
    fs.writeFileSync(legacyFile, 'x');
    timeline.add({timestamp_ms: 1000, aircraft: {a: {hex: 'A'}}, delay_doppler: {a: {delay: 1}}}, 1000);
    timeline.add({timestamp_ms: 1500, aircraft: {b: {hex: 'B'}}, delay_doppler: {b: {delay: 2}}}, 1500);
    await timeline.write(legacyFile, 1000, 2000, {sample_rate_hz: 1000});
    assert.equal(timeline.at(legacyFile, 600, 1000, 'aircraft').b.hex, 'B');
    const legacyLoaded = timeline.load(legacyFile);
    assert.equal(legacyLoaded.radar_summary.status, 'unavailable');
    assert.equal(legacyLoaded.radar_summary.reason, 'no_saved_radar_products');
    assert.equal(legacyLoaded.radar_summary.measured_moving_tracks, null);
    assert.equal(legacyLoaded.radar_summary.matched_detections, null);
    assert.equal(legacyLoaded.radar_summary.clutter_separation.available, false);
    assert.equal(legacyLoaded.radar_summary.clutter_separation.score_db, null);
    assert.deepEqual(timeline.loadRadarSummary(legacyFile), legacyLoaded.radar_summary);

    // Legacy v1 ADS-B-only timeline derived via summarizeTimeline
    const legacyV1Summary = summarizeTimeline({
      schema: 'vectorwarp-recording-timeline-v1',
      start_ms: 1000,
      frames: [{timestamp_ms: 1000, aircraft: {a: {hex: 'A'}}, delay_doppler: {a: {delay: 1}}}]
    });
    assert.equal(legacyV1Summary.status, 'unavailable');
    assert.equal(legacyV1Summary.reason, 'no_saved_radar_products');
    assert.equal(legacyV1Summary.measured_tracks_total, null);

    // 3. Multi-illuminator backward compatibility + replay isolation
    timeline.addIlluminator({
      timestamp_ms: 1700, illuminator: 'fm-a',
      aircraft: {c: {hex: 'C'}}, delay_doppler: {c: {delay: 3}},
      map: {timestamp: 1700}, detections: {timestamp: 1700}, tracks: {timestamp: 1700},
      first_input_sample: 10, end_input_sample: 19
    }, 1700);
    await timeline.write(legacyFile, 1000, 2000, {sample_rate_hz: 1000});
    assert.equal(timeline.load(legacyFile).schema, 'vectorwarp-recording-timeline-v2');
    assert.equal(timeline.at(legacyFile, 800, 1000, 'delay_doppler', 'fm-a').c.delay, 3);
    assert.equal(timeline.at(legacyFile, 800, 1000, 'tracks', 'fm-a').timestamp, 1700);
    assert.equal(timeline.at(legacyFile, 800, 1000, 'map', 'fm-a'), null);
    assert.equal(timeline.at(legacyFile, 800, 1000, 'map_summary', 'fm-a').nRows, null);
    assert.equal(timeline.at(legacyFile, 800, 1000, 'aircraft', 'fm-b'), null,
      'replay truth cannot leak across illuminators');

    // 4. Manual recording multi-lane retention + matrix omission
    const manual = path.join(directory, 'manual.blah2iq');
    fs.writeFileSync(manual, 'x');
    timeline.start(manual, 2000, {sample_rate_hz: 1000, receiver: 'RspDuo'});
    timeline.add({timestamp_ms: 2200, aircraft: {c: {hex: 'C'}}, delay_doppler: {}}, 2200);
    timeline.add({timestamp_ms: 2700, aircraft: {d: {hex: 'D'}}, delay_doppler: {}}, 2700);
    for (const illuminator of ['fm-a', 'fm-b', 'fm-c']) {
      timeline.addIlluminator({
        timestamp_ms: 2800, illuminator,
        aircraft: {[illuminator]: {hex: illuminator}},
        map: {illuminator, nRows: 181, nCols: 111, data: ['must-not-be-recorded']}
      }, 2800);
    }
    await timeline.stop(manual, 3000);
    assert.equal(timeline.at(manual, 750, 1000, 'aircraft').d.hex, 'D');
    assert.equal(timeline.load(manual).receiver, 'RspDuo');
    assert.equal(timeline.load(manual).schema, 'vectorwarp-recording-timeline-v2');
    assert.deepEqual(timeline.load(manual).frames.filter(frame => frame.timestamp_ms === 2800)
      .map(frame => frame.illuminator), ['fm-a', 'fm-b', 'fm-c'],
    'manual timeline retains every illuminator product at a shared CPI timestamp');
    assert.equal(timeline.at(manual, 850, 1000, 'aircraft', 'fm-c')['fm-c'].hex, 'fm-c');
    assert.equal(timeline.at(manual, 850, 1000, 'map', 'fm-c'), null);
    assert.equal(timeline.at(manual, 850, 1000, 'map_summary', 'fm-c').nCols, 111);
    assert.equal(zlib.gunzipSync(fs.readFileSync(`${manual}.timeline.jsonl.gz`))
      .includes('must-not-be-recorded'), false);
    assert.ok(timeline.loadRadarSummary(manual), 'manual stop writes .radar-summary.json sidecar');

    // 5. Parity test: standalone primary (out-of-order!) vs multi-illuminator
    const primaryTl = new RecordingTimeline();
    const multiTl = new RecordingTimeline();
    const cpis = [
      makeNativeCpi({
        ts: 10000, firstSample: 0, endSample: 1000, delayKm: 12.5, dopplerHz: 24.0, snrDb: 16.0,
        extraTracks: [
          {id: 'T-stat', state: 'active', measured: true, source: 'detector',
            delay: 5.0, doppler: 0.2, acceleration: 0.0, n: 3, associated_delay: [5.0, 5.0]},
          {id: 'T-pred', state: 'coasting', measured: false, source: 'prediction',
            delay: 20.0, doppler: 35.0, acceleration: 0.0, n: 2, associated_delay: [19.8, 19.9]}
        ]
      }),
      makeNativeCpi({
        ts: 10500, firstSample: 1000, endSample: 2000, delayKm: 12.6, dopplerHz: 25.0, snrDb: 18.0,
        extraTracks: [
          {id: 'T-stat', state: 'active', measured: true, source: 'detector',
            delay: 5.01, doppler: 0.1, acceleration: 0.0, n: 4, associated_delay: [5.0, 5.01]},
          {id: 'T-drift', state: 'active', measured: true, source: 'detector',
            delay: 8.0, doppler: 0.4, acceleration: 0.0, n: 2}
        ]
      }),
      makeNativeCpi({
        ts: 11000, firstSample: 2000, endSample: 3000, delayKm: 12.7, dopplerHz: 26.0, snrDb: 20.0,
        extraTracks: [
          {id: 'T-drift', state: 'active', measured: true, source: 'detector',
            delay: 8.09, doppler: 0.4, acceleration: 0.0, n: 3},
          {id: 'T-accel', state: 'active', measured: true, source: 'detector',
            delay: 15.0, doppler: 0.3, acceleration: 0.75, n: 2}
        ]
      })
    ];

    for (const cpi of cpis) {
      const truthAircraft = {abc123: {hex: 'ABC123', flight: 'TEST1'}};
      const truthDd = {abc123: {delay: cpi.detections.delay[0], doppler: cpi.detections.doppler[0]}};
      // Standalone primary arrives deliberately OUT OF ORDER: tracker -> detection -> map
      primaryTl.acceptPrimaryProduct('tracker', cpi.tracks, {receiver: 'Kraken', now: cpi.map.timestamp});
      primaryTl.acceptPrimaryProduct('detection', cpi.detections, {receiver: 'Kraken', now: cpi.map.timestamp});
      primaryTl.acceptPrimaryProduct('map', cpi.map, {receiver: 'Kraken', now: cpi.map.timestamp});
      primaryTl.attachTruth({
        illuminator: 'primary',
        timestamp_ms: cpi.map.timestamp,
        input_lineage: cpi.input_lineage,
        aircraft: truthAircraft,
        delay_doppler: truthDd
      });
      // Multi-illuminator path over identical native products & sample intervals
      multiTl.addIlluminator({
        timestamp_ms: cpi.map.timestamp,
        illuminator: 'primary',
        receiver: 'Kraken',
        input_lineage: cpi.input_lineage,
        aircraft: truthAircraft,
        delay_doppler: truthDd,
        map: cpi.map,
        detections: cpi.detections,
        tracks: cpi.tracks
      }, cpi.map.timestamp);
    }

    const primaryClip = path.join(directory, 'primary-parity.mchq');
    const multiClip = path.join(directory, 'multi-parity.mchq');
    fs.writeFileSync(primaryClip, 'iq');
    fs.writeFileSync(multiClip, 'iq');
    await primaryTl.write(primaryClip, 9500, 11500, {receiver: 'Kraken', sample_rate_hz: 1000});
    await multiTl.write(multiClip, 9500, 11500, {receiver: 'Kraken', sample_rate_hz: 1000});

    const pData = primaryTl.load(primaryClip);
    const mData = multiTl.load(multiClip);
    assert.equal(pData.frames.length, 3);
    assert.equal(mData.frames.length, 3);

    // Every compact product, lineage, and truth matches identically across both paths
    for (let i = 0; i < 3; ++i) {
      assert.deepEqual(pData.frames[i].products, mData.frames[i].products,
        `CPI ${i}: standalone primary and multi-illuminator produce identical compact products`);
      assert.deepEqual(pData.frames[i].truth, mData.frames[i].truth);
      assert.equal(pData.frames[i].capture_epoch, mData.frames[i].capture_epoch);
      assert.equal(pData.frames[i].first_input_sample, mData.frames[i].first_input_sample);
      assert.equal(pData.frames[i].end_input_sample, mData.frames[i].end_input_sample);
      assert.equal(pData.frames[i].receiver, 'Kraken');
      assert.equal(pData.frames[i].products.map, null, 'full map raster is never saved');
      assert.equal(pData.frames[i].coverage.joined_out_of_order, true,
        'out-of-order primary arrival is explicitly tracked');
      assert.equal(pData.frames[i].coverage.lineage_available, true);
      // Verify giant associated_* history arrays are omitted
      for (const track of pData.frames[i].products.tracks.data) {
        assert.equal(track.associated_delay, undefined);
        assert.equal(track.associated_doppler, undefined);
        assert.equal(track.associated_state, undefined);
        assert.equal(track.associated_measured, undefined);
      }
    }
    const rawPrimaryJson = fs.readFileSync(`${primaryClip}.timeline.json`, 'utf8');
    assert.equal(rawPrimaryJson.includes('associated_delay'), false);
    assert.deepEqual(pData.radar_summary, mData.radar_summary,
      'clip radar_summary is identical between standalone primary and multi-illuminator');
    assert.deepEqual(primaryTl.loadRadarSummary(primaryClip), pData.radar_summary);

    // Verify exact summary metrics:
    // Moving measured tracks: T1 (doppler>=1.5), T-drift (delay delta 0.09 >= 0.05), T-accel (acc 0.75 >= 0.5) => 3
    // Stationary measured track: T-stat => total measured tracks = 4 (T-pred excluded!)
    assert.equal(pData.radar_summary.status, 'available');
    assert.equal(pData.radar_summary.adsb_truth_only, true);
    assert.equal(pData.radar_summary.measured_moving_tracks, 3);
    assert.equal(pData.radar_summary.measured_tracks_total, 4);
    assert.equal(pData.radar_summary.measured_tracking_points, 8);
    assert.equal(pData.radar_summary.predicted_tracking_points, 1);
    assert.equal(pData.radar_summary.matched_detections, 3);
    assert.equal(pData.radar_summary.max_detection_snr_db, 20);
    assert.equal(pData.radar_summary.median_detection_snr_db, 18);
    assert.equal(pData.radar_summary.continuity.longest_measured_run_frames, 3);
    assert.equal(pData.radar_summary.continuity.measured_frame_ratio, 1);
    assert.equal(pData.radar_summary.continuity.coverage_ratio, 1);
    assert.equal(pData.radar_summary.continuity.score, 1);
    assert.equal(pData.radar_summary.clutter_separation.available, true);
    assert.equal(pData.radar_summary.clutter_separation.median_peak_to_noise_db, 21);
    assert.equal(pData.radar_summary.clutter_separation.median_moving_snr_db, 18);
    assert.equal(pData.radar_summary.clutter_separation.score_db, 18);
    assert.equal(pData.radar_summary.coverage.frames_total, 3);
    assert.equal(pData.radar_summary.coverage.frames_complete, 3);
    assert.equal(pData.radar_summary.coverage.frames_partial, 0);
    assert.equal(pData.radar_summary.coverage.gap_count, 0);
    assert.deepEqual(pData.radar_summary.coverage.epochs, ['7']);
    assert.deepEqual(pData.radar_summary.coverage.lanes, ['primary']);
    assert.equal(pData.radar_summary.coverage.first_input_sample, '0');
    assert.equal(pData.radar_summary.coverage.end_input_sample, '3000');

    // Backward-compatible at() works both with illuminator omitted and 'primary'
    assert.equal(primaryTl.at(primaryClip, 600, 1000, 'aircraft').abc123.flight, 'TEST1');
    assert.equal(primaryTl.at(primaryClip, 600, 1000, 'tracks').data[0].id, 'T1');
    assert.equal(primaryTl.at(primaryClip, 600, 1000, 'tracks', 'primary').data[0].id, 'T1');
    assert.equal(primaryTl.at(primaryClip, 600, 1000, 'map', 'primary'), null);
    assert.equal(primaryTl.at(primaryClip, 600, 1000, 'map_summary', 'primary').clutter_summary.peak_to_noise_db, 21);

    // 6. ADS-B truth-only isolation + unmeasurable clutter separation
    const adsbOnlyTl = new RecordingTimeline();
    adsbOnlyTl.acceptPrimaryProduct('map', {timestamp: 20000, nRows: 10, nCols: 10}, {receiver: 'Kraken', now: 20000});
    adsbOnlyTl.acceptPrimaryProduct('detection', {timestamp: 20000, delay: [2.0], doppler: [0.0], snr: [12.0]}, {receiver: 'Kraken', now: 20000});
    adsbOnlyTl.acceptPrimaryProduct('tracker', {
      timestamp: 20000, n: 1, nCoasting: 1,
      data: [{id: 'PRED-1', state: 'coasting', measured: false, source: 'prediction', delay: 2.0, doppler: 25.0}]
    }, {receiver: 'Kraken', now: 20000});
    adsbOnlyTl.attachTruth({
      illuminator: 'primary', timestamp_ms: 20000,
      aircraft: {a1: {hex: 'A1'}, a2: {hex: 'A2'}}, delay_doppler: {a1: {delay: 10, doppler: 30}}
    });
    const adsbClip = path.join(directory, 'adsb-only-truth.mchq');
    fs.writeFileSync(adsbClip, 'x');
    await adsbOnlyTl.write(adsbClip, 19500, 20500, {receiver: 'Kraken'});
    const adsbSummary = adsbOnlyTl.load(adsbClip).radar_summary;
    assert.equal(adsbOnlyTl.load(adsbClip).frames[0].coverage.lineage_available, false,
      'missing sample lineage falls back to timestamp join and records lineage_available=false');
    assert.equal(adsbSummary.measured_moving_tracks, 0, 'ADS-B truth and predicted points never count as measured radar tracks');
    assert.equal(adsbSummary.measured_tracks_total, 0);
    assert.equal(adsbSummary.measured_tracking_points, 0);
    assert.equal(adsbSummary.predicted_tracking_points, 1);
    assert.equal(adsbSummary.clutter_separation.available, false,
      'unmeasurable clutter separation reports available=false and score_db=null');
    assert.equal(adsbSummary.clutter_separation.score_db, null);

    // 7. Fault & edge accounting: pending eviction, late arrival, epoch change, disconnect, sample gap
    const faultTl = new RecordingTimeline({maxPending: 2, maxPendingAgeMs: 5000});
    // Push 3 partial CPIs (only map) -> oldest (30000) gets evicted when 3rd arrives!
    faultTl.acceptPrimaryProduct('map', {
      timestamp: 30000, nRows: 10, nCols: 10,
      input_lineage: {available: true, captureEpochExact: '1', firstInputSampleExact: '0', endInputSampleExact: '1000'}
    }, {receiver: 'Kraken', now: 30000});
    faultTl.acceptPrimaryProduct('map', {
      timestamp: 30500, nRows: 10, nCols: 10,
      input_lineage: {available: true, captureEpochExact: '1', firstInputSampleExact: '2000', endInputSampleExact: '3000'}
    }, {receiver: 'Kraken', now: 30500});
    faultTl.acceptPrimaryProduct('map', {
      timestamp: 31000, nRows: 10, nCols: 10,
      input_lineage: {available: true, captureEpochExact: '1', firstInputSampleExact: '3000', endInputSampleExact: '4000'}
    }, {receiver: 'Kraken', now: 31000});
    assert.equal(faultTl.stats.evicted_pending, 1, 'bounded pending buffer evicts oldest partial CPI');

    // Late arrival for the already-evicted CPI (30000)
    faultTl.acceptPrimaryProduct('detection', {
      timestamp: 30000, delay: [10], doppler: [20], snr: [15],
      input_lineage: {available: true, captureEpochExact: '1', firstInputSampleExact: '0', endInputSampleExact: '1000'}
    }, {receiver: 'Kraken', now: 31100});
    assert.equal(faultTl.stats.late_products, 1, 'late arrival after eviction is explicitly counted');

    // Epoch change flushes pending CPIs from epoch 1
    faultTl.acceptPrimaryProduct('map', {
      timestamp: 31500, nRows: 10, nCols: 10,
      input_lineage: {available: true, captureEpochExact: '2', firstInputSampleExact: '0', endInputSampleExact: '1000'}
    }, {receiver: 'Kraken', now: 31500});
    assert.equal(faultTl.stats.epoch_changes, 1, 'epoch transition is counted and flushes prior epoch');

    // Disconnect flushes pending CPI from epoch 2
    faultTl.noteDisconnect('map', 31600);
    assert.equal(faultTl.stats.disconnects, 1);
    assert.equal(faultTl.pendingProducts.size, 0);

    const faultClip = path.join(directory, 'faults.mchq');
    fs.writeFileSync(faultClip, 'x');
    await faultTl.write(faultClip, 29500, 32000, {receiver: 'Kraken'});
    const faultSummary = faultTl.load(faultClip).radar_summary;
    assert.equal(faultSummary.status, 'partial');
    assert.equal(faultSummary.coverage.evicted_pending, 1);
    assert.equal(faultSummary.coverage.late_products, 1);
    assert.equal(faultSummary.coverage.epoch_changes, 1);
    assert.equal(faultSummary.coverage.disconnects, 1);
    assert.ok(faultSummary.coverage.gap_count >= 4, 'partial frames + sample gap reflected in gap_count');
    assert.deepEqual(faultSummary.coverage.epochs, ['1', '2']);

    // 8. Disk write fault injection: failed timeline & summary writes NEVER throw!
    const failingIo = {
      ...fs,
      promises: {
        ...fs.promises,
        writeFile: async () => { throw new Error('ENOSPC: no space left on device'); },
        rename: async () => { throw new Error('ENOSPC: no space left on device'); },
        unlink: async () => {}
      },
      createWriteStream: () => { throw new Error('EACCES: permission denied'); }
    };
    const faultyDiskTl = new RecordingTimeline({io: failingIo});
    faultyDiskTl.acceptPrimaryProduct('map', {timestamp: 40000}, {receiver: 'Kraken', expectedProducts: {map_summary: true, detections: false, tracks: false}, now: 40000});
    const writeResult = await faultyDiskTl.write(path.join(directory, 'enospc.mchq'), 39000, 41000);
    assert.equal(writeResult, null, 'failed timeline write returns null without throwing');
    assert.ok(faultyDiskTl.stats.write_errors >= 2, 'timeline and summary write errors are counted');
    // start() with failing createWriteStream also never throws
    faultyDiskTl.start(path.join(directory, 'eacces.blah2iq'), 40000);
    assert.equal(faultyDiskTl.manual, null);
    assert.ok(faultyDiskTl.stats.write_errors >= 3);
    // P2 #4: writeReplayProfile catches errors cleanly without throwing
    const beforeReplayErr = faultyDiskTl.stats.write_errors;
    const replayWriteRes = await faultyDiskTl.writeReplayProfile(
      path.join(directory, 'enospc.mchq'),
      {schema: 'vectorwarp-replay-profile-v2', configuration_complete: true});
    assert.equal(replayWriteRes, null, 'failed writeReplayProfile returns null without throwing');
    assert.equal(faultyDiskTl.stats.write_errors, beforeReplayErr + 1);

    // 9. P1 #1 regression: synchronous multi-illuminator manual capture + generalized attachTruth
    const shortManual = path.join(directory, 'short-multi.blah2iq');
    fs.writeFileSync(shortManual, 'x');
    const shortTl = new RecordingTimeline();
    shortTl.start(shortManual, 60000, {receiver: 'Usrp', sample_rate_hz: 1000});
    const shortCpi = makeNativeCpi({ts: 60500, epoch: '3', firstSample: 0, endSample: 1000, trackId: 'U1'});
    // Synchronous addIlluminator with null truth while delayed ADS-B is still sleeping
    let resolveDelayedTruth;
    const pendingTruth = new Promise(resolve => { resolveDelayedTruth = resolve; });
    shortTl.addIlluminator({
      timestamp_ms: 60500, illuminator: 'fm-a', receiver: 'Usrp',
      input_lineage: shortCpi.input_lineage, aircraft: null, delay_doppler: null,
      map: shortCpi.map, detections: shortCpi.detections, tracks: shortCpi.tracks
    }, 60500);
    shortTl.track(60500, pendingTruth.then(aircraft => shortTl.attachTruth({
      illuminator: 'fm-a', timestamp_ms: 60500, input_lineage: shortCpi.input_lineage,
      aircraft, delay_doppler: {u1: {delay: 12.5, doppler: 24.0}}
    })));
    // Stop manual recording BEFORE delayed ADS-B truth resolves!
    await shortTl.stop(shortManual, 61000);
    resolveDelayedTruth({u1: {hex: 'U1'}});
    await pendingTruth;
    const shortLoaded = shortTl.load(shortManual);
    assert.equal(shortLoaded.frames.length, 1, 'short manual multi-illuminator capture retains trailing frames');
    assert.equal(shortLoaded.radar_summary.status, 'available');
    assert.equal(shortLoaded.radar_summary.measured_moving_tracks, 1);
    assert.equal(shortLoaded.radar_summary.matched_detections, 1);
    assert.equal(shortTl.loadRadarSummary(shortManual).measured_moving_tracks, 1);

    // Manual recording where delayed ADS-B truth resolves BEFORE stop() for non-primary illuminator
    const truthManual = path.join(directory, 'truth-multi.blah2iq');
    fs.writeFileSync(truthManual, 'x');
    const truthTl = new RecordingTimeline();
    truthTl.start(truthManual, 62000, {receiver: 'Usrp', sample_rate_hz: 1000});
    const cpiA = makeNativeCpi({ts: 62500, epoch: '4', firstSample: 0, endSample: 1000, trackId: 'MA1'});
    truthTl.addIlluminator({
      timestamp_ms: 62500, illuminator: 'fm-a', receiver: 'Usrp',
      input_lineage: cpiA.input_lineage, aircraft: null, delay_doppler: null,
      map: cpiA.map, detections: cpiA.detections, tracks: cpiA.tracks
    }, 62500);
    truthTl.attachTruth({
      illuminator: 'fm-a', timestamp: 62500, input_lineage: cpiA.input_lineage,
      aircraft: {abc: {hex: 'ABC'}}, delay_doppler: {abc: {delay: 12.5, doppler: 24.0}}
    });
    await truthTl.stop(truthManual, 63000);
    const truthLoaded = truthTl.load(truthManual);
    assert.equal(truthLoaded.frames.length, 1, 'delayed illuminator truth merges onto product frame without duplication');
    assert.equal(truthTl.at(truthManual, 600, 1000, 'aircraft', 'fm-a').abc.hex, 'ABC');
    assert.equal(truthTl.at(truthManual, 600, 1000, 'tracks', 'fm-a').data[0].id, 'MA1');
    assert.equal(truthTl.at(truthManual, 600, 1000, 'aircraft', 'fm-b'), null);

    // 10. P1 #3 regression: earlier faults never poison overlapping or unreserved automatic clips
    const overlapTl = new RecordingTimeline();
    overlapTl.noteDisconnect('map', 1000);
    overlapTl.recordFault('write_errors', 1500);
    overlapTl.reserve(50000, 60000, 50000);
    overlapTl.reserve(55000, 65000, 55000);
    for (const [idx, ts] of [[0, 52000], [1, 57000], [2, 62000], [3, 72000]]) {
      const cpi = makeNativeCpi({ts, epoch: '8', firstSample: idx * 1000, endSample: (idx + 1) * 1000, trackId: 'OV1'});
      overlapTl.acceptPrimaryProduct('map', cpi.map, {receiver: 'Kraken', now: ts});
      overlapTl.acceptPrimaryProduct('detection', cpi.detections, {receiver: 'Kraken', now: ts});
      overlapTl.acceptPrimaryProduct('tracker', cpi.tracks, {receiver: 'Kraken', now: ts});
    }
    const ovClip1 = path.join(directory, 'ov1.mchq');
    const ovClip2 = path.join(directory, 'ov2.mchq');
    const unreservedClip = path.join(directory, 'unreserved.mchq');
    for (const f of [ovClip1, ovClip2, unreservedClip]) fs.writeFileSync(f, 'iq');
    await overlapTl.write(ovClip1, 50000, 60000, {receiver: 'Kraken'});
    await overlapTl.write(ovClip2, 55000, 65000, {receiver: 'Kraken'});
    await overlapTl.write(unreservedClip, 70000, 75000, {receiver: 'Kraken'});
    for (const [label, f, expectedFrames] of [['ov1', ovClip1, 2], ['ov2', ovClip2, 2], ['unreserved', unreservedClip, 1]]) {
      const loaded = overlapTl.load(f);
      assert.equal(loaded.frames.length, expectedFrames, `${label} retains expected frames`);
      assert.equal(loaded.radar_summary.status, 'available', `${label} is not poisoned by earlier faults`);
      assert.equal(loaded.radar_summary.coverage.disconnects, 0, `${label} disconnects === 0`);
      assert.equal(loaded.radar_summary.coverage.write_errors, 0, `${label} write_errors === 0`);
    }

    // 11. P1 #4 regression: input_lineage.available === false with inclusive top-level counters produces zero false sample gaps
    const legacyLineageTl = new RecordingTimeline();
    legacyLineageTl.addIlluminator({
      timestamp_ms: 80000, illuminator: 'fm-a', receiver: 'Usrp',
      first_input_sample: 0, end_input_sample: 999,
      input_lineage: {available: false},
      map: {timestamp: 80000, noisePower: -45, maxPower: 20},
      detections: {timestamp: 80000, delay: [10], doppler: [20], snr: [16]},
      tracks: {timestamp: 80000, n: 1, data: [{id: 'L1', state: 'active', measured: true, source: 'detector', delay: 10, doppler: 20}]}
    }, 80000);
    legacyLineageTl.addIlluminator({
      timestamp_ms: 80500, illuminator: 'fm-a', receiver: 'Usrp',
      first_input_sample: 1000, end_input_sample: 1999,
      input_lineage: {available: false},
      map: {timestamp: 80500, noisePower: -45, maxPower: 20},
      detections: {timestamp: 80500, delay: [10.1], doppler: [20], snr: [16]},
      tracks: {timestamp: 80500, n: 1, data: [{id: 'L1', state: 'active', measured: true, source: 'detector', delay: 10.1, doppler: 20}]}
    }, 80500);
    const legacyLineageClip = path.join(directory, 'legacy-lineage.mchq');
    fs.writeFileSync(legacyLineageClip, 'iq');
    await legacyLineageTl.write(legacyLineageClip, 79500, 81000, {receiver: 'Usrp'});
    const llLoaded = legacyLineageTl.load(legacyLineageClip);
    assert.equal(llLoaded.frames[0].coverage.lineage_available, false);
    assert.equal(llLoaded.frames[1].coverage.lineage_available, false);
    assert.equal(llLoaded.radar_summary.coverage.gap_count, 0,
      'contiguous frames with input_lineage.available=false must not report false sample gaps');
    assert.equal(llLoaded.radar_summary.status, 'available');

    // 12. Replay profile round-trip preserved
    const profile = {
      schema: 'vectorwarp-replay-profile-v2', configuration_complete: true,
      capture: {channel_count: 5}, process: {data: {cpi: 0.5}}, location: {},
      multi_illuminator: {
        enabled: true, illuminators: [{
          id: 'fm-a', frequency_hz: 90100000,
          output_sample_rate_hz: 300000, transmitter: {latitude: 40.1, longitude: -79.9}
        }],
        timeline_semantics: 'per-illuminator-truth-derived-products-v3',
        map_storage: 'regenerated-from-full-passband-iq'
      }
    };
    await timeline.writeReplayProfile(manual, profile);
    assert.deepEqual(timeline.loadReplayProfile(manual), profile);
    fs.writeFileSync(`${manual}.replay.json`, '{bad');
    assert.equal(timeline.loadReplayProfile(manual), null);

    console.log('Recording timeline parity, radar summary, and fault-injection tests passed.');
  } finally {
    fs.rmSync(directory, {recursive: true, force: true});
  }
})().catch(error => { console.error(error); process.exitCode = 1; });
