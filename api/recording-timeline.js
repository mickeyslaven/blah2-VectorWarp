'use strict';
const fs = require('fs');
const zlib = require('zlib');

const RADAR_SUMMARY_SCHEMA = 'vectorwarp-clip-radar-summary-v1';
const MAX_DETECTIONS_PER_FRAME = 512;
const MAX_TRACKS_PER_FRAME = 256;
const MAX_AXIS_POINTS = 4096;
const MAX_EMITTED_INDEX = 512;
const MAX_SUMMARY_DIGEST_FRAMES = 20000;
const MOVING_DOPPLER_HZ = 1.5;
const MOVING_ACCELERATION = 0.5;
const MOVING_DELAY_DELTA_KM = 0.05;
const STAGE_ORDER = {map_summary: 0, detections: 1, tracks: 2};
const PRODUCT_SLOTS = ['map_summary', 'detections', 'tracks'];

const finite = value => typeof value === 'number' && Number.isFinite(value);
const finiteOrNull = value => finite(value) ? value : null;
const round4 = value => finite(value) ? Math.round(value * 10000) / 10000 : null;

function exactString(value) {
  if (typeof value === 'string') {
    const trimmed = value.trim();
    return /^\d+$/.test(trimmed) ? trimmed : null;
  }
  if (typeof value === 'number' && Number.isSafeInteger(value) && value >= 0) return String(value);
  if (typeof value === 'bigint' && value >= 0n) return value.toString();
  return null;
}

function minMaxFinite(values) {
  if (!Array.isArray(values) || !values.length) return {min: null, max: null};
  let min = Infinity, max = -Infinity, found = false;
  for (let i = 0; i < values.length; ++i) {
    const value = values[i];
    if (finite(value)) {
      if (value < min) min = value;
      if (value > max) max = value;
      found = true;
    }
  }
  return found ? {min, max} : {min: null, max: null};
}

function median(values) {
  if (!Array.isArray(values) || !values.length) return null;
  const sorted = values.filter(finite).sort((a, b) => a - b);
  if (!sorted.length) return null;
  const mid = Math.floor(sorted.length / 2);
  const raw = sorted.length % 2 === 1 ? sorted[mid] : (sorted[mid - 1] + sorted[mid]) / 2;
  return round4(raw);
}

function frameTimestampMs(payload) {
  const raw = payload?.frameTimestamp ?? payload?.timestamp_ms ?? payload?.timestamp;
  const candidate = Array.isArray(raw) ? raw.at(-1) : raw;
  const value = candidate instanceof Date ? candidate.getTime() : Number(candidate);
  return Number.isSafeInteger(value) && value >= 0 ? value : null;
}

function extractLineage(source, fallback = {}) {
  const rawLineage = source?.input_lineage ?? fallback?.input_lineage ?? null;
  if (rawLineage && typeof rawLineage === 'object' && rawLineage.available === false) {
    return {capture_epoch: null, first_input_sample: null, end_input_sample: null, lineage_available: false};
  }
  const lineage = rawLineage && typeof rawLineage === 'object' ? rawLineage : null;
  const capture_epoch = exactString(lineage?.captureEpochExact ?? lineage?.capture_epoch_exact ??
    source?.capture_epoch ?? fallback?.capture_epoch);
  const first_input_sample = exactString(lineage?.firstInputSampleExact ?? lineage?.first_input_sample_exact ??
    source?.first_input_sample ?? fallback?.first_input_sample);
  const end_input_sample = exactString(lineage?.endInputSampleExact ?? lineage?.end_input_sample_exact ??
    source?.end_input_sample ?? fallback?.end_input_sample);
  const lineage_available = first_input_sample !== null && end_input_sample !== null;
  return {capture_epoch, first_input_sample, end_input_sample, lineage_available};
}

function frameIdentity(frame) {
  return JSON.stringify([frame.timestamp_ms, frame.illuminator ?? '',
    frame.capture_epoch ?? null, frame.first_input_sample ?? null, frame.end_input_sample ?? null,
    frame.kind ?? 'products']);
}

function compactMapSummary(map) {
  if (!map || typeof map !== 'object') return null;
  const delayAxis = Array.isArray(map.delay) ? map.delay.slice(0, MAX_AXIS_POINTS) : null;
  const dopplerAxis = Array.isArray(map.doppler) ? map.doppler.slice(0, MAX_AXIS_POINTS) : null;
  const delayBounds = minMaxFinite(delayAxis);
  const dopplerBounds = minMaxFinite(dopplerAxis);
  const noisePower = finiteOrNull(map.noisePower);
  const maxPower = finiteOrNull(map.maxPower);
  // In native Map (src/data/Map.h), noisePower is mean floor dB and maxPower is
  // peak - noisePower (dynamic range / peak-to-noise in dB).
  const clutter_summary = noisePower !== null && maxPower !== null ? {
    noise_power_db: round4(noisePower),
    peak_power_db: round4(noisePower + maxPower),
    peak_to_noise_db: round4(maxPower)
  } : (map.clutter_summary && typeof map.clutter_summary === 'object' ? {
    noise_power_db: finiteOrNull(map.clutter_summary.noise_power_db),
    peak_power_db: finiteOrNull(map.clutter_summary.peak_power_db),
    peak_to_noise_db: finiteOrNull(map.clutter_summary.peak_to_noise_db)
  } : null);
  return {
    timestamp: map.timestamp ?? null,
    nRows: map.nRows ?? null,
    nCols: map.nCols ?? null,
    sourceRows: map.sourceRows ?? null,
    sourceCols: map.sourceCols ?? null,
    presentationStride: map.presentationStride ?? null,
    presentation_only: map.presentation_only === true,
    presentation_pooling: map.presentation_pooling ?? null,
    presentation_precision_db: map.presentation_precision_db ?? null,
    noisePower,
    maxPower,
    delay: delayAxis ?? (finite(map.delay) ? map.delay : null),
    doppler: dopplerAxis ?? (finite(map.doppler) ? map.doppler : null),
    delay_min: finiteOrNull(map.delay_min) ?? delayBounds.min,
    delay_max: finiteOrNull(map.delay_max) ?? delayBounds.max,
    doppler_min: finiteOrNull(map.doppler_min) ?? dopplerBounds.min,
    doppler_max: finiteOrNull(map.doppler_max) ?? dopplerBounds.max,
    clutter_summary,
    eventTime: map.eventTime ?? null
  };
}

function compactDetections(detections) {
  if (!detections || typeof detections !== 'object') return null;
  const rawDelay = Array.isArray(detections.delay) ? detections.delay : [];
  const rawDoppler = Array.isArray(detections.doppler) ? detections.doppler : [];
  const rawSnr = Array.isArray(detections.snr) ? detections.snr : [];
  const rawCount = Number.isSafeInteger(detections.count) && detections.count >= 0
    ? detections.count
    : Math.max(rawDelay.length, rawDoppler.length, rawSnr.length);
  const length = Math.min(Math.max(rawDelay.length, rawDoppler.length, rawSnr.length), MAX_DETECTIONS_PER_FRAME);
  const delay = [];
  const doppler = [];
  const snr = [];
  for (let i = 0; i < length; ++i) {
    delay.push(finiteOrNull(rawDelay[i]));
    doppler.push(finiteOrNull(rawDoppler[i]));
    snr.push(finiteOrNull(rawSnr[i]));
  }
  const evidence = Array.isArray(detections.evidence)
    ? detections.evidence.slice(0, MAX_DETECTIONS_PER_FRAME)
    : null;
  return {
    timestamp: detections.timestamp ?? null,
    count: rawCount,
    delay,
    doppler,
    snr,
    evidence_identity: detections.evidence_identity ?? null,
    evidence
  };
}

