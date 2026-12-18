'use strict';
const {geographicConfig, geographicContext} = require('./replay-geographic-sites');

const finite = value => typeof value !== 'boolean' && value !== null && value !== '' && value !== undefined &&
  Number.isFinite(Number(value));
const clone = value => value === undefined ? undefined : JSON.parse(JSON.stringify(value));

function compactTrack(track) {
  if (!track || typeof track !== 'object') return null;
  const state = String(track.state || '').toUpperCase();
  if (!['ACTIVE', 'CONFIRMED', 'COASTING', 'ASSOCIATED'].includes(state) ||
      track.delay === null || track.doppler === null ||
      !finite(track.delay) || !finite(track.doppler) || track.id === undefined || track.id === null ||
      track.delay_sigma_bins !== undefined &&
        (!finite(track.delay_sigma_bins) || Number(track.delay_sigma_bins) < 0))
    return null;
  return {id: String(track.id), state, delay: Number(track.delay), doppler: Number(track.doppler),
    n: Number(track.n) || 0,
    ...(finite(track.delay_sigma_bins) ? {delay_sigma_bins: Number(track.delay_sigma_bins)} : {}),
    ...(track.false_alarm !== undefined ? {false_alarm: clone(track.false_alarm)} : {}),
    ...(track.false_alarm_probability !== undefined ?
      {false_alarm_probability: clone(track.false_alarm_probability)} : {}),
    ...(track.pfa !== undefined ? {pfa: clone(track.pfa)} : {}),
    ...(track.measured !== undefined ? {measured: Boolean(track.measured)} : {}),
    ...(typeof track.source === 'string' ? {source: track.source} : {}),
    ...(track.measurement_evidence !== undefined ?
      {measurement_evidence: clone(track.measurement_evidence)} : {}),
    ...(track.provenance !== undefined ? {provenance: clone(track.provenance)} : {})};
}

