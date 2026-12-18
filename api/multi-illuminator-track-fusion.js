'use strict';
const {geographicContext, geographicConfig} = require('./replay-geographic-sites');

const {inverse} = require('./bistatic-geolocation');
const {envelopeCandidates, constrainWithBearing, EnvelopePersistence} = require('./altitude-envelope-fusion');
const {boundedMotionTrajectory} = require('./bounded-motion-feasibility');

const C_KM_S = 299792.458;
const finite = value => typeof value === 'number' && Number.isFinite(value);
const radians = degrees => degrees * Math.PI / 180;
const degrees = value => value * 180 / Math.PI;
// ASSOCIATED is still a tracker candidate in VectorWarp.  Feeding it into the
// geographic solver multiplies candidate clutter across illuminators and can
// make an unconfirmed range crossing look like a localized aircraft.
const operationalStates = new Set(['ACTIVE', 'CONFIRMED']);
const DEFAULT_LIMITS = Object.freeze({measurementsPerLane: 24, pairEvaluations: 8192,
  hypotheses: 256});
const statePriority = Object.freeze({CONFIRMED: 4, ACTIVE: 4, COASTING: 3, ASSOCIATED: 2});
const DEFAULT_GEOMETRY = Object.freeze({siteSeparationKm: .1, rangeNoiseSigmaKm: .05,
  maximumCondition: 100, maximumHorizontalSigmaKm: 2, maximumVerticalSigmaKm: 2,
  minimumAltitudeM: 0, maximumAltitudeM: 20000, maximumReceiverRangeKm: 300, maximumSpeedMps:450});
const numeric = value => typeof value !== 'boolean' && value !== null && value !== '' && value !== undefined && finite(Number(value));
const clone = value => value === undefined ? undefined : JSON.parse(JSON.stringify(value));
const dot = (a, b) => a.reduce((sum, value, index) => sum + value * b[index], 0);
const norm = a => Math.hypot(...a);
const sub = (a, b) => a.map((value, index) => value - b[index]);
const validLocation = value => [value?.latitude, value?.longitude, value?.altitude].every(numeric) &&
  Math.abs(Number(value.latitude)) <= 90 && Math.abs(Number(value.longitude)) <= 180;

// All ranges are Euclidean WGS84 ECEF distances in kilometres. Config altitude
// is metres above the WGS84 ellipsoid; no ADS-B or ground-plane altitude enters.
function ecef(point) {
  const latitude = radians(Number(point.latitude)), longitude = radians(Number(point.longitude));
  const altitude = Number(point.altitude) / 1000, e2 = 6.6943799901413165e-3;
  const radius = 6378.137 / Math.sqrt(1 - e2 * Math.sin(latitude) ** 2);
  return [(radius + altitude) * Math.cos(latitude) * Math.cos(longitude),
    (radius + altitude) * Math.cos(latitude) * Math.sin(longitude),
    (radius * (1 - e2) + altitude) * Math.sin(latitude)];
}

function basis(origin) {
  const lat = radians(Number(origin.latitude)), lon = radians(Number(origin.longitude));
  return [[-Math.sin(lon), Math.cos(lon), 0],
    [-Math.sin(lat) * Math.cos(lon), -Math.sin(lat) * Math.sin(lon), Math.cos(lat)],
    [Math.cos(lat) * Math.cos(lon), Math.cos(lat) * Math.sin(lon), Math.sin(lat)]];
}

function localPoint3d(origin, point) {
  const delta = sub(ecef(point), ecef(origin));
  return basis(origin).map(axis => dot(axis, delta));
}

function geographicPoint3d(origin, point) {
  const axes = basis(origin), center = ecef(origin);
  const xyz = center.map((value, index) => value + point.reduce((sum, component, axis) =>
    sum + component * axes[axis][index], 0));
  const p = Math.hypot(xyz[0], xyz[1]), e2 = 6.6943799901413165e-3;
  let lat = Math.atan2(xyz[2], p * (1 - e2));
  for (let iteration = 0; iteration < 12; iteration += 1) {
    const radius = 6378.137 / Math.sqrt(1 - e2 * Math.sin(lat) ** 2);
    lat = Math.atan2(xyz[2] + e2 * radius * Math.sin(lat), p);
  }
  const radius = 6378.137 / Math.sqrt(1 - e2 * Math.sin(lat) ** 2);
  const altitude = Math.abs(Math.cos(lat)) > 1e-8 ? p / Math.cos(lat) - radius :
    Math.abs(xyz[2]) - radius * (1 - e2);
  return {latitude: degrees(lat), longitude: degrees(Math.atan2(xyz[1], xyz[0])), altitude: altitude * 1000};
}

const excessPath3d = (point, transmitter) => norm(point) + norm(sub(point, transmitter)) - norm(transmitter);

function inverse3(matrix) {
  const [[a, b, c], [d, e, f], [g, h, i]] = matrix;
  const determinant = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
  const scale = Math.max(...matrix.flat().map(Math.abs));
  if (!finite(determinant) || Math.abs(determinant) < Math.max(1e-30, scale ** 3 * 1e-12)) return null;
  return {determinant, matrix: [[e * i - f * h, c * h - b * i, b * f - c * e],
    [f * g - d * i, a * i - c * g, c * d - a * f],
    [d * h - e * g, b * g - a * h, a * e - b * d]].map(row => row.map(value => value / determinant))};
}

// Three ellipsoid equations become three linear equations in [east,north,up,r]
// plus |position|² = r². Choosing the best three columns handles coplanar sites
// without assuming the receiver-to-aircraft slant range or altitude is known.
function tripleRoots(measurements) {
  const rows = measurements.map(item => [...item.transmitter, -(norm(item.transmitter) + item.excessKm)]);
  const rhs = measurements.map(item => (dot(item.transmitter, item.transmitter) -
    (norm(item.transmitter) + item.excessKm) ** 2) / 2);
  let best = null;
  for (let free = 0; free < 4; free += 1) {
    const columns = [0, 1, 2, 3].filter(index => index !== free);
    const inverse = inverse3(rows.map(row => columns.map(index => row[index])));
    if (inverse && (!best || Math.abs(inverse.determinant) > Math.abs(best.inverse.determinant)))
      best = {free, columns, inverse};
  }
  if (!best) return [];
  const a = [0, 0, 0, 0], b = [0, 0, 0, 0]; a[best.free] = 1;
  best.columns.forEach((column, index) => {
    b[column] = dot(best.inverse.matrix[index], rhs);
    a[column] = -dot(best.inverse.matrix[index], rows.map(row => row[best.free]));
  });
  const minkowski = (left, right) => dot(left.slice(0, 3), right.slice(0, 3)) - left[3] * right[3];
  const aa = minkowski(a, a), bb = 2 * minkowski(a, b), cc = minkowski(b, b);
  const discriminant = bb * bb - 4 * aa * cc;
  if (!finite(discriminant)) return [];
  if (discriminant < 0) {
    if (Math.abs(aa) < 1e-12) return [];
    const vertex = a.map((value, index) => value * (-bb / (2 * aa)) + b[index]);
    if (!vertex.every(finite) || !(vertex[3] > 0) ||
        !measurements.every(item => vertex[3] <= norm(item.transmitter) + item.excessKm + 2.0)) return [];
    const v3 = vertex.slice(0, 3);
    const maxSig = Math.max(...measurements.map(item =>
      Math.abs(excessPath3d(v3, item.transmitter) - item.excessKm) / Math.max(1e-6, item.sigmaKm || .05)));
    if (!(maxSig <= 12)) return [];
    return v3[2] <= .5 ? [v3, [v3[0], v3[1], Math.max(2.0, Math.abs(v3[2]))]] : [v3];
  }
  let roots;
  if (Math.abs(aa) < 1e-12) roots = Math.abs(bb) > 1e-12 ? [-cc / bb] : [];
  else {
    const q = -.5 * (bb + (bb >= 0 ? 1 : -1) * Math.sqrt(discriminant));
    roots = q === 0 ? [-bb / (2 * aa)] : [q / aa, cc / q];
  }
  return roots.map(root => a.map((value, index) => value * root + b[index]))
    .filter(value => value.every(finite) && value[3] > 0 &&
      measurements.every(item => value[3] <= norm(item.transmitter) + item.excessKm + 1e-6))
    .map(value => value.slice(0, 3));
}

function siteCatalog(definitions, receiver, minimumSeparationKm, groupingMode = 'automatic') {
  const entries = definitions.filter(item => validLocation(item.transmitter)).map(item => ({
    definition: item, point: localPoint3d(receiver, item.transmitter),
    explicit: String(item.transmitter.site_id ?? item.transmitter_site_id ?? '').trim()}));
  const parents = entries.map((_, index) => index), inconsistent = new Set();
  const root = index => parents[index] === index ? index : (parents[index] = root(parents[index]));
  for (let left = 0; left < entries.length; left += 1) for (let right = left + 1; right < entries.length; right += 1) {
    const a = entries[left], b = entries[right];
    const distance = inverse(a.definition.transmitter, b.definition.transmitter).distanceM / 1000;
    const sharedIdentity = a.explicit && a.explicit === b.explicit;
    if (sharedIdentity && distance > minimumSeparationKm) {
      inconsistent.add(left); inconsistent.add(right);
    }
    if (sharedIdentity || groupingMode !== 'explicit' && distance <= minimumSeparationKm)
      parents[root(right)] = root(left);
  }
  const groups = new Map();
  entries.forEach((entry, index) => {
    const key = root(index);
    if (!groups.has(key)) groups.set(key, []);
    groups.get(key).push({entry, index});
  });
  const catalog = new Map();
  for (const members of groups.values()) {
    const identity = [...new Set(members.map(item => item.entry.explicit).filter(Boolean))].sort().join('+') ||
      members.map(item => item.entry.definition.id).sort().join('+');
    const invalid = members.some(item => inconsistent.has(item.index));
    for (const {entry} of members) catalog.set(entry.definition.id, {...entry, identity: `site:${identity}`, invalid});
  }
  return catalog;
}


function laneMeasurements(frame, definition, receiver, limit = DEFAULT_LIMITS.measurementsPerLane,
    site = null, geometry = DEFAULT_GEOMETRY) {
  const sampleRate = Number(frame?.sample_rate_hz ?? definition?.output_sample_rate_hz);
  const carrierHz = Number(frame?.frequency_hz ?? definition?.frequency_hz);
  const transmitter = definition?.transmitter;
  if (!finite(sampleRate) || !(sampleRate > 0) || !finite(carrierHz) || !(carrierHz > 0) ||
      frame?.sample_rate_hz !== undefined && sampleRate !== Number(definition?.output_sample_rate_hz) ||
      frame?.frequency_hz !== undefined && carrierHz !== Number(definition?.frequency_hz) ||
      !validLocation(receiver) || !validLocation(transmitter) || site?.invalid) return [];
  const tx = localPoint3d(receiver, transmitter), resolutionKm = C_KM_S / sampleRate;
  const transmitterSite = site?.identity || `site:${transmitter.site_id || definition.id}`;
  return (Array.isArray(frame?.tracks?.data) ? frame.tracks.data : [])
    .filter(track => operationalStates.has(String(track?.state || '').toUpperCase()) &&
      track?.measured !== false && String(track?.source || '').toLowerCase() !== 'prediction' &&
      numeric(track?.delay) && numeric(track?.doppler) && Number(track.delay) > 0 &&
      (track.delay_sigma_bins === undefined ||
        numeric(track.delay_sigma_bins) && Number(track.delay_sigma_bins) >= 0) &&
      (track.federated_propagation_sigma_km === undefined ||
        numeric(track.federated_propagation_sigma_km) && Number(track.federated_propagation_sigma_km) >= 0) &&
      track.id !== undefined && track.id !== null)
    .map(track => ({lane: frame.id, trackId: String(track.id), state: String(track.state).toUpperCase(),
      delayBins: Number(track.delay), excessKm: Number(track.delay) * resolutionKm,
      dopplerHz: Number(track.doppler), rangeRateKmS: -Number(track.doppler) * C_KM_S / carrierHz,
      carrierHz, sampleRateHz: sampleRate, resolutionKm, transmitter: tx,
      sigmaKm: Math.hypot(resolutionKm / Math.sqrt(12), geometry.rangeNoiseSigmaKm,
        numeric(track.delay_sigma_bins) && Number(track.delay_sigma_bins) > 0 ?
          Number(track.delay_sigma_bins) * resolutionKm : 0,
        numeric(track.federated_propagation_sigma_km) &&
          Number(track.federated_propagation_sigma_km) >= 0 ?
          Number(track.federated_propagation_sigma_km) : 0),
      transmitterSite,
      provenance: {illuminator: frame.id, track_id: String(track.id),
        frame: clone(frame?.provenance) ?? null, track: clone(track?.provenance) ?? null},
      measurementEvidence: clone(track?.measurement_evidence ?? track?.provenance?.measurement_evidence ?? null),
      falseAlarm: clone(track?.false_alarm ?? track?.false_alarm_probability ?? track?.pfa) ?? null,
      historyLength: Number(track.n) || 0}))
    .sort((left, right) => (statePriority[right.state] || 0) - (statePriority[left.state] || 0) ||
      right.historyLength - left.historyLength || left.trackId.localeCompare(right.trackId))
    .slice(0, Math.max(1, limit));
}