function compactTrackItem(item) {
  const measured = typeof item.measured === 'boolean'
    ? item.measured
    : (item.source === 'detector' ? true : item.source === 'prediction' ? false : null);
  const source = typeof item.source === 'string'
    ? item.source
    : (measured === true ? 'detector' : measured === false ? 'prediction' : null);
  return {
    id: item.id ?? null,
    state: item.state ?? null,
    measured,
    source,
    delay: finiteOrNull(item.delay),
    doppler: finiteOrNull(item.doppler),
    acceleration: finiteOrNull(item.acceleration),
    n: finiteOrNull(item.n),
    snr: finiteOrNull(item.snr),
    measurement_evidence: item.measurement_evidence ?? null
  };
}

function compactTracks(tracks) {
  if (!tracks || typeof tracks !== 'object') return null;
  const rawData = Array.isArray(tracks.data) ? tracks.data : [];
  const data = [];
  for (let i = 0; i < rawData.length && data.length < MAX_TRACKS_PER_FRAME; ++i) {
    const item = rawData[i];
    if (item && typeof item === 'object') data.push(compactTrackItem(item));
  }
  const trackerDiagnostics = tracks.trackerDiagnostics && typeof tracks.trackerDiagnostics === 'object'
    ? {...tracks.trackerDiagnostics}
    : null;
  return {
    timestamp: tracks.timestamp ?? null,
    n: finiteOrNull(tracks.n) ?? rawData.length,
    nTentative: finiteOrNull(tracks.nTentative),
    nAssociated: finiteOrNull(tracks.nAssociated),
    nActive: finiteOrNull(tracks.nActive),
    nCoasting: finiteOrNull(tracks.nCoasting),
    trackerDiagnostics,
    data
  };
}

function normalizeProductKind(kind) {
  if (kind === 'map' || kind === 'map_summary') return 'map_summary';
  if (kind === 'detection' || kind === 'detections') return 'detections';
  if (kind === 'tracker' || kind === 'tracks') return 'tracks';
  return null;
}

function normalizeExpected(expectedProducts) {
  if (!expectedProducts || typeof expectedProducts !== 'object') {
    return {map_summary: true, detections: true, tracks: true};
  }
  return {
    map_summary: expectedProducts.map_summary !== false,
    detections: expectedProducts.detections !== false,
    tracks: expectedProducts.tracks !== false
  };
}

function missingSlots(expected, present) {
  const missing = [];
  for (const slot of PRODUCT_SLOTS) {
    if (expected[slot] && !present[slot]) missing.push(slot);
  }
  return missing;
}

function isRadarProductFrame(frame) {
  return Boolean(frame && typeof frame === 'object' && frame.kind !== 'coherent-fate' &&
    frame.products && typeof frame.products === 'object' &&
    (frame.products.map_summary != null || frame.products.detections != null ||
      frame.products.tracks != null || frame.products.map != null));
}

function unavailableRadarSummary(reason = 'no_saved_radar_products', extraCoverage = {}) {
  const count = value => Number.isSafeInteger(value) && value >= 0 ? value : 0;
  return {
    schema: RADAR_SUMMARY_SCHEMA,
    status: 'unavailable',
    reason: reason || 'no_saved_radar_products',
    adsb_truth_only: true,
    measured_moving_tracks: null,
    measured_tracks_total: null,
    measured_tracking_points: null,
    predicted_tracking_points: null,
    matched_detections: null,
    max_detection_snr_db: null,
    median_detection_snr_db: null,
    continuity: {
      longest_measured_run_frames: null,
      measured_frame_ratio: null,
      coverage_ratio: null,
      score: null
    },
    clutter_separation: {
      available: false,
      median_peak_to_noise_db: null,
      median_moving_doppler_hz: null,
      median_moving_snr_db: null,
      score_db: null
    },
    coverage: {
      frames_total: 0,
      frames_with_detections: 0,
      frames_with_tracks: 0,
      frames_with_map_summary: 0,
      frames_complete: 0,
      frames_partial: 0,
      gap_count: 0,
      evicted_pending: count(extraCoverage.evicted_pending),
      late_products: count(extraCoverage.late_products),
      epoch_changes: count(extraCoverage.epoch_changes),
      disconnects: count(extraCoverage.disconnects),
      write_errors: count(extraCoverage.write_errors),
      epochs: [],
      lanes: [],
      receiver: extraCoverage.receiver ?? null,
      first_input_sample: null,
      end_input_sample: null
    }
  };
}

function digestFrameForSummary(frame) {
  const products = frame.products || {};
  const mapSum = products.map_summary || null;
  const det = products.detections || null;
  const trk = products.tracks || null;
  const hasMapSummary = Boolean(mapSum || products.map);
  const hasDetections = Boolean(det);
  const hasTracks = Boolean(trk);
  const missing = Array.isArray(frame.coverage?.missing)
    ? frame.coverage.missing
    : [
      ...(!hasMapSummary ? ['map_summary'] : []),
      ...(!hasDetections ? ['detections'] : []),
      ...(!hasTracks ? ['tracks'] : [])
    ];
  let peakToNoiseDb = null;
  if (finite(mapSum?.clutter_summary?.peak_to_noise_db)) {
    peakToNoiseDb = mapSum.clutter_summary.peak_to_noise_db;
  } else if (finite(mapSum?.noisePower) && finite(mapSum?.maxPower)) {
    peakToNoiseDb = mapSum.maxPower;
  }
  const detectionSnrs = [];
  const movingDetectionDopplers = [];
  const movingDetectionSnrs = [];
  let detectionCount = 0;
  if (det && typeof det === 'object') {
    const delays = Array.isArray(det.delay) ? det.delay : [];
    const dopplers = Array.isArray(det.doppler) ? det.doppler : [];
    const snrs = Array.isArray(det.snr) ? det.snr : [];
    detectionCount = Number.isSafeInteger(det.count) && det.count >= 0
      ? det.count
      : Math.max(delays.length, dopplers.length, snrs.length);
    const len = Math.max(delays.length, dopplers.length, snrs.length);
    for (let i = 0; i < len; ++i) {
      const snrValue = finiteOrNull(snrs[i]);
      const dopplerValue = finiteOrNull(dopplers[i]);
      if (snrValue !== null) detectionSnrs.push(snrValue);
      if (dopplerValue !== null && Math.abs(dopplerValue) >= MOVING_DOPPLER_HZ) {
        movingDetectionDopplers.push(Math.abs(dopplerValue));
        if (snrValue !== null) movingDetectionSnrs.push(snrValue);
      }
    }
  }
  let measuredPoints = 0;
  let predictedPoints = 0;
  const measuredTrackObs = [];
  if (trk && Array.isArray(trk.data)) {
    for (const item of trk.data) {
      if (!item || typeof item !== 'object') continue;
      const isMeasured = item.measured === true || (item.measured !== false && item.source === 'detector');
      const isPredicted = item.measured === false || item.source === 'prediction';
      if (isMeasured) {
        ++measuredPoints;
        measuredTrackObs.push({
          id: item.id != null ? String(item.id) : null,
          delay: finiteOrNull(item.delay),
          doppler: finiteOrNull(item.doppler),
          acceleration: finiteOrNull(item.acceleration),
          snr: finiteOrNull(item.snr)
        });
      } else if (isPredicted) {
        ++predictedPoints;
      }
    }
  }
  return {
    timestamp_ms: frame.timestamp_ms ?? 0,
    illuminator: typeof frame.illuminator === 'string' ? frame.illuminator : 'primary',
    receiver: typeof frame.receiver === 'string' ? frame.receiver : null,
    capture_epoch: exactString(frame.capture_epoch),
    first_input_sample: exactString(frame.first_input_sample),
    end_input_sample: exactString(frame.end_input_sample),
    lineageAvailable: frame.coverage?.lineage_available === true,
    hasMapSummary,
    hasDetections,
    hasTracks,
    isComplete: missing.length === 0,
    lateArrival: frame.coverage?.late_arrival === true,
    peakToNoiseDb,
    detectionCount,
    detectionSnrs,
    movingDetectionDopplers,
    movingDetectionSnrs,
    measuredPoints,
    predictedPoints,
    measuredTrackObs
  };
}