function lineage(frame, timestamp) {
  const event = frame?.tracks?.eventTime || frame?.eventTime || null;
  const topNative = frame?.input_lineage;
  const trkNative = frame?.tracks?.input_lineage;
  const exact = value => typeof value === 'string' && /^\d+$/.test(value) &&
    BigInt(value) < 2n ** 64n ? value :
    Number.isSafeInteger(value) && value >= 0 ? String(value) : null;
  const parseNative = nat => {
    if (!nat || nat.available !== true) return {present: false};
    const ep = exact(nat.captureEpochExact), st = exact(nat.firstInputSampleExact), en = exact(nat.endInputSampleExact);
    if (!ep || !st || !en || BigInt(en) <= BigInt(st)) return {present: true, valid: false};
    return {present: true, valid: true, epoch: ep, first: st, end: en};
  };
  const pTop = parseNative(topNative), pTrk = parseNative(trkNative);
  if ((pTop.present && !pTop.valid) || (pTrk.present && !pTrk.valid) ||
      (pTop.present && pTrk.present && (pTop.epoch !== pTrk.epoch || pTop.first !== pTrk.first || pTop.end !== pTrk.end))) {
    return {epoch: null, first_sample: null, end_sample: null, frame_timestamp: timestamp, event_time: clone(event)};
  }
  const nat = pTop.present ? pTop : (pTrk.present ? pTrk : null);
  if (nat) {
    const nullLineage = {epoch: null, first_sample: null, end_sample: null, frame_timestamp: timestamp, event_time: clone(event)};
    const natEp = BigInt(nat.epoch), natFirst = BigInt(nat.first), natEnd = BigInt(nat.end);
    const MAX_SAFE_BIG = BigInt(Number.MAX_SAFE_INTEGER);
    const rawDecim = topNative?.input_samples_per_output ?? trkNative?.input_samples_per_output ??
      frame?.input_samples_per_output ?? frame?.tracks?.input_samples_per_output;
    const decim = (Number.isSafeInteger(rawDecim) && rawDecim >= 1) ? BigInt(rawDecim) : 1n;
    const validSamplePairAgainstNat = (rawSt, rawEn) => {
      if (natEnd <= MAX_SAFE_BIG || typeof rawSt === 'string' || typeof rawEn === 'string') {
        const capSt = exact(rawSt), capEn = exact(rawEn);
        if (!capSt || !capEn || BigInt(capEn) <= BigInt(capSt)) return false;
        const cSt = BigInt(capSt), cEn = BigInt(capEn);
        return (natEnd - natFirst) === (cEn - cSt) && natFirst >= cSt && (natFirst - cSt) < decim;
      }
      if (typeof rawSt !== 'number' || typeof rawEn !== 'number' ||
          !Number.isFinite(rawSt) || !Number.isFinite(rawEn) ||
          !Number.isInteger(rawSt) || !Number.isInteger(rawEn) ||
          rawSt < 0 || rawEn <= rawSt) return false;
      const len = natEnd - natFirst;
      const lo = natFirst >= (decim - 1n) ? natFirst - (decim - 1n) : 0n;
      const hi = natFirst;
      if (rawSt < Number(lo) || rawSt > Number(hi) ||
          rawEn < Number(lo + len) || rawEn > Number(hi + len)) return false;
      const lb = (fn, target) => {
        let l = lo, r = hi + 1n;
        while (l < r) { const m = (l + r) >> 1n; if (fn(m) < target) l = m + 1n; else r = m; }
        return l;
      };
      const ub = (fn, target) => {
        let l = lo, r = hi + 1n;
        while (l < r) { const m = (l + r) >> 1n; if (fn(m) <= target) l = m + 1n; else r = m; }
        return l - 1n;
      };
      const a1 = lb(x => Number(x), rawSt), b1 = ub(x => Number(x), rawSt);
      if (a1 > b1) return false;
      const a2 = lb(x => Number(x + len), rawEn), b2 = ub(x => Number(x + len), rawEn);
      return a2 <= b2 && (a1 > a2 ? a1 : a2) <= (b1 < b2 ? b1 : b2);
    };
    if (event?.epoch !== undefined && event?.epoch !== null) {
      if (natEp <= MAX_SAFE_BIG || typeof event.epoch === 'string') {
        const evEp = exact(event.epoch);
        if (!evEp || BigInt(evEp) !== natEp) return nullLineage;
      } else if (typeof event.epoch === 'number' && event.epoch !== Number(natEp)) {
        return nullLineage;
      }
    }
    if (event?.firstSample !== undefined || event?.endSample !== undefined) {
      if (!validSamplePairAgainstNat(event?.firstSample, event?.endSample)) return nullLineage;
    }
    if (frame?.capture_sample_position_available === true) {
      if (frame.capture_epoch !== undefined && frame.capture_epoch !== null) {
        if (natEp <= MAX_SAFE_BIG || typeof frame.capture_epoch === 'string') {
          const capEp = exact(frame.capture_epoch);
          if (!capEp || BigInt(capEp) !== natEp) return nullLineage;
        } else if (typeof frame.capture_epoch === 'number' && frame.capture_epoch !== Number(natEp)) {
          return nullLineage;
        }
      }
      if (frame.capture_first_input_sample !== undefined || frame.capture_end_input_sample !== undefined) {
        if (!validSamplePairAgainstNat(frame.capture_first_input_sample, frame.capture_end_input_sample))
          return nullLineage;
      }
    }
    return {epoch: natEp.toString(), first_sample: natFirst.toString(), end_sample: natEnd.toString(),
      frame_timestamp: timestamp, event_time: clone(event)};
  }
  const positioned = frame?.capture_sample_position_available === true;
  const emptyCompat = {epoch: null, first_sample: null, end_sample: null,
    frame_timestamp: timestamp, event_time: clone(event)};
  if (positioned && event) {
    if (event.epoch !== undefined && event.epoch !== null &&
        frame.capture_epoch !== undefined && frame.capture_epoch !== null) {
      const eEp = exact(event.epoch), cEp = exact(frame.capture_epoch);
      if (!eEp || !cEp || eEp !== cEp) return emptyCompat;
    }
    if ((event.firstSample !== undefined || event.endSample !== undefined) &&
        (frame.capture_first_input_sample !== undefined || frame.capture_end_input_sample !== undefined)) {
      const eSt = exact(event.firstSample), eEn = exact(event.endSample);
      const cSt = exact(frame.capture_first_input_sample), cEn = exact(frame.capture_end_input_sample);
      if (!eSt || !eEn || !cSt || !cEn || eSt !== cSt || eEn !== cEn) return emptyCompat;
    }
  }
  const epoch = event?.epoch ?? (positioned ? frame.capture_epoch : null);
  const first = event?.firstSample ?? (positioned ? frame.capture_first_input_sample : null);
  const end = event?.endSample ?? (positioned ? frame.capture_end_input_sample : null);
  return {epoch: exact(epoch), first_sample: exact(first), end_sample: exact(end),
    frame_timestamp: timestamp,
    event_time: clone(event)};
}