function cohortIdentity(frames) {
  if (!Array.isArray(frames) || frames.length < 2) return null;
  if (new Set(frames.map(frame => frame?.id)).size !== frames.length || frames.some(frame => !frame?.id)) return null;
  if (frames.some(frame => frame?.tracks?.timestamp !== undefined &&
      (!finite(frame.tracks.timestamp) || !finite(frame.timestamp) ||
       Number(frame.tracks.timestamp) !== Number(frame.timestamp)))) return null;
  const federated = frames.map(frame => frame?.federated_lineage);
  if (federated.every(item => item?.schema === 'vectorwarp-federated-radar-lineage-v1')) {
    const firstLineage = federated[0], keys = new Set(federated.map(item => item.cohort_key));
    const epochs = new Set(federated.map(item => item.lineage_epoch));
    const tokens = federated.map(item => item.evidence_token);
    const timestamp = Number(firstLineage.target_timestamp);
    const alignmentQualified = federated.every(item => item.alignment_qualified === true);
    const alignmentDiagnostic = federated.every(item => item.alignment_qualified === false);
    if (keys.size !== 1 || epochs.size !== 1 || new Set(tokens).size !== tokens.length ||
        !tokens.every(item => typeof item === 'string' && item.length > 0) ||
        !finite(timestamp) || timestamp < 0 || !(alignmentQualified || alignmentDiagnostic) ||
        !federated.every(item =>
          item.alignment_basis === (alignmentQualified ?
            'receipt-relative-source-age-with-bounded-rtt-and-doppler-propagation' :
            'diagnostic-receipt-relative-unbounded-producer-time') &&
          Number(item.target_timestamp) === timestamp && finite(item.source_timestamp) &&
          Number(item.source_timestamp) >= 0 && finite(item.maximum_skew_ms) &&
          (alignmentQualified ? finite(item.alignment_uncertainty_ms) &&
            Number(item.alignment_uncertainty_ms) >= 0 &&
            Number(item.alignment_uncertainty_ms) <= Number(item.maximum_skew_ms) :
            item.alignment_uncertainty_ms === null) &&
          timestamp - Number(item.source_timestamp) >= 0 &&
          timestamp - Number(item.source_timestamp) <= Number(item.maximum_skew_ms))) return null;
    return {capture_epoch: firstLineage.lineage_epoch,
      capture_first_input_sample: null, capture_end_input_sample: null,
      timestamp, capture_epoch_verified: false, evidence_lineage_verified: true,
      alignment_qualified: alignmentQualified,
      lineage_kind: 'federated-radar-observations', evidence_items: tokens,
      key: `federated:${firstLineage.cohort_key}`};
  }
  if (federated.some(Boolean)) return null;
  const first = frames[0];
  const captureAvailable = first.capture_sample_position_available === true;
  const epoch = captureAvailable ? first.capture_epoch : null;
  const start = first.capture_sample_position_available === true ?
    first.capture_first_input_sample : first.first_input_sample;
  const end = first.capture_sample_position_available === true ?
    first.capture_end_input_sample : first.end_input_sample;
  if (![start, end].every(Number.isSafeInteger) || start < 0 || end <= start) return null;
  if (captureAvailable && !(Number.isSafeInteger(epoch) && epoch >= 0 ||
      typeof epoch === 'string' && epoch.trim().length)) return null;
  const timestamp = Number(first.timestamp);
  const trackTimestamp = Number(first.tracks?.timestamp ?? first.timestamp);
  if (![first.timestamp, first.tracks?.timestamp ?? first.timestamp].every(numeric) ||
      ![timestamp, trackTimestamp].every(value => finite(value) && value >= 0)) return null;
  if (!frames.every(frame => {
    const frameEpoch = frame.capture_sample_position_available === true ? frame.capture_epoch : null;
    const frameStart = frame.capture_sample_position_available === true ?
      frame.capture_first_input_sample : frame.first_input_sample;
    const frameEnd = frame.capture_sample_position_available === true ?
      frame.capture_end_input_sample : frame.end_input_sample;
    return (frame.capture_sample_position_available === true) === captureAvailable &&
      frameEpoch === epoch && frameStart === start && frameEnd === end &&
      Number(frame.timestamp) === timestamp &&
      Number(frame.tracks?.timestamp ?? frame.timestamp) === trackTimestamp;
  })) return null;
  return {capture_epoch: epoch, capture_first_input_sample: start,
    capture_end_input_sample: end, timestamp: trackTimestamp,
    capture_epoch_verified: captureAvailable,
    key: `${typeof epoch}:${epoch ?? 'legacy'}:${start}:${end}`};
}

function selectMeasurements(point, groups, gateSigma = 3, lockedBySite = null, refVelocity = null, cpiSeconds = .5) {
  const selected = [];
  for (const group of groups) {
    const locked = lockedBySite?.get(group.site) || null;
    if (locked) {
      const residualKm = excessPath3d(point, locked.transmitter) - locked.excessKm;
      const normalized = Math.abs(residualKm) / locked.sigmaKm;
      if (normalized <= gateSigma) {
        selected.push({measurement: locked, residualKm, normalized});
        continue;
      }
    }
    let best = null;
    for (const measurement of group.measurements) {
      const residualKm = excessPath3d(point, measurement.transmitter) - measurement.excessKm;
      const normalized = Math.abs(residualKm) / measurement.sigmaKm;
      if (normalized > gateSigma) continue;
      let dopplerPenalty = 0;
      if (refVelocity && finite(measurement.rangeRateKmS) && finite(measurement.carrierHz) && measurement.carrierHz > 0) {
        const fromTx = sub(point, measurement.transmitter), rxR = norm(point), txR = norm(fromTx);
        if (rxR > 1e-6 && txR > 1e-6) {
          const grad = point.map((v, idx) => v / rxR + fromTx[idx] / txR);
          const rateSig = (C_KM_S / measurement.carrierHz) * Math.hypot(Math.max(2, 1 / Math.max(.1, cpiSeconds)), 1.5);
          dopplerPenalty = Math.abs(dot(grad, refVelocity) - measurement.rangeRateKmS) / Math.max(1e-6, rateSig);
        }
      }
      const rankScore = normalized + .25 * dopplerPenalty;
      if (!best || rankScore < best.rankScore - 1e-9 ||
          Math.abs(rankScore - best.rankScore) <= 1e-9 &&
            (measurement.lane.localeCompare(best.measurement.lane) ||
             measurement.trackId.localeCompare(best.measurement.trackId)) < 0)
        best = {measurement, residualKm, normalized, rankScore};
    }
    if (best) selected.push(best);
  }
  return selected;
}

// Carrier lanes at one physical transmitter are alternative observations of
// the same bistatic range, never independent votes. Grouping before seed
// generation and residual selection gives a transmitter geometry at most one
// hit per capture CPI while still allowing the selected carrier to change on
// every update as returns appear intermittently across frequencies.
function geometryGroups(lanes) {
  const groups = new Map();
  for (const lane of lanes) for (const measurement of lane.measurements) {
    if (!groups.has(measurement.transmitterSite))
      groups.set(measurement.transmitterSite, {site: measurement.transmitterSite, measurements: []});
    groups.get(measurement.transmitterSite).measurements.push(measurement);
  }
  return [...groups.values()].map(group => ({...group,
    measurements: group.measurements.sort((left, right) =>
      (statePriority[right.state] || 0) - (statePriority[left.state] || 0) ||
      right.historyLength - left.historyLength || left.lane.localeCompare(right.lane) ||
      left.trackId.localeCompare(right.trackId))}));
}

function independentMeasurements(selected) {
  const sites = new Map();
  for (const item of selected) {
    const prior = sites.get(item.measurement.transmitterSite);
    if (!prior || item.measurement.sigmaKm < prior.measurement.sigmaKm)
      sites.set(item.measurement.transmitterSite, item);
  }
  return [...sites.values()];
}

function information(point, selected) {
  const matrix = Array.from({length: 3}, () => [0, 0, 0]), gradient = [0, 0, 0];
  let score = 0;
  for (const {measurement} of independentMeasurements(selected)) {
    const fromTx = sub(point, measurement.transmitter), rxRange = norm(point), txRange = norm(fromTx);
    if (!(rxRange > 1e-6) || !(txRange > 1e-6)) return null;
    const derivative = point.map((value, index) => value / rxRange + fromTx[index] / txRange);
    const residual = excessPath3d(point, measurement.transmitter) - measurement.excessKm;
    const weight = 1 / measurement.sigmaKm ** 2;
    score += residual * residual * weight;
    for (let row = 0; row < 3; row += 1) {
      gradient[row] += derivative[row] * residual * weight;
      for (let column = 0; column < 3; column += 1) matrix[row][column] += derivative[row] * derivative[column] * weight;
    }
  }
  return {matrix, gradient, score};
}

function eigenvalues3(matrix) {
  const copy = matrix.map(row => [...row]);
  for (let iteration = 0; iteration < 30; iteration += 1) {
    let p = 0, q = 1;
    for (const [row, column] of [[0, 2], [1, 2]]) if (Math.abs(copy[row][column]) > Math.abs(copy[p][q])) { p = row; q = column; }
    if (Math.abs(copy[p][q]) < 1e-12) break;
    const theta = .5 * Math.atan2(2 * copy[p][q], copy[q][q] - copy[p][p]);
    const c = Math.cos(theta), s = Math.sin(theta), pp = copy[p][p], qq = copy[q][q], pq = copy[p][q];
    copy[p][p] = c * c * pp - 2 * s * c * pq + s * s * qq;
    copy[q][q] = s * s * pp + 2 * s * c * pq + c * c * qq;
    copy[p][q] = copy[q][p] = 0;
    for (let index = 0; index < 3; index += 1) if (index !== p && index !== q) {
      const ip = copy[index][p], iq = copy[index][q];
      copy[index][p] = copy[p][index] = c * ip - s * iq;
      copy[index][q] = copy[q][index] = s * ip + c * iq;
    }
  }
  return [copy[0][0], copy[1][1], copy[2][2]].sort((a, b) => a - b);
}

function solveDopplerKinematics(point, selected, cpiSeconds = 0.5, maximumSpeedMps = DEFAULT_GEOMETRY.maximumSpeedMps,
    positionCovariance = null) {
  const independent = independentMeasurements(selected);
  if (independent.length < 3) return {available: false, consistent: null, residual_validated: false};
  const dopplerSigmaHz = Math.hypot(Math.max(2.0, 1.0 / Math.max(0.1, cpiSeconds)), 1.5);
  const matrix = Array.from({length: 3}, () => [0, 0, 0]), rhs = [0, 0, 0];
  const posTrace = positionCovariance ? Math.max(0, positionCovariance[0][0] + positionCovariance[1][1] + positionCovariance[2][2]) : 0;
  const rows = [];
  for (const {measurement} of independent) {
    if (!finite(measurement.rangeRateKmS) || !finite(measurement.carrierHz) || !(measurement.carrierHz > 0))
      return {available: false, consistent: null, residual_validated: false};
    const fromTx = sub(point, measurement.transmitter), rxRange = norm(point), txRange = norm(fromTx);
    if (!(rxRange > 1e-6) || !(txRange > 1e-6)) return {available: false, consistent: null, residual_validated: false};
    const derivative = point.map((value, index) => value / rxRange + fromTx[index] / txRange);
    const baseSigmaKmS = (C_KM_S / measurement.carrierHz) * dopplerSigmaHz;
    const posRateSigmaKmS = posTrace > 0 ? (0.25 * Math.sqrt(posTrace)) / Math.max(1, Math.min(rxRange, txRange)) : 0;
    const sigmaKmS = Math.hypot(baseSigmaKmS, posRateSigmaKmS);
    const weight = 1 / (sigmaKmS * sigmaKmS);
    rows.push({derivative, rangeRateKmS: measurement.rangeRateKmS, sigmaKmS});
    for (let r = 0; r < 3; r += 1) {
      rhs[r] += derivative[r] * measurement.rangeRateKmS * weight;
      for (let c = 0; c < 3; c += 1) matrix[r][c] += derivative[r] * derivative[c] * weight;
    }
  }
  const rawInv = inverse3(matrix);
  const regMatrix = matrix.map((row, r) => row.map((v, c) => v + (r === 2 && c === 2 ? 1 / (0.06 ** 2) : 0)));
  const inv = rawInv || inverse3(regMatrix);
  if (!inv) return {available: false, consistent: null, residual_validated: false};
  const velocity = inv.matrix.map(row => dot(row, rhs));
  if (!velocity.every(finite)) return {available: false, consistent: null, residual_validated: false};
  const speedKmS = norm(velocity);
  const speedVariance = speedKmS > 1e-9 ?
    dot(velocity.map(v => v / speedKmS), inv.matrix.map(row => dot(row, velocity.map(v => v / speedKmS)))) :
    inv.matrix[0][0] + inv.matrix[1][1] + inv.matrix[2][2];
  const speedSigmaKmS = Math.sqrt(Math.max(0, speedVariance));
  const minimumPlausibleSpeedMps = Math.max(0, (speedKmS - 3 * speedSigmaKmS) * 1000);
  const regInv = inverse3(regMatrix) || inv;
  const regVel = regInv.matrix.map(row => dot(row, rhs));
  const horizSpeedKmS = Math.hypot(regVel[0], regVel[1]);
  const horizVar = horizSpeedKmS > 1e-9 ?
    ((regVel[0] ** 2) * regInv.matrix[0][0] + 2 * regVel[0] * regVel[1] * regInv.matrix[0][1] +
      (regVel[1] ** 2) * regInv.matrix[1][1]) / (horizSpeedKmS * horizSpeedKmS) :
    regInv.matrix[0][0] + regInv.matrix[1][1];
  const horizSigmaKmS = Math.sqrt(Math.max(0, horizVar));
  const minimumPlausibleHorizSpeedMps = Math.max(0, (horizSpeedKmS - 3 * horizSigmaKmS) * 1000);
  let chi2 = 0;
  for (const row of rows) {
    const residual = dot(row.derivative, velocity) - row.rangeRateKmS;
    chi2 += (residual / row.sigmaKmS) ** 2;
  }
  const dof = Math.max(0, rows.length - 3);
  const speedConsistent = minimumPlausibleSpeedMps <= maximumSpeedMps &&
    minimumPlausibleHorizSpeedMps <= maximumSpeedMps;
  const residualConsistent = dof === 0 || (chi2 / dof) <= 25.0;
  return {available: true, velocity_enu_km_s: velocity,
    speed_m_s: speedKmS * 1000, speed_sigma_m_s: speedSigmaKmS * 1000,
    horizontal_speed_m_s: horizSpeedKmS * 1000, horizontal_speed_sigma_m_s: horizSigmaKmS * 1000,
    minimum_plausible_speed_m_s: minimumPlausibleSpeedMps,
    minimum_plausible_horizontal_speed_m_s: minimumPlausibleHorizSpeedMps,
    residual_chi2: chi2, residual_dof: dof, residual_validated: dof > 0,
    consistent: speedConsistent && residualConsistent};
}