function compareDigests(left, right) {
  if (left.timestamp_ms !== right.timestamp_ms) return left.timestamp_ms - right.timestamp_ms;
  if (left.first_input_sample !== null && right.first_input_sample !== null &&
      left.first_input_sample !== right.first_input_sample) {
    const a = BigInt(left.first_input_sample), b = BigInt(right.first_input_sample);
    return a < b ? -1 : a > b ? 1 : 0;
  }
  return left.illuminator.localeCompare(right.illuminator);
}

function summarizeDigests(digests, extraCoverage = {}) {
  const count = value => Number.isSafeInteger(value) && value >= 0 ? value : 0;
  if (!digests.length) {
    return unavailableRadarSummary('no_saved_radar_products', extraCoverage);
  }
  const ordered = digests.slice().sort(compareDigests);
  let framesWithDetections = 0;
  let framesWithTracks = 0;
  let framesWithMapSummary = 0;
  let framesComplete = 0;
  let framesPartial = 0;
  let frameLateCount = 0;
  let measuredTrackingPoints = 0;
  let predictedTrackingPoints = 0;
  let matchedDetections = 0;
  let measuredFrames = 0;
  let sampleGapCount = 0;
  const allDetectionSnrs = [];
  const movingDetectionDopplers = [];
  const movingDetectionSnrs = [];
  const peakToNoiseValues = [];
  const trackStates = new Map();
  const epochs = new Set();
  const lanes = new Set();
  const laneRuns = new Map(); // lane -> {current, max, total}
  const lastEndByLaneEpoch = new Map(); // `${lane}:${epoch}` -> BigInt
  let receiver = extraCoverage.receiver ?? null;
  let minSample = null;
  let maxSample = null;

  for (const digest of ordered) {
    if (digest.hasMapSummary) ++framesWithMapSummary;
    if (digest.hasDetections) ++framesWithDetections;
    if (digest.hasTracks) ++framesWithTracks;
    if (digest.isComplete) ++framesComplete;
    else ++framesPartial;
    if (digest.lateArrival) ++frameLateCount;
    if (digest.receiver && !receiver) receiver = digest.receiver;
    if (digest.capture_epoch !== null) epochs.add(digest.capture_epoch);
    if (digest.illuminator) lanes.add(digest.illuminator);
    if (digest.first_input_sample !== null) {
      const start = BigInt(digest.first_input_sample);
      if (minSample === null || start < minSample) minSample = start;
      if (digest.end_input_sample !== null) {
        const end = BigInt(digest.end_input_sample);
        if (maxSample === null || end > maxSample) maxSample = end;
        if (digest.lineageAvailable) {
          const laneEpochKey = `${digest.illuminator}:${digest.capture_epoch ?? ''}`;
          const prevEnd = lastEndByLaneEpoch.get(laneEpochKey);
          if (prevEnd !== undefined && start > prevEnd) ++sampleGapCount;
          if (prevEnd === undefined || end > prevEnd) lastEndByLaneEpoch.set(laneEpochKey, end);
        }
      }
    } else if (digest.end_input_sample !== null) {
      const end = BigInt(digest.end_input_sample);
      if (maxSample === null || end > maxSample) maxSample = end;
    }

    if (digest.peakToNoiseDb !== null) peakToNoiseValues.push(digest.peakToNoiseDb);
    matchedDetections += digest.detectionCount;
    for (let i = 0; i < digest.detectionSnrs.length; ++i) allDetectionSnrs.push(digest.detectionSnrs[i]);
    for (let i = 0; i < digest.movingDetectionDopplers.length; ++i)
      movingDetectionDopplers.push(digest.movingDetectionDopplers[i]);
    for (let i = 0; i < digest.movingDetectionSnrs.length; ++i)
      movingDetectionSnrs.push(digest.movingDetectionSnrs[i]);

    measuredTrackingPoints += digest.measuredPoints;
    predictedTrackingPoints += digest.predictedPoints;
    const hasMeasured = digest.measuredPoints > 0;
    if (hasMeasured) ++measuredFrames;
    const laneRun = laneRuns.get(digest.illuminator) || {current: 0, max: 0, total: 0};
    ++laneRun.total;
    if (hasMeasured) {
      ++laneRun.current;
      if (laneRun.current > laneRun.max) laneRun.max = laneRun.current;
    } else {
      laneRun.current = 0;
    }
    laneRuns.set(digest.illuminator, laneRun);

    for (const obs of digest.measuredTrackObs) {
      if (obs.id === null) continue;
      const trackKey = `${digest.illuminator}:${obs.id}`;
      let state = trackStates.get(trackKey);
      if (!state) {
        state = {moving: false, minDelay: null, maxDelay: null, dopplers: [], snrs: []};
        trackStates.set(trackKey, state);
      }
      if (obs.doppler !== null) {
        if (Math.abs(obs.doppler) >= MOVING_DOPPLER_HZ) state.moving = true;
        state.dopplers.push(Math.abs(obs.doppler));
      }
      if (obs.acceleration !== null && Math.abs(obs.acceleration) >= MOVING_ACCELERATION) {
        state.moving = true;
      }
      if (obs.delay !== null) {
        if (state.minDelay === null || obs.delay < state.minDelay) state.minDelay = obs.delay;
        if (state.maxDelay === null || obs.delay > state.maxDelay) state.maxDelay = obs.delay;
      }
      if (obs.snr !== null) state.snrs.push(obs.snr);
    }
  }

  let measuredTracksTotal = 0;
  let measuredMovingTracks = 0;
  const movingTrackDopplers = [];
  const movingTrackSnrs = [];
  for (const state of trackStates.values()) {
    ++measuredTracksTotal;
    if (!state.moving && state.minDelay !== null && state.maxDelay !== null &&
        (state.maxDelay - state.minDelay) >= MOVING_DELAY_DELTA_KM) {
      state.moving = true;
    }
    if (state.moving) {
      ++measuredMovingTracks;
      for (let i = 0; i < state.dopplers.length; ++i) movingTrackDopplers.push(state.dopplers[i]);
      for (let i = 0; i < state.snrs.length; ++i) movingTrackSnrs.push(state.snrs[i]);
    }
  }

  const framesTotal = ordered.length;
  let longestMeasuredRun = 0;
  let bestLaneRunRatio = 0;
  for (const laneRun of laneRuns.values()) {
    if (laneRun.max > longestMeasuredRun) longestMeasuredRun = laneRun.max;
    const ratio = laneRun.total > 0 ? laneRun.max / laneRun.total : 0;
    if (ratio > bestLaneRunRatio) bestLaneRunRatio = ratio;
  }
  const measuredFrameRatio = round4(measuredFrames / framesTotal);
  const coverageRatio = round4(framesComplete / framesTotal);
  const continuityScore = measuredFrames === 0
    ? 0
    : round4((0.55 * measuredFrameRatio + 0.45 * bestLaneRunRatio) * coverageRatio);

  const maxDetectionSnrDb = allDetectionSnrs.length
    ? round4(allDetectionSnrs.reduce((best, value) => value > best ? value : best, -Infinity))
    : null;
  const medianDetectionSnrDb = median(allDetectionSnrs);

  const medianPeakToNoiseDb = median(peakToNoiseValues);
  const medianMovingDopplerHz = median(movingTrackDopplers.length ? movingTrackDopplers : movingDetectionDopplers);
  const medianMovingSnrDb = median(movingTrackSnrs.length ? movingTrackSnrs : movingDetectionSnrs);
  const clutterScoreDb = medianMovingSnrDb !== null ? medianMovingSnrDb : medianPeakToNoiseDb;

  const evictedPending = count(extraCoverage.evicted_pending);
  const lateProducts = Math.max(frameLateCount, count(extraCoverage.late_products));
  const epochChanges = Math.max(Math.max(0, epochs.size - 1), count(extraCoverage.epoch_changes));
  const disconnects = count(extraCoverage.disconnects);
  const writeErrors = count(extraCoverage.write_errors);
  const gapCount = framesPartial + sampleGapCount;
  const isPartial = framesPartial > 0 || gapCount > 0 || evictedPending > 0 ||
    disconnects > 0 || writeErrors > 0;

  return {
    schema: RADAR_SUMMARY_SCHEMA,
    status: isPartial ? 'partial' : 'available',
    reason: isPartial ? 'partial_radar_product_coverage' : null,
    adsb_truth_only: true,
    measured_moving_tracks: measuredMovingTracks,
    measured_tracks_total: measuredTracksTotal,
    measured_tracking_points: measuredTrackingPoints,
    predicted_tracking_points: predictedTrackingPoints,
    matched_detections: matchedDetections,
    max_detection_snr_db: maxDetectionSnrDb,
    median_detection_snr_db: medianDetectionSnrDb,
    continuity: {
      longest_measured_run_frames: longestMeasuredRun,
      measured_frame_ratio: measuredFrameRatio,
      coverage_ratio: coverageRatio,
      score: continuityScore
    },
    clutter_separation: {
      available: clutterScoreDb !== null,
      median_peak_to_noise_db: medianPeakToNoiseDb,
      median_moving_doppler_hz: medianMovingDopplerHz,
      median_moving_snr_db: medianMovingSnrDb,
      score_db: clutterScoreDb
    },
    coverage: {
      frames_total: framesTotal,
      frames_with_detections: framesWithDetections,
      frames_with_tracks: framesWithTracks,
      frames_with_map_summary: framesWithMapSummary,
      frames_complete: framesComplete,
      frames_partial: framesPartial,
      gap_count: gapCount,
      evicted_pending: evictedPending,
      late_products: lateProducts,
      epoch_changes: epochChanges,
      disconnects,
      write_errors: writeErrors,
      epochs: [...epochs].sort(),
      lanes: [...lanes].sort(),
      receiver,
      first_input_sample: minSample !== null ? minSample.toString() : null,
      end_input_sample: maxSample !== null ? maxSample.toString() : null
    }
  };
}