function measurementTime(frame, cpiSeconds = null) {
  const event = frame?.tracks?.eventTime || frame?.eventTime || null;
  const uncertaintyNs = event?.uncertaintyNs;
  if (event?.estimateAvailable === true && event?.uncertaintyBounded === true &&
      finite(uncertaintyNs) && Number(uncertaintyNs) >= 0)
    return {basis: 'producer-bounded-event-time', uncertainty_ms: Number(uncertaintyNs) / 1e6,
      source: String(event.source || 'producer-event-time')};
  // Cross-node federated alignment uses coordinator receipt-relative source age
  // (generated_at - channel.timestamp on the same host clock), which cancels
  // cross-host clock offset. Continuous hardware sample clocks (USRP UHD device
  // time) and converged multi-anchor host-receipt fits (Heimdall) bound CPI
  // midpoint alignment on that host clock within a conservative half-CPI margin
  // (plus measured fit residual), which FederatedGeographicFusion folds into
  // range propagation uncertainty. Exact absolute UTC provenance remains false
  // in lineage.event_time.
  const cpiMs = finite(cpiSeconds) && Number(cpiSeconds) > 0 ? Number(cpiSeconds) * 1000 : null;
  if (cpiMs !== null && event?.source === 'usrp_uhd_device_time' &&
      event?.deviceTimeAvailable === true)
    return {basis: 'producer-bounded-event-time', uncertainty_ms: cpiMs * 0.5,
      source: 'usrp_uhd_device_time_host_receipt_bound'};
  if (cpiMs !== null && event?.source === 'kraken_heimdall_host_arrival_estimate' &&
      event?.estimateAvailable === true &&
      finite(event?.hostReceipt?.anchors) && Number(event.hostReceipt.anchors) >= 5 &&
      finite(event?.hostReceipt?.maximumResidualNs) &&
      Number(event.hostReceipt.maximumResidualNs) >= 0 &&
      Number(event.hostReceipt.maximumResidualNs) <= cpiMs * 0.5 * 1e6) {
    const residualMs = Number(event.hostReceipt.maximumResidualNs) / 1e6;
    return {basis: 'producer-bounded-event-time',
      uncertainty_ms: Math.min(cpiMs, cpiMs * 0.5 + residualMs),
      source: 'kraken_heimdall_host_receipt_fit_bound'};
  }
  return {basis: 'producer-unbounded-event-time', uncertainty_ms: null,
    source: String(event?.source || 'unavailable')};
}