function solveAtFixedAltitude(seed, receiver, selected, targetAltitudeM) {
  let point = [...seed];
  const geo0 = geographicPoint3d(receiver, point);
  point[2] += (targetAltitudeM - geo0.altitude) / 1000;
  let lambda = 1e-4;
  const indep = independentMeasurements(selected);
  const eval2d = pt => {
    let score = 0; const g = [0, 0]; const H = [[0, 0], [0, 0]];
    for (const {measurement} of indep) {
      const fromTx = sub(pt, measurement.transmitter), rxR = norm(pt), txR = norm(fromTx);
      if (!(rxR > 1e-6) || !(txR > 1e-6)) return null;
      const d = [pt[0] / rxR + fromTx[0] / txR, pt[1] / rxR + fromTx[1] / txR];
      const res = excessPath3d(pt, measurement.transmitter) - measurement.excessKm;
      const w = 1 / measurement.sigmaKm ** 2;
      score += res * res * w;
      g[0] += d[0] * res * w; g[1] += d[1] * res * w;
      H[0][0] += d[0] * d[0] * w; H[0][1] += d[0] * d[1] * w; H[1][1] += d[1] * d[1] * w;
    }
    H[1][0] = H[0][1];
    return {score, g, H};
  };
  for (let it = 0; it < 16; it += 1) {
    const cur = eval2d(point);
    if (!cur) return null;
    const h00 = cur.H[0][0] + lambda * Math.max(1, cur.H[0][0]);
    const h11 = cur.H[1][1] + lambda * Math.max(1, cur.H[1][1]);
    const det = h00 * h11 - cur.H[0][1] ** 2;
    if (!finite(det) || Math.abs(det) < 1e-18) { lambda *= 10; continue; }
    let dx = -(h11 * cur.g[0] - cur.H[0][1] * cur.g[1]) / det;
    let dy = -(-cur.H[0][1] * cur.g[0] + h00 * cur.g[1]) / det;
    const mag = Math.hypot(dx, dy);
    if (!finite(mag)) break;
    if (mag > 25) { dx *= 25 / mag; dy *= 25 / mag; }
    if (mag < 1e-6) break;
    const cand = [point[0] + dx, point[1] + dy, point[2]];
    const geoC = geographicPoint3d(receiver, cand);
    cand[2] += (targetAltitudeM - geoC.altitude) / 1000;
    const trial = eval2d(cand);
    if (trial && trial.score <= cur.score + 1e-12) { point = cand; lambda = Math.max(1e-6, lambda * .3); }
    else lambda = Math.min(1e4, lambda * 10);
  }
  const final = eval2d(point);
  return final ? {point, score: final.score} : null;
}

function hasFeasibleAboveGroundContinuation(seed, receiver, selected, geometry, dominantPoints = []) {
  const support = independentMeasurements(selected).length;
  const maxScore = 9 * support;
  const testAlts = [geometry.minimumAltitudeM, Math.min(geometry.maximumAltitudeM, geometry.minimumAltitudeM + 1000),
    Math.min(geometry.maximumAltitudeM, geometry.minimumAltitudeM + 4000)];
  for (const altM of testAlts) {
    const solved = solveAtFixedAltitude(seed, receiver, selected, altM);
    if (!solved || !(solved.score <= maxScore) || norm(solved.point) > geometry.maximumReceiverRangeKm) continue;
    const sameAsDominant = dominantPoints.some(dom => norm(sub(solved.point, dom)) < 1.0);
    if (!sameAsDominant) return true;
  }
  return false;
}

function profileHorizontalEnvelope(point, receiver, selected, geometry, horizontalSigmaKm, baseScore = 0) {
  // Exact 3-sigma profile-likelihood interval for 1D nuisance parameter altitude:
  // delta chi^2 = score(z) - score_min <= 9, independent of channel count N.
  const maxScore = (finite(baseScore) ? baseScore : 0) + 9;
  const altitudes = [0, 1000, 2500, 5000, 8000, 12000, 16000, 20000]
    .filter(a => a >= geometry.minimumAltitudeM && a <= geometry.maximumAltitudeM);
  const feasiblePts = [];
  for (const altM of altitudes) {
    const solved = solveAtFixedAltitude(point, receiver, selected, altM);
    if (solved && solved.score <= maxScore && norm(solved.point) <= geometry.maximumReceiverRangeKm)
      feasiblePts.push(solved.point);
  }
  if (!feasiblePts.length) return {qualified: false, radiusKm: Infinity};
  let maxSpread = 0;
  for (const fp of feasiblePts) {
    const d = Math.hypot(fp[0] - point[0], fp[1] - point[1]);
    if (d > maxSpread) maxSpread = d;
  }
  const totalRadius = Math.hypot(maxSpread, horizontalSigmaKm);
  return {qualified: totalRadius <= geometry.maximumHorizontalSigmaKm, radiusKm: totalRadius, feasibleCount: feasiblePts.length};
}

function refinePoint(seed, lanes, acquisitionGateSigma = 3, seedMeasurements = null, cpiSeconds = .5) {
  let point = [...seed];
  let lambda = 1e-6;
  const lockedBySite = seedMeasurements ? new Map(seedMeasurements.map(m => [m.transmitterSite, m])) : null;
  let refVel = null;
  for (let iteration = 0; iteration < 20; iteration += 1) {
    const useLock = iteration < 4 ? lockedBySite : null;
    const selected = selectMeasurements(point, lanes, acquisitionGateSigma,
      useLock, refVel, cpiSeconds);
    if (independentMeasurements(selected).length < 3) return null;
    const info = information(point, selected);
    if (!info) return null;
    if (iteration === 3 && lockedBySite) {
      const seedVel = solveDopplerKinematics(point, selected, cpiSeconds);
      if (seedVel.available && seedVel.consistent !== false) refVel = seedVel.velocity_enu_km_s;
    }
    const damped = info.matrix.map((row, r) => row.map((v, c) => v + (r === c ? lambda * Math.max(1e-6, Math.abs(v)) : 0)));
    const inv = inverse3(damped);
    if (!inv) { lambda = Math.min(1e4, lambda * 10); continue; }
    let step = inv.matrix.map(row => -dot(row, info.gradient));
    if (!step.every(finite)) { lambda = Math.min(1e4, lambda * 10); continue; }
    const stepNorm = norm(step);
    if (stepNorm < 1e-7) break;
    if (stepNorm > 50) step = step.map(v => v * (50 / stepNorm));
    let accepted = false;
    for (let scale = 1; scale >= 1 / 64; scale /= 2) {
      const candidate = point.map((value, index) => value + step[index] * scale);
      const trial = information(candidate, selected);
      if (trial && trial.score <= info.score + 1e-12) {
        point = candidate;
        lambda = Math.max(1e-8, lambda * .3);
        accepted = true;
        break;
      }
    }
    if (!accepted) {
      lambda = Math.min(1e4, lambda * 10);
      if (lambda >= 1e4) break;
    }
  }
  const selected = selectMeasurements(point, lanes, 3, null, refVel, cpiSeconds);
  const support = independentMeasurements(selected).length;
  if (support < 3) return null;
  const info = information(point, selected), inv = info && inverse3(info.matrix);
  if (!inv) return null;
  const eigenvalues = eigenvalues3(info.matrix);
  if (!(eigenvalues[0] > 0)) return null;
  const dof = Math.max(0, support - 3);
  const inflation = dof > 0 ? Math.max(1, (6 + info.score) / (6 + dof)) : 1;
  const covariance = inv.matrix.map(row => row.map(value => value * inflation));
  const uncertainty = {kind: 'estimated', calibrated: false,
    method: 'linearized-range-jacobian-with-quantization-and-assumed-noise',
    covariance_enu_km2: covariance, horizontal_sigma_km: Math.sqrt(covariance[0][0] + covariance[1][1]),
    vertical_sigma_km: Math.sqrt(covariance[2][2]),
    jacobian_condition: Math.sqrt(eigenvalues[2] / eigenvalues[0]),
    independent_range_count: support, residual_degrees_of_freedom: dof,
    residual_variance_inflation: inflation,
    range_sigma_km_by_site: independentMeasurements(selected).map(item => ({
      transmitter_site: item.measurement.transmitterSite, sigma_km: item.measurement.sigmaKm}))};
  return {point, selected, info, uncertainty};
}