function summarizeTimeline(timeline, extraCoverage = {}) {
  const existingCoverage = timeline?.radar_summary?.coverage || {};
  const mergedExtra = {
    evicted_pending: extraCoverage.evicted_pending ?? existingCoverage.evicted_pending ?? 0,
    late_products: extraCoverage.late_products ?? existingCoverage.late_products ?? 0,
    epoch_changes: extraCoverage.epoch_changes ?? existingCoverage.epoch_changes ?? 0,
    disconnects: extraCoverage.disconnects ?? existingCoverage.disconnects ?? 0,
    write_errors: extraCoverage.write_errors ?? existingCoverage.write_errors ?? 0,
    receiver: extraCoverage.receiver ?? timeline?.receiver ?? existingCoverage.receiver ?? null
  };
  if (!timeline || !Array.isArray(timeline.frames)) {
    return unavailableRadarSummary('no_saved_radar_products', mergedExtra);
  }
  const digests = [];
  for (const frame of timeline.frames) {
    if (isRadarProductFrame(frame)) digests.push(digestFrameForSummary(frame));
  }
  return summarizeDigests(digests, mergedExtra);
}

async function eventTruthAt(source, kind, timestamp) {
  if (!source || !Number.isFinite(timestamp)) throw new Error('Recording truth time is invalid');
  if (typeof source.getAt === 'function') return source.getAt(kind, timestamp);
  if (typeof source.get === 'function') return source.get(kind);
  throw new Error('Recording truth source is unavailable');
}

class RecordingTimeline {
  constructor({maxAgeMs = 30000, maxPending = 128, maxPendingAgeMs = 15000, io = fs} = {}) {
    this.maxAgeMs = maxAgeMs;
    this.maxPending = Math.max(1, Number.isInteger(maxPending) ? maxPending : 128);
    this.maxPendingAgeMs = Math.max(100, Number.isFinite(maxPendingAgeMs) ? maxPendingAgeMs : 15000);
    this.io = io;
    this.frames = [];
    this.pending = new Set();
    this.reservations = [];
    this.cache = {file: '', mtimeMs: 0, size: 0, value: null};
    this.manual = null;
    this.coherentFrames = [];
    this.coherentBytes = 0;
    this.coherentEvicted = 0;
    this.manualIdentityEvictions = 0;
    this.pendingProducts = new Map();
    this.emittedIndex = new Map();
    this.lastEpochByLane = new Map();
    this.latestEmittedTsByLane = new Map();
    this.faultEvents = [];
    this.stats = {
      joined_out_of_order: 0,
      late_products: 0,
      evicted_pending: 0,
      epoch_changes: 0,
      disconnects: 0,
      write_errors: 0
    };
  }

  recordFault(kind, at = Date.now()) {
    if (Object.hasOwn(this.stats, kind)) ++this.stats[kind];
    this.faultEvents.push({kind, at: Number.isFinite(at) ? at : Date.now()});
    while (this.faultEvents.length > 512) this.faultEvents.shift();
  }

  windowCoverage(startMs, endMs, extra = {}) {
    const counts = {evicted_pending: 0, late_products: 0, epoch_changes: 0, disconnects: 0, write_errors: 0};
    for (const event of this.faultEvents) {
      if (event.at >= startMs && event.at <= endMs && Object.hasOwn(counts, event.kind)) {
        ++counts[event.kind];
      }
    }
    for (const key of Object.keys(counts)) {
      if (Number.isSafeInteger(extra[key]) && extra[key] > 0) counts[key] += extra[key];
    }
    return counts;
  }

  coverageSnapshot(baseline = null) {
    const diff = key => Math.max(0, this.stats[key] - (baseline?.[key] || 0));
    return {
      evicted_pending: diff('evicted_pending'),
      late_products: diff('late_products'),
      epoch_changes: diff('epoch_changes'),
      disconnects: diff('disconnects'),
      write_errors: diff('write_errors')
    };
  }

  track(timestamp, promise) {
    const item = {timestamp, promise: null};
    item.promise = Promise.resolve(promise).finally(() => this.pending.delete(item));
    this.pending.add(item);
    return item.promise;
  }

  async settle(startMs, endMs) {
    for (;;) {
      const relevant = [...this.pending].filter(item =>
        item.timestamp >= startMs && item.timestamp <= endMs);
      if (!relevant.length) return;
      await Promise.allSettled(relevant.map(item => item.promise));
    }
  }

  reserve(startMs, endMs, now = Date.now()) {
    if (!Number.isFinite(startMs) || !Number.isFinite(endMs) || endMs < startMs) return;
    const frames = this.frames.filter(frame =>
      frame.timestamp_ms >= startMs && frame.timestamp_ms <= endMs);
    for (const existing of this.reservations) {
      if (startMs <= existing.endMs && endMs >= existing.startMs) {
        for (const frame of existing.frames) {
          if (frame.timestamp_ms >= startMs && frame.timestamp_ms <= endMs) frames.push(frame);
        }
      }
    }
    const unique = new Map();
    for (const frame of frames) unique.set(frameIdentity(frame), frame);
    this.reservations.push({startMs, endMs, createdAt: now, frames: [...unique.values()]});
    const cutoff = now - Math.max(this.maxAgeMs * 4, 120000);
    this.reservations = this.reservations.filter(item => item.createdAt >= cutoff);
    while (this.reservations.length > 64) this.reservations.shift();
  }