function channelObservation({nodeId, serverSessionId, configRevision, id, receiver, transmitter,
    frequencyHz, sampleRateHz, cpiSeconds, frame}) {
  if (typeof frame === 'string') try { frame = JSON.parse(frame); } catch (_) { return null; }
  const tracks = frame?.tracks || frame;
  for (const name of ['sample_rate_hz', 'frequency_hz']) {
    if ([tracks, frame].some(item => item?.[name] !== undefined &&
        (!finite(item[name]) || Number(item[name]) <= 0))) return null;
    if (tracks?.[name] !== undefined && frame?.[name] !== undefined &&
        Number(tracks[name]) !== Number(frame[name])) return null;
  }
  // Tracker delay is in the native product's actual sample bins. The saved
  // process.delay_reference_sample_rate_hz is only a configuration coordinate
  // convention and cannot label published tracker measurements.
  sampleRateHz = tracks?.sample_rate_hz ?? frame?.sample_rate_hz ?? sampleRateHz;
  frequencyHz = tracks?.frequency_hz ?? frame?.frequency_hz ?? frequencyHz;
  if (tracks?.timestamp !== undefined && frame?.timestamp !== undefined &&
      (!finite(tracks.timestamp) || !finite(frame.timestamp) ||
       Number(tracks.timestamp) !== Number(frame.timestamp))) return null;
  const rawTimestamp = tracks?.timestamp ?? frame?.timestamp;
  const timestamp = Number(rawTimestamp);
  if (!nodeId || !serverSessionId || !configRevision || !id || !finite(rawTimestamp) || timestamp <= 0 ||
      !finite(frequencyHz) || Number(frequencyHz) <= 0 ||
      !finite(sampleRateHz) || Number(sampleRateHz) <= 0 ||
      !finite(cpiSeconds) || Number(cpiSeconds) <= 0 ||
      !receiver || !transmitter) return null;
  return {id, source_key: `${nodeId}:${id}`, node_id: nodeId,
    server_session_id: serverSessionId, config_revision: configRevision,
    receiver: clone(receiver), transmitter: clone(transmitter),
    altitude_datum: 'WGS84-ellipsoid',
    frequency_hz: Number(frequencyHz), delay_reference_sample_rate_hz: Number(sampleRateHz),
    cpi_seconds: Number(cpiSeconds),
    measurement_time: measurementTime(frame, cpiSeconds),
    timestamp, delay_units: 'bins-at-delay-reference-sample-rate',
    doppler_units: 'hz-positive-closing', lineage: lineage(frame, timestamp),
    tracks: {timestamp, data: (Array.isArray(tracks?.data) ? tracks.data : [])
      .map(compactTrack).filter(Boolean)}};
}

function buildObservationBundle({nodeId, serverSessionId, configRevision, config,
    illuminatorFrames, primaryTracks}) {
  const geographic = geographicContext(config);
  config = geographicConfig(config);
  const multi = config?.process?.multi_illuminator;
  const cpiSeconds = Number(config?.process?.data?.cpi);
  let channels = [];
  if (multi?.enabled === true) channels = (multi.illuminators || [])
    .filter(item => item?.enabled === true).map(item => channelObservation({nodeId,
      serverSessionId, configRevision, id: item.id, receiver: config.location?.rx,
      transmitter: item.transmitter, frequencyHz: item.frequency_hz,
      sampleRateHz: item.output_sample_rate_hz, cpiSeconds,
      frame: illuminatorFrames?.latest(item.id)}));
  else channels = [channelObservation({nodeId, serverSessionId, configRevision, id: 'primary',
    receiver: config?.location?.rx, transmitter: config?.location?.tx,
    frequencyHz: config?.capture?.replay?.state === true ?
      config.capture.replay.frequency_hz : config?.capture?.fc,
    sampleRateHz: config?.capture?.replay?.state === true ?
      config.capture.replay.sample_rate_hz : config?.capture?.fs,
    cpiSeconds,
    frame: primaryTracks})];
  return {schema: 'vectorwarp-radar-observation-bundle-v1', node_id: nodeId,
    server_session_id: serverSessionId, config_revision: configRevision,
    generated_at: Date.now(), geographic_provenance: geographic,
    channels: channels.filter(Boolean)};
}

module.exports = {compactTrack, channelObservation, buildObservationBundle};