function fuseTrackCohort(frames, config, requestedLimits = {}, {bearingConstraints=[]} = {}) {
  const geographic = geographicContext(config);
  if (!geographic.available) return {schema: 'vectorwarp-multi-illuminator-track-fusion-v1',
    available: false, operational_localization: false, reason: geographic.reason, hypotheses: [], tracks: []};
  config = geographicConfig(config);
  const limits = Object.fromEntries(Object.entries(DEFAULT_LIMITS).map(([key, maximum]) =>
    [key, Number.isSafeInteger(requestedLimits[key]) && requestedLimits[key] > 0 ?
      Math.min(maximum, requestedLimits[key]) : maximum]));
  const geometry = {...DEFAULT_GEOMETRY};
  const configuredGeometry = config?.process?.multi_illuminator?.localization || {};
  for (const key of Object.keys(geometry)) if (numeric(configuredGeometry[key]) &&
      (key === 'minimumAltitudeM' || Number(configuredGeometry[key]) > 0)) geometry[key] = Number(configuredGeometry[key]);
  // The separation floor prevents coordinate rounding from becoming geometry.
  const rawRadiusM = config?.process?.multi_illuminator?.co_location_radius_m;
  geometry.siteSeparationKm = numeric(rawRadiusM) && Number(rawRadiusM) >= 0 ?
    Number(rawRadiusM) / 1000 : Math.max(.1, geometry.siteSeparationKm);
  const groupingMode = config?.process?.multi_illuminator?.transmitter_site_grouping || 'automatic';
  const cohort = cohortIdentity(frames), receiver = config?.location?.rx;
  const enabled = (config?.process?.multi_illuminator?.illuminators || []).filter(item => item?.enabled === true);
  const definitions = new Map(enabled.map(item => [item.id, item]));
  if (!cohort || !validLocation(receiver) || definitions.size < 2 || definitions.size !== enabled.length ||
      frames.some(frame => !definitions.has(frame.id)))
    return {available: false, operational_localization: false,
      reason: 'Aligned capture epoch, timestamps and valid receiver/transmitter geometry are required.', hypotheses: []};
  const sites = siteCatalog(enabled, receiver, geometry.siteSeparationKm, groupingMode);
  const lanes = frames.map(frame => ({frame, measurements:
    laneMeasurements(frame, definitions.get(frame.id), receiver, limits.measurementsPerLane,
      sites.get(frame.id), geometry)})).filter(lane => lane.measurements.length);
  const groups = geometryGroups(lanes), hypotheses = [], siteCount = groups.length;
  // Truncating measurements can hide another branch; bounded work may only
  // produce diagnostics when the complete eligible search was not examined.
  let truncated = frames.some(frame => (frame.tracks?.data || []).filter(track =>
    operationalStates.has(String(track?.state || '').toUpperCase())).length > limits.measurementsPerLane);
  const cpiSeconds = Math.max(0.05, Number(config?.process?.data?.cpi) || 0.5);
  const pairCompatible = (a, b) => {
    const txDist = norm(sub(a.transmitter, b.transmitter));
    const rSumDiff = Math.abs((a.excessKm + norm(a.transmitter)) - (b.excessKm + norm(b.transmitter)));
    return rSumDiff <= txDist + 6 * (a.sigmaKm + b.sigmaKm) + .5;
  };
  let tripleEvaluations = 0, prunedTriples = 0;
  tripleLoop: for (let left = 0; left < groups.length; left += 1) for (let middle = left + 1; middle < groups.length; middle += 1)
    for (let right = middle + 1; right < groups.length; right += 1)
      for (const first of groups[left].measurements) for (const second of groups[middle].measurements) {
        if (!pairCompatible(first, second)) { prunedTriples += groups[right].measurements.length; continue; }
        for (const third of groups[right].measurements) {
          if (!pairCompatible(first, third) || !pairCompatible(second, third)) { prunedTriples += 1; continue; }
          if (tripleEvaluations >= limits.pairEvaluations || hypotheses.length >= limits.hypotheses) {
            truncated = true; break tripleLoop;
          }
          tripleEvaluations += 1;
          const seedTuple = [first, second, third];
          for (const seed of tripleRoots(seedTuple)) for (const acquisitionGateSigma of [3, 12]) {
            if (norm(seed) > geometry.maximumReceiverRangeKm * 2) continue;
            const refined = refinePoint(seed, groups, acquisitionGateSigma, seedTuple, cpiSeconds);
            if (!refined) continue;
            const {point, selected, info, uncertainty} = refined;
            const geographic = geographicPoint3d(receiver, point);
            const normal = basis(geographic)[2], altitudeGradient = basis(receiver).map(axis => dot(axis, normal));
            uncertainty.altitude_sigma_m = 1000 * Math.sqrt(dot(altitudeGradient,
              uncertainty.covariance_enu_km2.map(row => dot(row, altitudeGradient))));
            const contributors = selected.map(({measurement, residualKm}) => ({illuminator: measurement.lane,
              track_id: measurement.trackId, state: measurement.state, doppler_hz: measurement.dopplerHz,
              carrier_frequency_hz: measurement.carrierHz, sample_rate_hz: measurement.sampleRateHz,
              bistatic_range_rate_km_s: measurement.rangeRateKmS,
              transmitter_site: measurement.transmitterSite, excess_path_km: measurement.excessKm,
              physical_delay_definition: 'excess-bistatic-path-km',
              range_rate_definition: 'time-derivative-of-excess-bistatic-path-km-per-second',
              residual_km: Math.abs(residualKm), range_sigma_km: measurement.sigmaKm,
              provenance: measurement.provenance, source_false_alarm: measurement.falseAlarm,
              ...(measurement.measurementEvidence ? {measurement_evidence: measurement.measurementEvidence} : {})}));
            const support = new Set(contributors.map(item => item.transmitter_site)).size;
            const signature = contributors.map(item => `${item.illuminator}:${item.track_id}`).sort().join('|');
            const bounded = [uncertainty.horizontal_sigma_km, uncertainty.vertical_sigma_km,
              uncertainty.jacobian_condition].every(finite) && uncertainty.horizontal_sigma_km <= geometry.maximumHorizontalSigmaKm &&
              uncertainty.vertical_sigma_km <= geometry.maximumVerticalSigmaKm && uncertainty.jacobian_condition <= geometry.maximumCondition;
            const admissible = geographic.altitude >= geometry.minimumAltitudeM &&
              geographic.altitude <= geometry.maximumAltitudeM && norm(point) <= geometry.maximumReceiverRangeKm;
            const altitudeMarginM = uncertainty.altitude_sigma_m * 3;
            const rangeMarginKm = 3 * Math.hypot(uncertainty.horizontal_sigma_km, uncertainty.vertical_sigma_km);
            const mayBeAdmissible = geographic.altitude + altitudeMarginM >= geometry.minimumAltitudeM &&
              geographic.altitude - altitudeMarginM <= geometry.maximumAltitudeM && norm(point) - rangeMarginKm <= geometry.maximumReceiverRangeKm;
            const dopplerKinematics = solveDopplerKinematics(point, selected, cpiSeconds, geometry.maximumSpeedMps,
              uncertainty.covariance_enu_km2);
            const reasons = [];
            if (!admissible) reasons.push('outside-aircraft-envelope');
            if (!bounded) reasons.push('ill-conditioned-or-unbounded-uncertainty');
            if (dopplerKinematics.available && dopplerKinematics.consistent === false)
              reasons.push('kinematically-inconsistent-doppler');
            if (!cohort.capture_epoch_verified &&
                !(cohort.evidence_lineage_verified && cohort.alignment_qualified))
              reasons.push('unverified-evidence-lineage');
            const candidate = {...geographic, local_east_km: point[0], local_north_km: point[1], local_up_km: point[2],
              contributors, support, geometric_support: support, lane_support: contributors.length,
              normalized_range_score: info?.score ?? null, altitude_model: 'three-dimensional-wgs84-ellipsoid',
              localization_mode: '3d', altitude_resolved: true, horizontal_qualified: false,
              signature, uncertainty, doppler_kinematics: dopplerKinematics,
              physically_admissible: admissible, uncertainty_overlaps_aircraft_envelope: mayBeAdmissible,
              diagnostic_reasons: reasons, resolved: false, _bounded: bounded, _selected: selected};
            const duplicate = hypotheses.find(existing => existing.signature === signature &&
              norm(sub([existing.local_east_km, existing.local_north_km, existing.local_up_km], point)) < 1e-4);
            if (!duplicate) {
              if (!mayBeAdmissible && hypotheses.length >= 64) continue;
              if (hypotheses.length >= limits.hypotheses) { truncated = true; break tripleLoop; }
              hypotheses.push(candidate);
            }
            else if (candidate.normalized_range_score < duplicate.normalized_range_score) Object.assign(duplicate, candidate);
          }
        }
      }
  const admissibleDominants = hypotheses.filter(h => h.physically_admissible && h.doppler_kinematics?.consistent !== false)
    .map(h => ({point: [h.local_east_km, h.local_north_km, h.local_up_km], support: h.support}));
  for (const item of hypotheses) {
    if (!item.physically_admissible && item.uncertainty_overlaps_aircraft_envelope &&
        item.altitude < geometry.minimumAltitudeM) {
      const domPts = admissibleDominants.filter(d => d.support > item.support).map(d => d.point);
      if (domPts.length && !hasFeasibleAboveGroundContinuation(
          [item.local_east_km, item.local_north_km, item.local_up_km], receiver, item._selected, geometry, domPts)) {
        item.uncertainty_overlaps_aircraft_envelope = false;
      }
    }
  }
  for (const item of hypotheses) {
    const contributorKeys = new Set(item.contributors.map(value => `${value.illuminator}:${value.track_id}`));
    const competing = hypotheses.filter(other => {
      if (other === item || !other.uncertainty_overlaps_aircraft_envelope) return false;
      if (other.doppler_kinematics?.consistent === false) return false;
      if (!other.contributors.some(value => contributorKeys.has(`${value.illuminator}:${value.track_id}`))) return false;
      if (item.physically_admissible && !other.physically_admissible && other.support < item.support) return false;
      // An unbounded/ill-conditioned lower-support strict subset (e.g. a degenerate nearly-collinear
      // 3-site triple whose singular ridge disagrees with the remaining sites) cannot veto a
      // strictly higher-support solution that explains every one of its contributors.
      if (item.physically_admissible && other.support < item.support && !other._bounded &&
          other.contributors.every(value => contributorKeys.has(`${value.illuminator}:${value.track_id}`)))
        return false;
      return true;
    });
    item.branch_count = 1 + competing.length;
    if (competing.length) item.diagnostic_reasons.push('mutually-exclusive-contributor-branches');
    if (truncated) item.diagnostic_reasons.push('incomplete-bounded-search');
    item.resolved = item.diagnostic_reasons.length === 0;
    if (!item.resolved && item.physically_admissible && !truncated &&
        item.uncertainty.horizontal_sigma_km <= geometry.maximumHorizontalSigmaKm &&
        item.doppler_kinematics?.consistent !== false &&
        !item.diagnostic_reasons.includes('unverified-evidence-lineage')) {
      const cov = item.uncertainty.covariance_enu_km2;
      const tr = cov[0][0] + cov[1][1], det = cov[0][0] * cov[1][1] - cov[0][1] * cov[1][0];
      const disc = Math.sqrt(Math.max(0, tr * tr - 4 * det));
      const lamMin = Math.max(0, (tr - disc) / 2), lamMax = (tr + disc) / 2;
      const horizCondition = lamMin > 0 ? Math.sqrt(lamMax / lamMin) : Infinity;
      const horizCompeting = competing.filter(other => {
        if (other.physically_admissible && other._bounded) return true;
        const dHoriz = Math.hypot(other.local_east_km - item.local_east_km, other.local_north_km - item.local_north_km);
        const tol = Math.min(geometry.maximumHorizontalSigmaKm,
          Math.max(0.5, 3 * Math.hypot(item.uncertainty.horizontal_sigma_km, other.uncertainty.horizontal_sigma_km)));
        return dHoriz > tol;
      });
      if (!horizCompeting.length && horizCondition <= geometry.maximumCondition) {
        const profile = profileHorizontalEnvelope([item.local_east_km, item.local_north_km, item.local_up_km],
          receiver, item._selected, geometry, item.uncertainty.horizontal_sigma_km, item.normalized_range_score);
        if (profile.qualified) {
          item.horizontal_qualified = true;
          item.localization_mode = 'horizontal-only';
          item.altitude_resolved = false;
          item.horizontal_profile_radius_km = profile.radiusKm;
        }
      }
    }
  }
  for (const item of hypotheses) { delete item._selected; delete item._bounded; }
  // If multiple vertical-ridge solutions for the same contributors qualify horizontally,
  // retain horizontal_qualified only on the best-scoring highest-support representative.
  const horizClaimed = new Set();
  const horizRanked = hypotheses.filter(h => h.horizontal_qualified).sort((a, b) =>
    b.support - a.support || a.normalized_range_score - b.normalized_range_score ||
    a.uncertainty.horizontal_sigma_km - b.uncertainty.horizontal_sigma_km);
  for (const h of horizRanked) {
    const keys = h.contributors.map(c => `${c.illuminator}:${c.track_id}`);
    if (keys.some(k => horizClaimed.has(k))) {
      h.horizontal_qualified = false;
      h.localization_mode = '3d';
      h.altitude_resolved = true;
      delete h.horizontal_profile_radius_km;
    } else {
      for (const k of keys) horizClaimed.add(k);
    }
  }
  hypotheses.sort((left, right) => Number(right.resolved) - Number(left.resolved) ||
    Number(right.horizontal_qualified) - Number(left.horizontal_qualified) ||
    Number(right.physically_admissible) - Number(left.physically_admissible) || right.support - left.support ||
    left.normalized_range_score - right.normalized_range_score);
  const claimedKeys = new Set(hypotheses.filter(h => h.resolved || h.horizontal_qualified)
    .flatMap(h => h.contributors.map(c => `${c.illuminator}:${c.track_id}`)));
  const envelopes = envelopeCandidates(groups, receiver, geometry, cohort, geographicPoint3d,
    {cpiSeconds, pairLimit: Math.min(32, limits.pairEvaluations), candidateLimit: Math.min(32, limits.hypotheses),
      claimedKeys});
  if (truncated) {
    envelopes.envelope_computation.truncated = true;
    for (const candidate of envelopes.position_candidates)
      if (!candidate.diagnostic_reasons.includes('incomplete-bounded-search'))
        candidate.diagnostic_reasons.push('incomplete-bounded-search');
  }
  const bearing = constrainWithBearing(envelopes.position_candidates,bearingConstraints,receiver,cohort,geometry,
    configuredGeometry.bearingConstraintEnabled === true);
  envelopes.position_candidates = bearing.candidates;
  envelopes.bearing_constraint_status = bearing.status;
  envelopes.position_candidate_semantics.bearing_constraint_used = bearing.status.accepted_constraints > 0;
  return {schema: 'vectorwarp-multi-illuminator-track-fusion-v1', available: true,
    ...envelopes,
    ...cohort, lanes: frames.map(frame => frame.id), independent_transmitter_sites: siteCount,
    definition: 'Independent bistatic ranges solved in three dimensions using receiver and transmitter WGS84 coordinates.',
    adsb_used_by_solver: false, operational_localization: hypotheses.some(item => item.resolved),
    horizontal_localization: hypotheses.some(item => item.horizontal_qualified === true),
    localization_limit: 'Uniqueness is conditional on the configured aircraft envelope and estimated range-noise model; uncertainty is not field-calibrated.',
    diagnostic_reasons: [...(siteCount < 3 ? ['fewer-than-three-independent-transmitter-sites'] : []),
      ...(hypotheses.length ? [] : ['no-admissible-well-conditioned-three-dimensional-solution']),
      ...(!cohort.capture_epoch_verified &&
          !(cohort.evidence_lineage_verified && cohort.alignment_qualified) ?
        ['unverified-evidence-lineage'] : []),
      ...(sites.size !== enabled.length ? ['missing-transmitter-altitude-or-coordinates'] : []),
      ...([...sites.values()].some(site => site.invalid) ? ['inconsistent-transmitter-site-identity'] : []),
      ...(truncated ? ['incomplete-bounded-search'] : [])],
    aircraft_envelope: {minimum_altitude_m: geometry.minimumAltitudeM, maximum_altitude_m: geometry.maximumAltitudeM,
      maximum_receiver_range_km: geometry.maximumReceiverRangeKm, altitude_datum: 'WGS84-ellipsoid'},
    uncertainty_model: {calibrated: false, assumed_range_noise_sigma_km: geometry.rangeNoiseSigmaKm,
      quantization: 'uniform within one delay bin', colocated_lanes_counted_once: true},
    measurement_semantics: {canonical_delay: 'excess-bistatic-path-km',
      canonical_range_rate: 'time-derivative-of-excess-bistatic-path-km-per-second',
      transmitter_site_grouping: groupingMode,
      automatic_co_location_radius_m: geometry.siteSeparationKm * 1000,
      explicit_site_ids_authoritative: true,
      geometry_group_vote_limit_per_cpi: 1,
      cross_frequency_combination: 'alternative-observations-not-independent-votes',
      false_alarm: 'source-lane metadata preserved; probabilities are not multiplied or treated as independent'},
    computation: {pair_evaluations: tripleEvaluations, triple_evaluations: tripleEvaluations,
      measurement_limit_per_illuminator: limits.measurementsPerLane, hypothesis_limit: limits.hypotheses, truncated}, hypotheses};
}