  add(frame, now = Date.now()) {
    if (!Number.isSafeInteger(frame?.timestamp_ms) || frame.timestamp_ms < 0) return;
    this.frames.push(frame);
    while (this.frames.length > 1 && this.frames[0].timestamp_ms < now - this.maxAgeMs)
      this.frames.shift();
    for (const reservation of this.reservations)
      if (frame.timestamp_ms >= reservation.startMs && frame.timestamp_ms <= reservation.endMs)
        reservation.frames.push(frame);
    if (this.manual && frame.timestamp_ms >= this.manual.startMs)
      this.writeManualFrame(this.manual, frame);
  }

  writeManualFrame(manual, frame) {
    if (!manual || manual.error) return;
    // Acquisition completion may arrive out of event-time order. Retain it;
    // source samples and event time, not write order, identify the CPI.
    const key = frameIdentity(frame);
    if (manual.identities.has(key)) return;
    manual.identities.set(key, frame.timestamp_ms);
    while (manual.identities.size > 32768) {
      manual.identities.delete(manual.identities.keys().next().value);
      ++this.manualIdentityEvictions;
    }
    if (frame.timestamp_ms > manual.latestTimestamp) {
      manual.latestTimestamp = frame.timestamp_ms;
      for (const [identity, timestamp] of manual.identities)
        if (timestamp < frame.timestamp_ms - this.maxAgeMs) manual.identities.delete(identity);
    }
    if (isRadarProductFrame(frame) && manual.summaryDigests.length < MAX_SUMMARY_DIGEST_FRAMES) {
      manual.summaryDigests.push(digestFrameForSummary(frame));
    }
    try {
      manual.gzip.write(`${JSON.stringify({type: 'frame', value: frame})}\n`);
    } catch (error) {
      manual.error ||= error;
      this.recordFault('write_errors', frame.timestamp_ms);
    }
  }

  buildJoinKey({receiver, illuminator, lineage, timestamp_ms}) {
    const rx = receiver || '';
    if (lineage.lineage_available) {
      return `sample|${rx}|${illuminator}|${lineage.capture_epoch ?? ''}|${lineage.first_input_sample}|${lineage.end_input_sample}`;
    }
    return `time|${rx}|${illuminator}|${timestamp_ms}`;
  }

  noteEpoch(laneScope, captureEpoch, now = Date.now(), eventAt = now) {
    if (captureEpoch === null) return;
    const previous = this.lastEpochByLane.get(laneScope);
    if (previous !== undefined && previous !== captureEpoch) {
      this.recordFault('epoch_changes', eventAt);
      this.flushPending({laneScope, excludeEpoch: captureEpoch, now});
    }
    this.lastEpochByLane.set(laneScope, captureEpoch);
  }

  expirePending(now = Date.now()) {
    for (const [key, entry] of this.pendingProducts) {
      if (now - entry.createdAt > this.maxPendingAgeMs) {
        this.pendingProducts.delete(key);
        this.emitJoinedEntry(entry, now);
      }
    }
  }

  emitJoinedEntry(entry, now = Date.now()) {
    const present = {
      map_summary: Boolean(entry.products.map_summary),
      detections: Boolean(entry.products.detections),
      tracks: Boolean(entry.products.tracks)
    };
    const missing = missingSlots(entry.expected, present);
    const frame = {
      timestamp_ms: entry.timestamp_ms,
      illuminator: entry.illuminator,
      receiver: entry.receiver,
      capture_epoch: entry.capture_epoch,
      first_input_sample: entry.first_input_sample,
      end_input_sample: entry.end_input_sample,
      ...(entry.input_samples_per_output !== null ? {input_samples_per_output: entry.input_samples_per_output} : {}),
      truth: {
        aircraft: entry.truth.aircraft ?? null,
        delay_doppler: entry.truth.delay_doppler ?? null
      },
      products: {
        map: null,
        map_summary: entry.products.map_summary ?? null,
        detections: entry.products.detections ?? null,
        tracks: entry.products.tracks ?? null,
        doppler_window: entry.doppler_window ?? 'unknown',
        atsc_reference: entry.atsc_reference ?? null,
        fm_hd_reference: entry.fm_hd_reference ?? null
      },
      coverage: {
        present,
        missing,
        lineage_available: entry.lineage_available,
        joined_out_of_order: entry.joined_out_of_order,
        late_arrival: entry.late_arrival
      }
    };
    if (entry.joined_out_of_order) ++this.stats.joined_out_of_order;
    this.emittedIndex.set(entry.key, {frame, emittedAt: now, timestamp_ms: entry.timestamp_ms, expected: entry.expected});
    while (this.emittedIndex.size > MAX_EMITTED_INDEX) {
      this.emittedIndex.delete(this.emittedIndex.keys().next().value);
    }
    const prevTs = this.latestEmittedTsByLane.get(entry.laneScope);
    if (prevTs === undefined || entry.timestamp_ms > prevTs) {
      this.latestEmittedTsByLane.set(entry.laneScope, entry.timestamp_ms);
    }
    this.add(frame, now);
    return frame;
  }

  acceptRadarProduct(kind, payload, options = {}) {
    const slot = normalizeProductKind(kind);
    if (!slot) return null;
    let parsed = payload;
    if (typeof parsed === 'string') {
      try { parsed = JSON.parse(parsed); } catch (_) { return null; }
    }
    if (!parsed || typeof parsed !== 'object') return null;
    const now = Number.isFinite(options.now) ? options.now : Date.now();
    this.expirePending(now);
    const timestamp_ms = Number.isSafeInteger(options.timestamp_ms) && options.timestamp_ms >= 0
      ? options.timestamp_ms
      : frameTimestampMs(parsed);
    if (timestamp_ms === null) return null;
    const illuminator = typeof options.illuminator === 'string' && options.illuminator
      ? options.illuminator
      : (typeof options.lane === 'string' && options.lane
        ? options.lane
        : (typeof parsed.illuminator_id === 'string' && parsed.illuminator_id ? parsed.illuminator_id : 'primary'));
    const receiver = typeof options.receiver === 'string' && options.receiver ? options.receiver : null;
    const lineage = extractLineage(parsed, options);
    const laneScope = `${receiver || ''}|${illuminator}`;
    this.noteEpoch(laneScope, lineage.capture_epoch, now, timestamp_ms);
    const key = this.buildJoinKey({receiver, illuminator, lineage, timestamp_ms});
    const compact = slot === 'map_summary'
      ? compactMapSummary(parsed)
      : slot === 'detections'
        ? compactDetections(parsed)
        : compactTracks(parsed);
    if (!compact) return null;
    const expected = normalizeExpected(options.expectedProducts);
    expected[slot] = true;

    const alreadyEmitted = this.emittedIndex.get(key);
    if (alreadyEmitted) {
      this.recordFault('late_products', timestamp_ms);
      const emittedFrame = alreadyEmitted.frame;
      if (emittedFrame && emittedFrame.products) {
        if (!emittedFrame.products[slot]) emittedFrame.products[slot] = compact;
        emittedFrame.coverage.present[slot] = true;
        const mergedExpected = {
          map_summary: alreadyEmitted.expected.map_summary || expected.map_summary,
          detections: alreadyEmitted.expected.detections || expected.detections,
          tracks: alreadyEmitted.expected.tracks || expected.tracks
        };
        alreadyEmitted.expected = mergedExpected;
        emittedFrame.coverage.missing = missingSlots(mergedExpected, emittedFrame.coverage.present);
        emittedFrame.coverage.late_arrival = true;
        emittedFrame.coverage.joined_out_of_order = true;
      }
      return emittedFrame || null;
    }

    let entry = this.pendingProducts.get(key);
    const stageOrder = STAGE_ORDER[slot];
    const latestEmittedTs = this.latestEmittedTsByLane.get(laneScope);
    if (!entry) {
      const isLate = latestEmittedTs !== undefined && timestamp_ms < latestEmittedTs - this.maxPendingAgeMs;
      if (isLate) this.recordFault('late_products', timestamp_ms);
      entry = {
        key,
        laneScope,
        timestamp_ms,
        illuminator,
        receiver,
        capture_epoch: lineage.capture_epoch,
        first_input_sample: lineage.first_input_sample,
        end_input_sample: lineage.end_input_sample,
        lineage_available: lineage.lineage_available,
        input_samples_per_output: finiteOrNull(options.input_samples_per_output ?? parsed.input_samples_per_output),
        doppler_window: options.doppler_window ?? parsed.doppler_window ?? 'unknown',
        atsc_reference: options.atsc_reference ?? parsed.atsc_reference ?? null,
        fm_hd_reference: options.fm_hd_reference ?? parsed.fm_hd_reference ?? null,
        truth: {
          aircraft: options.truth?.aircraft ?? options.aircraft ?? null,
          delay_doppler: options.truth?.delay_doppler ?? options.delay_doppler ?? null
        },
        products: {map_summary: null, detections: null, tracks: null},
        expected,
        maxStageOrder: stageOrder,
        joined_out_of_order: latestEmittedTs !== undefined && timestamp_ms < latestEmittedTs,
        late_arrival: isLate,
        createdAt: now
      };
      this.pendingProducts.set(key, entry);
      while (this.pendingProducts.size > this.maxPending) {
        const oldestKey = this.pendingProducts.keys().next().value;
        if (oldestKey === key) break;
        const evicted = this.pendingProducts.get(oldestKey);
        this.pendingProducts.delete(oldestKey);
        this.recordFault('evicted_pending', evicted.timestamp_ms);
        this.emitJoinedEntry(evicted, now);
      }
    } else {
      if (stageOrder < entry.maxStageOrder) entry.joined_out_of_order = true;
      if (stageOrder > entry.maxStageOrder) entry.maxStageOrder = stageOrder;
      entry.expected.map_summary = entry.expected.map_summary || expected.map_summary;
      entry.expected.detections = entry.expected.detections || expected.detections;
      entry.expected.tracks = entry.expected.tracks || expected.tracks;
      if (options.doppler_window && entry.doppler_window === 'unknown') entry.doppler_window = options.doppler_window;
      if (options.atsc_reference && !entry.atsc_reference) entry.atsc_reference = options.atsc_reference;
      if (options.fm_hd_reference && !entry.fm_hd_reference) entry.fm_hd_reference = options.fm_hd_reference;
      if (options.truth?.aircraft && !entry.truth.aircraft) entry.truth.aircraft = options.truth.aircraft;
      if (options.truth?.delay_doppler && !entry.truth.delay_doppler) entry.truth.delay_doppler = options.truth.delay_doppler;
    }

    entry.products[slot] = compact;
    const present = {
      map_summary: Boolean(entry.products.map_summary),
      detections: Boolean(entry.products.detections),
      tracks: Boolean(entry.products.tracks)
    };
    if (missingSlots(entry.expected, present).length === 0) {
      this.pendingProducts.delete(key);
      return this.emitJoinedEntry(entry, now);
    }
    return null;
  }

  addRadarProduct(kind, payload, options = {}) {
    return this.acceptRadarProduct(kind, payload, options);
  }

  acceptPrimaryProduct(kind, payload, options = {}) {
    return this.acceptRadarProduct(kind, payload, {illuminator: 'primary', ...options});
  }

  attachTruth({illuminator = 'primary', timestamp_ms, timestamp, capture_epoch, first_input_sample,
      end_input_sample, input_lineage, aircraft = null, delay_doppler = null} = {}) {
    const ts = Number.isSafeInteger(timestamp_ms) ? timestamp_ms : timestamp;
    if (!Number.isSafeInteger(ts) || ts < 0 || typeof illuminator !== 'string' || !illuminator) return false;
    if (aircraft === null && delay_doppler === null) return false;
    const lineage = extractLineage({capture_epoch, first_input_sample, end_input_sample, input_lineage});
    let attached = false;
    let updatedPending = false;
    const matches = item => {
      if (item.illuminator !== illuminator) return false;
      if (lineage.lineage_available && item.first_input_sample !== null && item.end_input_sample !== null) {
        return item.first_input_sample === lineage.first_input_sample &&
          item.end_input_sample === lineage.end_input_sample &&
          (lineage.capture_epoch === null || item.capture_epoch === null ||
            item.capture_epoch === lineage.capture_epoch);
      }
      return item.timestamp_ms === ts;
    };
    for (const entry of this.pendingProducts.values()) {
      if (matches(entry)) {
        entry.truth.aircraft = aircraft ?? entry.truth.aircraft;
        entry.truth.delay_doppler = delay_doppler ?? entry.truth.delay_doppler;
        attached = true;
        updatedPending = true;
      }
    }
    const updateFrame = frame => {
      if (frame.kind === 'coherent-fate' || frame.kind === 'truth' || !matches(frame)) return;
      frame.truth ||= {aircraft: null, delay_doppler: null};
      frame.truth.aircraft = aircraft ?? frame.truth.aircraft;
      frame.truth.delay_doppler = delay_doppler ?? frame.truth.delay_doppler;
      attached = true;
    };
    for (const frame of this.frames) updateFrame(frame);
    for (const reservation of this.reservations) {
      for (const frame of reservation.frames) updateFrame(frame);
    }
    // Manual recordings stream radar products synchronously as they arrive;
    // when delayed ADS-B truth resolves later for ANY illuminator, append a
    // compact truth record merged back on load without duplicating products.
    if (this.manual && !updatedPending && ts >= this.manual.startMs) {
      this.writeManualFrame(this.manual, {
        kind: 'truth',
        timestamp_ms: ts,
        illuminator,
        capture_epoch: lineage.capture_epoch,
        first_input_sample: lineage.first_input_sample,
        end_input_sample: lineage.end_input_sample,
        truth: {aircraft, delay_doppler}
      });
    }
    return attached;
  }

  flushPending({startMs = -Infinity, endMs = Infinity, lane = null, laneScope = null,
      excludeEpoch = null, now = Date.now()} = {}) {
    const flushed = [];
    for (const [key, entry] of [...this.pendingProducts.entries()]) {
      if (entry.timestamp_ms < startMs || entry.timestamp_ms > endMs) continue;
      if (lane !== null && entry.illuminator !== lane) continue;
      if (laneScope !== null && entry.laneScope !== laneScope) continue;
      if (excludeEpoch !== null && entry.capture_epoch === excludeEpoch) continue;
      this.pendingProducts.delete(key);
      flushed.push(this.emitJoinedEntry(entry, now));
    }
    return flushed;
  }

  noteDisconnect(source = 'primary', now = Date.now()) {
    this.recordFault('disconnects', now);
    if (source === 'illuminator') return this.flushPending({now});
    if (['primary', 'map', 'detection', 'track', 'tracker'].includes(source)) {
      return this.flushPending({lane: 'primary', now});
    }
    return this.flushPending({lane: source, now});
  }