function validateFusionAgainstAdsb(result, value, {maximumErrorKm = 5} = {}) {
  const aircraft = (Array.isArray(value?.aircraft) ? value.aircraft :
    Object.entries(value || {}).filter(([id]) => id !== 'now' && id !== 'vectorwarp_fusion')
      .map(([hex, item]) => ({hex, ...item})))
    .map(item => ({hex: item?.hex || null, flight: item?.flight || '',
      latitude: Number(item?.latitude ?? item?.lat),
      longitude: Number(item?.longitude ?? item?.lon),
      altitude: numeric(item?.alt_geom) ? Number(item.alt_geom) * .3048 :
        numeric(item?.altitude) ? Number(item.altitude) : null}))
    .filter(item => [item.latitude, item.longitude].every(finite));
  const operational = (result?.tracks || []).filter(item =>
    ['FUSED_ACTIVE', 'FUSED_COASTING', 'FUSED_HORIZONTAL_ACTIVE', 'FUSED_HORIZONTAL_COASTING']
      .includes(String(item?.state || '').toUpperCase()));
  const candidates = operational.length ? operational : (result?.hypotheses || []);
  const adj = Array.from({length: candidates.length}, () => []);
  for (let candidateIndex = 0; candidateIndex < candidates.length; candidateIndex += 1) {
    const candidate = candidates[candidateIndex];
    if (![candidate?.latitude, candidate?.longitude].every(finite)) continue;
    const altSigmaM = finite(candidate?.uncertainty?.altitude_sigma_m) ? Number(candidate.uncertainty.altitude_sigma_m) : 500;
    const radarAltValid = candidate?.altitude_resolved !== false && finite(candidate?.altitude);
    for (let aircraftIndex = 0; aircraftIndex < aircraft.length; aircraftIndex += 1) {
      const truth = aircraft[aircraftIndex];
      const errorKm = inverse(candidate, truth).distanceM / 1000;
      if (errorKm > maximumErrorKm) continue;
      if (radarAltValid && finite(truth.altitude)) {
        const altErrM = Math.abs(candidate.altitude - truth.altitude);
        if (altErrM > Math.max(3500, 4 * altSigmaM)) continue;
      }
      adj[candidateIndex].push({aircraftIndex, errorKm});
    }
    adj[candidateIndex].sort((a, b) => a.errorKm - b.errorKm);
  }
  const nC = candidates.length, nA = aircraft.length;
  const matchA = new Array(nA).fill(-1), matchC = new Array(nC).fill(-1);
  const costMatrix = Array.from({length: nC}, () => new Map());
  for (let c = 0; c < nC; c += 1) for (const e of adj[c]) costMatrix[c].set(e.aircraftIndex, e.errorKm);
  for (let start = 0; start < nC; start += 1) {
    if (!adj[start].length) continue;
    const distC = new Array(nC).fill(Infinity), distA = new Array(nA).fill(Infinity);
    const parentA = new Array(nA).fill(-1), parentC = new Array(nC).fill(-1);
    distC[start] = 0;
    let updated = true;
    for (let iter = 0; iter < nC + nA && updated; iter += 1) {
      updated = false;
      for (let c = 0; c < nC; c += 1) {
        if (!Number.isFinite(distC[c])) continue;
        for (const e of adj[c]) {
          if (matchC[c] === e.aircraftIndex) continue;
          const nd = distC[c] + e.errorKm;
          if (nd + 1e-12 < distA[e.aircraftIndex]) {
            distA[e.aircraftIndex] = nd; parentA[e.aircraftIndex] = c; updated = true;
          }
        }
      }
      for (let a = 0; a < nA; a += 1) {
        const mc = matchA[a];
        if (mc < 0 || !Number.isFinite(distA[a])) continue;
        const nd = distA[a] - costMatrix[mc].get(a);
        if (nd + 1e-12 < distC[mc]) {
          distC[mc] = nd; parentC[mc] = a; updated = true;
        }
      }
    }
    let bestA = -1, bestDist = Infinity;
    for (let a = 0; a < nA; a += 1) if (matchA[a] < 0 && distA[a] < bestDist) { bestDist = distA[a]; bestA = a; }
    if (bestA >= 0) {
      let curA = bestA;
      while (curA >= 0) {
        const prevC = parentA[curA], prevA = parentC[prevC];
        matchA[curA] = prevC; matchC[prevC] = curA;
        curA = prevA;
      }
    }
  }
  const matches = [];
  for (let candidateIndex = 0; candidateIndex < nC; candidateIndex += 1) {
    const aircraftIndex = matchC[candidateIndex];
    if (aircraftIndex < 0) continue;
    const candidate = candidates[candidateIndex], truth = aircraft[aircraftIndex];
    const errorKm = costMatrix[candidateIndex].get(aircraftIndex);
    matches.push({candidate_id: candidate.id || null, candidate_index: candidateIndex,
      support: Number(candidate.support) || 0, state: candidate.state || null,
      adsb_hex: truth.hex, adsb_flight: truth.flight, error_km: errorKm,
      altitude_error_m: candidate?.altitude_resolved !== false && finite(candidate.altitude) && finite(truth.altitude) ?
        Math.abs(candidate.altitude - truth.altitude) : null});
  }
  matches.sort((a, b) => a.error_km - b.error_km);
  const errors = matches.map(item => item.error_km).sort((a, b) => a - b);
  const percentile = fraction => errors.length ? errors[Math.min(errors.length - 1,
    Math.max(0, Math.ceil(errors.length * fraction) - 1))] : null;
  return {schema: 'vectorwarp-multi-illuminator-fusion-adsb-validation-v1',
    held_out_truth: true, adsb_used_by_solver: false,
    timestamp: result?.timestamp ?? null,
    target_kind: operational.length ? 'operational-fused-tracks' : 'fusion-hypotheses',
    candidate_count: candidates.length, adsb_aircraft_count: aircraft.length,
    maximum_match_error_km: maximumErrorKm, matched_candidates: matches.length,
    unmatched_candidates: Math.max(0, candidates.length - matches.length),
    error_km: {minimum: errors[0] ?? null, median: percentile(.5),
      p90: percentile(.9), maximum: errors.at(-1) ?? null}, matches};
}

const DEFAULT_CROSS_FREQUENCY_SUPPORT = Object.freeze({maximumCoastSeconds: 10,
  maxTracks: 256, maxMeasurementsPerSite: 64});

function rawDetectionMeasurements(frame, definition, site) {
  const sampleRate = Number(frame?.sample_rate_hz), carrierHz = Number(frame?.frequency_hz);
  if (!site || site.invalid || !finite(sampleRate) || !(sampleRate > 0) ||
      !finite(carrierHz) || !(carrierHz > 0) ||
      sampleRate !== Number(definition?.output_sample_rate_hz) ||
      carrierHz !== Number(definition?.frequency_hz)) return null;
  const delay = frame?.detections?.delay, doppler = frame?.detections?.doppler;
  const snr = frame?.detections?.snr;
  if (!numeric(frame?.detections?.timestamp) ||
      Number(frame.detections.timestamp) !== Number(frame.timestamp) ||
      ![delay, doppler, snr].every(Array.isArray) || delay.length !== doppler.length ||
      delay.length !== snr.length) return null;
  const output = [];
  for (let index = 0; index < delay.length; index += 1) {
    if (![delay[index], doppler[index], snr[index]].every(numeric) || Number(delay[index]) <= 0)
      return null;
    const sourceFalseAlarm = Array.isArray(frame.detections.false_alarm) ?
      frame.detections.false_alarm[index] : frame.detections.false_alarm ??
      frame.detections.false_alarm_probability ?? frame.detections.pfa ?? null;
    output.push({site: site.identity, lane: frame.id, detectionIndex: index,
      excessKm: Number(delay[index]), dopplerHz: Number(doppler[index]), snrDb: Number(snr[index]),
      rangeRateKmS: -Number(doppler[index]) * C_KM_S / carrierHz,
      carrierHz, sampleRateHz: sampleRate,
      // Native multi-lane detection JSON is serialized to two decimal places;
      // retain at least that 10 m quantization even when a very high sample
      // rate makes one delay bin narrower.
      delayResolutionKm: Math.max(C_KM_S / sampleRate, .01),
      provenance: {illuminator: frame.id, detection_index: index,
        capture_epoch: frame.capture_epoch,
        capture_first_input_sample: frame.capture_first_input_sample,
        capture_end_input_sample: frame.capture_end_input_sample,
        frame: clone(frame?.provenance) ?? null,
        detection: Array.isArray(frame.detections.provenance) ?
          clone(frame.detections.provenance[index]) ?? null :
          clone(frame.detections.provenance) ?? null},
      falseAlarm: clone(sourceFalseAlarm)});
  }
  return output;
}