  addIlluminator(frame, now = Date.now()) {
    if (!frame || typeof frame.illuminator !== 'string') return null;
    if (!Number.isSafeInteger(frame.timestamp_ms) || frame.timestamp_ms < 0) return null;
    const receiver = typeof frame.receiver === 'string' && frame.receiver ? frame.receiver : null;
    const embeddedLineage = frame.input_lineage ?? frame.tracks?.input_lineage ??
      frame.detections?.input_lineage ?? frame.map?.input_lineage ?? null;
    const lineage = extractLineage(frame, {input_lineage: embeddedLineage});
    const laneScope = `${receiver || ''}|${frame.illuminator}`;
    this.noteEpoch(laneScope, lineage.capture_epoch, now, frame.timestamp_ms);
    const mapSum = compactMapSummary(frame.map);
    const det = compactDetections(frame.detections);
    const trk = compactTracks(frame.tracks);
    const expected = normalizeExpected(frame.expectedProducts);
    const present = {
      map_summary: Boolean(mapSum),
      detections: Boolean(det),
      tracks: Boolean(trk)
    };
    const missing = missingSlots(expected, present);
    const inputSamplesPerOutput = finiteOrNull(frame.input_samples_per_output);
    const record = {
      timestamp_ms: frame.timestamp_ms,
      illuminator: frame.illuminator,
      receiver,
      capture_epoch: lineage.capture_epoch,
      first_input_sample: lineage.first_input_sample,
      end_input_sample: lineage.end_input_sample,
      ...(inputSamplesPerOutput !== null ? {input_samples_per_output: inputSamplesPerOutput} : {}),
      truth: {
        aircraft: frame.aircraft ?? null,
        delay_doppler: frame.delay_doppler ?? null
      },
      // Delay-Doppler matrices are deterministic products of the full-passband
      // IQ and replay profile. Do not duplicate every large matrix once per
      // lane in the timeline; replay regenerates them.
      products: {
        map: null,
        map_summary: mapSum,
        detections: det,
        tracks: trk,
        doppler_window: frame.doppler_window ?? 'unknown',
        atsc_reference: frame.atsc_reference ?? null,
        fm_hd_reference: frame.fm_hd_reference ?? null
      },
      coverage: {
        present,
        missing,
        lineage_available: lineage.lineage_available,
        joined_out_of_order: false,
        late_arrival: false
      }
    };
    const prevTs = this.latestEmittedTsByLane.get(laneScope);
    if (prevTs === undefined || frame.timestamp_ms > prevTs) {
      this.latestEmittedTsByLane.set(laneScope, frame.timestamp_ms);
    }
    this.add(record, now);
    return record;
  }

  addCoherentFate(receipt, now = Date.now()) {
    this.add({kind: 'coherent-fate', timestamp_ms: receipt.timestamp_ms,
      illuminator: receipt.channel, capture_epoch: receipt.lineage.capture_epoch_exact,
      first_input_sample: receipt.lineage.first_input_sample_exact,
      end_input_sample: receipt.lineage.end_input_sample_exact,
      products: {coherent_fate: receipt}}, now);
    const frame = this.frames.at(-1), bytes = Buffer.byteLength(JSON.stringify(frame));
    this.coherentFrames.push({frame, bytes}); this.coherentBytes += bytes;
    while (this.coherentFrames.length > 128 || this.coherentBytes > 8 * 1024 * 1024 ||
        this.coherentFrames[0]?.frame.timestamp_ms < now - this.maxAgeMs) {
      const expired = this.coherentFrames.shift(); this.coherentBytes -= expired.bytes;
      const index = this.frames.indexOf(expired.frame);
      if (index >= 0) this.frames.splice(index, 1);
      ++this.coherentEvicted;
    }
  }

  coherentRetention() {
    return {maximum_frames: 128, maximum_json_bytes: 8 * 1024 * 1024,
      retained_frames: this.coherentFrames.length, retained_json_bytes: this.coherentBytes,
      evicted_preroll_frames: this.coherentEvicted, maximum_manual_identities: 32768,
      manual_identity_evictions: this.manualIdentityEvictions,
      identity_eviction: 'oldest_insertion_allows_duplicate_old_rows_never_suppresses_new_rows'};
  }

  async writeRadarSummary(file, summary) {
    if (!file || summary?.schema !== RADAR_SUMMARY_SCHEMA) return null;
    const output = `${file}.radar-summary.json`;
    const temporary = `${output}.tmp-${process.pid}-${Date.now()}-${Math.random().toString(16).slice(2, 8)}`;
    try {
      await this.io.promises.writeFile(temporary, `${JSON.stringify(summary)}\n`, {mode: 0o640});
      await this.io.promises.rename(temporary, output);
      return output;
    } catch (_) {
      this.recordFault('write_errors', Date.now());
      try { await this.io.promises.unlink(temporary); } catch (__) {}
      return null;
    }
  }

  loadRadarSummary(file) {
    if (!file) return null;
    try {
      const filename = `${file}.radar-summary.json`;
      const stat = this.io.statSync(filename);
      if (!stat.isFile() || stat.size > 4 * 1024 * 1024) return null;
      const value = JSON.parse(this.io.readFileSync(filename, 'utf8'));
      return value?.schema === RADAR_SUMMARY_SCHEMA ? value : null;
    } catch (_) { return null; }
  }

  start(file, startMs, metadata = {}) {
    if (!file || !Number.isFinite(startMs)) return;
    if (this.manual?.file === file) return;
    if (this.manual) void this.stop(this.manual.file, Date.now());
    const output = `${file}.timeline.jsonl.gz`;
    const temporary = `${output}.tmp-${process.pid}-${Date.now()}`;
    let destination, gzip;
    try {
      destination = this.io.createWriteStream(temporary, {mode: 0o640});
      gzip = zlib.createGzip({level: 6});
      gzip.pipe(destination);
      gzip.write(`${JSON.stringify({type: 'header', value: {
        schema: 'vectorwarp-recording-timeline-v2', start_ms: startMs, ...metadata}})}\n`);
    } catch (_) {
      this.recordFault('write_errors', startMs);
      try { destination?.destroy(); } catch (__) {}
      try { gzip?.destroy(); } catch (__) {}
      return;
    }
    const manual = {
      file, output, temporary, destination, gzip, startMs,
      identities: new Map(), latestTimestamp: -1, metadata, error: null,
      summaryDigests: []
    };
    const failed = error => { manual.error ||= error; };
    destination.on('error', failed);
    gzip.on('error', error => { failed(error); destination.destroy(error); });
    this.manual = manual;
    for (const frame of this.frames)
      if (frame.timestamp_ms >= startMs) this.writeManualFrame(manual, frame);
  }

  async stop(file, endMs = Date.now()) {
    const manual = this.manual;
    if (!manual || (file && manual.file !== file)) return null;
    this.flushPending({startMs: manual.startMs, now: endMs});
    this.manual = null;
    const stopEnd = Math.max(endMs, manual.latestTimestamp >= 0 ? manual.latestTimestamp : endMs);
    const radar_summary = summarizeDigests(manual.summaryDigests, {
      receiver: manual.metadata?.receiver ?? null,
      ...this.windowCoverage(manual.startMs, stopEnd)
    });
    if (!manual.error) {
      try {
        manual.gzip.write(`${JSON.stringify({type: 'footer', value: {
          end_ms: endMs, radar_summary, coherent_retention: this.coherentRetention()}})}\n`);
      } catch (error) {
        manual.error ||= error;
      }
    }
    const completed = manual.destination.closed ? Promise.resolve() :
      new Promise(resolve => manual.destination.once('close', resolve));
    try { manual.gzip.end(); } catch (error) { manual.error ||= error; }
    let output = null;
    try {
      await completed;
      if (manual.error) throw manual.error;
      await this.io.promises.rename(manual.temporary, manual.output);
      this.cache = {file: '', mtimeMs: 0, size: 0, value: null};
      output = manual.output;
    } catch (_) {
      this.recordFault('write_errors', endMs);
      try { await this.io.promises.unlink(manual.temporary); } catch (__) {}
    }
    const summaryWithErrors = output
      ? radar_summary
      : summarizeDigests(manual.summaryDigests, {
        receiver: manual.metadata?.receiver ?? null,
        ...this.windowCoverage(manual.startMs, stopEnd)
      });
    await this.writeRadarSummary(manual.file, summaryWithErrors);
    return output;
  }

  async write(file, startMs, endMs, metadata = {}) {
    if (!file || !Number.isFinite(startMs) || !Number.isFinite(endMs)) return null;
    this.flushPending({startMs, endMs});
    const combined = [...this.frames];
    for (const reservation of this.reservations) {
      if (startMs <= reservation.endMs && endMs >= reservation.startMs) {
        combined.push(...reservation.frames);
      }
    }
    const unique = new Map();
    for (const frame of combined) {
      if (frame.timestamp_ms >= startMs && frame.timestamp_ms <= endMs) {
        unique.set(frameIdentity(frame), frame);
      }
    }
    const frames = [...unique.values()].sort((a, b) => a.timestamp_ms - b.timestamp_ms);
    const extraCoverage = {
      receiver: metadata.receiver ?? null,
      ...this.windowCoverage(startMs, endMs)
    };
    const radar_summary = summarizeTimeline({frames, receiver: metadata.receiver ?? null}, extraCoverage);
    const value = {
      schema: 'vectorwarp-recording-timeline-v2',
      start_ms: startMs,
      end_ms: endMs,
      ...metadata,
      radar_summary,
      frames
    };
    const output = `${file}.timeline.json`;
    const temporary = `${output}.tmp-${process.pid}-${Date.now()}-${Math.random().toString(16).slice(2, 8)}`;
    let written = null;
    let writeErrors = 0;
    try {
      await this.io.promises.writeFile(temporary, `${JSON.stringify(value)}\n`, {mode: 0o640});
      await this.io.promises.rename(temporary, output);
      written = output;
    } catch (_) {
      ++writeErrors;
      this.recordFault('write_errors', Date.now());
      try { await this.io.promises.unlink(temporary); } catch (__) {}
    }
    this.cache = {file: '', mtimeMs: 0, size: 0, value: null};
    const finalSummary = written
      ? radar_summary
      : summarizeTimeline({frames, receiver: metadata.receiver ?? null}, {
        receiver: metadata.receiver ?? null,
        ...this.windowCoverage(startMs, endMs, {write_errors: writeErrors})
      });
    await this.writeRadarSummary(file, finalSummary);
    return written;
  }

  async writeReplayProfile(file, profile) {
    if (!file || profile?.schema !== 'vectorwarp-replay-profile-v2') return null;
    const output = `${file}.replay.json`;
    const temporary = `${output}.tmp-${process.pid}-${Date.now()}-${Math.random().toString(16).slice(2, 8)}`;
    try {
      await this.io.promises.writeFile(temporary, `${JSON.stringify(profile)}\n`, {mode: 0o640});
      await this.io.promises.rename(temporary, output);
      return output;
    } catch (_) {
      this.recordFault('write_errors', Date.now());
      try { await this.io.promises.unlink(temporary); } catch (__) {}
      return null;
    }
  }

  loadReplayProfile(file) {
    if (!file) return null;
    try {
      const filename = `${file}.replay.json`, stat = this.io.statSync(filename);
      if (!stat.isFile() || stat.size > 4 * 1024 * 1024) return null;
      const value = JSON.parse(this.io.readFileSync(filename, 'utf8'));
      return value?.schema === 'vectorwarp-replay-profile-v2' ? value : null;
    } catch (_) { return null; }
  }

  has(file) {
    if (!file) return false;
    try { return this.io.statSync(`${file}.timeline.json`).isFile(); } catch (_) {}
    try { return this.io.statSync(`${file}.timeline.jsonl.gz`).isFile(); } catch (_) {}
    return false;
  }

  loadFile(filename, maxBytes = 256 * 1024 * 1024) {
    if (!filename) return null;
    try {
      const stat = this.io.statSync(filename);
      if (!stat.isFile() || stat.size > maxBytes) return null;
      if (this.cache.file === filename && this.cache.mtimeMs === stat.mtimeMs &&
          this.cache.size === stat.size) return this.cache.value;
      let value;
      if (filename.endsWith('.gz')) {
        const text = zlib.gunzipSync(this.io.readFileSync(filename),
          {maxOutputLength: 512 * 1024 * 1024}).toString('utf8');
        value = {frames: []};
        const byInterval = new Map();
        const byTime = new Map();
        const intervalKey = item => `${item.illuminator ?? ''}\0${item.capture_epoch ?? ''}\0${item.first_input_sample}\0${item.end_input_sample}`;
        const timeKey = item => `${item.illuminator ?? ''}\0${item.timestamp_ms}`;
        for (const line of text.trim().split('\n')) {
          if (!line) continue;
          const entry = JSON.parse(line);
          if (entry.type === 'header') Object.assign(value, entry.value);
          else if (entry.type === 'frame') {
            const frame = entry.value;
            if (frame?.kind === 'truth' && frame.truth) {
              const hasInterval = frame.first_input_sample !== null && frame.end_input_sample !== null;
              const target = hasInterval
                ? (byInterval.get(intervalKey(frame)) || byInterval.get(`${frame.illuminator ?? ''}\0\0${frame.first_input_sample}\0${frame.end_input_sample}`))
                : byTime.get(timeKey(frame));
              if (target) {
                target.truth ||= {aircraft: null, delay_doppler: null};
                target.truth.aircraft = frame.truth.aircraft ?? target.truth.aircraft;
                target.truth.delay_doppler = frame.truth.delay_doppler ?? target.truth.delay_doppler;
              } else {
                value.frames.push({timestamp_ms: frame.timestamp_ms, illuminator: frame.illuminator, truth: frame.truth});
              }
            } else {
              value.frames.push(frame);
              if (frame && frame.kind !== 'coherent-fate' && frame.kind !== 'truth') {
                if (frame.first_input_sample !== null && frame.end_input_sample !== null) {
                  byInterval.set(intervalKey(frame), frame);
                  byInterval.set(`${frame.illuminator ?? ''}\0\0${frame.first_input_sample}\0${frame.end_input_sample}`, frame);
                }
                byTime.set(timeKey(frame), frame);
              }
            }
          } else if (entry.type === 'footer') Object.assign(value, entry.value);
        }
      } else value = JSON.parse(this.io.readFileSync(filename, 'utf8'));
      if (!['vectorwarp-recording-timeline-v1', 'vectorwarp-recording-timeline-v2'].includes(value?.schema) ||
          !Array.isArray(value.frames)) return null;
      this.cache = {file: filename, mtimeMs: stat.mtimeMs, size: stat.size, value};
      return value;
    } catch (_) { return null; }
  }

  load(file) {
    let filename = `${file}.timeline.json`;
    try {
      if (!this.io.existsSync(filename)) filename = `${file}.timeline.jsonl.gz`;
      return this.loadFile(filename);
    } catch (_) { return null; }
  }

  at(file, positionSamples, sampleRate, kind, illuminator) {
    const timeline = this.load(file); if (!timeline || !(sampleRate > 0)) return null;
    const timestamp = timeline.start_ms + positionSamples * 1000 / sampleRate;
    const extract = frame => {
      if (illuminator !== undefined) {
        if (kind === 'aircraft' || kind === 'delay_doppler') return frame.truth?.[kind] ?? null;
        return frame.products?.[kind] ?? null;
      }
      if (kind === 'aircraft' || kind === 'delay_doppler') {
        return frame[kind] ?? frame.truth?.[kind] ?? null;
      }
      return frame[kind] ?? frame.products?.[kind] ?? null;
    };
    let selected = null;
    let selectedValue = null;
    for (const frame of timeline.frames) {
      if (frame.timestamp_ms > timestamp) continue;
      if ((kind === 'coherent_fate') !== (frame.kind === 'coherent-fate')) continue;
      if (illuminator === undefined) {
        if (frame.illuminator !== undefined && frame.illuminator !== 'primary') continue;
      } else if (frame.illuminator !== illuminator) continue;
      const value = extract(frame);
      if (!selected || frame.timestamp_ms > selected.timestamp_ms ||
          (frame.timestamp_ms === selected.timestamp_ms && selectedValue === null && value !== null)) {
        selected = frame;
        selectedValue = value;
      }
    }
    return selected ? selectedValue : null;
  }
}

module.exports = {
  RecordingTimeline,
  eventTruthAt,
  summarizeTimeline,
  unavailableRadarSummary,
  compactMapSummary,
  compactDetections,
  compactTracks,
  isRadarProductFrame,
  RADAR_SUMMARY_SCHEMA
};