// This tracker intentionally has no receiver/transmitter geographic solver.
// Its state is meaningful only inside one physical transmitter geometry and
// exists to show recurring cross-carrier evidence below per-lane track
// promotion. Separate sites can interact only in fuseTrackCohort's ellipsoid
// hypotheses after their own lane trackers become operational.
class CrossFrequencySupportTracker {
  constructor(config, options = {}) {
    this.config = config;
    this.options = {...DEFAULT_CROSS_FREQUENCY_SUPPORT};
    for (const [key, maximum] of Object.entries(this.options)) if (numeric(options[key]) && Number(options[key]) > 0)
      this.options[key] = Math.min(maximum, Number(options[key]));
    this.options.maxTracks = Math.max(1, Math.floor(this.options.maxTracks));
    this.options.maxMeasurementsPerSite = Math.max(1,
      Math.floor(this.options.maxMeasurementsPerSite));
    this.delayGateOverrideKm = numeric(options.delayGateKm) && Number(options.delayGateKm) > 0 ?
      Number(options.delayGateKm) : null;
    this.rangeRateGateOverrideKmS = numeric(options.rangeRateGateKmS) &&
      Number(options.rangeRateGateKmS) > 0 ? Number(options.rangeRateGateKmS) : null;
    this.rangeAccelerationOverrideKmS2 = numeric(options.maximumRangeAccelerationKmS2) &&
      Number(options.maximumRangeAccelerationKmS2) >= 0 ?
      Number(options.maximumRangeAccelerationKmS2) : null;
    this.cpiSeconds = Number(config?.process?.data?.cpi);
    this.maximumAccelerationHzS = Number(config?.process?.tracker?.initiate?.maxAcc);
    this.m = Math.min(255, Math.max(2, Math.floor(Number(options.m) ||
      Number(config?.process?.tracker?.initiate?.M) || 3)));
    this.n = Math.min(255, Math.max(this.m, Math.floor(Number(options.n) ||
      Number(config?.process?.tracker?.initiate?.N) || 6)));
    this.deleteAfter = Math.max(1, Math.floor(Number(options.deleteAfter) ||
      Number(config?.process?.tracker?.delete) || 3));
    this.tracks = new Map(); this.nextId = 1; this.lastKey = null;
    this.lastTimestamp = null; this.lastEpoch = null; this.lastCaptureEnd = null;
    this.seenCpis = new Set(); this.lastResult = null; this.lastReceiptAt = null;
  }
  reset() {
    this.tracks.clear(); this.nextId = 1; this.lastKey = null;
    this.lastTimestamp = null; this.lastEpoch = null; this.lastCaptureEnd = null;
    this.seenCpis.clear(); this.lastResult = null; this.lastReceiptAt = null;
  }
  invalid(reason, cohort = null) {
    return {schema: 'vectorwarp-cross-frequency-support-v1', available: false,
      diagnostic_only: true, geographic_claim: false, operational_track_claim: false,
      reason, timestamp: cohort?.timestamp ?? null, tracks: []};
  }
  publicTrack(track, timestamp) {
    const lanes = [...new Set(track.laneHistory.flat())].sort();
    const carriers = new Set(track.carrierHistory.flat());
    const hitCount = track.hits.filter(Boolean).length;
    const crossFrequency = carriers.size >= 2;
    return {id: track.id, state: track.confirmed ?
      (track.misses ? 'SUPPORT_COASTING' : 'SUPPORT_ACTIVE') : 'SUPPORT_CANDIDATE',
      diagnostic_only: true, geographic_claim: false, transmitter_site: track.site,
      timestamp, measurement_timestamp: track.timestamp,
      excess_path_km: track.excessKm, bistatic_range_rate_km_s: track.rangeRateKmS,
      physical_delay_definition: 'excess-bistatic-path-km',
      range_rate_definition: 'time-derivative-of-excess-bistatic-path-km-per-second',
      supporting_cpis: hitCount, required_supporting_cpis: this.m,
      distinct_carriers: carriers.size, distinct_lanes: lanes,
      cross_frequency_supported: crossFrequency, misses: track.misses,
      vote_count_this_cpi: track.misses ? 0 : 1,
      contributors: track.misses ? [] : track.contributors};
  }
  update(frames) {
    const geographic = geographicContext(this.config);
    if (!geographic.available) { this.reset(); return this.invalid(geographic.reason); }
    this.config = geographicConfig(this.config);
    const cohort = cohortIdentity(frames);
    if (!cohort || !cohort.capture_epoch_verified ||
        !Number.isSafeInteger(cohort.capture_epoch) || cohort.capture_epoch < 0)
      return this.invalid('Verified aligned capture-CPI provenance is required.', cohort);
    const enabled = (this.config?.process?.multi_illuminator?.illuminators || [])
      .filter(item => item?.enabled === true);
    const definitions = new Map(enabled.map(item => [item.id, item]));
    const receiver = this.config?.location?.rx;
    if (!validLocation(receiver) || !finite(this.cpiSeconds) || !(this.cpiSeconds > 0) ||
        !finite(this.maximumAccelerationHzS) || this.maximumAccelerationHzS < 0 ||
        frames.some(frame => !definitions.has(frame.id)))
      return this.invalid('Receiver or illuminator provenance is invalid.', cohort);
    const rawRadiusM = this.config?.process?.multi_illuminator?.co_location_radius_m;
    const rawSep = this.config?.process?.multi_illuminator?.localization?.siteSeparationKm;
    const siteSeparationKm = numeric(rawRadiusM) && Number(rawRadiusM) >= 0 ? Number(rawRadiusM) / 1000 :
      numeric(rawSep) && Number(rawSep) > 0 ? Number(rawSep) : DEFAULT_GEOMETRY.siteSeparationKm;
    const groupingMode = this.config?.process?.multi_illuminator?.transmitter_site_grouping || 'automatic';
    const sites = siteCatalog(enabled, receiver, siteSeparationKm, groupingMode);
    const measurements = [];
    for (const frame of frames) {
      const rows = rawDetectionMeasurements(frame, definitions.get(frame.id), sites.get(frame.id));
      if (!rows) return this.invalid('Detection units, carrier, sample rate, or transmitter-site provenance is invalid.', cohort);
      measurements.push(...rows);
    }
    const cpiKey = `${typeof cohort.capture_epoch}:${cohort.capture_epoch}:` +
      `${cohort.capture_first_input_sample}:${cohort.capture_end_input_sample}`;
    if (cpiKey === this.lastKey || this.seenCpis.has(cpiKey))
      return this.lastResult || this.invalid('Capture CPI was already consumed.', cohort);
    if (this.lastTimestamp !== null && cohort.capture_epoch === this.lastEpoch &&
        (cohort.timestamp <= this.lastTimestamp ||
         cohort.capture_first_input_sample < this.lastCaptureEnd))
      return this.invalid('Out-of-order or replayed capture CPI was rejected.', cohort);
    if (this.lastEpoch !== null && cohort.capture_epoch !== this.lastEpoch) {
      if (cohort.capture_epoch <= this.lastEpoch)
        return this.invalid('A previously consumed capture epoch cannot be replayed.', cohort);
      this.tracks.clear(); this.seenCpis.clear(); this.lastTimestamp = null;
      this.lastCaptureEnd = null;
    }
    const bySite = new Map();
    for (const measurement of measurements) {
      if (!bySite.has(measurement.site)) bySite.set(measurement.site, []);
      bySite.get(measurement.site).push(measurement);
    }
    let truncated = false;
    const observations = [];
    for (const [site, rows] of bySite) {
      rows.sort((left, right) => right.snrDb - left.snrDb || left.excessKm - right.excessKm ||
        left.rangeRateKmS - right.rangeRateKmS || left.lane.localeCompare(right.lane) ||
        left.detectionIndex - right.detectionIndex);
      if (rows.length > this.options.maxMeasurementsPerSite) truncated = true;
      const bounded = rows.slice(0, this.options.maxMeasurementsPerSite);
      const clusters = [];
      for (const row of bounded) {
        row.rangeRateResolutionKmS = C_KM_S / row.carrierHz / this.cpiSeconds;
        row.maximumRangeAccelerationKmS2 = this.rangeAccelerationOverrideKmS2 ??
          C_KM_S / row.carrierHz * this.maximumAccelerationHzS;
        const existing = clusters.find(cluster => {
          const representative = cluster.representative;
          const delayGate = this.delayGateOverrideKm ??
            Math.max(representative.delayResolutionKm, row.delayResolutionKm);
          const rateGate = this.rangeRateGateOverrideKmS ??
            Math.max(representative.rangeRateResolutionKmS, row.rangeRateResolutionKmS);
          return Math.abs(representative.excessKm - row.excessKm) <= delayGate &&
            Math.abs(representative.rangeRateKmS - row.rangeRateKmS) <= rateGate;
        });
        if (existing) existing.sources.push(row);
        else clusters.push({site, representative: row, sources: [row]});
      }
      observations.push(...clusters);
    }
    const pairs = [];
    for (const track of this.tracks.values()) for (let index = 0; index < observations.length; index += 1) {
      const observation = observations[index];
      if (track.site !== observation.site) continue;
      const dt = (cohort.timestamp - track.timestamp) / 1000;
      if (!(dt > 0) || dt > this.options.maximumCoastSeconds) continue;
      const predicted = track.excessKm + track.rangeRateKmS * dt;
      const baseDelayGate = this.delayGateOverrideKm ??
        Math.max(track.delayResolutionKm, observation.representative.delayResolutionKm);
      const baseRateGate = this.rangeRateGateOverrideKmS ??
        Math.max(track.rangeRateResolutionKmS, observation.representative.rangeRateResolutionKmS);
      const acceleration = this.rangeAccelerationOverrideKmS2 ??
        Math.max(track.maximumRangeAccelerationKmS2,
          observation.representative.maximumRangeAccelerationKmS2);
      const delayGate = baseDelayGate + .5 * acceleration * dt * dt;
      const rateGate = baseRateGate + acceleration * dt;
      const delayResidual = Math.abs(observation.representative.excessKm - predicted);
      const rateResidual = Math.abs(observation.representative.rangeRateKmS - track.rangeRateKmS);
      if (delayResidual <= delayGate && rateResidual <= rateGate)
        pairs.push({track, index, observation, score: delayResidual / delayGate + rateResidual / rateGate});
    }
    pairs.sort((left, right) => left.score - right.score || left.track.id.localeCompare(right.track.id) ||
      left.observation.representative.lane.localeCompare(right.observation.representative.lane));
    const usedTracks = new Set(), usedObservations = new Set();
    const contributors = observation => observation.sources.map(source => ({illuminator: source.lane,
      detection_index: source.detectionIndex, carrier_frequency_hz: source.carrierHz,
      sample_rate_hz: source.sampleRateHz, delay_km: source.excessKm,
      doppler_hz: source.dopplerHz, bistatic_range_rate_km_s: source.rangeRateKmS,
      snr_db: source.snrDb, provenance: source.provenance,
      source_false_alarm: source.falseAlarm}));
    for (const pair of pairs) {
      if (usedTracks.has(pair.track.id) || usedObservations.has(pair.index)) continue;
      usedTracks.add(pair.track.id); usedObservations.add(pair.index);
      const source = pair.observation.representative;
      pair.track.excessKm = source.excessKm; pair.track.rangeRateKmS = source.rangeRateKmS;
      pair.track.delayResolutionKm = source.delayResolutionKm;
      pair.track.rangeRateResolutionKmS = source.rangeRateResolutionKmS;
      pair.track.maximumRangeAccelerationKmS2 = source.maximumRangeAccelerationKmS2;
      pair.track.timestamp = cohort.timestamp; pair.track.misses = 0;
      pair.track.hits.push(true); pair.track.hits = pair.track.hits.slice(-this.n);
      pair.track.laneHistory.push([...new Set(pair.observation.sources.map(item => item.lane))]);
      pair.track.carrierHistory.push([...new Set(pair.observation.sources.map(item => item.carrierHz))]);
      pair.track.laneHistory = pair.track.laneHistory.slice(-this.n);
      pair.track.carrierHistory = pair.track.carrierHistory.slice(-this.n);
      if (pair.track.hits.filter(Boolean).length >= this.m &&
          new Set(pair.track.carrierHistory.flat()).size >= 2) pair.track.confirmed = true;
      pair.track.contributors = contributors(pair.observation);
    }
    for (const track of this.tracks.values()) if (!usedTracks.has(track.id)) {
      track.hits.push(false); track.hits = track.hits.slice(-this.n); track.misses += 1;
      track.laneHistory.push([]); track.laneHistory = track.laneHistory.slice(-this.n);
      track.carrierHistory.push([]); track.carrierHistory = track.carrierHistory.slice(-this.n);
      track.contributors = [];
    }
    for (let index = 0; index < observations.length; index += 1) if (!usedObservations.has(index)) {
      if (this.tracks.size >= this.options.maxTracks) { truncated = true; continue; }
      const observation = observations[index], source = observation.representative;
      const id = `X${String(this.nextId++).padStart(4, '0')}`;
      this.tracks.set(id, {id, site: observation.site, excessKm: source.excessKm,
        rangeRateKmS: source.rangeRateKmS, delayResolutionKm: source.delayResolutionKm,
        rangeRateResolutionKmS: source.rangeRateResolutionKmS,
        maximumRangeAccelerationKmS2: source.maximumRangeAccelerationKmS2,
        timestamp: cohort.timestamp,
        hits: [true], misses: 0, confirmed: false,
        laneHistory: [[...new Set(observation.sources.map(item => item.lane))]],
        carrierHistory: [[...new Set(observation.sources.map(item => item.carrierHz))]],
        contributors: contributors(observation)});
    }
    for (const [id, track] of this.tracks) if (track.misses > this.deleteAfter ||
        (cohort.timestamp - track.timestamp) / 1000 > this.options.maximumCoastSeconds)
      this.tracks.delete(id);
    this.lastKey = cpiKey; this.seenCpis.add(cpiKey);
    while (this.seenCpis.size > 128) this.seenCpis.delete(this.seenCpis.values().next().value);
    this.lastTimestamp = cohort.timestamp; this.lastEpoch = cohort.capture_epoch;
    this.lastCaptureEnd = cohort.capture_end_input_sample; this.lastReceiptAt = Date.now();
    const tracks = [...this.tracks.values()].map(track => this.publicTrack(track, cohort.timestamp))
      .sort((left, right) => left.id.localeCompare(right.id));
    this.lastResult = {schema: 'vectorwarp-cross-frequency-support-v1', available: true,
      diagnostic_only: true, geographic_claim: false, operational_track_claim: false,
      ...cohort, definition: 'Same-transmitter cross-frequency detection persistence in canonical bistatic path coordinates.',
      measurement_semantics: {geometry_group_vote_limit_per_cpi: 1,
        false_alarm: 'source-lane metadata preserved; coincident lanes form one vote and probabilities are not combined',
        separate_transmitter_sites_raw_merged: false,
        default_gate_model: 'one-delay-bin-and-one-doppler-bin-plus-configured-tracker-acceleration',
        held_out_null_calibrated: false},
      computation: {measurement_limit_per_site: this.options.maxMeasurementsPerSite,
        track_limit: this.options.maxTracks, truncated}, tracks};
    return this.lastResult;
  }
  snapshot(now = Date.now()) {
    if (!this.lastResult) return null;
    const ageSeconds = this.lastReceiptAt === null ? Infinity :
      Math.max(0, (now - this.lastReceiptAt) / 1000);
    if (ageSeconds <= this.options.maximumCoastSeconds) return this.lastResult;
    return {...this.lastResult, available: false,
      reason: 'Cross-frequency detection input stopped; diagnostic support expired.', tracks: []};
  }
}

class MultiIlluminatorTrackFuser {
  constructor(config, {maxSpeedMps = null, maxAccelerationMps2 = 80, maximumCoastSeconds = 10} = {}) {
    this.config = config;
    const cfgSpeed = config?.process?.multi_illuminator?.localization?.maximumSpeedMps;
    const resolvedSpeed = numeric(maxSpeedMps) && Number(maxSpeedMps) > 0 ? Number(maxSpeedMps) :
      numeric(cfgSpeed) && Number(cfgSpeed) > 0 ? Number(cfgSpeed) : DEFAULT_GEOMETRY.maximumSpeedMps;
    this.maxSpeedKmS = resolvedSpeed / 1000;
    this.maxAccelerationKmS2 = maxAccelerationMps2 / 1000;
    this.maximumCoastSeconds = maximumCoastSeconds;
    this.m = Math.max(2, Number(config?.process?.tracker?.initiate?.M) || 3);
    this.n = Math.max(this.m, Number(config?.process?.tracker?.initiate?.N) || 6);
    this.deleteAfter = Math.max(1, Number(config?.process?.tracker?.delete) || 3);
    this.tracks = new Map(); this.nextId = 1; this.lastKey = null; this.lastResult = null;
    this.seenEpochs = new Set();
    this.seenCaptureIntervals = new Map(); this.seenEvidenceItems = new Set();
    this.lastCaptureEnd = null;
    this.lastReceiptAt = null;
    this.crossFrequencySupport = new CrossFrequencySupportTracker(config);
    this.envelopePersistence = new EnvelopePersistence({required:this.m,maxSpeedKmS:this.maxSpeedKmS,
      maxAccelerationKmS2:this.maxAccelerationKmS2,maximumGapSeconds:this.maximumCoastSeconds,
      cpiSeconds:Number(config?.process?.data?.cpi)||.5});
  }
  updateConfig(config) {
    const prevGeo = geographicContext(this.config);
    const nextGeo = geographicContext(config);
    this.config = config;
    if (this.crossFrequencySupport) this.crossFrequencySupport.config = config;
    if (prevGeo.available && nextGeo.available && prevGeo.mode === nextGeo.mode) {
      this.geographicIdentity = JSON.stringify(nextGeo);
    }
  }
  reset() {
    this.tracks.clear(); this.nextId = 1; this.lastKey = null; this.lastResult = null;
    this.seenEpochs.clear(); this.seenCaptureIntervals.clear(); this.seenEvidenceItems.clear();
    this.lastCaptureEnd = null;
    this.lastReceiptAt = null; this.crossFrequencySupport.reset(); this.envelopePersistence.reset();
  }
  snapshot(now = Date.now()) {
    if (!this.lastResult) return null;
    const crossFrequencySupport = this.crossFrequencySupport.snapshot(now) ||
      this.lastResult.cross_frequency_support;
    const ageSeconds = this.lastReceiptAt === null ? Infinity :
      Math.max(0, (now - this.lastReceiptAt) / 1000);
    const staleAfterSeconds = Math.max(.1,
      2 * (Number(this.config?.process?.data?.cpi) || .5));
    if (ageSeconds <= staleAfterSeconds) return crossFrequencySupport ===
      this.lastResult.cross_frequency_support ? this.lastResult : {...this.lastResult,
        cross_frequency_support: crossFrequencySupport};
    if (ageSeconds > this.maximumCoastSeconds) return {...this.lastResult,
      available: false, operational_localization: false, horizontal_localization: false,
      reason: 'Fused input cohorts stopped; stale tracks expired.', tracks: [],
      position_candidates: [],
      cross_frequency_support: crossFrequencySupport,
      hypotheses: this.lastResult.hypotheses.map(item => ({...item, resolved: false, horizontal_qualified: false,
        diagnostic_reasons: [...new Set([...(item.diagnostic_reasons || []), 'stale-input-cohort'])]}))};
    const receiver = this.config?.location?.rx;
    return {...this.lastResult, operational_localization: false, horizontal_localization: false,
      reason: 'Fused input cohorts are stale; last tracks are propagated bounded coasts.',
      hypotheses: (this.lastResult.hypotheses || []).map(item => ({...item, resolved: false, horizontal_qualified: false,
        diagnostic_reasons: [...new Set([...(item.diagnostic_reasons || []), 'stale-input-cohort'])]})),
      position_candidates: (this.lastResult.position_candidates || []).map(item => ({...item,
        state:'ENVELOPE_STALE',temporal_support:{...item.temporal_support,stale_input_seconds:ageSeconds}})),
      cross_frequency_support: crossFrequencySupport,
      tracks: this.lastResult.tracks.map(item => {
        const dt = ageSeconds;
        const vx = finite(item.velocity_east_km_s) ? item.velocity_east_km_s : 0;
        const vy = finite(item.velocity_north_km_s) ? item.velocity_north_km_s : 0;
        const vz = finite(item.velocity_up_km_s) ? item.velocity_up_km_s : 0;
        const pt = [item.local_east_km + vx * dt, item.local_north_km + vy * dt, item.local_up_km + vz * dt];
        const pos = validLocation(receiver) ? geographicPoint3d(receiver, pt) : item;
        const baseCov = item.uncertainty?.covariance_enu_km2;
        const envKm = (this.maxSpeedKmS + Math.hypot(vx, vy, vz)) * dt;
        const cov = baseCov ? baseCov.map((row, r) => row.map((v, c) => v + (r === c ? envKm * envKm : 0))) : null;
        const isHoriz = item.localization_mode === 'horizontal-only';
        const nextState = item.state === 'FUSED_CANDIDATE' ? item.state :
          (isHoriz ? 'FUSED_HORIZONTAL_COASTING' : 'FUSED_COASTING');
        const coastAge = (finite(item.coast_age_seconds) ? item.coast_age_seconds : 0) + dt;
        return {...item, latitude: pos.latitude, longitude: pos.longitude,
          altitude: isHoriz ? null : pos.altitude,
          local_east_km: pt[0], local_north_km: pt[1], local_up_km: pt[2],
          state: nextState, contributors: [], support: 0, geometric_support: 0,
          stale_input_seconds: dt, coast_age_seconds: coastAge,
          bounded_coast: item.state !== 'FUSED_CANDIDATE' && coastAge <= 5,
          ...(cov ? {uncertainty: {...item.uncertainty, kind: 'propagated', covariance_enu_km2: cov,
            horizontal_sigma_km: Math.sqrt(cov[0][0] + cov[1][1]),
            vertical_sigma_km: Math.sqrt(cov[2][2]),
            propagation_seconds: (item.uncertainty?.propagation_seconds || 0) + dt}} : {})};
      })};
  }
  unavailable(reason, source = this.lastResult) {
    this.lastResult = {...source, available: false, operational_localization: false,
      reason, tracks: [], hypotheses: [], position_candidates: []};
    return this.lastResult;
  }
  update(frames, {bearingConstraints=[]} = {}) {
    const geographic = geographicContext(this.config);
    const identity = JSON.stringify(geographic);
    if (this.geographicIdentity !== identity) { this.reset(); this.geographicIdentity = identity; }
    if (!geographic.available) return this.unavailable(geographic.reason);
    this.config = geographicConfig(this.config);
    const crossFrequencySupport = this.crossFrequencySupport.update(frames);
    if ((frames || []).some(frame => (frame?.tracks?.data || []).some(track =>
      ['delay_sigma_bins', 'federated_propagation_sigma_km'].some(field =>
        track?.[field] !== undefined && (!numeric(track[field]) || Number(track[field]) < 0)))))
      return this.unavailable('Invalid source measurement uncertainty.');
    const result = fuseTrackCohort(frames, this.config, {}, {bearingConstraints});
    if (result.available && result.evidence_lineage_verified && !result.alignment_qualified) {
      this.tracks.clear(); this.envelopePersistence.reset();
      const diagnostic = {...result, operational_localization: false,
        hypotheses: (result.hypotheses || []).map(item => ({...item, resolved: false,
          diagnostic_reasons: [...new Set([...(item.diagnostic_reasons || []),
            'unbounded-cross-node-acquisition-alignment'])]})), tracks: [],
        position_candidates: (result.position_candidates || []).map(item => ({...item,
          operational_position: false, state: 'ENVELOPE_DIAGNOSTIC',
          diagnostic_reasons: [...new Set([...(item.diagnostic_reasons || []),
            'unbounded-cross-node-acquisition-alignment'])]}))};
      this.lastKey = result.key; this.lastResult = diagnostic; this.lastReceiptAt = Date.now();
      return diagnostic;
    }
    if (!result.available) return this.unavailable(result.reason || 'Invalid fusion input.',
      {...this.lastResult, cross_frequency_support: crossFrequencySupport});
    if (result.key === this.lastKey && result.timestamp === this.lastResult?.timestamp)
      return this.snapshot();
    const timestamp = result.timestamp;
    if (this.lastResult && this.lastResult.capture_epoch !== result.capture_epoch) {
      if (this.seenEpochs.has(result.capture_epoch))
        return this.unavailable('Previously consumed capture epoch was replayed.');
      this.tracks.clear(); this.lastResult = null;
      this.envelopePersistence.reset();
      this.seenCaptureIntervals.clear(); this.seenEvidenceItems.clear(); this.lastCaptureEnd = null;
    }
    const interval = `${result.capture_first_input_sample}:${result.capture_end_input_sample}`;
    // Re-delivery of an accepted observation is a no-op, including an older
    // CPI. Keep receipt age unchanged so replay cannot revive stale support.
    if (this.seenCaptureIntervals.get(interval) === timestamp) return this.snapshot();
    if (this.lastResult && finite(this.lastResult.timestamp) &&
        timestamp <= this.lastResult.timestamp)
      return this.unavailable('Fusion observation time did not advance.');
    if (result.evidence_lineage_verified && result.alignment_qualified) {
      if (!Array.isArray(result.evidence_items) || !result.evidence_items.length ||
          result.evidence_items.some(item => this.seenEvidenceItems.has(item)))
        return this.unavailable('Fusion source evidence was missing or already consumed.');
      for (const item of result.evidence_items) this.seenEvidenceItems.add(item);
      while (this.seenEvidenceItems.size > 512)
        this.seenEvidenceItems.delete(this.seenEvidenceItems.values().next().value);
    } else {
      // Raw capture evidence can vote only once, regardless of later presentation
      // timestamps. The end watermark also rejects old intervals after eviction
      // from the bounded ledger and prevents overlapping windows reusing samples.
      if (this.seenCaptureIntervals.has(interval) || this.lastCaptureEnd !== null &&
          result.capture_first_input_sample < this.lastCaptureEnd)
        return this.unavailable('Fusion source intervals overlap previously consumed evidence.');
      this.seenCaptureIntervals.set(interval, timestamp);
      if (this.seenCaptureIntervals.size > 128)
        this.seenCaptureIntervals.delete(this.seenCaptureIntervals.keys().next().value);
      this.lastCaptureEnd = result.capture_end_input_sample;
    }
    this.seenEpochs.add(result.capture_epoch);
    for (const [id, track] of this.tracks) if ((timestamp - track.timestamp) / 1000 > this.maximumCoastSeconds)
      this.tracks.delete(id);
    const hypotheses = result.hypotheses.map((item, index) => ({...item, index,
      diagnostic_reasons: [...item.diagnostic_reasons]}));
    const observation = hypothesis => ({timestamp,
      center: [hypothesis.local_east_km, hypothesis.local_north_km, hypothesis.local_up_km],
      covariance: hypothesis.uncertainty.covariance_enu_km2,
      contributors: new Map((hypothesis.contributors || []).map(c => [c.illuminator, {
        excess_path_km: c.excess_path_km, bistatic_range_rate_km_s: c.bistatic_range_rate_km_s,
        range_sigma_km: c.range_sigma_km}]))});
    const pairs = [], motionRejectedHypotheses = new Set();
    let covarianceAttempts = 0, covarianceAttemptBudgetExhausted = false;
    const evidenceIndependent = (track, hypothesis) => {
      const seen = track.consumedSequences;
      if (!seen) return true;
      let hasExplicitSeq = false, anyFresh = false;
      for (const c of hypothesis.contributors || []) {
        const seqs = c.measurement_evidence?.sequences;
        if (!Array.isArray(seqs) || !seqs.length) continue;
        hasExplicitSeq = true;
        const prev = seen.get(c.illuminator);
        if (!prev || seqs.every(sq => !prev.has(sq))) anyFresh = true;
      }
      return !hasExplicitSeq || anyFresh;
    };
    const recordSequences = (track, hypothesis) => {
      if (!track.consumedSequences) track.consumedSequences = new Map();
      for (const c of hypothesis.contributors || []) {
        const seqs = c.measurement_evidence?.sequences;
        if (!Array.isArray(seqs) || !seqs.length) continue;
        if (!track.consumedSequences.has(c.illuminator)) track.consumedSequences.set(c.illuminator, new Set());
        const set = track.consumedSequences.get(c.illuminator);
        for (const sq of seqs) set.add(sq);
        while (set.size > 64) set.delete(set.values().next().value);
      }
    };
    const mahalanobisScore = (delta, cov, horizontalOnly = false) => {
      if (!cov) return norm(delta);
      if (horizontalOnly) {
        const det = cov[0][0] * cov[1][1] - cov[0][1] ** 2;
        if (!(det > 1e-12)) return Math.hypot(delta[0], delta[1]);
        const d2 = (cov[1][1] * delta[0] ** 2 - 2 * cov[0][1] * delta[0] * delta[1] + cov[0][0] * delta[1] ** 2) / det;
        return Math.sqrt(Math.max(0, d2));
      }
      const inv = inverse3(cov);
      if (!inv) return norm(delta);
      return Math.sqrt(Math.max(0, dot(delta, inv.matrix.map(row => dot(row, delta)))));
    };
    const dopplerConsistentWithHistory = (track, point, hypothesis, nowMs) => {
      const firstObs = track.motionHistory[0];
      if (!firstObs) return true;
      const spanS = (nowMs - firstObs.timestamp) / 1000;
      if (!(spanS >= 1.0)) return true;
      // Per-lane bistatic range change vs integrated Doppler range-rate check (F08):
      // uses exact per-lane delay sigma without 3D GDOP amplification.
      if (firstObs.contributors && Array.isArray(hypothesis.contributors)) {
        let compared = 0, inconsistent = 0;
        for (const c of hypothesis.contributors) {
          const b = firstObs.contributors.get(c.illuminator);
          if (!b || !finite(c.excess_path_km) || !finite(b.excess_path_km) ||
              !finite(c.bistatic_range_rate_km_s) || !finite(b.bistatic_range_rate_km_s)) continue;
          const obsDelta = c.excess_path_km - b.excess_path_km;
          const avgRate = 0.5 * (c.bistatic_range_rate_km_s + b.bistatic_range_rate_km_s);
          if (Math.abs(avgRate) < 0.08) continue;
          const expDelta = avgRate * spanS;
          const rangeNoise = 3 * Math.hypot(c.range_sigma_km || 0.06, b.range_sigma_km || 0.06);
          const rateTol = 0.02 * spanS;
          const accelMargin = 0.5 * this.maxAccelerationKmS2 * spanS * spanS;
          const tol = rangeNoise + rateTol + accelMargin;
          compared += 1;
          if (Math.abs(obsDelta - expDelta) > tol) inconsistent += 1;
        }
        if (compared >= 2 && inconsistent >= Math.ceil(compared / 2)) return false;
      }
      const dk = hypothesis.doppler_kinematics;
      if (!dk?.available || dk.consistent === false || !Array.isArray(dk.velocity_enu_km_s)) return true;
      const dVel = [dk.velocity_enu_km_s[0], dk.velocity_enu_km_s[1]];
      const dHorizSpeedKmS = Math.hypot(dVel[0], dVel[1]);
      const dSigKmS = (dk.horizontal_speed_sigma_m_s ?? dk.speed_sigma_m_s ?? 20) / 1000;
      if (dHorizSpeedKmS - 3 * dSigKmS < 0.08) return true;
      const obsDisp = [point[0] - firstObs.center[0], point[1] - firstObs.center[1]];
      const obsProj = (obsDisp[0] * dVel[0] + obsDisp[1] * dVel[1]) / dHorizSpeedKmS;
      const posSig = Math.hypot(hypothesis.uncertainty?.horizontal_sigma_km || .5,
        Math.sqrt((firstObs.covariance?.[0]?.[0] || .25) + (firstObs.covariance?.[1]?.[1] || .25)));
      const minExpectedKm = Math.max(0, (dHorizSpeedKmS - 3 * dSigKmS) * spanS - .5 * this.maxAccelerationKmS2 * spanS * spanS);
      return obsProj + 3 * posSig >= minExpectedKm * 0.5 || minExpectedKm <= 0.5;
    };
    const promotable = hypotheses.filter(item => item.resolved || item.horizontal_qualified === true);
    for (const track of this.tracks.values()) for (const hypothesis of promotable) {
      const dt = (timestamp - track.timestamp) / 1000;
      let point = [hypothesis.local_east_km, hypothesis.local_north_km, hypothesis.local_up_km];
      let velocity = sub(point, track.point).map(value => value / dt);
      const predicted = track.point.map((value, index) => value + track.velocity[index] * dt);
      const isHorizPair = hypothesis.horizontal_qualified === true || track.hypothesis?.horizontal_qualified === true;
      const velocitySeparation = (track.velocityIntervalSeconds + dt) / 2;
      const speed = isHorizPair ? Math.hypot(velocity[0], velocity[1]) : norm(velocity);
      const acceleration = track.velocityKnown ?
        (isHorizPair ? Math.hypot(velocity[0] - track.velocity[0], velocity[1] - track.velocity[1]) :
          norm(sub(velocity, track.velocity))) / velocitySeparation : 0;
      let motionValid = dt > 0 && speed <= this.maxSpeedKmS && acceleration <= this.maxAccelerationKmS2;
      const keys = new Set(track.hypothesis.contributors.map(item => `${item.illuminator}:${item.track_id}`));
      const sharedContributor = hypothesis.contributors.some(item => keys.has(`${item.illuminator}:${item.track_id}`));
      const horizDeltaKm = Math.hypot(point[0] - predicted[0], point[1] - predicted[1]);
      const nearPredicted = dt > 0 && horizDeltaKm <= this.maxSpeedKmS * dt + 3 * Math.max(
        hypothesis.uncertainty.horizontal_sigma_km, track.hypothesis?.uncertainty?.horizontal_sigma_km || .5);
      const history = [...track.motionHistory, observation(hypothesis)];
      let witness = null;
      if (!motionValid && (sharedContributor || nearPredicted) && covarianceAttempts < 64) {
        covarianceAttempts += 1;
        witness = boundedMotionTrajectory(history, {maxSpeedKmS: this.maxSpeedKmS,
          maxAccelerationKmS2: this.maxAccelerationKmS2});
        if (witness) {
          const envelope = result.aircraft_envelope, receiver = this.config.location.rx;
          if (!witness.points.every(value => {
                const altitude = geographicPoint3d(receiver, value).altitude;
                return altitude >= envelope.minimum_altitude_m && altitude <= envelope.maximum_altitude_m &&
                  norm(value) <= envelope.maximum_receiver_range_km;
              })) witness = null;
        }
        if (witness) {
          point = witness.points.at(-1); velocity = witness.velocity; motionValid = true;
        }
      } else if (!motionValid && sharedContributor) covarianceAttemptBudgetExhausted = true;
      if (motionValid && !dopplerConsistentWithHistory(track, point, hypothesis, timestamp)) {
        motionValid = false;
        motionRejectedHypotheses.add(hypothesis);
      }
      if (!motionValid && sharedContributor) motionRejectedHypotheses.add(hypothesis);
      if (motionValid) {
        const score = mahalanobisScore(sub(point, predicted), hypothesis.uncertainty.covariance_enu_km2, isHorizPair);
        pairs.push({track, hypothesis, point, velocity, dt, history, witness, distance: score});
      }
    }
    pairs.sort((left, right) => left.distance - right.distance);
    const usedTracks = new Set(), usedHypotheses = new Set();
    for (const pair of pairs) {
      if (usedTracks.has(pair.track.id) || usedHypotheses.has(pair.hypothesis.index)) continue;
      usedTracks.add(pair.track.id); usedHypotheses.add(pair.hypothesis.index);
      const independentVote = evidenceIndependent(pair.track, pair.hypothesis);
      pair.track.velocity = pair.velocity; pair.track.velocityKnown = true;
      pair.track.velocityIntervalSeconds = pair.dt;
      pair.track.point = pair.point;
      pair.track.timestamp = timestamp; pair.track.misses = 0;
      if (independentVote) {
        pair.track.hits.push(true);
        pair.track.hits = pair.track.hits.slice(-this.n);
        recordSequences(pair.track, pair.hypothesis);
      }
      pair.track.hypothesis = pair.hypothesis;
      pair.track.motionHistory = pair.history.map((item, index) => ({...item,
        point: pair.witness ? pair.witness.points[index] : (item.point ?? item.center)}));
      if (pair.track.motionHistory.length > 8) {
        pair.track.motionHistory = pair.track.motionHistory.slice(-8);
        pair.track.motionHistory[0].fixed = true; pair.track.motionHistory[1].fixed = true;
      }
      pair.track.motionAssociation = {method: pair.witness ? 'covariance-ellipsoid-trajectory-witness' : 'point-estimate',
        ellipsoid_sigma: 3, calibrated: false,
        history_observations: pair.track.motionHistory.length,
        maximum_speed_m_s: this.maxSpeedKmS * 1000,
        maximum_secant_acceleration_m_s2: this.maxAccelerationKmS2 * 1000,
        witness_iterations: pair.witness?.iterations ?? 0,
        current_mahalanobis_distance: pair.witness?.currentMahalanobisDistance ?? 0};
      if (pair.track.hits.filter(Boolean).length >= this.m) pair.track.confirmed = true;
    }
    for (const hypothesis of motionRejectedHypotheses) if (!usedHypotheses.has(hypothesis.index)) {
      hypothesis.motion_rejected = true;
      hypothesis.diagnostic_reasons.push('no-certified-bounded-motion-continuation');
    }
    for (const track of this.tracks.values()) if (!usedTracks.has(track.id)) {
      track.hits.push(false); track.hits = track.hits.slice(-this.n); track.misses += 1;
    }
    for (const hypothesis of promotable) if (!hypothesis.motion_rejected && !usedHypotheses.has(hypothesis.index)) {
      const id = `F${String(this.nextId++).padStart(4, '0')}`;
      const newTrack = {id, point: [hypothesis.local_east_km, hypothesis.local_north_km, hypothesis.local_up_km],
        velocity: [0, 0, 0], velocityKnown: false, velocityIntervalSeconds: null,
        timestamp, hits: [true], misses: 0,
        confirmed: false, hypothesis, motionHistory: [observation(hypothesis)],
        lineageEpoch: result.capture_epoch, consumedSequences: new Map()};
      recordSequences(newTrack, hypothesis);
      this.tracks.set(id, newTrack);
    }
    for (const [id, track] of this.tracks)
      if (track.misses > this.deleteAfter) this.tracks.delete(id);
    const receiver = this.config?.location?.rx;
    const tracks = [...this.tracks.values()].map(track => {
      const elapsed = (timestamp - track.timestamp) / 1000;
      const point = track.point.map((value, index) => value + track.velocity[index] * elapsed);
      const position = geographicPoint3d(receiver, point);
      const motionEnvelope = (this.maxSpeedKmS + norm(track.velocity)) * elapsed;
      const witnessScale = (1 + (track.motionAssociation?.current_mahalanobis_distance || 0)) ** 2;
      const covariance = track.hypothesis.uncertainty.covariance_enu_km2.map((row, rowIndex) => row.map((value, columnIndex) =>
        value * witnessScale + (rowIndex === columnIndex ? motionEnvelope ** 2 : 0)));
      const normal = basis(position)[2], altitudeGradient = basis(receiver).map(axis => dot(axis, normal));
      const isHoriz = track.hypothesis.horizontal_qualified === true && !track.hypothesis.resolved;
      const uncertainty = {...track.hypothesis.uncertainty,
        kind: track.misses ? 'propagated' : 'estimated', covariance_enu_km2: covariance,
        horizontal_sigma_km: Math.sqrt(covariance[0][0] + covariance[1][1]), vertical_sigma_km: Math.sqrt(covariance[2][2]),
        altitude_sigma_m: 1000 * Math.sqrt(dot(altitudeGradient, covariance.map(row => dot(row, altitudeGradient)))),
        measurement_covariance_enu_km2: track.hypothesis.uncertainty.covariance_enu_km2,
        witness_recentring_covariance_scale: witnessScale,
        propagation_seconds: elapsed, propagation_model: 'constant-velocity-with-maximum-speed-position-envelope',
        additional_position_envelope_km: motionEnvelope};
      const state = track.confirmed ?
        (isHoriz ? (track.misses ? 'FUSED_HORIZONTAL_COASTING' : 'FUSED_HORIZONTAL_ACTIVE') :
          (track.misses ? 'FUSED_COASTING' : 'FUSED_ACTIVE')) :
        'FUSED_CANDIDATE';
      return {id: track.id, track_key: `${result.capture_epoch ?? 'local'}:${track.id}`,
        latitude: position.latitude, longitude: position.longitude,
        altitude: isHoriz ? null : position.altitude,
        altitude_resolved: !isHoriz,
        localization_mode: isHoriz ? 'horizontal-only' : '3d',
        local_east_km: point[0], local_north_km: point[1], local_up_km: point[2],
        timestamp, measurement_timestamp: track.timestamp,
        coast_age_seconds: elapsed,
        bounded_coast: track.confirmed && track.misses > 0 && elapsed <= 5,
        qualification: {qualified: track.confirmed, mode: isHoriz ? 'horizontal-only' : '3d'},
        velocity_east_km_s: track.velocity[0], velocity_north_km_s: track.velocity[1], velocity_up_km_s: track.velocity[2],
        speed_m_s: norm(track.velocity) * 1000,
        motion_association: track.motionAssociation ?? null,
        state,
        supporting_frames: track.hits.filter(Boolean).length,
        required_supporting_frames: this.m, misses: track.misses,
        contributors: track.misses ? [] : track.hypothesis.contributors,
        support: track.misses ? 0 : track.hypothesis.support,
        last_measured_support: track.hypothesis.support,
        geometric_support: track.misses ? 0 : track.hypothesis.support,
        altitude_model: isHoriz ? 'horizontal-profiled-altitude-unresolved' : 'three-dimensional-wgs84-ellipsoid',
        uncertainty};
    });
    this.lastKey = result.key;
    result.position_candidates = this.envelopePersistence.update(result.position_candidates || [],timestamp,
      (result.capture_epoch_verified === true ||
        result.evidence_lineage_verified === true && result.alignment_qualified === true) &&
        result.envelope_computation?.truncated === false);
    this.lastResult = {...result, operational_localization: tracks.some(item => item.state === 'FUSED_ACTIVE'),
      horizontal_localization: tracks.some(item => item.state === 'FUSED_HORIZONTAL_ACTIVE'),
      motion_association_computation: {covariance_feasibility_attempts: covarianceAttempts,
        attempt_limit: 64, attempt_budget_exhausted: covarianceAttemptBudgetExhausted,
        iteration_limit_per_attempt: 128, history_observation_limit: 8,
        uncertified_continuation_policy: 'reject-without-claiming-proof-of-impossibility'},
      hypotheses: hypotheses.map(({index, ...item}) => ({...item, resolved: item.resolved && !item.motion_rejected})), tracks};
    this.lastResult.cross_frequency_support = crossFrequencySupport;
    this.lastReceiptAt = Date.now();
    return this.lastResult;
  }
}

module.exports = {localPoint3d, geographicPoint3d, excessPath3d, tripleRoots,
  cohortIdentity, siteCatalog, laneMeasurements, geometryGroups, fuseTrackCohort, validateFusionAgainstAdsb,
  rawDetectionMeasurements, CrossFrequencySupportTracker, MultiIlluminatorTrackFuser};
