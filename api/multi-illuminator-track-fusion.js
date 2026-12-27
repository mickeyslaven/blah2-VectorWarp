'use strict';
const {geographicContext, geographicConfig} = require('./replay-geographic-sites');

const {inverse} = require('./bistatic-geolocation');
const {envelopeCandidates, constrainWithBearing, EnvelopePersistence} = require('./altitude-envelope-fusion');
const {boundedMotionTrajectory, continuousReachable, continuousTripleReachable, continuousSequenceFeasible} = require('./bounded-motion-feasibility');
const {MultiFrameBranchResolver, jacobianDet3, sameOrientationConvexBasin, dopplerVelocityStepCheck} = require('./multi-frame-branch-resolver');
const {HorizontalClutterQuarantine} = require('./horizontal-clutter-quarantine');

const C_KM_S = 299792.458;
const finite = value => typeof value === 'number' && Number.isFinite(value);
const radians = degrees => degrees * Math.PI / 180;
const degrees = value => value * 180 / Math.PI;
// ASSOCIATED is still a tracker candidate in VectorWarp.  Feeding it into the
// geographic solver multiplies candidate clutter across illuminators and can
// make an unconfirmed range crossing look like a localized aircraft.
const operationalStates = new Set(['ACTIVE', 'CONFIRMED']);
const DEFAULT_LIMITS = Object.freeze({measurementsPerLane: 64, pairEvaluations: 65536,
  hypotheses: 4096});
const COVARIANCE_ATTEMPT_LIMIT = 256;
const statePriority = Object.freeze({CONFIRMED: 4, ACTIVE: 4, COASTING: 3, ASSOCIATED: 2});
const DEFAULT_GEOMETRY = Object.freeze({siteSeparationKm: .1, rangeNoiseSigmaKm: .05,
  maximumCondition: 100, maximumHorizontalSigmaKm: 2, maximumHorizontalDisplaySigmaKm: 5, maximumVerticalSigmaKm: 2,
  minimumAltitudeM: 0, maximumAltitudeM: 20000, maximumReceiverRangeKm: 300, maximumSpeedMps:450,
  maximumVerticalSpeedMps: 75});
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
function solveTriple3x4(t0, s0, rhs0, t1, s1, rhs1, t2, s2, rhs2, m0, m1, m2) {
  // Rows are [tx, ty, tz, -s] * [x, y, z, r]^T = rhs.
  // Compute all 4 3x3 column determinants via shared 2x2 minors (exact same pivot selection as 4x inverse3).
  const x0 = t0[0], y0 = t0[1], z0 = t0[2], w0 = -s0;
  const x1 = t1[0], y1 = t1[1], z1 = t1[2], w1 = -s1;
  const x2 = t2[0], y2 = t2[1], z2 = t2[2], w2 = -s2;
  // Choose column to leave free with largest |det| of remaining 3 columns
  const det3 = x0 * (y1 * z2 - z1 * y2) - y0 * (x1 * z2 - z1 * x2) + z0 * (x1 * y2 - y1 * x2);
  const det0 = y0 * (z1 * w2 - w1 * z2) - z0 * (y1 * w2 - w1 * y2) + w0 * (y1 * z2 - z1 * y2);
  const det1 = x0 * (z1 * w2 - w1 * z2) - z0 * (x1 * w2 - w1 * x2) + w0 * (x1 * z2 - z1 * x2);
  const det2 = x0 * (y1 * w2 - w1 * y2) - y0 * (x1 * w2 - w1 * x2) + w0 * (x1 * y2 - y1 * x2);
  let bestFree = -1, bestAbs = 1e-12, bestDet = 0;
  const abs0 = Math.abs(det0), abs1 = Math.abs(det1), abs2 = Math.abs(det2), abs3 = Math.abs(det3);
  if (abs0 > bestAbs) { bestAbs = abs0; bestFree = 0; bestDet = det0; }
  if (abs1 > bestAbs) { bestAbs = abs1; bestFree = 1; bestDet = det1; }
  if (abs2 > bestAbs) { bestAbs = abs2; bestFree = 2; bestDet = det2; }
  if (abs3 > bestAbs) { bestAbs = abs3; bestFree = 3; bestDet = det3; }
  if (bestFree < 0) return [];

  // Extract 3 pivot columns [A, B, C] and free column F
  let a0, b0, c0, f0, a1, b1, c1, f1, a2, b2, c2, f2;
  if (bestFree === 3) {
    a0 = x0; b0 = y0; c0 = z0; f0 = w0;
    a1 = x1; b1 = y1; c1 = z1; f1 = w1;
    a2 = x2; b2 = y2; c2 = z2; f2 = w2;
  } else if (bestFree === 0) {
    a0 = y0; b0 = z0; c0 = w0; f0 = x0;
    a1 = y1; b1 = z1; c1 = w1; f1 = x1;
    a2 = y2; b2 = z2; c2 = w2; f2 = x2;
  } else if (bestFree === 1) {
    a0 = x0; b0 = z0; c0 = w0; f0 = y0;
    a1 = x1; b1 = z1; c1 = w1; f1 = y1;
    a2 = x2; b2 = z2; c2 = w2; f2 = y2;
  } else {
    a0 = x0; b0 = y0; c0 = w0; f0 = z0;
    a1 = x1; b1 = y1; c1 = w1; f1 = z1;
    a2 = x2; b2 = y2; c2 = w2; f2 = z2;
  }
  const invD = 1 / bestDet;
  const i00 = (b1 * c2 - c1 * b2) * invD, i01 = (c0 * b2 - b0 * c2) * invD, i02 = (b0 * c1 - c0 * b1) * invD;
  const i10 = (c1 * a2 - a1 * c2) * invD, i11 = (a0 * c2 - c0 * a2) * invD, i12 = (c0 * a1 - a0 * c1) * invD;
  const i20 = (a1 * b2 - b1 * a2) * invD, i21 = (b0 * a2 - a0 * b2) * invD, i22 = (a0 * b1 - b0 * a1) * invD;

  const p0 = i00 * rhs0 + i01 * rhs1 + i02 * rhs2;
  const p1 = i10 * rhs0 + i11 * rhs1 + i12 * rhs2;
  const p2 = i20 * rhs0 + i21 * rhs1 + i22 * rhs2;
  const d0 = -(i00 * f0 + i01 * f1 + i02 * f2);
  const d1 = -(i10 * f0 + i11 * f1 + i12 * f2);
  const d2 = -(i20 * f0 + i21 * f1 + i22 * f2);

  let ax, ay, az, ar, bx, by, bz, br;
  if (bestFree === 3) { ax = d0; ay = d1; az = d2; ar = 1; bx = p0; by = p1; bz = p2; br = 0; }
  else if (bestFree === 0) { ax = 1; ay = d0; az = d1; ar = d2; bx = 0; by = p0; bz = p1; br = p2; }
  else if (bestFree === 1) { ax = d0; ay = 1; az = d1; ar = d2; bx = p0; by = 0; bz = p1; br = p2; }
  else { ax = d0; ay = d1; az = 1; ar = d2; bx = p0; by = p1; bz = 0; br = p2; }

  const aa = ax * ax + ay * ay + az * az - ar * ar;
  const bb = 2 * (ax * bx + ay * by + az * bz - ar * br);
  const cc = bx * bx + by * by + bz * bz - br * br;
  const discriminant = bb * bb - 4 * aa * cc;
  if (!finite(discriminant)) return [];
  if (discriminant < 0) {
    if (Math.abs(aa) < 1e-12) return [];
    const t = -bb / (2 * aa);
    const vx = ax * t + bx, vy = ay * t + by, vz = az * t + bz, vr = ar * t + br;
    if (!finite(vx) || !finite(vy) || !finite(vz)) return [];
    let v3 = [vx, vy, vz];
    const sig0 = Math.max(1e-6, m0.sigmaKm || .05), sig1 = Math.max(1e-6, m1.sigmaKm || .05), sig2 = Math.max(1e-6, m2.sigmaKm || .05);
    let vrOk = vr > 0 && vr <= s0 + 2.0 && vr <= s1 + 2.0 && vr <= s2 + 2.0;
    let r0 = vrOk ? Math.abs(excessPath3d(v3, t0) - m0.excessKm) / sig0 : Infinity;
    let r1 = vrOk ? Math.abs(excessPath3d(v3, t1) - m1.excessKm) / sig1 : Infinity;
    let r2 = vrOk ? Math.abs(excessPath3d(v3, t2) - m2.excessKm) / sig2 : Infinity;
    if (!vrOk || Math.max(r0, r1, r2) > 12) {
      // C1 fold recovery: algebraic vertex t=-bb/(2*aa) slides along shallow fold tangent under 10-50m noise.
      // Run damped 2D fixed-altitude Gauss-Newton near the fold to recover genuine <3-sigma low-altitude 3-site aircraft.
      const vNorm = Math.hypot(vx, vy);
      let x = vNorm <= 150 ? vx : (t0[0] + t1[0] + t2[0]) / 3;
      let y = vNorm <= 150 ? vy : (t0[1] + t1[1] + t2[1]) / 3;
      const z = Math.max(0.05, Math.min(2.0, finite(vz) ? Math.abs(vz) : 0.25));
      const txs = [t0, t1, t2], exs = [m0.excessKm, m1.excessKm, m2.excessKm], sigs = [sig0, sig1, sig2];
      for (let it = 0; it < 10; it += 1) {
        let h00 = 1e-3, h01 = 0, h11 = 1e-3, g0 = 0, g1 = 0;
        const pt = [x, y, z], rR = Math.hypot(x, y, z);
        if (!(rR > 1e-6)) break;
        for (let k = 0; k < 3; k += 1) {
          const tx = txs[k], dx = x - tx[0], dy = y - tx[1], dz = z - tx[2], rT = Math.hypot(dx, dy, dz);
          if (!(rT > 1e-6)) continue;
          const res = (excessPath3d(pt, tx) - exs[k]) / sigs[k];
          const j0 = (x / rR + dx / rT) / sigs[k], j1 = (y / rR + dy / rT) / sigs[k];
          h00 += j0 * j0; h01 += j0 * j1; h11 += j1 * j1; g0 += j0 * res; g1 += j1 * res;
        }
        const det = h00 * h11 - h01 * h01;
        if (!(det > 1e-12)) break;
        const sx = (h11 * g0 - h01 * g1) / det, sy = (-h01 * g0 + h00 * g1) / det;
        const step = Math.hypot(sx, sy);
        const scale = step > 20 ? 20 / step : 1;
        x -= sx * scale; y -= sy * scale;
        if (step < 1e-4) break;
      }
      const cand = [x, y, z];
      const cr0 = Math.abs(excessPath3d(cand, t0) - m0.excessKm) / sig0;
      const cr1 = Math.abs(excessPath3d(cand, t1) - m1.excessKm) / sig1;
      const cr2 = Math.abs(excessPath3d(cand, t2) - m2.excessKm) / sig2;
      if (Math.max(cr0, cr1, cr2) <= 3.0) {
        v3 = cand; r0 = cr0; r1 = cr1; r2 = cr2;
      }
    }
    if (!(Math.max(r0, r1, r2) <= 12)) return [];
    return v3[2] <= .5 ? [v3, [v3[0], v3[1], Math.max(2.0, Math.abs(v3[2]))]] : [v3];
  }
  const out = [];
  let rA, rB, nRoots = 0;
  if (Math.abs(aa) < 1e-12) {
    if (Math.abs(bb) > 1e-12) { rA = -cc / bb; nRoots = 1; }
  } else {
    const q = -.5 * (bb + (bb >= 0 ? 1 : -1) * Math.sqrt(discriminant));
    if (q === 0) { rA = -bb / (2 * aa); nRoots = 1; }
    else { rA = q / aa; rB = cc / q; nRoots = 2; }
  }
  for (let ri = 0; ri < nRoots; ri += 1) {
    const t = ri === 0 ? rA : rB;
    const vx = ax * t + bx, vy = ay * t + by, vz = az * t + bz, vr = ar * t + br;
    if (finite(vx) && finite(vy) && finite(vz) && vr > 0 &&
        vr <= s0 + 1e-6 && vr <= s1 + 1e-6 && vr <= s2 + 1e-6) {
      out.push([vx, vy, vz]);
    }
  }
  return out;
}

function tripleRoots(measurements) {
  const m0 = measurements[0], m1 = measurements[1], m2 = measurements[2];
  const t0 = m0.transmitter, t1 = m1.transmitter, t2 = m2.transmitter;
  const n0 = m0.txNorm ?? norm(t0), n1 = m1.txNorm ?? norm(t1), n2 = m2.txNorm ?? norm(t2);
  const s0 = m0.totalPath ?? (n0 + m0.excessKm);
  const s1 = m1.totalPath ?? (n1 + m1.excessKm);
  const s2 = m2.totalPath ?? (n2 + m2.excessKm);
  const rhs0 = m0.rhs ?? 0.5 * (n0 * n0 - s0 * s0);
  const rhs1 = m1.rhs ?? 0.5 * (n1 * n1 - s1 * s1);
  const rhs2 = m2.rhs ?? 0.5 * (n2 * n2 - s2 * s2);
  return solveTriple3x4(t0, s0, rhs0, t1, s1, rhs1, t2, s2, rhs2, m0, m1, m2);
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
    site = null, geometry = DEFAULT_GEOMETRY, {recentActiveTracks = null, currentEpoch = null,
      frameTimestamp = null, cpiSeconds = 0.5} = {}) {
  const sampleRate = Number(frame?.sample_rate_hz ?? definition?.output_sample_rate_hz);
  const carrierHz = Number(frame?.frequency_hz ?? definition?.frequency_hz);
  const transmitter = definition?.transmitter;
  if (!finite(sampleRate) || !(sampleRate > 0) || !finite(carrierHz) || !(carrierHz > 0) ||
      frame?.sample_rate_hz !== undefined && sampleRate !== Number(definition?.output_sample_rate_hz) ||
      frame?.frequency_hz !== undefined && carrierHz !== Number(definition?.frequency_hz) ||
      !validLocation(receiver) || !validLocation(transmitter) || site?.invalid) return [];
  const tx = localPoint3d(receiver, transmitter), resolutionKm = C_KM_S / sampleRate;
  const transmitterSite = site?.identity || `site:${transmitter.site_id || definition.id}`;
  const maxShortCoastSec = Math.min(2.0, Math.max(1.0, 3 * cpiSeconds));
  const shortCoastAge = track => {
    if (!recentActiveTracks || !finite(frameTimestamp) || currentEpoch === null) return null;
    if (String(track?.state || '').toUpperCase() !== 'COASTING') return null;
    const rec = recentActiveTracks.get(`${frame.id}:${String(track.id)}`);
    if (!rec || rec.epoch !== currentEpoch || rec.activeCount < 2) return null;
    const ageSec = (frameTimestamp - rec.timestamp) / 1000;
    return ageSec > 0 && ageSec <= maxShortCoastSec ? ageSec : null;
  };
  const allEligible = (Array.isArray(frame?.tracks?.data) ? frame.tracks.data : [])
    .filter(track => {
      if (track?.id === undefined || track?.id === null) return false;
      if (!numeric(track?.delay) || !numeric(track?.doppler) || !(Number(track.delay) > 0)) return false;
      if (track.delay_sigma_bins !== undefined &&
          (!numeric(track.delay_sigma_bins) || Number(track.delay_sigma_bins) < 0)) return false;
      if (track.federated_propagation_sigma_km !== undefined &&
          (!numeric(track.federated_propagation_sigma_km) || Number(track.federated_propagation_sigma_km) < 0)) return false;
      const st = String(track?.state || '').toUpperCase();
      if (operationalStates.has(st) &&
          track?.measured !== false && String(track?.source || '').toLowerCase() !== 'prediction') return true;
      return shortCoastAge(track) !== null;
    })
    .map(track => {
      const st = String(track.state).toUpperCase();
      const coastAgeSec = st === 'COASTING' ? shortCoastAge(track) : null;
      const coastSigmaKm = coastAgeSec !== null ? 0.08 * Math.max(1, coastAgeSec / Math.max(0.1, cpiSeconds)) : 0;
      return {lane: frame.id, trackId: String(track.id), state: st,
        isCoasting: coastAgeSec !== null,
        ...(coastAgeSec !== null ? {coastAgeSeconds: coastAgeSec} : {}),
        delayBins: Number(track.delay), excessKm: Number(track.delay) * resolutionKm,
        dopplerHz: Number(track.doppler), rangeRateKmS: -Number(track.doppler) * C_KM_S / carrierHz,
        carrierHz, sampleRateHz: sampleRate, resolutionKm, transmitter: tx,
        sigmaKm: Math.hypot(resolutionKm / Math.sqrt(12), geometry.rangeNoiseSigmaKm, coastSigmaKm,
          numeric(track.delay_sigma_bins) && Number(track.delay_sigma_bins) > 0 ?
            Number(track.delay_sigma_bins) * resolutionKm : 0,
          numeric(track.federated_propagation_sigma_km) &&
            Number(track.federated_propagation_sigma_km) >= 0 ?
            Number(track.federated_propagation_sigma_km) : 0),
        transmitterSite,
        provenance: {illuminator: frame.id, track_id: String(track.id),
          frame: clone(frame?.provenance) ?? null, track: clone(track?.provenance) ?? null},
        measurementEvidence: coastAgeSec !== null ? null :
          clone(track?.measurement_evidence ?? track?.provenance?.measurement_evidence ?? null),
        falseAlarm: clone(track?.false_alarm ?? track?.false_alarm_probability ?? track?.pfa) ?? null,
        historyLength: Number(track.n) || 0};
    })
    .sort((left, right) => (statePriority[right.state] || 0) - (statePriority[left.state] || 0) ||
      right.historyLength - left.historyLength || left.trackId.localeCompare(right.trackId));
  const bounded = Math.max(1, limit);
  const sliced = allEligible.slice(0, bounded);
  sliced._truncated = allEligible.length > bounded;
  return sliced;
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
  const parseExactUint64 = value => {
    if (typeof value === 'bigint') return value >= 0n && value < (1n << 64n) ? value : null;
    if (typeof value !== 'string' || !/^\d+$/.test(value)) return null;
    try {
      const bi = BigInt(value);
      return bi >= 0n && bi < (1n << 64n) ? bi : null;
    } catch (_) { return null; }
  };
  const parseCompatUint64 = value => {
    if (Number.isSafeInteger(value) && value >= 0) return BigInt(value);
    return parseExactUint64(value);
  };
  const extractFrameLineage = frame => {
    const topNat = frame?.input_lineage;
    const trkNat = frame?.tracks?.input_lineage;
    const parseNat = nat => {
      if (!nat || nat.available !== true) return {present: false};
      const ep = parseExactUint64(nat.captureEpochExact);
      const st = parseExactUint64(nat.firstInputSampleExact);
      const en = parseExactUint64(nat.endInputSampleExact);
      if (ep === null || st === null || en === null || en <= st) return {present: true, valid: false};
      return {present: true, valid: true, epochBig: ep, epochExact: ep.toString(),
        startExact: st.toString(), endExact: en.toString(), startBig: st, endBig: en};
    };
    const pTop = parseNat(topNat), pTrk = parseNat(trkNat);
    if ((pTop.present && !pTop.valid) || (pTrk.present && !pTrk.valid)) return null;
    if (pTop.present && pTrk.present &&
        (pTop.epochExact !== pTrk.epochExact || pTop.startExact !== pTrk.startExact || pTop.endExact !== pTrk.endExact))
      return null;
    const nat = pTop.present ? pTop : (pTrk.present ? pTrk : null);
    if (nat) {
      let alignStBig = nat.startBig, alignEnBig = nat.endBig;
      if (frame.capture_sample_position_available === true) {
        const MAX_SAFE_BIG = BigInt(Number.MAX_SAFE_INTEGER);
        if (frame.capture_epoch !== undefined && frame.capture_epoch !== null) {
          if (nat.epochBig <= MAX_SAFE_BIG || typeof frame.capture_epoch === 'string') {
            const capEp = parseCompatUint64(frame.capture_epoch);
            if (capEp === null || capEp.toString() !== nat.epochExact) return null;
          } else if (typeof frame.capture_epoch === 'number' && frame.capture_epoch !== Number(nat.epochBig)) {
            return null;
          }
        }
        const hasCapBounds = frame.capture_first_input_sample !== undefined || frame.capture_end_input_sample !== undefined;
        if (hasCapBounds) {
          if (nat.endBig <= MAX_SAFE_BIG ||
              typeof frame.capture_first_input_sample === 'string' || typeof frame.capture_end_input_sample === 'string') {
            const capSt = parseCompatUint64(frame.capture_first_input_sample);
            const capEn = parseCompatUint64(frame.capture_end_input_sample);
            if (capSt === null || capEn === null || capEn <= capSt) return null;
            const rawDecim = topNat?.input_samples_per_output ?? trkNat?.input_samples_per_output ??
              frame?.input_samples_per_output ?? frame?.tracks?.input_samples_per_output;
            const decim = (Number.isSafeInteger(rawDecim) && rawDecim >= 1) ? BigInt(rawDecim) : 1n;
            // ReplayCoherentObserver.h:278-279 decimation offset contract (R4-H6).
            if ((nat.endBig - nat.startBig) !== (capEn - capSt) ||
                nat.startBig < capSt || (nat.startBig - capSt) >= decim) return null;
            alignStBig = capSt;
            alignEnBig = capEn;
          } else if (typeof frame.capture_first_input_sample === 'number' && typeof frame.capture_end_input_sample === 'number') {
            const capSt = frame.capture_first_input_sample;
            const capEn = frame.capture_end_input_sample;
            if (!Number.isFinite(capSt) || !Number.isFinite(capEn) ||
                !Number.isInteger(capSt) || !Number.isInteger(capEn) ||
                capSt < 0 || capEn <= capSt) return null;
            const rawDecim = topNat?.input_samples_per_output ?? trkNat?.input_samples_per_output ??
              frame?.input_samples_per_output ?? frame?.tracks?.input_samples_per_output;
            const decim = (Number.isSafeInteger(rawDecim) && rawDecim >= 1) ? BigInt(rawDecim) : 1n;
            const len = nat.endBig - nat.startBig;
            const lo = nat.startBig >= (decim - 1n) ? nat.startBig - (decim - 1n) : 0n;
            const hi = nat.startBig;
            if (capSt < Number(lo) || capSt > Number(hi) ||
                capEn < Number(lo + len) || capEn > Number(hi + len)) return null;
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
            const a1 = lb(x => Number(x), capSt), b1 = ub(x => Number(x), capSt);
            if (a1 > b1) return null;
            const a2 = lb(x => Number(x + len), capEn), b2 = ub(x => Number(x + len), capEn);
            const loInt = a1 > a2 ? a1 : a2, hiInt = b1 < b2 ? b1 : b2;
            if (loInt > hiInt) return null;
            // Align decimated lanes > 2^53 to exact preimage capture interval (R5-H6 / SubR6 #3).
            if (decim > 1n) {
              const capStBig = BigInt(capSt);
              alignStBig = (capStBig >= loInt && capStBig <= hiInt) ? capStBig : loInt;
              alignEnBig = alignStBig + len;
            }
          }
        }
      }
      const epochOut = nat.epochBig <= BigInt(Number.MAX_SAFE_INTEGER) ? Number(nat.epochBig) : nat.epochExact;
      return {captureAvailable: true, epoch: epochOut,
        start: alignStBig <= BigInt(Number.MAX_SAFE_INTEGER) ? Number(alignStBig) : alignStBig.toString(),
        end: alignEnBig <= BigInt(Number.MAX_SAFE_INTEGER) ? Number(alignEnBig) : alignEnBig.toString(),
        startExact: alignStBig.toString(), endExact: alignEnBig.toString(), epochExact: nat.epochExact};
    }
    const captureAvailable = frame.capture_sample_position_available === true;
    const rawEpoch = captureAvailable ? frame.capture_epoch : null;
    const start = captureAvailable ? frame.capture_first_input_sample : frame.first_input_sample;
    const end = captureAvailable ? frame.capture_end_input_sample : frame.end_input_sample;
    if (![start, end].every(Number.isSafeInteger) || start < 0 || end <= start) return null;
    if (captureAvailable && !(Number.isSafeInteger(rawEpoch) && rawEpoch >= 0 ||
        typeof rawEpoch === 'string' && rawEpoch.trim().length)) return null;
    const epBig = captureAvailable ? parseCompatUint64(rawEpoch) : null;
    const epochExact = rawEpoch === null ? 'legacy' : (epBig !== null ? epBig.toString() : String(rawEpoch));
    const epoch = epBig !== null && epBig <= BigInt(Number.MAX_SAFE_INTEGER) ? Number(epBig) : rawEpoch;
    return {captureAvailable, epoch, start, end,
      startExact: String(start), endExact: String(end), epochExact};
  };
  const lineages = frames.map(extractFrameLineage);
  if (lineages.some(l => !l)) return null;
  const first = frames[0], firstLin = lineages[0];
  const timestamp = Number(first.timestamp);
  const trackTimestamp = Number(first.tracks?.timestamp ?? first.timestamp);
  if (![first.timestamp, first.tracks?.timestamp ?? first.timestamp].every(numeric) ||
      ![timestamp, trackTimestamp].every(value => finite(value) && value >= 0)) return null;
  if (!frames.every((frame, idx) => {
    const lin = lineages[idx];
    return lin.captureAvailable === firstLin.captureAvailable &&
      lin.epochExact === firstLin.epochExact &&
      lin.startExact === firstLin.startExact &&
      lin.endExact === firstLin.endExact &&
      Number(frame.timestamp) === timestamp &&
      Number(frame.tracks?.timestamp ?? frame.timestamp) === trackTimestamp;
  })) return null;
  return {capture_epoch: firstLin.epoch, capture_epoch_exact: firstLin.epochExact,
    capture_first_input_sample: firstLin.start,
    capture_end_input_sample: firstLin.end,
    capture_first_input_sample_exact: firstLin.startExact,
    capture_end_input_sample_exact: firstLin.endExact,
    timestamp: trackTimestamp,
    capture_epoch_verified: firstLin.captureAvailable,
    key: `${firstLin.captureAvailable ? 'exact' : 'legacy'}:${firstLin.epochExact}:${firstLin.startExact}:${firstLin.endExact}`};
}

function selectMeasurements(point, groups, gateSigma = 3, lockedBySite = null, refVelocity = null, cpiSeconds = .5) {
  const selected = [];
  const px = point[0], py = point[1], pz = point[2];
  const rxR = Math.hypot(px, py, pz);
  const hasRefVel = refVelocity !== null && refVelocity !== undefined;
  const rateScale = hasRefVel ? Math.hypot(Math.max(2, 1 / Math.max(.1, cpiSeconds)), 1.5) : 0;
  for (let gi = 0; gi < groups.length; gi += 1) {
    const group = groups[gi];
    const locked = lockedBySite ? lockedBySite.get(group.site) : null;
    if (locked) {
      const tx = locked.transmitter;
      const txN = locked.txNorm ?? Math.hypot(tx[0], tx[1], tx[2]);
      const residualKm = rxR + Math.hypot(px - tx[0], py - tx[1], pz - tx[2]) - txN - locked.excessKm;
      const normalized = Math.abs(residualKm) / locked.sigmaKm;
      if (normalized <= gateSigma) {
        selected.push({measurement: locked, residualKm, normalized});
        continue;
      }
    }
    let best = null;
    const byExcess = group.byExcess;
    if (group.sameTx && byExcess && byExcess.length > 4) {
      const tx = group.repTx;
      const dx = px - tx[0], dy = py - tx[1], dz = pz - tx[2];
      const txR = Math.hypot(dx, dy, dz);
      const predExcess = rxR + txR - group.repTxNorm;
      const maxWin = gateSigma * group.maxSigmaKm + 1e-6;
      const loVal = predExcess - maxWin, hiVal = predExcess + maxWin;
      let lo = 0, hi = byExcess.length;
      while (lo < hi) {
        const mid = (lo + hi) >>> 1;
        if (byExcess[mid].excessKm < loVal) lo = mid + 1; else hi = mid;
      }
      const gx = (hasRefVel && rxR > 1e-6 && txR > 1e-6) ? (px / rxR + dx / txR) : 0;
      const gy = (hasRefVel && rxR > 1e-6 && txR > 1e-6) ? (py / rxR + dy / txR) : 0;
      const gz = (hasRefVel && rxR > 1e-6 && txR > 1e-6) ? (pz / rxR + dz / txR) : 0;
      const predRate = hasRefVel ? (gx * refVelocity[0] + gy * refVelocity[1] + gz * refVelocity[2]) : 0;
      const velValid = hasRefVel && rxR > 1e-6 && txR > 1e-6;
      for (let i = lo; i < byExcess.length; i += 1) {
        const measurement = byExcess[i];
        if (measurement.excessKm > hiVal) break;
        const residualKm = predExcess - measurement.excessKm;
        const normalized = Math.abs(residualKm) / measurement.sigmaKm;
        if (normalized > gateSigma) continue;
        let dopplerPenalty = 0;
        if (velValid && finite(measurement.rangeRateKmS) && finite(measurement.carrierHz) && measurement.carrierHz > 0) {
          const rateSig = (C_KM_S / measurement.carrierHz) * rateScale;
          dopplerPenalty = Math.abs(predRate - measurement.rangeRateKmS) / Math.max(1e-6, rateSig);
        }
        const rankScore = normalized + .25 * dopplerPenalty;
        if (!best || rankScore < best.rankScore - 1e-4 ||
            Math.abs(rankScore - best.rankScore) <= 1e-4 &&
              (measurement.lane.localeCompare(best.measurement.lane) ||
               measurement.trackId.localeCompare(best.measurement.trackId)) < 0)
          best = {measurement, residualKm, normalized, rankScore};
      }
    } else {
      const list = group.measurements;
      for (let i = 0; i < list.length; i += 1) {
        const measurement = list[i];
        const tx = measurement.transmitter;
        const dx = px - tx[0], dy = py - tx[1], dz = pz - tx[2];
        const txR = Math.hypot(dx, dy, dz);
        const txN = measurement.txNorm ?? Math.hypot(tx[0], tx[1], tx[2]);
        const residualKm = rxR + txR - txN - measurement.excessKm;
        const normalized = Math.abs(residualKm) / measurement.sigmaKm;
        if (normalized > gateSigma) continue;
        let dopplerPenalty = 0;
        if (hasRefVel && finite(measurement.rangeRateKmS) && finite(measurement.carrierHz) && measurement.carrierHz > 0 && rxR > 1e-6 && txR > 1e-6) {
          const predRate = (px / rxR + dx / txR) * refVelocity[0] +
            (py / rxR + dy / txR) * refVelocity[1] + (pz / rxR + dz / txR) * refVelocity[2];
          const rateSig = (C_KM_S / measurement.carrierHz) * rateScale;
          dopplerPenalty = Math.abs(predRate - measurement.rangeRateKmS) / Math.max(1e-6, rateSig);
        }
        const rankScore = normalized + .25 * dopplerPenalty;
        if (!best || rankScore < best.rankScore - 1e-4 ||
            Math.abs(rankScore - best.rankScore) <= 1e-4 &&
              (measurement.lane.localeCompare(best.measurement.lane) ||
               measurement.trackId.localeCompare(best.measurement.trackId)) < 0)
          best = {measurement, residualKm, normalized, rankScore};
      }
    }
    if (best) selected.push(best);
  }
  return selected;
}

// Check in O(S log m) whether any group contains a measurement within the relaxed gate
// (<= min(6, 12)*sigma or <= 0.5 km) that was not already selected in the tight pass (R4).
function hasWiderGateExtra(point, groups, tightSelected) {
  const px = point[0], py = point[1], pz = point[2];
  const rxR = Math.hypot(px, py, pz);
  const selBySite = new Map();
  for (let i = 0; i < tightSelected.length; i += 1) {
    selBySite.set(tightSelected[i].measurement.transmitterSite, tightSelected[i].measurement);
  }
  for (let gi = 0; gi < groups.length; gi += 1) {
    const group = groups[gi];
    if (selBySite.has(group.site)) continue;
    const byExcess = group.byExcess;
    if (group.sameTx && byExcess && byExcess.length > 4) {
      const tx = group.repTx;
      const predExcess = rxR + Math.hypot(px - tx[0], py - tx[1], pz - tx[2]) - group.repTxNorm;
      const maxWin = Math.max(6 * group.maxSigmaKm, 0.5) + 1e-6;
      const loVal = predExcess - maxWin, hiVal = predExcess + maxWin;
      let lo = 0, hi = byExcess.length;
      while (lo < hi) {
        const mid = (lo + hi) >>> 1;
        if (byExcess[mid].excessKm < loVal) lo = mid + 1; else hi = mid;
      }
      for (let i = lo; i < byExcess.length; i += 1) {
        const m = byExcess[i];
        if (m.excessKm > hiVal) break;
        const absRes = Math.abs(predExcess - m.excessKm);
        if (absRes <= 6 * m.sigmaKm && (absRes <= 3 * m.sigmaKm || absRes <= 0.5)) return true;
      }
    } else {
      for (const m of group.measurements) {
        const tx = m.transmitter;
        const txN = m.txNorm ?? Math.hypot(tx[0], tx[1], tx[2]);
        const absRes = Math.abs(rxR + Math.hypot(px - tx[0], py - tx[1], pz - tx[2]) - txN - m.excessKm);
        if (absRes <= 6 * m.sigmaKm && (absRes <= 3 * m.sigmaKm || absRes <= 0.5)) return true;
      }
    }
  }
  return false;
}

function geometryGroups(lanes) {
  const groups = new Map();
  for (const lane of lanes) for (const measurement of lane.measurements) {
    const tx = measurement.transmitter;
    const txNorm = Math.hypot(tx[0], tx[1], tx[2]);
    measurement.txNorm = txNorm;
    measurement.txNormSq = tx[0] * tx[0] + tx[1] * tx[1] + tx[2] * tx[2];
    measurement.totalPath = txNorm + measurement.excessKm;
    measurement.rhs = 0.5 * (measurement.txNormSq - measurement.totalPath * measurement.totalPath);
    measurement.invVar = 1 / (measurement.sigmaKm * measurement.sigmaKm);
    measurement.key = `${measurement.lane}:${measurement.trackId}`;
    if (!groups.has(measurement.transmitterSite))
      groups.set(measurement.transmitterSite, {site: measurement.transmitterSite, measurements: []});
    groups.get(measurement.transmitterSite).measurements.push(measurement);
  }
  return [...groups.values()].map(group => {
    const sorted = group.measurements.sort((left, right) =>
      (statePriority[right.state] || 0) - (statePriority[left.state] || 0) ||
      right.historyLength - left.historyLength || left.lane.localeCompare(right.lane) ||
      left.trackId.localeCompare(right.trackId));
    const byExcess = [...sorted].sort((a, b) => a.excessKm - b.excessKm);
    const repTx = sorted[0].transmitter;
    const repTxNorm = sorted[0].txNorm;
    let sameTx = true, maxSigmaKm = 0;
    for (let i = 0; i < sorted.length; i += 1) {
      const m = sorted[i];
      if (m.sigmaKm > maxSigmaKm) maxSigmaKm = m.sigmaKm;
      if (sameTx && i > 0) {
        const t = m.transmitter;
        if (Math.hypot(t[0] - repTx[0], t[1] - repTx[1], t[2] - repTx[2]) > 1e-5) sameTx = false;
      }
    }
    // R1 + H5: Deduplicate co-located seed observations of the same physical target across different lanes
    // using uncertainty-aware range/range-rate compatibility (prevents 0.1m-25m independent channel noise on
    // co-located channels from creating mutually vetoing signature combinations), while keeping distinct aircraft separate.
    const seedMeasurements = [];
    for (let i = 0; i < sorted.length; i += 1) {
      const m = sorted[i];
      let dup = false;
      for (let j = 0; j < seedMeasurements.length; j += 1) {
        const sM = seedMeasurements[j];
        const txDist = Math.hypot(m.transmitter[0] - sM.transmitter[0], m.transmitter[1] - sM.transmitter[1], m.transmitter[2] - sM.transmitter[2]);
        const sameLaneExact = m.lane === sM.lane &&
          Math.abs(m.excessKm - sM.excessKm) <= 1e-6 &&
          Math.abs(m.sigmaKm - sM.sigmaKm) <= 1e-6 &&
          Math.abs((m.rangeRateKmS || 0) - (sM.rangeRateKmS || 0)) <= 1e-6 &&
          txDist <= 1e-5;
        const diffLaneColocated = m.lane !== sM.lane && txDist <= 0.1 &&
          Math.abs(m.excessKm - sM.excessKm) <= Math.min(0.25, 2.5 * Math.hypot(m.sigmaKm, sM.sigmaKm)) &&
          (!finite(m.rangeRateKmS) || !finite(sM.rangeRateKmS) || Math.abs(m.rangeRateKmS - sM.rangeRateKmS) <= 0.025);
        if (sameLaneExact || diffLaneColocated) {
          dup = true; break;
        }
      }
      if (!dup) seedMeasurements.push(m);
    }
    return {...group, measurements: sorted, byExcess, seedMeasurements, sameTx, repTx, repTxNorm, maxSigmaKm};
  });
}

function independentMeasurements(selected) {
  // Fast path: selectMeasurements returns at most one measurement per transmitterSite.
  if (selected.length <= 1) return selected;
  let unique = true;
  for (let i = 1; i < selected.length && unique; i += 1) {
    const siteI = selected[i].measurement.transmitterSite;
    for (let j = 0; j < i; j += 1) {
      if (selected[j].measurement.transmitterSite === siteI) { unique = false; break; }
    }
  }
  if (unique) return selected;
  const sites = new Map();
  for (const item of selected) {
    const prior = sites.get(item.measurement.transmitterSite);
    if (!prior || item.measurement.sigmaKm < prior.measurement.sigmaKm)
      sites.set(item.measurement.transmitterSite, item);
  }
  return [...sites.values()];
}

function information(point, selected) {
  const px = point[0], py = point[1], pz = point[2];
  const rxRange = Math.hypot(px, py, pz);
  if (!(rxRange > 1e-6)) return null;
  const invRx = 1 / rxRange;
  const rx0 = px * invRx, rx1 = py * invRx, rx2 = pz * invRx;
  let m00 = 0, m01 = 0, m02 = 0, m11 = 0, m12 = 0, m22 = 0;
  let g0 = 0, g1 = 0, g2 = 0, score = 0;
  const rows = independentMeasurements(selected);
  for (let i = 0; i < rows.length; i += 1) {
    const m = rows[i].measurement;
    const tx = m.transmitter;
    const dx = px - tx[0], dy = py - tx[1], dz = pz - tx[2];
    const txRange = Math.hypot(dx, dy, dz);
    if (!(txRange > 1e-6)) return null;
    const invTx = 1 / txRange;
    const d0 = rx0 + dx * invTx, d1 = rx1 + dy * invTx, d2 = rx2 + dz * invTx;
    const txN = m.txNorm ?? Math.hypot(tx[0], tx[1], tx[2]);
    const residual = rxRange + txRange - txN - m.excessKm;
    const weight = m.invVar ?? (1 / (m.sigmaKm * m.sigmaKm));
    const wr = weight * residual;
    score += wr * residual;
    g0 += wr * d0; g1 += wr * d1; g2 += wr * d2;
    m00 += weight * d0 * d0; m01 += weight * d0 * d1; m02 += weight * d0 * d2;
    m11 += weight * d1 * d1; m12 += weight * d1 * d2; m22 += weight * d2 * d2;
  }
  return {
    matrix: [[m00, m01, m02], [m01, m11, m12], [m02, m12, m22]],
    gradient: [g0, g1, g2],
    score,
  };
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
    positionCovariance = null, maximumVerticalSpeedMps = DEFAULT_GEOMETRY.maximumVerticalSpeedMps) {
  const independent = independentMeasurements(selected);
  if (independent.length < 3) return {available: false, consistent: null, residual_validated: false};
  const dopplerSigmaHz = Math.hypot(Math.max(2.0, 1.0 / Math.max(0.1, cpiSeconds)), 2.5);
  const maxSpeedKmS = maximumSpeedMps / 1000;
  const geomRows = [];
  let rangeRateCeilingViolated = false;
  for (const {measurement} of independent) {
    if (!finite(measurement.rangeRateKmS) || !finite(measurement.carrierHz) || !(measurement.carrierHz > 0))
      return {available: false, consistent: null, residual_validated: false};
    const fromTx = sub(point, measurement.transmitter), rxRange = norm(point), txRange = norm(fromTx);
    if (!(rxRange > 1e-6) || !(txRange > 1e-6)) return {available: false, consistent: null, residual_validated: false};
    const uRx = point.map(v => v / rxRange), uTx = fromTx.map(v => v / txRange);
    const derivative = uRx.map((v, idx) => v + uTx[idx]);
    const baseSigmaKmS = (C_KM_S / measurement.carrierHz) * dopplerSigmaHz;
    // Geometry-independent bistatic range-rate ceiling: |rho_dot| <= 2 * v_max (Astra #3).
    if (Math.abs(measurement.rangeRateKmS) > 2 * maxSpeedKmS + 3 * baseSigmaKmS)
      rangeRateCeilingViolated = true;
    geomRows.push({uRx, uTx, rxRange, txRange, derivative, rangeRateKmS: measurement.rangeRateKmS, baseSigmaKmS});
  }
  // Initial nominal velocity estimate (using measured Doppler sigma only) for Jacobian position-uncertainty propagation.
  const initMat = Array.from({length: 3}, () => [0, 0, 0]), initRhs = [0, 0, 0];
  for (const row of geomRows) {
    const w = 1 / (row.baseSigmaKmS * row.baseSigmaKmS);
    for (let r = 0; r < 3; r += 1) {
      initRhs[r] += row.derivative[r] * row.rangeRateKmS * w;
      for (let c = 0; c < 3; c += 1) initMat[r][c] += row.derivative[r] * row.derivative[c] * w;
    }
  }
  const vzPriorKmS = Math.min(0.03, Math.max(0.015, (maximumVerticalSpeedMps / 1000) / 2.0));
  const vzPriorInvVar = 1 / (vzPriorKmS * vzPriorKmS);
  const initReg = initMat.map((row, r) => row.map((v, c) => v + (r === 2 && c === 2 ? vzPriorInvVar : 0)));
  const initInv = inverse3(initReg) || inverse3(initMat);
  const vNomRaw = initInv ? initInv.matrix.map(row => dot(row, initRhs)) : [0, 0, 0];
  // Bound vNom to physical aircraft envelope before evaluating position-to-range-rate sensitivity G_p (C2).
  const maxVertKmS = maximumVerticalSpeedMps / 1000;
  const vNomClamped = [vNomRaw[0], vNomRaw[1], Math.max(-maxVertKmS, Math.min(maxVertKmS, vNomRaw[2]))];
  const vNomMag = norm(vNomClamped);
  const vNom = vNomMag > maxSpeedKmS ? vNomClamped.map(v => v * (maxSpeedKmS / vNomMag)) : vNomClamped;

  // Build exact correlated effective Doppler covariance R_eff = R_f + G_p * P_p * G_p^T (C2).
  // Preserving cross-site correlation prevents vertical position uncertainty from excusing a single-site outlier.
  const mRows = geomRows.length;
  const gpRows = geomRows.map(row => {
    if (!positionCovariance) return [0, 0, 0];
    const dotR = dot(row.uRx, vNom), dotT = dot(row.uTx, vNom);
    return [0, 1, 2].map(k =>
      (vNom[k] - row.uRx[k] * dotR) / row.rxRange + (vNom[k] - row.uTx[k] * dotT) / row.txRange);
  });
  const rEff = Array.from({length: mRows}, () => new Array(mRows).fill(0));
  for (let i = 0; i < mRows; i += 1) {
    const pGi = positionCovariance ? positionCovariance.map(r => dot(r, gpRows[i])) : [0, 0, 0];
    for (let j = i; j < mRows; j += 1) {
      const covIJ = positionCovariance ? dot(gpRows[j], pGi) : 0;
      const val = (i === j ? geomRows[i].baseSigmaKmS * geomRows[i].baseSigmaKmS + Math.max(0, covIJ) : covIJ);
      rEff[i][j] = val;
      rEff[j][i] = val;
    }
  }
  // Small m x m Cholesky solver for R_eff * x = b (m = 3..16 sites).
  const cholL = Array.from({length: mRows}, () => new Array(mRows).fill(0));
  let cholOk = true;
  for (let i = 0; i < mRows && cholOk; i += 1) {
    for (let j = 0; j <= i; j += 1) {
      let s = rEff[i][j];
      for (let k = 0; k < j; k += 1) s -= cholL[i][k] * cholL[j][k];
      if (i === j) {
        if (!(s > 1e-18) || !Number.isFinite(s)) { cholOk = false; break; }
        cholL[i][j] = Math.sqrt(s);
      } else {
        cholL[i][j] = s / cholL[j][j];
      }
    }
  }
  const solveReff = vec => {
    if (!cholOk) return vec.map((v, i) => v / Math.max(1e-12, rEff[i][i]));
    const y = new Array(mRows).fill(0);
    for (let i = 0; i < mRows; i += 1) {
      let s = vec[i];
      for (let k = 0; k < i; k += 1) s -= cholL[i][k] * y[k];
      y[i] = s / cholL[i][i];
    }
    const x = new Array(mRows).fill(0);
    for (let i = mRows - 1; i >= 0; i -= 1) {
      let s = y[i];
      for (let k = i + 1; k < mRows; k += 1) s -= cholL[k][i] * x[k];
      x[i] = s / cholL[i][i];
    }
    return x;
  };
  const quadReff = vec => {
    const sol = solveReff(vec);
    let q = 0;
    for (let i = 0; i < mRows; i += 1) q += vec[i] * sol[i];
    return Math.max(0, q);
  };

  // Generalized least squares: (A^T R_eff^{-1} A) v = A^T R_eff^{-1} y
  const colSol = [0, 1, 2].map(c => solveReff(geomRows.map(r => r.derivative[c])));
  const ySol = solveReff(geomRows.map(r => r.rangeRateKmS));
  const matrix = Array.from({length: 3}, () => [0, 0, 0]), rhs = [0, 0, 0];
  for (let r = 0; r < 3; r += 1) {
    let rv = 0;
    for (let i = 0; i < mRows; i += 1) rv += geomRows[i].derivative[r] * ySol[i];
    rhs[r] = rv;
    for (let c = 0; c < 3; c += 1) {
      let mv = 0;
      for (let i = 0; i < mRows; i += 1) mv += geomRows[i].derivative[r] * colSol[c][i];
      matrix[r][c] = mv;
    }
  }
  const rows = geomRows.map((row, i) => ({
    derivative: row.derivative,
    rangeRateKmS: row.rangeRateKmS,
    sigmaKmS: Math.sqrt(Math.max(row.baseSigmaKmS * row.baseSigmaKmS, rEff[i][i])),
    baseSigmaKmS: row.baseSigmaKmS,
  }));
  const rawInv = inverse3(matrix);
  const regMatrix = matrix.map((row, r) => row.map((v, c) => v + (r === 2 && c === 2 ? vzPriorInvVar : 0)));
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
  const resVec = rows.map(row => dot(row.derivative, velocity) - row.rangeRateKmS);
  const chi2 = quadReff(resVec);
  const dof = Math.max(0, rows.length - 3);
  const vertSpeedMps = Math.abs(velocity[2]) * 1000;
  const vertSigmaMps = Math.sqrt(Math.max(0, inv.matrix[2][2])) * 1000;
  const minimumPlausibleVertSpeedMps = Math.max(0, vertSpeedMps - 3 * vertSigmaMps);
  const verticalConsistent = !rawInv || minimumPlausibleVertSpeedMps <= maximumVerticalSpeedMps;
  const regResVec = rows.map(row => dot(row.derivative, regVel) - row.rangeRateKmS);
  const regChi2 = quadReff(regResVec) + (regVel[2] / vzPriorKmS) ** 2;
  const regDof = Math.max(1, rows.length - 2);
  // Canonical 12.0/dof Doppler gate (H2) + individual outlier check under physical vertical prior (C2)
  const regularizedConsistent = (regChi2 / regDof) <= 12.0;
  let singleContributorOutlier = false;
  if (rows.length >= 4) {
    for (let i = 0; i < mRows; i += 1) {
      // Leave-one-out check against physically bounded regVel: catches a +278 Hz outlier even at poor VDOP
      if (Math.abs(regResVec[i]) > Math.max(4.5 * rows[i].sigmaKmS, 0.045)) {
        singleContributorOutlier = true;
        break;
      }
    }
  }
  const speedConsistent = !rangeRateCeilingViolated &&
    minimumPlausibleSpeedMps <= maximumSpeedMps &&
    minimumPlausibleHorizSpeedMps <= maximumSpeedMps &&
    verticalConsistent &&
    regularizedConsistent &&
    !singleContributorOutlier;
  const residualConsistent = dof === 0 || (chi2 / dof) <= 12.0;
  return {available: true, velocity_enu_km_s: velocity,
    horizontal_velocity_enu_km_s: [regVel[0], regVel[1]],
    speed_m_s: speedKmS * 1000, speed_sigma_m_s: speedSigmaKmS * 1000,
    horizontal_speed_m_s: horizSpeedKmS * 1000, horizontal_speed_sigma_m_s: horizSigmaKmS * 1000,
    vertical_speed_m_s: velocity[2] * 1000, vertical_speed_sigma_m_s: vertSigmaMps,
    minimum_plausible_vertical_speed_m_s: minimumPlausibleVertSpeedMps,
    vertical_speed_consistent: verticalConsistent,
    minimum_plausible_speed_m_s: minimumPlausibleSpeedMps,
    minimum_plausible_horizontal_speed_m_s: minimumPlausibleHorizSpeedMps,
    range_rate_ceiling_violated: rangeRateCeilingViolated,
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

function hasFeasibleAboveGroundContinuation(seed, receiver, selected, geometry, dominantEntries = []) {
  const support = independentMeasurements(selected).length;
  const maxScore = 9 * support;
  const lo = geometry.minimumAltitudeM, hi = geometry.maximumAltitudeM;
  const testAlts = [lo, Math.min(hi, lo + 250), Math.min(hi, lo + 1000),
    Math.min(hi, lo + 4000), Math.min(hi, lo + 10000), hi];
  const scoreOn = (pt, rows) => {
    let s = 0;
    for (const {measurement} of rows) {
      const res = excessPath3d(pt, measurement.transmitter) - measurement.excessKm;
      const ratio = res / measurement.sigmaKm;
      s += ratio * ratio;
    }
    return s;
  };
  for (const altM of testAlts) {
    const solved = solveAtFixedAltitude(seed, receiver, selected, altM);
    if (!solved || !(solved.score <= maxScore) || norm(solved.point) > geometry.maximumReceiverRangeKm) continue;
    const sameAsDominant = dominantEntries.some(dom => norm(sub(solved.point, dom.point)) < 1.0);
    if (sameAsDominant) continue;
    if (dominantEntries.length && dominantEntries.every(dom =>
        dom.selected && scoreOn(solved.point, dom.selected) > 9 * dom.support)) {
      continue;
    }
    return true;
  }
  return false;
}

function profileHorizontalEnvelope(point, receiver, selected, geometry, horizontalSigmaKm, baseScore = 0) {
  // Dense endpoint-inclusive altitude sweep with adaptive boundary bisection (Astra #2 / Subagent #10).
  const maxScore = (finite(baseScore) ? baseScore : 0) + 9;
  const lo = geometry.minimumAltitudeM, hi = geometry.maximumAltitudeM;
  if (!(hi >= lo)) return {qualified: false, radiusKm: Infinity};
  const steps = 24;
  const grid = [];
  for (let i = 0; i <= steps; i += 1) grid.push(lo + (hi - lo) * (i / steps));
  const evalAlt = altM => {
    const solved = solveAtFixedAltitude(point, receiver, selected, altM);
    const ok = Boolean(solved && solved.score <= maxScore && norm(solved.point) <= geometry.maximumReceiverRangeKm);
    return {altM, ok, point: ok ? solved.point : null};
  };
  const results = grid.map(evalAlt);
  const feasiblePts = results.filter(r => r.ok).map(r => r.point);
  let maxStepMargin = 0;
  for (let i = 0; i < results.length - 1; i += 1) {
    if (results[i].ok && results[i + 1].ok) {
      const stepJump = Math.hypot(results[i + 1].point[0] - results[i].point[0],
        results[i + 1].point[1] - results[i].point[1]);
      if (0.5 * stepJump > maxStepMargin) maxStepMargin = 0.5 * stepJump;
      continue;
    }
    if (results[i].ok === results[i + 1].ok) continue;
    let a = results[i], b = results[i + 1];
    for (let step = 0; step < 8; step += 1) {
      const mid = evalAlt(0.5 * (a.altM + b.altM));
      if (mid.ok) feasiblePts.push(mid.point);
      if (mid.ok === a.ok) a = mid; else b = mid;
    }
    const okEnd = a.ok ? a : b;
    const badEnd = a.ok ? b : a;
    const solvedBad = solveAtFixedAltitude(point, receiver, selected, badEnd.altM);
    if (solvedBad) {
      const boundaryJump = Math.hypot(solvedBad.point[0] - okEnd.point[0], solvedBad.point[1] - okEnd.point[1]);
      if (boundaryJump > maxStepMargin) maxStepMargin = boundaryJump;
    }
  }
  if (!feasiblePts.length) return {qualified: false, radiusKm: Infinity};
  let maxSpread = 0;
  for (const fp of feasiblePts) {
    const d = Math.hypot(fp[0] - point[0], fp[1] - point[1]);
    if (d > maxSpread) maxSpread = d;
  }
  const spreadKm = maxSpread + maxStepMargin;
  const totalRadius = spreadKm + horizontalSigmaKm;
  return {qualified: totalRadius <= geometry.maximumHorizontalSigmaKm, radiusKm: totalRadius, spreadKm, feasibleCount: feasiblePts.length};
}

function refinePoint(seed, lanes, acquisitionGateSigma = 3, seedMeasurements = null, cpiSeconds = .5, geometry = DEFAULT_GEOMETRY) {
  let point = [...seed];
  let lambda = 1e-6;
  const lockedBySite = seedMeasurements ? new Map(seedMeasurements.map(m => [m.transmitterSite, m])) : null;
  let refVel = null;
  let lastLmConverged = false;
  const runLm = (lock, maxIter) => {
    lastLmConverged = false;
    for (let iteration = 0; iteration < maxIter; iteration += 1) {
      const selected = selectMeasurements(point, lanes, acquisitionGateSigma, lock, refVel, cpiSeconds);
      if (independentMeasurements(selected).length < 3) return false;
      const info = information(point, selected);
      if (!info) return false;
      const damped = info.matrix.map((row, r) => row.map((v, c) => v + (r === c ? lambda * Math.max(1e-6, Math.abs(v)) : 0)));
      const inv = inverse3(damped);
      if (!inv) { lambda = Math.min(1e4, lambda * 10); continue; }
      let step = inv.matrix.map(row => -dot(row, info.gradient));
      if (!step.every(finite)) { lambda = Math.min(1e4, lambda * 10); continue; }
      const stepNorm = norm(step);
      if (stepNorm < 1e-7) { lastLmConverged = true; break; }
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
    return true;
  };
  const polishFixed = (fixedSel, maxIter = 6) => {
    let pt = [...point], lam = 1e-6;
    for (let it = 0; it < maxIter; it += 1) {
      const curInfo = information(pt, fixedSel);
      if (!curInfo) return null;
      const damped = curInfo.matrix.map((row, r) => row.map((v, c) => v + (r === c ? lam * Math.max(1e-6, Math.abs(v)) : 0)));
      const invM = inverse3(damped);
      if (!invM) { lam = Math.min(1e4, lam * 10); continue; }
      let step = invM.matrix.map(row => -dot(row, curInfo.gradient));
      if (!step.every(finite)) { lam = Math.min(1e4, lam * 10); continue; }
      const sn = norm(step);
      if (sn < 1e-7) break;
      if (sn > 50) step = step.map(v => v * (50 / sn));
      let acc = false;
      for (let sc = 1; sc >= 1 / 64; sc /= 2) {
        const candPt = pt.map((v, idx) => v + step[idx] * sc);
        const tr = information(candPt, fixedSel);
        if (tr && tr.score <= curInfo.score + 1e-12) { pt = candPt; lam = Math.max(1e-8, lam * 0.3); acc = true; break; }
      }
      if (!acc) { lam = Math.min(1e4, lam * 10); if (lam >= 1e4) break; }
    }
    const finalInfo = information(pt, fixedSel);
    const finalInv = finalInfo && inverse3(finalInfo.matrix);
    if (!finalInfo || !finalInv) return null;
    const sup = independentMeasurements(fixedSel).length;
    const dof = Math.max(0, sup - 3);
    const infl = Math.max(1, (6 + finalInfo.score) / (6 + dof));
    const cov = finalInv.matrix.map(row => row.map(v => v * infl));
    return {pt, info: finalInfo, cov};
  };
  const maxSpd = geometry?.maximumSpeedMps ?? DEFAULT_GEOMETRY.maximumSpeedMps;
  const maxVSpd = geometry?.maximumVerticalSpeedMps ?? DEFAULT_GEOMETRY.maximumVerticalSpeedMps;
  const sameSelection = (a, b) => {
    if (!a || !b || a.length !== b.length) return false;
    for (let i = 0; i < a.length; i += 1) if (a[i].measurement !== b[i].measurement) return false;
    return true;
  };
  let phase1LockedSel = null;
  let phase2Skipped = false;
  // Exact zero-residual 3-site fast-path (R4): when seed is an exact 3-ellipsoid root
  // (all 3 seed residuals < 1e-6 km) and both locked & unlocked selection at seed contain ONLY
  // those 3 seed measurements, seed is ALREADY the exact global minimum (score=0, grad=0).
  // Skip redundant LM iterations & polishing (100% identical point, info, covariance).
  if (lockedBySite && lockedBySite.size === 3) {
    const selL = selectMeasurements(point, lanes, acquisitionGateSigma, lockedBySite, null, cpiSeconds);
    if (selL.length === 3 &&
        Math.abs(selL[0].residualKm) < 1e-6 && Math.abs(selL[1].residualKm) < 1e-6 && Math.abs(selL[2].residualKm) < 1e-6) {
      const selU = selectMeasurements(point, lanes, acquisitionGateSigma, null, null, cpiSeconds);
      if (sameSelection(selL, selU)) {
        const info = information(point, selL);
        const inv = info && inverse3(info.matrix);
        const eigenvalues = info && eigenvalues3(info.matrix);
        if (!info || !inv || !eigenvalues || !(eigenvalues[0] > 1e-12)) return null;
        const support = independentMeasurements(selL).length;
        const dof = Math.max(0, support - 3);
        const inflation = Math.max(1, (6 + info.score) / (6 + dof));
        const covariance = inv.matrix.map(row => row.map(value => value * inflation));
        const uncertainty = {kind: 'estimated', calibrated: false,
          method: 'linearized-range-jacobian-with-quantization-and-assumed-noise',
          covariance_enu_km2: covariance, horizontal_sigma_km: Math.sqrt(covariance[0][0] + covariance[1][1]),
          vertical_sigma_km: Math.sqrt(covariance[2][2]),
          jacobian_condition: Math.sqrt(eigenvalues[2] / eigenvalues[0]),
          independent_range_count: support, residual_degrees_of_freedom: dof,
          residual_variance_inflation: inflation,
          range_sigma_km_by_site: independentMeasurements(selL).map(item => ({
            transmitter_site: item.measurement.transmitterSite, sigma_km: item.measurement.sigmaKm}))};
        const widerGateExtra = acquisitionGateSigma === 3 ? hasWiderGateExtra(point, lanes, selL) : false;
        return {point, selected: selL, info, uncertainty, widerGateExtra};
      }
    }
  }
    // Phase 1: converge on seed tuple lock first and extract reference velocity before releasing lock (Astra #9).
  if (lockedBySite) {
    if (!runLm(lockedBySite, 8)) return null;
    phase1LockedSel = selectMeasurements(point, lanes, acquisitionGateSigma, lockedBySite, null, cpiSeconds);
    const seedVel = solveDopplerKinematics(point, phase1LockedSel, cpiSeconds, maxSpd, null, maxVSpd);
    if (seedVel.available && seedVel.consistent !== false) refVel = seedVel.velocity_enu_km_s;
    const unlockedAtPhase1 = selectMeasurements(point, lanes, acquisitionGateSigma, null, refVel, cpiSeconds);
    if (lastLmConverged && sameSelection(phase1LockedSel, unlockedAtPhase1)) {
      phase2Skipped = true;
    } else {
      lambda = 1e-6;
    }
  }
  // Phase 2: polish unlocked only if releasing lock changed selection (98% identical -> skip duplicate LM!).
  if (!phase2Skipped) {
    if (!runLm(null, 12)) return null;
  }
  const tightSelected = (phase2Skipped && acquisitionGateSigma === 3)
    ? phase1LockedSel
    : selectMeasurements(point, lanes, 3, null, refVel, cpiSeconds);
  let selected = tightSelected;
  let selectionChanged = false;
  if (acquisitionGateSigma > 3) {
    const relaxedGate = Math.min(6, acquisitionGateSigma);
    const rawRelaxed = selectMeasurements(point, lanes, relaxedGate, null, refVel, cpiSeconds)
      .filter(row => row.normalized <= 3 || Math.abs(row.residualKm) <= 0.5);
    const relaxedSup = independentMeasurements(rawRelaxed).length;
    const tightSup = independentMeasurements(tightSelected).length;
    if (relaxedSup > tightSup && relaxedSup >= 4) {
      const polished = polishFixed(rawRelaxed, 6);
      const rDof = Math.max(1, relaxedSup - 3);
      if (polished && (polished.info.score / rDof) <= 36) {
        const rDk = solveDopplerKinematics(polished.pt, rawRelaxed, cpiSeconds, maxSpd, polished.cov, maxVSpd);
        if (rDk.consistent !== false) {
          selected = rawRelaxed;
          point = polished.pt;
          selectionChanged = true;
        }
      }
    }
  }
  // If unlocked tie-breaking degraded Doppler consistency vs seed lock at equal range, preserve seed lock.
  if (lockedBySite) {
    const lockGate = selected === tightSelected ? 3 : Math.min(6, acquisitionGateSigma);
    const lockedFinal = selectMeasurements(point, lanes, lockGate, lockedBySite, refVel, cpiSeconds)
      .filter(row => row.normalized <= 3 || Math.abs(row.residualKm) <= 0.5);
    const lockedSup = independentMeasurements(lockedFinal).length;
    if (!sameSelection(lockedFinal, selected) && lockedSup >= independentMeasurements(selected).length) {
      const polU = polishFixed(selected, 4);
      const polL = polishFixed(lockedFinal, 6);
      const lDof = Math.max(1, lockedSup - 3);
      const lockScoreOk = lockGate <= 3 || (polL && (polL.info.score / lDof) <= 36);
      if (polL && lockScoreOk) {
        const dkUnlocked = solveDopplerKinematics(polU ? polU.pt : point, selected, cpiSeconds, maxSpd, polU?.cov ?? null, maxVSpd);
        const dkLocked = solveDopplerKinematics(polL.pt, lockedFinal, cpiSeconds, maxSpd, polL.cov, maxVSpd);
        if (dkLocked.available && dkLocked.consistent !== false &&
            (!dkUnlocked.available || dkUnlocked.consistent === false)) {
          selected = lockedFinal;
          point = polL.pt;
          selectionChanged = true;
        }
      }
    }
  }
  if (!selectionChanged && selected.length >= 3) {
    const pol = polishFixed(selected, 4);
    if (pol) point = pol.pt;
  }
  selected = selected.map(row => {
    const residualKm = excessPath3d(point, row.measurement.transmitter) - row.measurement.excessKm;
    return {...row, residualKm, normalized: Math.abs(residualKm) / row.measurement.sigmaKm};
  });
  const support = independentMeasurements(selected).length;
  if (support < 3) return null;
  const info = information(point, selected), inv = info && inverse3(info.matrix);
  if (!inv) return null;
  const eigenvalues = eigenvalues3(info.matrix);
  if (!(eigenvalues[0] > 0)) return null;
  const dof = Math.max(0, support - 3);
  const inflation = Math.max(1, (6 + info.score) / (6 + dof));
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
  const widerGateExtra = acquisitionGateSigma === 3 ? hasWiderGateExtra(point, lanes, selected) : false;
  return {point, selected, info, uncertainty, widerGateExtra};
}

function fuseTrackCohort(frames, config, requestedLimits = {}, {bearingConstraints = [], recentActiveTracks = null, currentEpoch = null, skipEnvelope = false} = {}) {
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
  const cpiSeconds = Math.max(0.05, Number(config?.process?.data?.cpi) || 0.5);
  const sites = siteCatalog(enabled, receiver, geometry.siteSeparationKm, groupingMode);
  const lmOpts = {recentActiveTracks, currentEpoch, frameTimestamp: cohort.timestamp, cpiSeconds};
  const lanes = frames.map(frame => ({frame, measurements:
    laneMeasurements(frame, definitions.get(frame.id), receiver, limits.measurementsPerLane,
      sites.get(frame.id), geometry, lmOpts)})).filter(lane => lane.measurements.length);
  const activeOnlyLanes = lanes.map(lane => ({frame: lane.frame,
    measurements: lane.measurements.filter(m => !m.isCoasting)})).filter(lane => lane.measurements.length);
  const groups = geometryGroups(lanes), activeGroups = geometryGroups(activeOnlyLanes);
  const hypotheses = [], siteCount = groups.length;
  // Truncating measurements can hide another branch; bounded work may only
  // produce diagnostics when the complete eligible search was not examined.
  let truncated = lanes.some(lane => lane.measurements._truncated === true) ||
    frames.some(frame => (frame.tracks?.data || []).filter(track =>
      operationalStates.has(String(track?.state || '').toUpperCase())).length > limits.measurementsPerLane);
  const cohortIndependentSites = Math.max(siteCount, new Set(frames.map(frame => sites.get(frame.id)?.identity || frame.id)).size);
  // R1: Precompute pair-compatibility adjacency lists & flat bit tables once per cohort using sorted excessKm windows.
  // R10: When measurement truncation is already known, short-circuit combinatorial search immediately so
  // overload frames stay bounded (<1 ms) and preserve existing branch/track history cleanly.
  const nGroups = groups.length;
  const seedLists = groups.map(g => g.seedMeasurements || g.measurements);
  const pairAdj = Array.from({length: nGroups}, () => Array(nGroups).fill(null));
  const pairCompatMat = Array.from({length: nGroups}, () => Array(nGroups).fill(null));
  const preTruncated = truncated;
  const effPairLimit = preTruncated ? Math.min(limits.pairEvaluations, 32) : limits.pairEvaluations;
  const effHypLimit = preTruncated ? Math.min(limits.hypotheses, 8) : limits.hypotheses;
  const maxSeedScan = preTruncated ? 8 : Infinity;
  for (let i = 0; i < nGroups; i += 1) {
    const listA = seedLists[i];
    for (let j = i + 1; j < nGroups; j += 1) {
      const listB = seedLists[j];
      const nA = Math.min(listA.length, maxSeedScan), nB = Math.min(listB.length, maxSeedScan);
      const mat = new Uint8Array(nA * nB);
      const adjA = Array.from({length: nA}, () => []);
      for (let a = 0; a < nA; a += 1) {
        const mA = listA[a];
        const tA = mA.transmitter, sA = mA.totalPath, sigA = mA.sigmaKm;
        for (let b = 0; b < nB; b += 1) {
          const mB = listB[b];
          const tB = mB.transmitter;
          const txDist = Math.hypot(tA[0] - tB[0], tA[1] - tB[1], tA[2] - tB[2]);
          if (Math.abs(sA - mB.totalPath) <= txDist + 6 * (sigA + mB.sigmaKm) + .5) {
            mat[a * nB + b] = 1;
            adjA[a].push(b);
          }
        }
      }
      pairAdj[i][j] = adjA;
      pairCompatMat[i][j] = mat;
    }
  }
  let tripleEvaluations = 0, activeHypCount = 0, deadDiagCount = 0;
  const maxDiagCount = limits.hypotheses > 4 ? Math.min(32, Math.floor(limits.hypotheses / 4)) : 0;
  const hypsBySig = new Map();
  const hypsByKeySearch = new Map();
  const registerHypBySig = h => {
    let bucket = hypsBySig.get(h.signature);
    if (!bucket) { bucket = []; hypsBySig.set(h.signature, bucket); }
    bucket.push(h);
    for (const k of h._keySet) {
      let kb = hypsByKeySearch.get(k);
      if (!kb) { kb = []; hypsByKeySearch.set(k, kb); }
      kb.push(h);
    }
  };
  const removeHypBySig = h => {
    const bucket = hypsBySig.get(h.signature);
    if (bucket) { const idx = bucket.indexOf(h); if (idx >= 0) bucket.splice(idx, 1); }
    for (const k of h._keySet) {
      const kb = hypsByKeySearch.get(k);
      if (kb) { const idx = kb.indexOf(h); if (idx >= 0) kb.splice(idx, 1); }
    }
  };
  const findDupBySig = (signature, point, uncertainty, contributorsForDet) => {
    const bucket = hypsBySig.get(signature);
    if (!bucket || !bucket.length) return null;
    for (let bi = 0; bi < bucket.length; bi += 1) {
      const existing = bucket[bi];
      const dx = existing.local_east_km - point[0];
      const dy = existing.local_north_km - point[1];
      const dz = existing.local_up_km - point[2];
      if (Math.hypot(dx, dy, dz) < 1e-3) return existing;
      const dH = Math.hypot(dx, dy), dV = Math.abs(dz);
      const sigH = Math.max(1e-3, Math.min(existing.uncertainty?.horizontal_sigma_km || 0.05, uncertainty.horizontal_sigma_km));
      const sigV = Math.max(1e-3, Math.min(existing.uncertainty?.vertical_sigma_km || 0.05, uncertainty.vertical_sigma_km));
      if (!(dH <= 0.1 * sigH && dV <= 0.1 * sigV)) continue;
      const detA = jacobianDet3([existing.local_east_km, existing.local_north_km, existing.local_up_km], existing.contributors);
      const detB = jacobianDet3(point, contributorsForDet);
      if (!(finite(detA) && finite(detB) && Math.abs(detA) > 1e-6 && Math.abs(detB) > 1e-6 && Math.sign(detA) !== Math.sign(detB))) {
        return existing;
      }
    }
    return null;
  };
  const receiverBasis = basis(receiver);
  tripleLoop:
  for (let left = 0; left < nGroups; left += 1) {
    const listA = seedLists[left];
    for (let middle = left + 1; middle < nGroups; middle += 1) {
      const listB = seedLists[middle];
      const adjAB = pairAdj[left][middle];
      for (let right = middle + 1; right < nGroups; right += 1) {
        const listC = seedLists[right];
        const adjAC = pairAdj[left][right];
        const matBC = pairCompatMat[middle][right];
        const nC = listC.length;
        for (let ia = 0; ia < Math.min(listA.length, maxSeedScan); ia += 1) {
          const bList = adjAB[ia], cList = adjAC[ia];
          if (!bList.length || !cList.length) continue;
          const first = listA[ia];
          for (let bi = 0; bi < bList.length; bi += 1) {
            const ib = bList[bi];
            const second = listB[ib];
            const rowOff = ib * nC;
            for (let ci = 0; ci < cList.length; ci += 1) {
              const ic = cList[ci];
              if (!matBC[rowOff + ic]) continue;
              if (tripleEvaluations >= effPairLimit) { truncated = true; break tripleLoop; }
              tripleEvaluations += 1;
              const third = listC[ic];
              const seedTuple = [first, second, third];
              const seeds = solveTriple3x4(
                first.transmitter, first.totalPath, first.rhs,
                second.transmitter, second.totalPath, second.rhs,
                third.transmitter, third.totalPath, third.rhs,
                first, second, third
              );
              let minRootSep = Infinity;
              for (let si = 0; si < seeds.length; si += 1) for (let sj = si + 1; sj < seeds.length; sj += 1)
                minRootSep = Math.min(minRootSep, norm(sub(seeds[si], seeds[sj])));
              const preTupleCount = hypotheses.length;
              const explainTol = Math.min(0.25, 0.25 * minRootSep);
              const k0 = first.key, k1 = second.key, k2 = third.key;
              for (let si = 0; si < seeds.length; si += 1) {
                const seed = seeds[si];
                if (Math.hypot(seed[0], seed[1], seed[2]) > geometry.maximumReceiverRangeKm * 2) continue;
                let alreadyExplained = false;
                const b0 = hypsByKeySearch.get(k0), b1 = hypsByKeySearch.get(k1), b2 = hypsByKeySearch.get(k2);
                if (b0 && b1 && b2) {
                  const small = b0.length <= b1.length ? (b0.length <= b2.length ? b0 : b2) : (b1.length <= b2.length ? b1 : b2);
                  for (let hi = 0; hi < small.length; hi += 1) {
                    const h = small[hi];
                    if (h._searchIdx < preTupleCount && h._keySet.has(k0) && h._keySet.has(k1) && h._keySet.has(k2) &&
                        Math.hypot(seed[0] - h.local_east_km, seed[1] - h.local_north_km, seed[2] - h.local_up_km) <= explainTol) {
                      alreadyExplained = true; break;
                    }
                  }
                }
                if (alreadyExplained) continue;
                let seedGate3Cand = null;
                let runWideGate = true;
                for (let giPass = 0; giPass < 2; giPass += 1) {
                  const acquisitionGateSigma = giPass === 0 ? 3 : 12;
                  if (giPass === 1 && !runWideGate) break;
                  const refined = refinePoint(seed, groups, acquisitionGateSigma, seedTuple, cpiSeconds, geometry);
                  if (!refined) continue;
                  if (giPass === 0 && !refined.widerGateExtra) runWideGate = false;
                  const {point, selected, info, uncertainty} = refined;
                  const sigParts = [];
                  for (let k = 0; k < selected.length; k += 1) sigParts.push(selected[k].measurement.key);
                  sigParts.sort();
                  const signature = sigParts.join('|');
                  // Fast numeric dedup BEFORE expensive WGS84 / contributors / Doppler construction when score is worse (R4)!
                  const quickExisting = findDupBySig(signature, point, uncertainty,
                    selected.map(({measurement}) => ({illuminator: measurement.lane, transmitter_site: measurement.transmitterSite, transmitter_enu: measurement.transmitter})));
                  if (quickExisting && !(info.score < quickExisting.normalized_range_score)) {
                    if (giPass === 0) seedGate3Cand = quickExisting;
                    continue;
                  }
                  // Conservative early skip for obviously out-of-envelope dead diagnostics once deadDiagCount is full (R4):
                  // Accounting for Earth curvature drop (r^2 / 12700 km) + 3*sigma margin; 100% equivalent to dropping at deadDiagCount check.
                  if (!quickExisting && limits.hypotheses > 4 && deadDiagCount >= maxDiagCount) {
                    const rxRQuick = Math.hypot(point[0], point[1], point[2]);
                    const rMarg = 3 * Math.hypot(uncertainty.horizontal_sigma_km, uncertainty.vertical_sigma_km) + 1.0;
                    const curvKm = (point[0] * point[0] + point[1] * point[1]) / 12700;
                    const approxAltM = (receiver.altitude || 0) + (point[2] + curvKm) * 1000;
                    const vMargM = 3 * uncertainty.vertical_sigma_km * 1000 + 2500;
                    if (rxRQuick - rMarg > geometry.maximumReceiverRangeKm ||
                        approxAltM + vMargM < geometry.minimumAltitudeM ||
                        approxAltM - vMargM > geometry.maximumAltitudeM) {
                      continue;
                    }
                  }
                  const geographic = geographicPoint3d(receiver, point);
                  const normal = basis(geographic)[2], altitudeGradient = receiverBasis.map(axis => dot(axis, normal));
                  uncertainty.altitude_sigma_m = 1000 * Math.sqrt(dot(altitudeGradient,
                    uncertainty.covariance_enu_km2.map(row => dot(row, altitudeGradient))));
                  const contributors = selected.map(({measurement, residualKm}) => ({illuminator: measurement.lane,
                    track_id: measurement.trackId, state: measurement.state, doppler_hz: measurement.dopplerHz,
                    carrier_frequency_hz: measurement.carrierHz, sample_rate_hz: measurement.sampleRateHz,
                    bistatic_range_rate_km_s: measurement.rangeRateKmS,
                    transmitter_site: measurement.transmitterSite, transmitter_enu: measurement.transmitter, excess_path_km: measurement.excessKm,
                    physical_delay_definition: 'excess-bistatic-path-km',
                    range_rate_definition: 'time-derivative-of-excess-bistatic-path-km-per-second',
                    residual_km: Math.abs(residualKm), range_sigma_km: measurement.sigmaKm,
                    provenance: measurement.provenance, source_false_alarm: measurement.falseAlarm,
                    ...(measurement.measurementEvidence ? {measurement_evidence: measurement.measurementEvidence} : {})}));
                  const support = new Set(contributors.map(item => item.transmitter_site)).size;
                  const activeSupport = new Set(contributors.filter(item => item.state !== 'COASTING')
                    .map(item => item.transmitter_site)).size;
                  const minActiveRequired = support >= 4 ? support - 1 : support;
                  if (activeSupport < minActiveRequired || activeSupport < 3) continue;
                  const admissible = geographic.altitude >= geometry.minimumAltitudeM &&
                    geographic.altitude <= geometry.maximumAltitudeM && norm(point) <= geometry.maximumReceiverRangeKm;
                  // H4: Nonlinear 3D altitude profile check — linearized local Jacobian can understate altitude error
                  // by >5x on flat low-elevation geometries with ~80-100m site range bias. Probe fixed altitudes
                  // beyond +/- maxVerticalSigmaKm and inflate vertical_sigma_km if the nonlinear range-score basin is flat.
                  if (admissible && support >= 4 &&
                      uncertainty.horizontal_sigma_km <= geometry.maximumHorizontalSigmaKm &&
                      uncertainty.vertical_sigma_km <= geometry.maximumVerticalSigmaKm &&
                      uncertainty.jacobian_condition <= geometry.maximumCondition) {
                    const baseScore = info.score;
                    const maxVertM = geometry.maximumVerticalSigmaKm * 1000;
                    const probeDzM = Math.max(2000, Math.min(3000, maxVertM * 1.25));
                    const txPlaneAltM = Math.max(geometry.minimumAltitudeM, (receiver?.altitude || 0) + 150);
                    const probeSpecs = [
                      {altM: Math.max(geometry.minimumAltitudeM, geographic.altitude - probeDzM), thresh: 9.0, minDzKm: 1.0},
                      {altM: Math.min(geometry.maximumAltitudeM, geographic.altitude + probeDzM), thresh: 9.0, minDzKm: 1.0},
                    ];
                    if (geographic.altitude - txPlaneAltM >= maxVertM) {
                      probeSpecs.push({altM: txPlaneAltM, thresh: 12.0, minDzKm: geometry.maximumVerticalSigmaKm});
                    }
                    let worstProfileVertKm = uncertainty.vertical_sigma_km;
                    for (const spec of probeSpecs) {
                      const dzKm = Math.abs(spec.altM - geographic.altitude) / 1000;
                      if (!(dzKm >= spec.minDzKm)) continue;
                      const prof = solveAtFixedAltitude(point, receiver, selected, spec.altM);
                      if (!prof || !Number.isFinite(prof.score)) continue;
                      const dScore = Math.max(0, prof.score - baseScore);
                      // Exact 1D profile-likelihood test: if moving +/-2.5 km remains within 3 sigma (Delta chi2 < 9)
                      // OR dropping all the way to the transmitter plane remains within 3.5 sigma (Delta chi2 < 12),
                      // the nonlinear altitude valley is flat and must downgrade cleanly to honest 2D horizontal.
                      if (dScore < spec.thresh) {
                        const impliedVertKm = Math.max(dzKm, geometry.maximumVerticalSigmaKm + 0.15);
                        if (impliedVertKm > worstProfileVertKm) worstProfileVertKm = impliedVertKm;
                      }
                    }
                    if (worstProfileVertKm > uncertainty.vertical_sigma_km) {
                      uncertainty.vertical_sigma_km = worstProfileVertKm;
                      uncertainty.altitude_sigma_m = Math.max(uncertainty.altitude_sigma_m, worstProfileVertKm * 1000);
                      uncertainty.covariance_enu_km2[2][2] = Math.max(uncertainty.covariance_enu_km2[2][2], worstProfileVertKm * worstProfileVertKm);
                    }
                  }
                  const bounded = uncertainty.horizontal_sigma_km <= geometry.maximumHorizontalSigmaKm &&
                    uncertainty.vertical_sigma_km <= geometry.maximumVerticalSigmaKm &&
                    uncertainty.jacobian_condition <= geometry.maximumCondition;
                  const altitudeMarginM = 3 * uncertainty.altitude_sigma_m;
                  const rangeMarginKm = 3 * Math.hypot(uncertainty.horizontal_sigma_km, uncertainty.vertical_sigma_km);
                  const mayBeAdmissible = geographic.altitude + altitudeMarginM >= geometry.minimumAltitudeM &&
                    geographic.altitude - altitudeMarginM <= geometry.maximumAltitudeM && norm(point) - rangeMarginKm <= geometry.maximumReceiverRangeKm;
                  const dopplerKinematics = solveDopplerKinematics(point, selected, cpiSeconds, geometry.maximumSpeedMps,
                    uncertainty.covariance_enu_km2, geometry.maximumVerticalSpeedMps);
                  const reasons = [];
                  if (!admissible) reasons.push('outside-aircraft-envelope');
                  if (!bounded) reasons.push('ill-conditioned-or-unbounded-uncertainty');
                  if (dopplerKinematics.available && dopplerKinematics.consistent === false)
                    reasons.push('kinematically-inconsistent-doppler');
                  if (nGroups >= 4 && support >= 4 && activeSupport < 4)
                    reasons.push('prediction-assisted-geometric-support');
                  if (!cohort.capture_epoch_verified &&
                      !(cohort.evidence_lineage_verified && cohort.alignment_qualified))
                    reasons.push('unverified-evidence-lineage');
                  if (support >= nGroups) runWideGate = false;
                  const keySet = new Set(sigParts);
                  const candidate = {...geographic, local_east_km: point[0], local_north_km: point[1], local_up_km: point[2],
                    contributors, support, active_support: activeSupport, geometric_support: support, lane_support: contributors.length,
                    normalized_range_score: info?.score ?? null, altitude_model: 'three-dimensional-wgs84-ellipsoid',
                    localization_mode: '3d', altitude_resolved: true, horizontal_qualified: false,
                    signature, uncertainty, doppler_kinematics: dopplerKinematics,
                    physically_admissible: admissible, uncertainty_overlaps_aircraft_envelope: mayBeAdmissible,
                    diagnostic_reasons: reasons, resolved: false, _bounded: bounded, _selected: selected, _keySet: keySet};
                  // Geometrically-certified exclusion (R3-compliant): a lower-support candidate
                  // (c.support <= h.support - 2, so NEVER fires on 4-vs-3 C3, 4-vs-4 C1/C2/C5, or 5-vs-4 C4!)
                  // whose contributors are 100% covered by tight bounded hypotheses h (each with h.support >= c.support + 2,
                  // score/dof <= 1.0) AND whose 3D point is strongly rejected (extraScore > 9*extraSites) on >=2 extra
                  // independent sites of covering hypotheses is mathematically infeasible as a competing explanation.
                  const geometricallyExcluded = !quickExisting && limits.hypotheses > 4 && nGroups >= 5 && (() => {
                    const doms = [];
                    const touchedSet = new Set();
                    for (const k of keySet) {
                      const kb = hypsByKeySearch.get(k);
                      if (kb) for (let ki = 0; ki < kb.length; ki += 1) touchedSet.add(kb[ki]);
                    }
                    for (const h of touchedSet) {
                      if (!h.physically_admissible || !h._bounded || h.doppler_kinematics?.consistent === false) continue;
                      if (h.support < support + 2) continue;
                      const hDof = Math.max(1, h.support - 3);
                      if (finite(h.normalized_range_score) && h.normalized_range_score > 1.0 * hDof) continue;
                      let touches = false;
                      for (const k of keySet) if (h._keySet.has(k)) { touches = true; break; }
                      if (!touches) continue;
                      // Verify >=2 extra independent sites of h strongly reject candidate point (extraScore > 9*extraSites)
                      let extraSites = 0, extraScore = 0;
                      const seenSites = new Set();
                      for (let ci = 0; ci < h._selected.length; ci += 1) {
                        const m = h._selected[ci].measurement;
                        if (keySet.has(m.key) || seenSites.has(m.transmitterSite)) continue;
                        seenSites.add(m.transmitterSite);
                        extraSites += 1;
                        const r = (excessPath3d(point, m.transmitter) - m.excessKm) / m.sigmaKm;
                        extraScore += r * r;
                      }
                      if (extraSites >= 2 && extraScore > 9 * extraSites) doms.push(h);
                    }
                    if (!doms.length) return false;
                    // Every contributor of candidate must be covered by these geometrically-rejecting dominants
                    for (const k of keySet) {
                      let cov = false;
                      for (let di = 0; di < doms.length; di += 1) if (doms[di]._keySet.has(k)) { cov = true; break; }
                      if (!cov) return false;
                    }
                    return true;
                  })();
                  if (geometricallyExcluded) continue;
                  if (!quickExisting) {
                    const isActiveCand = mayBeAdmissible && dopplerKinematics.consistent !== false;
                    const replacesSeedGate3 = acquisitionGateSigma === 12 && seedGate3Cand &&
                        seedGate3Cand.support < candidate.support &&
                        candidate.physically_admissible && candidate._bounded &&
                        candidate.doppler_kinematics?.consistent !== false &&
                        candidate.support > seedGate3Cand.support &&
                        (!finite(candidate.normalized_range_score) ||
                          candidate.normalized_range_score <= 3.0 * Math.max(1, candidate.support - 3)) &&
                        seedGate3Cand.contributors.every(c => candidate._keySet.has(`${c.illuminator}:${c.track_id}`)) &&
                        sameOrientationConvexBasin(candidate, seedGate3Cand) &&
                        hypotheses.indexOf(seedGate3Cand) >= 0;
                    if (replacesSeedGate3) {
                      const prevIdx = hypotheses.indexOf(seedGate3Cand);
                      hypotheses.splice(prevIdx, 1);
                      removeHypBySig(seedGate3Cand);
                      const prevActive = seedGate3Cand.uncertainty_overlaps_aircraft_envelope &&
                        seedGate3Cand.doppler_kinematics?.consistent !== false;
                      if (prevActive) activeHypCount = Math.max(0, activeHypCount - 1);
                      else deadDiagCount = Math.max(0, deadDiagCount - 1);
                    }
                    if (!isActiveCand && limits.hypotheses > 4) {
                      if (deadDiagCount >= maxDiagCount || hypotheses.length >= effHypLimit) continue;
                      deadDiagCount += 1;
                    } else {
                      if (hypotheses.length >= effHypLimit) {
                        const evictIdx = limits.hypotheses > 4 ?
                          hypotheses.findIndex(h => !h.uncertainty_overlaps_aircraft_envelope || h.doppler_kinematics?.consistent === false) : -1;
                        if (evictIdx >= 0) {
                          const removed = hypotheses.splice(evictIdx, 1)[0];
                          removeHypBySig(removed);
                          deadDiagCount = Math.max(0, deadDiagCount - 1);
                        } else {
                          truncated = true; break tripleLoop;
                        }
                      }
                      if (isActiveCand) activeHypCount += 1;
                    }
                    candidate._searchIdx = hypotheses.length;
                    hypotheses.push(candidate);
                    registerHypBySig(candidate);
                    if (giPass === 0) seedGate3Cand = candidate;
                  } else if (candidate.normalized_range_score < quickExisting.normalized_range_score) {
                    const prevActive = quickExisting.uncertainty_overlaps_aircraft_envelope &&
                      quickExisting.doppler_kinematics?.consistent !== false;
                    const nextActive = candidate.uncertainty_overlaps_aircraft_envelope &&
                      candidate.doppler_kinematics?.consistent !== false;
                    if (prevActive !== nextActive) {
                      if (nextActive) { activeHypCount += 1; deadDiagCount = Math.max(0, deadDiagCount - 1); }
                      else { activeHypCount = Math.max(0, activeHypCount - 1); deadDiagCount += 1; }
                    }
                    Object.assign(quickExisting, candidate);
                  }
                }
              }
            }
          }
        }
      }
    }
  }
  const admissibleDominants = hypotheses.filter(h => h.physically_admissible && h._bounded && h.doppler_kinematics?.consistent !== false)
    .map(h => ({point: [h.local_east_km, h.local_north_km, h.local_up_km], support: h.support,
      selected: h._selected, keySet: h._keySet}));
  for (const item of hypotheses) {
    if (!item.physically_admissible && item.uncertainty_overlaps_aircraft_envelope &&
        item.altitude < geometry.minimumAltitudeM) {
      const domEntries = admissibleDominants.filter(d =>
        d.support > item.support &&
        item.contributors.every(c => d.keySet?.has(`${c.illuminator}:${c.track_id}`)));
      if (domEntries.length && !hasFeasibleAboveGroundContinuation(
          [item.local_east_km, item.local_north_km, item.local_up_km], receiver, item._selected, geometry, domEntries)) {
        item.uncertainty_overlaps_aircraft_envelope = false;
      }
    }
  }
  // Permutation-invariant exact weighted component uniqueness for disjointStrongCover (C1/C2 safe!):
  // Within each connected component of tight >=4-site hypotheses, maximize sum(h.support).
  // A hypothesis h enters disjointStrongHyps ONLY if EVERY maximum-support-weight disjoint
  // explanation of its component includes h (optWithout(h) < opt). On C1 ({A,B} vs {C,D}),
  // both packings have identical weight 8 -> optWithout(A)=8 === opt -> NONE enter!
  const {covered: disjointStrongCover, domHyps: disjointStrongHyps} = (() => {
    const strong = hypotheses.filter(h =>
      h.physically_admissible && h._bounded && h.doppler_kinematics?.consistent !== false &&
      h.support >= 4 && (!finite(h.normalized_range_score) || h.normalized_range_score <= 0.5 * Math.max(1, h.support - 3)));
    const covered = new Map();
    const domHyps = new Set();
    const n = strong.length;
    if (!n) return {covered, domHyps};
    const byKey = new Map();
    for (let i = 0; i < n; i += 1) {
      for (const k of strong[i]._keySet) {
        let arr = byKey.get(k);
        if (!arr) { arr = []; byKey.set(k, arr); }
        arr.push(i);
      }
    }
    const adj = Array.from({length: n}, () => new Set());
    for (const arr of byKey.values()) {
      if (arr.length < 2) continue;
      for (let a = 0; a < arr.length; a += 1) {
        for (let b = a + 1; b < arr.length; b += 1) {
          adj[arr[a]].add(arr[b]);
          adj[arr[b]].add(arr[a]);
        }
      }
    }
    const visited = new Uint8Array(n);
    for (let start = 0; start < n; start += 1) {
      if (visited[start]) continue;
      const comp = [];
      const q = [start];
      visited[start] = 1;
      while (q.length) {
        const u = q.pop();
        comp.push(u);
        for (const v of adj[u]) if (!visited[v]) { visited[v] = 1; q.push(v); }
      }
      if (comp.length === 1) {
        const h = strong[comp[0]];
        domHyps.add(h);
        for (const k of h._keySet) covered.set(k, h.support);
        continue;
      }
      if (comp.length > 18) {
        const maxSup = Math.max(...comp.map(idx => strong[idx].support));
        const topOnly = comp.filter(idx => strong[idx].support === maxSup);
        const topKeys = new Set();
        let disjointTop = true;
        for (const idx of topOnly) {
          for (const k of strong[idx]._keySet) {
            if (topKeys.has(k)) { disjointTop = false; break; }
            topKeys.add(k);
          }
          if (!disjointTop) break;
        }
        if (disjointTop) {
          let gapOk = true;
          for (const idx of topOnly) {
            for (const nb of adj[idx]) {
              if (strong[nb].support >= maxSup) { gapOk = false; break; }
            }
            if (!gapOk) break;
          }
          if (gapOk) {
            for (const idx of topOnly) {
              const h = strong[idx];
              domHyps.add(h);
              for (const k of h._keySet) covered.set(k, h.support);
            }
          }
        }
        continue;
      }
      const m = comp.length;
      const localIdx = new Map();
      const weights = new Int32Array(m);
      for (let i = 0; i < m; i += 1) {
        localIdx.set(comp[i], i);
        weights[i] = strong[comp[i]].support;
      }
      const masks = new Int32Array(m);
      for (let i = 0; i < m; i += 1) {
        let mask = 1 << i;
        for (const nb of adj[comp[i]]) {
          const li = localIdx.get(nb);
          if (li !== undefined) mask |= (1 << li);
        }
        masks[i] = mask;
      }
      const solveMaxWeight = (forbiddenMask) => {
        let best = 0, nodes = 0, aborted = false;
        const dfs = (availMask, curW) => {
          if (aborted) return;
          if (curW > best) best = curW;
          if (availMask === 0) return;
          let remW = 0, tmp = availMask;
          while (tmp) {
            const bit = tmp & -tmp;
            remW += weights[31 - Math.clz32(bit)];
            tmp &= tmp - 1;
          }
          if (curW + remW <= best) return;
          nodes += 1;
          if (nodes > 4096) { aborted = true; return; }
          const bit = availMask & -availMask;
          const idx = 31 - Math.clz32(bit);
          dfs(availMask & ~masks[idx], curW + weights[idx]);
          dfs(availMask & ~bit, curW);
        };
        dfs(((1 << m) - 1) & ~forbiddenMask, 0);
        return aborted ? null : best;
      };
      const opt = solveMaxWeight(0);
      if (opt === null) continue;
      for (let i = 0; i < m; i += 1) {
        const wWithout = solveMaxWeight(1 << i);
        if (wWithout !== null && wWithout < opt) {
          const h = strong[comp[i]];
          domHyps.add(h);
          for (const k of h._keySet) covered.set(k, h.support);
        }
      }
    }
    return {covered, domHyps};
  })();
  // Index admissible hypotheses by contributor key for O(H * deg) competing lookup
  const sfHypsByKey = new Map();
  for (const h of hypotheses) {
    if (!h.uncertainty_overlaps_aircraft_envelope || h.doppler_kinematics?.consistent === false) continue;
    for (const k of h._keySet) {
      let arr = sfHypsByKey.get(k);
      if (!arr) { arr = []; sfHypsByKey.set(k, arr); }
      arr.push(h);
    }
  }
  for (const item of hypotheses) {
    const contributorKeys = item._keySet || new Set(item.contributors.map(value => `${value.illuminator}:${value.track_id}`));
    const nearbySet = new Set();
    for (const k of contributorKeys) {
      const arr = sfHypsByKey.get(k);
      if (arr) for (let ai = 0; ai < arr.length; ai += 1) if (arr[ai] !== item) nearbySet.add(arr[ai]);
    }
    const competing = [...nearbySet].filter(other => {
      if (other !== item && item.physically_admissible && item._bounded && !disjointStrongHyps.has(other) &&
          other.contributors.every(v => disjointStrongCover.has(`${v.illuminator}:${v.track_id}`))) {
        const covSups = other.contributors.map(v => disjointStrongCover.get(`${v.illuminator}:${v.track_id}`));
        const minCov = Math.min(...covSups), maxCov = Math.max(...covSups);
        // Lower-support mixed ghosts OR worse-fitting (>=0.5) mixed ghosts covered by exact
        // permutation-invariant uniquely-required disjoint targets cannot veto them (C1 stays empty!).
        const crossesDisjointTargets = disjointStrongHyps.size >= 2 &&
          !other.contributors.every(v => contributorKeys.has(`${v.illuminator}:${v.track_id}`));
        const strictSupportDominated = disjointStrongHyps.has(item) &&
          (minCov >= other.support + 2 ||
           (crossesDisjointTargets && (minCov >= other.support + 1 || maxCov >= other.support + 2)));
        // Only dismiss an equal-support mixed cross-term on a single frame when it fails a >3-sigma/dof
        // chi-squared test (score/dof > 9.0, impossible under Gaussian measurement noise) while item
        // is tight (<= 0.5/dof) and uniquely required by disjoint targets; near-noise ties route to temporal solver.
        const otherDofDom = Math.max(1, other.support - 3);
        const severelyInconsistentMixed = disjointStrongHyps.has(item) && crossesDisjointTargets &&
          other.signature !== item.signature && other.support >= 4 &&
          finite(other.normalized_range_score) && (other.normalized_range_score / otherDofDom) > 9.0;
        if (strictSupportDominated || severelyInconsistentMixed) return false;
      }
      if (other === item || !other.uncertainty_overlaps_aircraft_envelope) return false;
      if (other.doppler_kinematics?.consistent === false) return false;
      if (!other.contributors.some(value => contributorKeys.has(`${value.illuminator}:${value.track_id}`))) return false;
      // Only a STRICT subset of item's contributors can be dominated by item:
      // never discard a competing branch that brings independent contributors (Astra #1).
      const isStrictSubset = other.support < item.support &&
        other.contributors.every(value => contributorKeys.has(`${value.illuminator}:${value.track_id}`));

      if (item.physically_admissible && item._bounded && isStrictSubset &&
          item.support - other.support >= 2 && item._selected) {
        const otherKeys = new Set(other.contributors.map(v => `${v.illuminator}:${v.track_id}`));
        const extraRows = item._selected.filter(({measurement}) =>
          !otherKeys.has(`${measurement.lane}:${measurement.trackId}`));
        const extraSites = new Set(extraRows.map(({measurement}) => measurement.transmitterSite)).size;
        if (extraSites >= 2) {
          const otherPt = [other.local_east_km, other.local_north_km, other.local_up_km];
          let extraScore = 0;
          for (const {measurement} of extraRows) {
            const r = (excessPath3d(otherPt, measurement.transmitter) - measurement.excessKm) / measurement.sigmaKm;
            extraScore += r * r;
          }
          if (extraScore > 9 * extraSites) return false;
        }
      }
      if (item.physically_admissible && isStrictSubset && !other._bounded) {
        // C1: If a distant physically-admissible 3-site strict subset has ZERO exact tripleRoots within
        // maxH of item (e.g. TX2..4 all belong to real low-altitude Aircraft A 2.3 km away while item is a
        // grazing cross-aircraft ghost with TX1:B), NEVER dismiss it as an unbounded second root!
        // Conversely, if its triple DOES have an exact root at item (genuine 4-site target whose 3-site
        // subset merely has a stray 2nd algebraic root), apply the normal horizontal-profile dismissal.
        const dHoriz = Math.hypot(other.local_east_km - item.local_east_km, other.local_north_km - item.local_north_km);
        const sameSpotKm = Math.min(geometry.maximumHorizontalSigmaKm,
          Math.max(0.5, 4 * (item.uncertainty?.horizontal_sigma_km || 0.15)));
        if (dHoriz <= sameSpotKm) return false;
        if (other.physically_admissible && other.support === 3 && other._selected && other._selected.length >= 3) {
          if (other._tripleRoots === undefined) {
            const seenT = new Set(), tri = [];
            for (const row of other._selected) {
              const m = row.measurement;
              if (!m || seenT.has(m.transmitterSite)) continue;
              seenT.add(m.transmitterSite);
              tri.push(m);
              if (tri.length === 3) break;
            }
            other._tripleRoots = tri.length === 3 ? tripleRoots(tri) : [];
          }
          if (other._tripleRoots.length && !other._tripleRoots.some(r =>
              Math.hypot(r[0] - item.local_east_km, r[1] - item.local_north_km) <= sameSpotKm)) {
            item.disjoint_subset_competitor = true;
            return true;
          }
        }
        if (dHoriz <= geometry.maximumHorizontalSigmaKm) return false;
        if (other.uncertainty.horizontal_sigma_km > geometry.maximumHorizontalSigmaKm) return false;
        if (other._horizProfileOk === undefined) {
          other._horizProfileOk = profileHorizontalEnvelope(
            [other.local_east_km, other.local_north_km, other.local_up_km],
            receiver, other._selected, geometry, other.uncertainty.horizontal_sigma_km,
            other.normalized_range_score).qualified;
        }
        if (!other._horizProfileOk) return false;
      }
      return true;
    });
    item.branch_count = 1 + competing.length;
    if (competing.length) item.diagnostic_reasons.push('mutually-exclusive-contributor-branches');
    if (truncated) item.diagnostic_reasons.push('incomplete-bounded-search');
    if (item.physically_admissible && item.support === 4 && item._selected && item._selected.length >= 4 &&
        item.doppler_kinematics?.available && (item.doppler_kinematics.residual_dof || 0) >= 1 &&
        (item.doppler_kinematics.residual_chi2 / item.doppler_kinematics.residual_dof) > 2.5) {
      // C1 observability-coupled Doppler check: if any 3-site leave-one-out subset has collapsed 3D observability
      // (horizontal_sigma > maxH, meaning localization relies entirely on the 4th site being the same target)
      // AND the 4th site exhibits >1.6-sigma Doppler disagreement (chi2/dof > 2.5), treat as ambiguous mixed branch.
      const pt4 = [item.local_east_km, item.local_north_km, item.local_up_km];
      const uniqRows = [];
      const seenSt = new Set();
      for (const row of item._selected) {
        if (!row?.measurement || seenSt.has(row.measurement.transmitterSite)) continue;
        seenSt.add(row.measurement.transmitterSite);
        uniqRows.push(row);
        if (uniqRows.length === 4) break;
      }
      if (uniqRows.length === 4) {
        let hasWeakSubset = false;
        for (let skip = 0; skip < 4; skip += 1) {
          const sub3 = uniqRows.filter((_, idx) => idx !== skip);
          const subInfo = information(pt4, sub3);
          const subInv = subInfo && inverse3(subInfo.matrix);
          const subHorizSig = subInv ? Math.sqrt(Math.max(0, subInv.matrix[0][0] + subInv.matrix[1][1])) : Infinity;
          if (!Number.isFinite(subHorizSig) || subHorizSig > geometry.maximumHorizontalSigmaKm) {
            hasWeakSubset = true;
            break;
          }
        }
        if (hasWeakSubset) {
          item.disjoint_subset_competitor = true;
          if (!item.diagnostic_reasons.includes("mutually-exclusive-contributor-branches")) {
            item.diagnostic_reasons.push("mutually-exclusive-contributor-branches");
          }
        }
      }
    }
    item.resolved = item.diagnostic_reasons.length === 0;
    const itemRangeDof = Math.max(1, (item.support || 0) - 3);
    const itemRangeTight = (item.support || 0) < 4 || !finite(item.normalized_range_score) || (item.normalized_range_score / itemRangeDof) <= 9.0;
    const itemDopDof = Math.max(0, item.doppler_kinematics?.residual_dof || 0);
    const itemDopTight = !item.doppler_kinematics?.available || (item.doppler_kinematics.consistent !== false && (itemDopDof === 0 || (item.doppler_kinematics.residual_chi2 / itemDopDof) <= 12.0));
    if (!item.resolved && !item.disjoint_subset_competitor && item.physically_admissible && !truncated &&
        item.uncertainty.horizontal_sigma_km <= geometry.maximumHorizontalSigmaKm &&
        itemRangeTight && itemDopTight &&
        !item.diagnostic_reasons.includes('unverified-evidence-lineage') &&
        !item.diagnostic_reasons.includes('prediction-assisted-geometric-support') &&
        (cohortIndependentSites < 4 || (item.support || 0) >= 4)) {
      const cov = item.uncertainty.covariance_enu_km2;
      const tr = cov[0][0] + cov[1][1], det = cov[0][0] * cov[1][1] - cov[0][1] * cov[1][0];
      const disc = Math.sqrt(Math.max(0, tr * tr - 4 * det));
      const lamMin = Math.max(0, (tr - disc) / 2), lamMax = (tr + disc) / 2;
      const horizCondition = lamMin > 0 ? Math.sqrt(lamMax / lamMin) : Infinity;
      const horizCompeting = competing.filter(other => {
        if (other.physically_admissible && other._bounded) return true;
        const dHoriz = Math.hypot(other.local_east_km - item.local_east_km, other.local_north_km - item.local_north_km);
        const sameSpotKm = Math.min(geometry.maximumHorizontalSigmaKm,
          Math.max(0.5, 4 * (item.uncertainty?.horizontal_sigma_km || 0.15)));
        if (other.physically_admissible && other.support === 3 && dHoriz > sameSpotKm &&
            Array.isArray(other._tripleRoots) && other._tripleRoots.length &&
            !other._tripleRoots.some(r => Math.hypot(r[0] - item.local_east_km, r[1] - item.local_north_km) <= sameSpotKm)) {
          return true;
        }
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
  for (const item of hypotheses) { delete item._selected; delete item._bounded; delete item._horizProfileOk; delete item._tripleRoots; delete item._keySet; }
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
  const buildEnvelopes = (extraClaimedKeys = null) => {
    const claimedKeys = new Set(hypotheses.filter(h => h.resolved || h.horizontal_qualified)
      .flatMap(h => h.contributors.map(c => `${c.illuminator}:${c.track_id}`)));
    if (extraClaimedKeys) for (const k of extraClaimedKeys) claimedKeys.add(k);
    const env = envelopeCandidates(activeGroups, receiver, geometry, cohort, geographicPoint3d,
      {cpiSeconds,
        pairLimit: truncated ? 4 : Math.min(64, limits.pairEvaluations),
        candidateLimit: truncated ? 4 : Math.min(64, limits.hypotheses),
        totalSampleLimit: truncated ? 512 : 32768,
        claimedKeys});
    if (truncated) {
      env.envelope_computation.truncated = true;
      for (const candidate of env.position_candidates)
        if (!candidate.diagnostic_reasons.includes('incomplete-bounded-search'))
          candidate.diagnostic_reasons.push('incomplete-bounded-search');
    }
    const bearing = constrainWithBearing(env.position_candidates, bearingConstraints, receiver, cohort, geometry,
      configuredGeometry.bearingConstraintEnabled === true);
    env.position_candidates = bearing.candidates;
    env.bearing_constraint_status = bearing.status;
    env.position_candidate_semantics.bearing_constraint_used = bearing.status.accepted_constraints > 0;
    return env;
  };
  const envelopes = skipEnvelope ? {position_candidates: [], envelope_computation: {truncated: false}} : buildEnvelopes();
  return {schema: 'vectorwarp-multi-illuminator-track-fusion-v1', available: true,
    replay: Boolean(geographic.replay), geographic_provenance: geographic,
    ...envelopes,
    ...cohort, lanes: frames.map(frame => frame.id), independent_transmitter_sites: siteCount, cohort_independent_transmitter_sites: cohortIndependentSites,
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
      measurement_limit_per_illuminator: limits.measurementsPerLane, hypothesis_limit: limits.hypotheses, truncated},
    ...(skipEnvelope ? {_buildEnvelopes: buildEnvelopes} : {}), hypotheses};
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
  const operational = (result?.tracks || []).filter(item => {
    if (!item || item.operational_position === false || item.diagnostic_only === true ||
        item.qualification?.qualified === false) return false;
    const st = String(item.state || '').toUpperCase();
    if (st === 'FUSED_ACTIVE' || st === 'FUSED_HORIZONTAL_ACTIVE') return true;
    if ((st === 'FUSED_COASTING' || st === 'FUSED_HORIZONTAL_COASTING') && item.bounded_coast === true) {
      return typeof item.coast_age_seconds === 'number' && Number.isFinite(item.coast_age_seconds) &&
        item.coast_age_seconds >= 0 && item.coast_age_seconds <= 5;
    }
    return false;
  });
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
      let matchCost = errorKm;
      if (radarAltValid && finite(truth.altitude)) {
        const altErrM = Math.abs(candidate.altitude - truth.altitude);
        if (altErrM > Math.max(2000, 3.5 * altSigmaM)) continue;
        // H14: Minimize 3D distance (km) so horizontally crossing planes at distinct altitudes
        // are never cross-assigned with manufactured 3,400 m altitude errors.
        matchCost = Math.hypot(errorKm, altErrM / 1000);
      }
      adj[candidateIndex].push({aircraftIndex, errorKm, matchCost});
    }
    adj[candidateIndex].sort((a, b) => a.matchCost - b.matchCost);
  }
  const nC = candidates.length, nA = aircraft.length;
  const matchA = new Array(nA).fill(-1), matchC = new Array(nC).fill(-1);
  const costMatrix = Array.from({length: nC}, () => new Map());
  for (let c = 0; c < nC; c += 1) for (const e of adj[c]) costMatrix[c].set(e.aircraftIndex, e.matchCost);
  // Global minimum-cost maximum-cardinality bipartite matching via successive shortest
  // augmenting paths from a super-source over all unmatched candidates (Astra #11 / Subagent #2).
  const maxMatches = Math.min(nC, nA);
  for (let round = 0; round < maxMatches; round += 1) {
    const distC = new Array(nC).fill(Infinity), distA = new Array(nA).fill(Infinity);
    const parentA = new Array(nA).fill(-1), parentC = new Array(nC).fill(-1);
    let anyFree = false;
    for (let c = 0; c < nC; c += 1) if (matchC[c] < 0 && adj[c].length) { distC[c] = 0; anyFree = true; }
    if (!anyFree) break;
    let updated = true;
    for (let iter = 0; iter < nC + nA && updated; iter += 1) {
      updated = false;
      for (let c = 0; c < nC; c += 1) {
        if (!Number.isFinite(distC[c])) continue;
        for (const e of adj[c]) {
          if (matchC[c] === e.aircraftIndex) continue;
          const nd = distC[c] + e.matchCost;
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
    if (bestA < 0) break;
    let curA = bestA;
    while (curA >= 0) {
      const prevC = parentA[curA], prevA = parentC[prevC];
      matchA[curA] = prevC; matchC[prevC] = curA;
      curA = prevA;
    }
  }
  const matches = [];
  for (let candidateIndex = 0; candidateIndex < nC; candidateIndex += 1) {
    const aircraftIndex = matchC[candidateIndex];
    if (aircraftIndex < 0) continue;
    const candidate = candidates[candidateIndex], truth = aircraft[aircraftIndex];
    const edge = adj[candidateIndex].find(e => e.aircraftIndex === aircraftIndex);
    const errorKm = edge ? edge.errorKm : costMatrix[candidateIndex].get(aircraftIndex);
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
    timestamp: result?.validation_timestamp ?? result?.timestamp ?? null,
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
    this.lastTimestamp = null; this.lastEpoch = null; this.lastEpochBig = null;
    this.lastCaptureEnd = null; this.lastCaptureEndBig = null;
    this.seenCpis = new Set(); this.lastResult = null; this.lastReceiptAt = null;
  }
  reset() {
    this.tracks.clear(); this.nextId = 1; this.lastKey = null;
    this.lastTimestamp = null; this.lastEpoch = null; this.lastEpochBig = null;
    this.lastCaptureEnd = null; this.lastCaptureEndBig = null;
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
    const parseEpochBig = v => {
      if (typeof v === 'bigint') return v >= 0n && v < (1n << 64n) ? v : null;
      if (Number.isSafeInteger(v) && v >= 0) return BigInt(v);
      if (typeof v === 'string' && /^\d+$/.test(v)) {
        const b = BigInt(v);
        return b >= 0n && b < (1n << 64n) ? b : null;
      }
      return null;
    };
    const epochBig = cohort ? parseEpochBig(cohort.capture_epoch_exact ?? cohort.capture_epoch) : null;
    if (!cohort || !cohort.capture_epoch_verified || epochBig === null)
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
    const firstExact = cohort.capture_first_input_sample_exact ?? String(cohort.capture_first_input_sample);
    const endExact = cohort.capture_end_input_sample_exact ?? String(cohort.capture_end_input_sample);
    const firstBig = BigInt(firstExact), endBig = BigInt(endExact);
    const cpiKey = `${epochBig.toString()}:${firstExact}:${endExact}`;
    if (cpiKey === this.lastKey || this.seenCpis.has(cpiKey))
      return this.lastResult || this.invalid('Capture CPI was already consumed.', cohort);
    if (this.lastTimestamp !== null && this.lastEpochBig !== null && epochBig === this.lastEpochBig &&
        (cohort.timestamp <= this.lastTimestamp ||
         (this.lastCaptureEndBig !== null && firstBig < this.lastCaptureEndBig)))
      return this.invalid('Out-of-order or replayed capture CPI was rejected.', cohort);
    if (this.lastEpochBig !== null && epochBig !== this.lastEpochBig) {
      if (epochBig <= this.lastEpochBig)
        return this.invalid('A previously consumed capture epoch cannot be replayed.', cohort);
      this.tracks.clear(); this.seenCpis.clear(); this.lastTimestamp = null;
      this.lastCaptureEnd = null; this.lastCaptureEndBig = null;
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
    this.lastTimestamp = cohort.timestamp; this.lastEpoch = cohort.capture_epoch; this.lastEpochBig = epochBig;
    this.lastCaptureEnd = cohort.capture_end_input_sample; this.lastCaptureEndBig = endBig; this.lastReceiptAt = Date.now();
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
  constructor(config, {maxSpeedMps = null, maxAccelerationMps2 = 80, maximumCoastSeconds = 10, horizontalClutterQuarantine = undefined} = {}) {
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
    this.maxObservedCohortSites = 0;
    this.seenCaptureIntervals = new Map(); this.seenEvidenceItems = new Set(); this.observedSupportSeqs = new Map();
    this.recentActiveTracks = new Map();
    this.lastCaptureEnd = null;
    this.lastReceiptAt = null;
    this.crossFrequencySupport = new CrossFrequencySupportTracker(config);
    this.envelopePersistence = new EnvelopePersistence({required:this.m,maxSpeedKmS:this.maxSpeedKmS,
      maxAccelerationKmS2:this.maxAccelerationKmS2,maximumGapSeconds:this.maximumCoastSeconds,
      cpiSeconds:Number(config?.process?.data?.cpi)||.5});
    const cfgVertSpeed = config?.process?.multi_illuminator?.localization?.maximumVerticalSpeedMps;
    const resolvedVertSpeed = numeric(cfgVertSpeed) && Number(cfgVertSpeed) > 0 ? Number(cfgVertSpeed) : DEFAULT_GEOMETRY.maximumVerticalSpeedMps;
    this.branchResolver = new MultiFrameBranchResolver({maxSpeedKmS: this.maxSpeedKmS,
      maxAccelerationKmS2: this.maxAccelerationKmS2, maxVerticalSpeedMps: resolvedVertSpeed,
      requiredHits: this.m, windowSize: this.n, maximumCoastSeconds: this.maximumCoastSeconds});
    this.horizontalClutterQuarantine = new HorizontalClutterQuarantine(horizontalClutterQuarantine);
  }
  updateConfig(config) {
    const prevGeo = geographicContext(this.config);
    const nextGeo = geographicContext(config);
    const prevRx = this.config?.location?.rx, nextRx = config?.location?.rx;
    const sameRx = validLocation(prevRx) && validLocation(nextRx) &&
      Math.abs(Number(prevRx.latitude) - Number(nextRx.latitude)) < 1e-7 &&
      Math.abs(Number(prevRx.longitude) - Number(nextRx.longitude)) < 1e-7 &&
      Math.abs(Number(prevRx.altitude) - Number(nextRx.altitude)) < 1e-3;
    const prevMI = this.config?.process?.multi_illuminator || {};
    const nextMI = config?.process?.multi_illuminator || {};
    const prevEnabled = (prevMI.illuminators || []).filter(x => x?.enabled === true);
    const nextEnabled = (nextMI.illuminators || []).filter(x => x?.enabled === true);
    const prevIll = new Map(prevEnabled.map(x => [x.id, x]));
    const nextIll = new Map(nextEnabled.map(x => [x.id, x]));
    const siteSepOf = mi => {
      const r = mi.co_location_radius_m, s = mi.localization?.siteSeparationKm;
      return numeric(r) && Number(r) >= 0 ? Number(r) / 1000 :
        numeric(s) && Number(s) > 0 ? Number(s) : DEFAULT_GEOMETRY.siteSeparationKm;
    };
    const prevGrouping = prevMI.transmitter_site_grouping || 'automatic';
    const nextGrouping = nextMI.transmitter_site_grouping || 'automatic';
    const prevSep = siteSepOf(prevMI), nextSep = siteSepOf(nextMI);
    const prevSites = validLocation(prevRx) ? siteCatalog(prevEnabled, prevRx, prevSep, prevGrouping) : new Map();
    const nextSites = validLocation(nextRx) ? siteCatalog(nextEnabled, nextRx, nextSep, nextGrouping) : new Map();
    const prevIds = [...prevIll.keys()];
    const sitePartitionChanged = prevIds.some((id1, i) =>
      prevIds.slice(i + 1).some(id2 =>
        (prevSites.get(id1)?.identity === prevSites.get(id2)?.identity) !==
        (nextSites.get(id1)?.identity === nextSites.get(id2)?.identity)));
    const existingIllChanged = prevGrouping !== nextGrouping || Math.abs(prevSep - nextSep) > 1e-9 ||
      sitePartitionChanged ||
      [...prevIll.entries()].some(([id, a]) => {
        const b = nextIll.get(id);
        if (!b) return true; // Removing an active illuminator invalidates prior geometry (Astra R4-M3).
        const ta = a.transmitter || {}, tb = b.transmitter || {};
        const aSiteId = a.transmitter_site_id ?? a.site_id ?? ta.transmitter_site_id ?? ta.site_id ?? '';
        const bSiteId = b.transmitter_site_id ?? b.site_id ?? tb.transmitter_site_id ?? tb.site_id ?? '';
        return Math.abs(Number(ta.latitude) - Number(tb.latitude)) >= 1e-7 ||
          Math.abs(Number(ta.longitude) - Number(tb.longitude)) >= 1e-7 ||
          Math.abs(Number(ta.altitude) - Number(tb.altitude)) >= 1e-3 ||
          Number(a.frequency_hz) !== Number(b.frequency_hz) ||
          Number(a.output_sample_rate_hz) !== Number(b.output_sample_rate_hz) ||
          String(aSiteId) !== String(bSiteId);
      });
    const cfgSpeed = config?.process?.multi_illuminator?.localization?.maximumSpeedMps;
    const nextMaxSpeedKmS = (numeric(cfgSpeed) && Number(cfgSpeed) > 0 ?
      Number(cfgSpeed) : DEFAULT_GEOMETRY.maximumSpeedMps) / 1000;
    const nextM = Math.max(2, Number(config?.process?.tracker?.initiate?.M) || 3);
    const nextN = Math.max(nextM, Number(config?.process?.tracker?.initiate?.N) || 6);
    const nextDelete = Math.max(1, Number(config?.process?.tracker?.delete) || 3);
    const nextCpi = Number(config?.process?.data?.cpi) || .5;
    const prevCpi = Number(this.config?.process?.data?.cpi) || .5;
    const prevLoc = JSON.stringify(this.config?.process?.multi_illuminator?.localization || {});
    const nextLoc = JSON.stringify(config?.process?.multi_illuminator?.localization || {});
    const paramsChanged = Math.abs(nextMaxSpeedKmS - this.maxSpeedKmS) > 1e-9 ||
      nextM !== this.m || nextN !== this.n || nextDelete !== this.deleteAfter ||
      Math.abs(nextCpi - prevCpi) > 1e-9 || prevLoc !== nextLoc ||
      (this.config?.capture?.replay?.state === true) !== (config?.capture?.replay?.state === true);
    this.config = config;
    this.maxSpeedKmS = nextMaxSpeedKmS;
    this.m = nextM; this.n = nextN; this.deleteAfter = nextDelete;
    if (prevGeo.available && nextGeo.available && Boolean(prevGeo.replay) === Boolean(nextGeo.replay) &&
        sameRx && !existingIllChanged && !paramsChanged) {
      if (this.crossFrequencySupport) this.crossFrequencySupport.config = config;
      this.geographicIdentity = JSON.stringify(nextGeo);
    } else {
      this.crossFrequencySupport = new CrossFrequencySupportTracker(config);
      this.envelopePersistence = new EnvelopePersistence({required: this.m, maxSpeedKmS: this.maxSpeedKmS,
        maxAccelerationKmS2: this.maxAccelerationKmS2, maximumGapSeconds: this.maximumCoastSeconds,
        cpiSeconds: nextCpi});
      const cfgVertSpeed = config?.process?.multi_illuminator?.localization?.maximumVerticalSpeedMps;
      const nextVertSpeed = numeric(cfgVertSpeed) && Number(cfgVertSpeed) > 0 ? Number(cfgVertSpeed) : DEFAULT_GEOMETRY.maximumVerticalSpeedMps;
      this.branchResolver.configure({maxSpeedKmS: this.maxSpeedKmS, maxAccelerationKmS2: this.maxAccelerationKmS2,
        maxVerticalSpeedMps: nextVertSpeed, requiredHits: this.m, windowSize: this.n, maximumCoastSeconds: this.maximumCoastSeconds});
      this.reset();
      this.geographicIdentity = JSON.stringify(nextGeo);
    }
  }
  reset() {
    this.tracks.clear(); this.branchResolver?.reset(); this.nextId = 1; this.lastKey = null; this.lastResult = null;
    this.seenEpochs.clear(); this.seenCaptureIntervals.clear(); this.seenEvidenceItems.clear(); this.observedSupportSeqs.clear();
    this.recentActiveTracks.clear();
    this.lastCaptureEnd = null;
    this.lastReceiptAt = null; this.maxObservedCohortSites = 0;
    this.crossFrequencySupport.reset(); this.envelopePersistence.reset();
    this.horizontalClutterQuarantine?.reset();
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
      horizontal_clutter_quarantine: this.horizontalClutterQuarantine.summary(this.lastResult.timestamp ?? null, 0),
      cross_frequency_support: crossFrequencySupport,
      hypotheses: this.lastResult.hypotheses.map(item => ({...item, resolved: false, horizontal_qualified: false,
        diagnostic_reasons: [...new Set([...(item.diagnostic_reasons || []), 'stale-input-cohort'])]}))};
    const receiver = this.config?.location?.rx;
    const validationTs = finite(this.lastResult.timestamp) ?
      Number(this.lastResult.timestamp) + Math.round(ageSeconds * 1000) : now;
    return {...this.lastResult, operational_localization: false, horizontal_localization: false,
      validation_timestamp: validationTs,
      reason: 'Fused input cohorts are stale; last tracks are propagated bounded coasts.',
      hypotheses: (this.lastResult.hypotheses || []).map(item => ({...item, resolved: false, horizontal_qualified: false,
        diagnostic_reasons: [...new Set([...(item.diagnostic_reasons || []), 'stale-input-cohort'])]})),
      position_candidates: (this.lastResult.position_candidates || []).map(item => ({...item,
        state:'ENVELOPE_STALE',temporal_support:{...item.temporal_support,stale_input_seconds:ageSeconds}})),
      cross_frequency_support: crossFrequencySupport,
      tracks: this.lastResult.tracks.map(item => {
        const dt = ageSeconds;
        const isHoriz = item.localization_mode === 'horizontal-only';
        const vx = finite(item.velocity_east_km_s) ? item.velocity_east_km_s : 0;
        const vy = finite(item.velocity_north_km_s) ? item.velocity_north_km_s : 0;
        const vz = (!isHoriz && finite(item.velocity_up_km_s)) ? item.velocity_up_km_s : 0;
        const pt = [item.local_east_km + vx * dt, item.local_north_km + vy * dt, item.local_up_km + vz * dt];
        const pos = validLocation(receiver) ? geographicPoint3d(receiver, pt) : item;
        const baseCov = item.uncertainty?.covariance_enu_km2;
        const speedMag = isHoriz ? Math.hypot(vx, vy) : Math.hypot(vx, vy, vz);
        const envKm = (this.maxSpeedKmS + speedMag) * dt;
        const cov = baseCov ? baseCov.map((row, r) => row.map((v, c) => v + (r === c ? envKm * envKm : 0))) : null;
        const altSigmaM = cov && validLocation(receiver) ? (() => {
          const n = basis(pos)[2], g = basis(receiver).map(ax => dot(ax, n));
          return 1000 * Math.sqrt(Math.max(0, dot(g, cov.map(row => dot(row, g)))));
        })() : item.uncertainty?.altitude_sigma_m;
        const nextState = item.state === 'FUSED_CANDIDATE' ? item.state :
          (isHoriz ? 'FUSED_HORIZONTAL_COASTING' : 'FUSED_COASTING');
        const coastAge = (finite(item.coast_age_seconds) ? item.coast_age_seconds : 0) + dt;
        const propTs = finite(item.timestamp) ? Number(item.timestamp) + Math.round(dt * 1000) : now;
        return {...item, latitude: pos.latitude, longitude: pos.longitude,
          altitude: isHoriz ? null : pos.altitude,
          local_east_km: pt[0], local_north_km: pt[1], local_up_km: pt[2],
          velocity_up_km_s: isHoriz ? null : vz,
          speed_m_s: speedMag * 1000,
          propagated_timestamp: propTs,
          state: nextState, contributors: [], support: 0, geometric_support: 0,
          stale_input_seconds: dt, coast_age_seconds: coastAge,
          bounded_coast: item.state !== 'FUSED_CANDIDATE' && coastAge <= 5,
          ...(cov ? {uncertainty: {...item.uncertainty, kind: 'propagated', covariance_enu_km2: cov,
            horizontal_sigma_km: Math.sqrt(cov[0][0] + cov[1][1]),
            vertical_sigma_km: Math.sqrt(cov[2][2]),
            altitude_sigma_m: altSigmaM,
            additional_position_envelope_km: (item.uncertainty?.additional_position_envelope_km || 0) + envKm,
            propagation_seconds: (item.uncertainty?.propagation_seconds || 0) + dt}} : {})};
      })};
  }
  unavailable(reason, source = this.lastResult) {
    this.lastResult = {...source, available: false, operational_localization: false,
      horizontal_localization: false,
      horizontal_clutter_quarantine: this.horizontalClutterQuarantine.summary(source?.timestamp ?? null, 0),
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
    const canonicalEpochOf = (exact, raw) => {
      const v = exact !== undefined && exact !== null ? exact : raw;
      if (typeof v === 'bigint') return v.toString();
      if (Number.isSafeInteger(v) && v >= 0) return String(v);
      if (typeof v === 'string' && /^\d+$/.test(v.trim())) return BigInt(v.trim()).toString();
      return String(v);
    };
    const preCohort = cohortIdentity(frames);
    if (preCohort && preCohort.key === this.lastKey && preCohort.timestamp === this.lastResult?.timestamp)
      return this.snapshot();
    const preEpochKey = preCohort ? canonicalEpochOf(preCohort.capture_epoch_exact, preCohort.capture_epoch) : null;
    if (preCohort && !preCohort.evidence_lineage_verified && this.lastResult &&
        preEpochKey === canonicalEpochOf(this.lastResult.capture_epoch_exact, this.lastResult.capture_epoch) &&
        validLocation(this.config?.location?.rx)) {
      const enabled = (this.config?.process?.multi_illuminator?.illuminators || []).filter(item => item?.enabled === true);
      const ids = new Set(enabled.map(item => item.id));
      const preFirst = preCohort.capture_first_input_sample_exact ?? String(preCohort.capture_first_input_sample);
      const preEnd = preCohort.capture_end_input_sample_exact ?? String(preCohort.capture_end_input_sample);
      if (ids.size >= 2 && ids.size === enabled.length && frames.every(frame => ids.has(frame.id)) &&
          this.seenCaptureIntervals.get(`${preFirst}:${preEnd}`) === preCohort.timestamp)
        return this.snapshot();
    }
    const result = fuseTrackCohort(frames, this.config, {}, {
      bearingConstraints,
      recentActiveTracks: this.recentActiveTracks,
      currentEpoch: preEpochKey,
      skipEnvelope: true,
    });
    if (result.available && result.evidence_lineage_verified && !result.alignment_qualified) {
      if (typeof result._buildEnvelopes === 'function') {
        Object.assign(result, result._buildEnvelopes());
        delete result._buildEnvelopes;
      }
      const diagnostic = {...result, operational_localization: false, horizontal_localization: false,
        hypotheses: (result.hypotheses || []).map(item => ({...item, resolved: false, horizontal_qualified: false,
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
    const currEpochKey = canonicalEpochOf(result.capture_epoch_exact, result.capture_epoch);
    const prevEpochKey = this.lastResult ? canonicalEpochOf(this.lastResult.capture_epoch_exact, this.lastResult.capture_epoch) : null;
    if (this.lastResult && prevEpochKey !== currEpochKey) {
      if (this.seenEpochs.has(currEpochKey))
        return this.unavailable('Previously consumed capture epoch was replayed.');
      this.tracks.clear(); this.branchResolver?.reset(); this.lastResult = null;
      this.envelopePersistence.reset();
      this.horizontalClutterQuarantine.reset();
      this.seenCaptureIntervals.clear(); this.seenEvidenceItems.clear(); this.observedSupportSeqs.clear();
      this.recentActiveTracks.clear(); this.lastCaptureEnd = null;
    }
    const firstExact = result.capture_first_input_sample_exact ?? String(result.capture_first_input_sample);
    const endExact = result.capture_end_input_sample_exact ?? String(result.capture_end_input_sample);
    const interval = `${firstExact}:${endExact}`;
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
      const firstBig = BigInt(firstExact), endBig = BigInt(endExact);
      if (this.seenCaptureIntervals.has(interval) || this.lastCaptureEnd !== null &&
          firstBig < BigInt(this.lastCaptureEnd))
        return this.unavailable('Fusion source intervals overlap previously consumed evidence.');
      this.seenCaptureIntervals.set(interval, timestamp);
      if (this.seenCaptureIntervals.size > 128)
        this.seenCaptureIntervals.delete(this.seenCaptureIntervals.keys().next().value);
      this.lastCaptureEnd = endExact;
    }
    this.seenEpochs.add(currEpochKey);
    while (this.seenEpochs.size > 256) this.seenEpochs.delete(this.seenEpochs.values().next().value);
    const cpiSec = Math.max(0.05, Number(this.config?.process?.data?.cpi) || 0.5);
    const maxRecentAgeMs = Math.min(2000, Math.max(1000, 3 * cpiSec * 1000)) + 1000;
    for (const [rk, rec] of this.recentActiveTracks) {
      if (rec.epoch !== currEpochKey || timestamp - rec.timestamp > maxRecentAgeMs)
        this.recentActiveTracks.delete(rk);
    }
    for (const frame of frames || []) {
      for (const track of frame?.tracks?.data || []) {
        const st = String(track?.state || '').toUpperCase();
        if (track?.id !== undefined && track?.id !== null && operationalStates.has(st) &&
            track?.measured !== false && String(track?.source || '').toLowerCase() !== 'prediction' &&
            numeric(track?.delay) && Number(track.delay) > 0 && numeric(track?.doppler)) {
          const rk = `${frame.id}:${String(track.id)}`;
          const prev = this.recentActiveTracks.get(rk);
          const cnt = prev && prev.epoch === currEpochKey ? prev.activeCount + 1 : 1;
          this.recentActiveTracks.delete(rk);
          this.recentActiveTracks.set(rk, {timestamp, activeCount: cnt, epoch: currEpochKey});
        }
      }
    }
    while (this.recentActiveTracks.size > 1024)
      this.recentActiveTracks.delete(this.recentActiveTracks.keys().next().value);
    for (const [id, track] of this.tracks) if ((timestamp - track.timestamp) / 1000 > this.maximumCoastSeconds) {
      this.horizontalClutterQuarantine.recordRetiredTrack(track, timestamp);
      this.tracks.delete(id);
    }
    const hypotheses = result.hypotheses.map((item, index) => ({...item, index,
      diagnostic_reasons: [...item.diagnostic_reasons]}));
    const observation = hypothesis => ({timestamp,
      center: [hypothesis.local_east_km, hypothesis.local_north_km, hypothesis.local_up_km],
      covariance: hypothesis.uncertainty.covariance_enu_km2,
      contributors: new Map((hypothesis.contributors || []).map(c => [c.illuminator, {
        excess_path_km: c.excess_path_km, bistatic_range_rate_km_s: c.bistatic_range_rate_km_s,
        range_sigma_km: c.range_sigma_km, carrier_frequency_hz: c.carrier_frequency_hz,
        transmitter_enu: c.transmitter_enu || null}]))});
    const pairs = [], motionRejectedHypotheses = new Set();
    let covarianceAttempts = 0, covarianceAttemptBudgetExhausted = false;
    const parseSeqUint64 = v => {
      if (typeof v === 'bigint') return v >= 0n && v < (1n << 64n) ? v : null;
      if (Number.isSafeInteger(v) && v >= 0) return BigInt(v);
      if (typeof v === 'string') {
        const t = v.trim();
        if (/^\d+$/.test(t)) {
          const b = BigInt(t);
          if (b >= 0n && b < (1n << 64n)) return b;
        }
      }
      return null;
    };
    const ledgerHasEntry = (ledgerMap, scopeKey, entry) => {
      const rec = ledgerMap?.get(`${scopeKey}:${entry.ep}`);
      if (!rec) return false;
      if (entry.seqBig !== undefined) return (rec.floor !== null && entry.seqBig <= rec.floor) || rec.set.has(entry.seqBig);
      return rec.opaque.has(entry.opaque);
    };
    const ledgerAddEntry = (ledgerMap, scopeKey, entry, cap = 128, maxScopes = 512) => {
      const fullKey = `${scopeKey}:${entry.ep}`;
      let rec = ledgerMap.get(fullKey);
      if (!rec) {
        rec = {set: new Set(), floor: null, opaque: new Set()};
        ledgerMap.set(fullKey, rec);
        while (ledgerMap.size > maxScopes) ledgerMap.delete(ledgerMap.keys().next().value);
      }
      if (entry.seqBig !== undefined) {
        if (rec.floor !== null && entry.seqBig <= rec.floor) return;
        rec.set.add(entry.seqBig);
        while (rec.set.size > cap) {
          let minVal = null;
          for (const val of rec.set) if (minVal === null || val < minVal) minVal = val;
          rec.set.delete(minVal);
          if (rec.floor === null || minVal > rec.floor) rec.floor = minVal;
        }
      } else {
        rec.opaque.add(entry.opaque);
        while (rec.opaque.size > cap) rec.opaque.delete(rec.opaque.values().next().value);
      }
    };
    const extractSupportSeqs = c => {
      const ev = c?.measurement_evidence;
      if (!ev || typeof ev !== 'object') return null;
      const raw = Array.isArray(ev.support_sequences_exact) && ev.support_sequences_exact.length ?
        ev.support_sequences_exact :
        (Array.isArray(ev.sequences) && ev.sequences.length ? ev.sequences : null);
      if (!raw) return null;
      const rawEp = ev.epoch_exact ?? ev.capture_epoch_exact ?? ev.capture_epoch ?? result.capture_epoch_exact ?? result.capture_epoch ?? '';
      const epBig = parseSeqUint64(rawEp);
      const ep = epBig !== null ? epBig.toString() : String(rawEp);
      const parsed = [];
      for (const sq of raw) {
        const sb = parseSeqUint64(sq);
        if (sb === null) return {invalid: true};
        parsed.push({ep, seqBig: sb});
      }
      return parsed;
    };
    const classifyEvidence = (track, hypothesis) => {
      const credited = track.creditedSequences;
      const observed = track.observedSequences;
      if (!credited && !observed) return 'independent';
      let explicitCount = 0;
      let maxSupportSpan = track.maxSupportSpan || 1;
      const disjointSites = new Set(), advancingSites = new Set();
      const measuredSites = new Set();
      for (const c of hypothesis.contributors || []) {
        if (String(c.state || '').toUpperCase() === 'COASTING') continue;
        const site = c.transmitter_site || c.illuminator;
        measuredSites.add(site);
        const seqs = extractSupportSeqs(c);
        if (!seqs) {
          disjointSites.add(site);
          advancingSites.add(site);
          continue;
        }
        if (seqs.invalid === true) return 'duplicate';
        explicitCount += 1;
        if (seqs.length > maxSupportSpan) maxSupportSpan = seqs.length;
        const hasUnseen = seqs.some(sq => !ledgerHasEntry(observed, c.illuminator, sq));
        const disjointFromCred = seqs.every(sq => !ledgerHasEntry(credited, c.illuminator, sq));
        if (hasUnseen && disjointFromCred) {
          disjointSites.add(site);
          advancingSites.add(site);
        } else if (hasUnseen) {
          advancingSites.add(site);
        }
      }
      track.maxSupportSpan = maxSupportSpan;
      if (!explicitCount) return 'independent';
      const requiredSites = Math.min(3, measuredSites.size);
      if (requiredSites === 0) return 'duplicate';
      if (disjointSites.size >= requiredSites) return 'independent';
      const slidingCap = Math.min(24, Math.max(8, 2 * maxSupportSpan));
      if (advancingSites.size >= requiredSites && (track.slidingOnlyCount || 0) < slidingCap) return 'sliding';
      return 'duplicate';
    };
    const recordSequences = (track, hypothesis, {credit = true, skipGlobal = false} = {}) => {
      if (!track.observedSequences) track.observedSequences = new Map();
      if (!track.creditedSequences) track.creditedSequences = new Map();
      for (const c of hypothesis.contributors || []) {
        const seqs = extractSupportSeqs(c);
        if (!seqs || seqs.invalid === true) continue;
        if (seqs.length > (track.maxSupportSpan || 1)) track.maxSupportSpan = seqs.length;
        const measKey = `${c.illuminator}:${c.track_id}`;
        for (const sq of seqs) {
          ledgerAddEntry(track.observedSequences, c.illuminator, sq, 128, 256);
          if (!skipGlobal) ledgerAddEntry(this.observedSupportSeqs, measKey, sq, 256, 1024);
          else {
            if (!track.observedGlobalSequences) track.observedGlobalSequences = new Map();
            ledgerAddEntry(track.observedGlobalSequences, measKey, sq, 128, 256);
          }
          if (credit) ledgerAddEntry(track.creditedSequences, c.illuminator, sq, 128, 256);
        }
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
    const dopplerConsistentWithHistory = (track, point, hypothesis, nowMs, isHorizPair = false) => {
      const firstObs = track.motionHistory[0];
      if (!firstObs) return true;
      const spanS = (nowMs - firstObs.timestamp) / 1000;
      if (!(spanS > 0)) return true;
      const cpiS = Math.max(0.05, Number(this.config?.process?.data?.cpi) || 0.5);
      const dopSigHz = Math.hypot(Math.max(2.0, 1.0 / Math.max(0.1, cpiS)), 1.5);
      const chain = [...track.motionHistory, {timestamp: nowMs, center: point,
        contributors: new Map((hypothesis.contributors || []).map(c => [c.illuminator, c]))}];
      const geomBistaticRate = (pt, tx, vel) => {
        const rRx = norm(pt);
        if (!(rRx > 1e-4)) return null;
        const uRx = [pt[0] / rRx, pt[1] / rRx, pt[2] / rRx];
        if (!tx) return dot(uRx, vel);
        const dTx = sub(pt, tx), rTx = norm(dTx);
        if (!(rTx > 1e-4)) return null;
        return dot(uRx, vel) + dot([dTx[0] / rTx, dTx[1] / rTx, dTx[2] / rTx], vel);
      };
      const lastPrev = chain[chain.length - 2];
      const stepDtLast = (nowMs - lastPrev.timestamp) / 1000;
      if (stepDtLast > 0 && lastPrev.contributors && Array.isArray(hypothesis.contributors)) {
        const prevCenter = lastPrev.center || lastPrev.point;
        const rawVSec = prevCenter ? sub(point, prevCenter).map(x => x / stepDtLast) : [0, 0, 0];
        if (isHorizPair) rawVSec[2] = 0;
        const rawNorm = norm(rawVSec);
        const vSec = rawNorm > this.maxSpeedKmS ? rawVSec.map(x => x * (this.maxSpeedKmS / rawNorm)) : rawVSec;
        const vSecNorm = Math.min(this.maxSpeedKmS, rawNorm);
        const posCov = hypothesis.uncertainty?.covariance_enu_km2;
        const posSigKm = posCov ? Math.sqrt(Math.max(0, posCov[0][0] + posCov[1][1] + posCov[2][2])) : 0.2;
        let ratePairs = 0, rateViolations = 0;
        for (const c of hypothesis.contributors) {
          const prev = lastPrev.contributors.get(c.illuminator);
          if (!prev || !finite(c.bistatic_range_rate_km_s) || !finite(prev.bistatic_range_rate_km_s)) continue;
          const tx = c.transmitter_enu || prev.transmitter_enu || null;
          const gPrev = prevCenter ? geomBistaticRate(prevCenter, tx, vSec) : null;
          const gCurr = geomBistaticRate(point, tx, vSec);
          const predGeomDelta = (gPrev !== null && gCurr !== null) ? (gCurr - gPrev) : 0;
          const rRxMin = Math.max(0.15, prevCenter ? Math.min(norm(prevCenter), norm(point)) : norm(point));
          const rTxMin = tx && prevCenter ?
            Math.max(0.15, Math.min(norm(sub(prevCenter, tx)), norm(sub(point, tx)))) : Infinity;
          const geomUncert = (vSecNorm * posSigKm * 3) * (1 / (rRxMin * rRxMin) + (Number.isFinite(rTxMin) ? 1 / (rTxMin * rTxMin) : 0)) * stepDtLast * vSecNorm;
          const carrier = finite(c.carrier_frequency_hz) && c.carrier_frequency_hz > 0 ? c.carrier_frequency_hz : 500e6;
          const rateSig = (C_KM_S / carrier) * dopSigHz;
          const maxRateDelta = 2 * this.maxAccelerationKmS2 * stepDtLast + 4 * Math.SQRT2 * rateSig + Math.min(0.25, geomUncert);
          ratePairs += 1;
          if (Math.abs((c.bistatic_range_rate_km_s - prev.bistatic_range_rate_km_s) - predGeomDelta) > maxRateDelta)
            rateViolations += 1;
        }
        if (ratePairs >= 2 && rateViolations >= Math.ceil(ratePairs / 2)) return false;
      }
      if (chain.length >= 3 && Array.isArray(hypothesis.contributors)) {
        let compared = 0, inconsistent = 0;
        for (const c of hypothesis.contributors) {
          if (!finite(c.excess_path_km) || !finite(c.bistatic_range_rate_km_s)) continue;
          let startIdx = chain.length - 1;
          while (startIdx > 0 && chain[startIdx - 1].contributors?.has(c.illuminator)) startIdx -= 1;
          if (chain.length - 1 - startIdx < 2) continue;
          const b = chain[startIdx].contributors.get(c.illuminator);
          if (!b || !finite(b.excess_path_km)) continue;
          const carrier = finite(c.carrier_frequency_hz) && c.carrier_frequency_hz > 0 ? c.carrier_frequency_hz : 500e6;
          const rateSig = (C_KM_S / carrier) * dopSigHz;
          let expDelta = 0, accelMargin = 0, coveredSpan = 0, validChain = true;
          for (let s = startIdx; s < chain.length - 1; s += 1) {
            const p0 = chain[s].contributors.get(c.illuminator);
            const p1 = chain[s + 1].contributors.get(c.illuminator);
            const stepDt = (chain[s + 1].timestamp - chain[s].timestamp) / 1000;
            if (!p0 || !p1 || !(stepDt > 0) ||
                !finite(p0.bistatic_range_rate_km_s) || !finite(p1.bistatic_range_rate_km_s)) {
              validChain = false; break;
            }
            expDelta += 0.5 * (p0.bistatic_range_rate_km_s + p1.bistatic_range_rate_km_s) * stepDt;
            accelMargin += 0.5 * this.maxAccelerationKmS2 * stepDt * stepDt;
            coveredSpan += stepDt;
          }
          if (!validChain || !(coveredSpan > 0)) continue;
          const obsDelta = c.excess_path_km - b.excess_path_km;
          const rangeNoise = 3 * Math.hypot(c.range_sigma_km || 0.06, b.range_sigma_km || 0.06);
          const rateTol = Math.max(0.025, 3 * rateSig) * coveredSpan;
          const tol = rangeNoise + rateTol + accelMargin;
          compared += 1;
          const absErr = Math.abs(obsDelta - expDelta);
          if (absErr > tol) inconsistent += 1;
          // C2: Reject a single gross range-vs-Doppler outlier (e.g. +278 Hz substituted on 1 of 4 sites)
          if (absErr > Math.max(2.0 * tol, rangeNoise + 0.06 * coveredSpan + accelMargin)) return false;
        }
        if (compared >= 2 && inconsistent >= Math.ceil(compared / 2)) return false;
      }
      const dk = hypothesis.doppler_kinematics;
      const dVel = Array.isArray(dk?.horizontal_velocity_enu_km_s) ? dk.horizontal_velocity_enu_km_s :
        (Array.isArray(dk?.velocity_enu_km_s) ? [dk.velocity_enu_km_s[0], dk.velocity_enu_km_s[1]] : null);
      if (!dk?.available || dk.consistent === false || !dVel || spanS < 1.0) return true;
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
    const cfgGeomPre = this.config?.process?.multi_illuminator?.localization || {};
    const preMaxH = numeric(cfgGeomPre.maximumHorizontalSigmaKm) && Number(cfgGeomPre.maximumHorizontalSigmaKm) > 0 ? Number(cfgGeomPre.maximumHorizontalSigmaKm) : DEFAULT_GEOMETRY.maximumHorizontalSigmaKm;
    const preMaxHDisp = numeric(cfgGeomPre.maximumHorizontalDisplaySigmaKm) && Number(cfgGeomPre.maximumHorizontalDisplaySigmaKm) > 0 ? Number(cfgGeomPre.maximumHorizontalDisplaySigmaKm) : Math.max(preMaxH, DEFAULT_GEOMETRY.maximumHorizontalDisplaySigmaKm);
    const preMaxRangeKm = numeric(cfgGeomPre.maximumReceiverRangeKm) && Number(cfgGeomPre.maximumReceiverRangeKm) > 0 ? Number(cfgGeomPre.maximumReceiverRangeKm) : DEFAULT_GEOMETRY.maximumReceiverRangeKm;
    const preMaxV = numeric(cfgGeomPre.maximumVerticalSigmaKm) && Number(cfgGeomPre.maximumVerticalSigmaKm) > 0 ? Number(cfgGeomPre.maximumVerticalSigmaKm) : DEFAULT_GEOMETRY.maximumVerticalSigmaKm;
    const preMaxCond = numeric(cfgGeomPre.maximumCondition) && Number(cfgGeomPre.maximumCondition) > 0 ? Number(cfgGeomPre.maximumCondition) : DEFAULT_GEOMETRY.maximumCondition;
    const preMinAltM = numeric(cfgGeomPre.minimumAltitudeM) ? Number(cfgGeomPre.minimumAltitudeM) : DEFAULT_GEOMETRY.minimumAltitudeM;
    const isAllConsumedGlobally = hyp => {
      const explicit = (hyp.contributors || []).map(c => ({key: `${c.illuminator}:${c.track_id}`, seqs: extractSupportSeqs(c)})).filter(x => x.seqs);
      if (explicit.some(x => x.seqs.invalid === true)) return true;
      return explicit.length > 0 && explicit.every(x => x.seqs.every(sq => ledgerHasEntry(this.observedSupportSeqs, x.key, sq)));
    };
    const {promotedHypotheses: branchPromoted, branchMetaByIndex} = this.branchResolver.resolveFrame({
      hypotheses, timestamp, truncated: result.computation?.truncated === true,
      lineageVerified: result.capture_epoch_verified === true || (result.evidence_lineage_verified === true && result.alignment_qualified === true),
      maxHorizSigKm: preMaxH, maxHorizDisplaySigKm: preMaxHDisp, maxVertSigKm: preMaxV, maxCondition: preMaxCond, minimumAltitudeM: preMinAltM, maxReceiverRangeKm: preMaxRangeKm, activeTracks: [...this.tracks.values()],
      classifyEvidence, recordLocalSequences: (tr, hyp, opts) => recordSequences(tr, hyp, {...opts, skipGlobal: true}),
      isAllConsumedGlobally, observation,
      isContinuationKinematicallyConsistent: (bt, h, hPos, isHoriz = false) => dopplerConsistentWithHistory(bt, hPos, h, timestamp, isHoriz),
    });
    // C3: Preserve admitted transmitter topology independently of current frame delivery availability
    // so a dropped 4th node cannot downgrade a 4+-site system into unguarded 3-site mode.
    const cfgMi = this.config?.process?.multi_illuminator || {};
    const cfgEnabledIll = (cfgMi.illuminators || []).filter(x => x?.enabled === true);
    let cfgSiteCount = 0;
    if (cfgEnabledIll.length && validLocation(this.config?.location?.rx)) {
      const cfgSep = numeric(cfgMi.co_location_radius_m) && Number(cfgMi.co_location_radius_m) >= 0
        ? Number(cfgMi.co_location_radius_m) / 1000
        : (numeric(cfgMi.localization?.siteSeparationKm) && Number(cfgMi.localization.siteSeparationKm) > 0
          ? Number(cfgMi.localization.siteSeparationKm) : DEFAULT_GEOMETRY.siteSeparationKm);
      const cfgSites = siteCatalog(cfgEnabledIll, this.config.location.rx, cfgSep, cfgMi.transmitter_site_grouping || 'automatic');
      cfgSiteCount = new Set([...cfgSites.values()].map(s => s?.identity).filter(Boolean)).size;
    }
    const rawCohortSites = Math.max(result.cohort_independent_transmitter_sites || 0, result.independent_transmitter_sites || 0);
    if (rawCohortSites > this.maxObservedCohortSites) this.maxObservedCohortSites = rawCohortSites;
    if (cfgSiteCount > this.maxObservedCohortSites) this.maxObservedCohortSites = cfgSiteCount;
    const cohortSites = Math.max(rawCohortSites, this.maxObservedCohortSites);
    const requireMeasured4ForBirth = cohortSites >= 4;
    const promotableByIndex = new Map();
    for (const item of hypotheses) {
      if (item.resolved || item.horizontal_qualified === true) {
        if (requireMeasured4ForBirth && ((item.support || 0) < 4 || (item.active_support ?? item.support ?? 0) < 4)) continue;
        promotableByIndex.set(item.index, item);
      }
    }
    for (const item of branchPromoted) {
      const meta = branchMetaByIndex.get(item.index);
      if (meta?.horizontal_only) {
        item.horizontal_qualified = true;
        item.localization_mode = 'horizontal-only';
        item.altitude_resolved = false;
        const spread = meta.mirror_horizontal_spread_km || 0;
        if (spread > 0 && item.uncertainty?.covariance_enu_km2) {
          const halfS2 = 0.5 * spread * spread;
          item.uncertainty = {
            ...item.uncertainty,
            covariance_enu_km2: item.uncertainty.covariance_enu_km2.map((row, r) =>
              row.map((v, c) => v + (r === c && r < 2 ? halfS2 : 0))),
            horizontal_sigma_km: Math.hypot(item.uncertainty.horizontal_sigma_km || 0, spread),
          };
        }
      }
      promotableByIndex.set(item.index, item);
    }
    const promotable = [...promotableByIndex.values()];
    const cfgGeom = this.config?.process?.multi_illuminator?.localization || {};
    const maxHorizSigKm = numeric(cfgGeom.maximumHorizontalSigmaKm) && Number(cfgGeom.maximumHorizontalSigmaKm) > 0 ?
      Number(cfgGeom.maximumHorizontalSigmaKm) : DEFAULT_GEOMETRY.maximumHorizontalSigmaKm;
    const maxHorizDisplaySigKm = numeric(cfgGeom.maximumHorizontalDisplaySigmaKm) && Number(cfgGeom.maximumHorizontalDisplaySigmaKm) > 0 ?
      Number(cfgGeom.maximumHorizontalDisplaySigmaKm) : Math.max(maxHorizSigKm, DEFAULT_GEOMETRY.maximumHorizontalDisplaySigmaKm);
    const maxVertSigKm = numeric(cfgGeom.maximumVerticalSigmaKm) && Number(cfgGeom.maximumVerticalSigmaKm) > 0 ?
      Number(cfgGeom.maximumVerticalSigmaKm) : DEFAULT_GEOMETRY.maximumVerticalSigmaKm;
    // Order candidate (track, hypothesis) pairs so sharedContributor pairs consume covarianceAttempts before nearPredicted (Subagent #11).
    const pairInputs = [];
    for (const track of this.tracks.values()) {
      const keys = new Set(track.hypothesis.contributors.map(item => `${item.illuminator}:${item.track_id}`));
      for (const hypothesis of promotable) {
        const sharedContributor = hypothesis.contributors.some(item => keys.has(`${item.illuminator}:${item.track_id}`));
        pairInputs.push({track, hypothesis, sharedContributor});
      }
    }
    pairInputs.sort((a, b) => Number(b.sharedContributor) - Number(a.sharedContributor));
    for (const {track, hypothesis, sharedContributor} of pairInputs) {
      const dt = (timestamp - track.timestamp) / 1000;
      const isHorizPair = (hypothesis.horizontal_qualified === true && !hypothesis.resolved) ||
        (track.hypothesis?.horizontal_qualified === true && !track.hypothesis?.resolved);
      let point = [hypothesis.local_east_km, hypothesis.local_north_km, hypothesis.local_up_km];
      let velocity = sub(point, track.point).map(value => value / dt);
      if (isHorizPair) velocity[2] = 0;
      const predicted = track.point.map((value, index) => value + (isHorizPair && index === 2 ? 0 : track.velocity[index]) * dt);
      const velocitySeparation = (track.velocityIntervalSeconds + dt) / 2;
      const speed = isHorizPair ? Math.hypot(velocity[0], velocity[1]) : norm(velocity);
      const acceleration = track.velocityKnown ?
        (isHorizPair ? Math.hypot(velocity[0] - track.velocity[0], velocity[1] - track.velocity[1]) :
          norm(sub(velocity, track.velocity))) / velocitySeparation : 0;
      const history = [...track.motionHistory, observation(hypothesis)];
      const vPrev = isHorizPair ? [track.velocity[0], track.velocity[1], 0] : track.velocity;
      let reachOk = !track.velocityKnown || continuousReachable(
        vPrev, velocity, track.velocityIntervalSeconds, dt, this.maxSpeedKmS, this.maxAccelerationKmS2);
      if (reachOk && track.velocityKnown && track.prevVelocity && track.prevVelocityIntervalSeconds > 0) {
        const vPrev2 = isHorizPair ? [track.prevVelocity[0], track.prevVelocity[1], 0] : track.prevVelocity;
        reachOk = continuousTripleReachable(vPrev2, vPrev, velocity,
          track.prevVelocityIntervalSeconds, track.velocityIntervalSeconds, dt, this.maxAccelerationKmS2);
      }
      if (reachOk && history.length >= 3) {
        const rawPts = history.map(item => {
          const p = item.point ?? item.center;
          return isHorizPair ? [p[0], p[1], 0] : p;
        });
        const rawSecants = [], rawDts = [];
        for (let k = 0; k + 1 < rawPts.length; k += 1) {
          const segDt = (history[k + 1].timestamp - history[k].timestamp) / 1000;
          if (!(segDt > 0)) { reachOk = false; break; }
          rawDts.push(segDt);
          rawSecants.push(sub(rawPts[k + 1], rawPts[k]).map(x => x / segDt));
        }
        if (reachOk) {
          reachOk = continuousSequenceFeasible(rawSecants, rawDts, this.maxSpeedKmS, this.maxAccelerationKmS2);
        }
      }
      let motionValid = dt > 0 && speed <= this.maxSpeedKmS && acceleration <= this.maxAccelerationKmS2 && reachOk;
      const horizDeltaKm = Math.hypot(point[0] - predicted[0], point[1] - predicted[1]);
      const nearPredicted = dt > 0 && horizDeltaKm <= this.maxSpeedKmS * dt + 3 * Math.max(
        hypothesis.uncertainty.horizontal_sigma_km, track.hypothesis?.uncertainty?.horizontal_sigma_km || .5);
      let witness = null;
      if (!motionValid && (sharedContributor || nearPredicted) && covarianceAttempts < COVARIANCE_ATTEMPT_LIMIT) {
        covarianceAttempts += 1;
        witness = boundedMotionTrajectory(history, {maxSpeedKmS: this.maxSpeedKmS,
          maxAccelerationKmS2: this.maxAccelerationKmS2});
        if (witness) {
          const envelope = result.aircraft_envelope, receiver = this.config.location.rx;
          const sigmaScale = 1 + (witness.currentMahalanobisDistance || 0);
          const covOk = hypothesis.uncertainty.horizontal_sigma_km * sigmaScale <= (isHorizPair ? maxHorizDisplaySigKm : maxHorizSigKm) &&
            (isHorizPair || hypothesis.uncertainty.vertical_sigma_km * sigmaScale <= maxVertSigKm);
          if (!covOk || !witness.points.every(value => {
                const altitude = geographicPoint3d(receiver, value).altitude;
                return altitude >= envelope.minimum_altitude_m && altitude <= envelope.maximum_altitude_m &&
                  norm(value) <= envelope.maximum_receiver_range_km;
              })) witness = null;
        }
        if (witness) {
          point = witness.points.at(-1);
          velocity = [...witness.velocity];
          if (isHorizPair) velocity[2] = 0;
          motionValid = true;
        }
      } else if (!motionValid && sharedContributor) covarianceAttemptBudgetExhausted = true;
      if (motionValid && !dopplerConsistentWithHistory(track, point, hypothesis, timestamp, isHorizPair)) {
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
      const evClass = classifyEvidence(pair.track, pair.hypothesis);
      if (evClass === 'duplicate') {
        pair.track.hits.push(false);
        pair.track.hits = pair.track.hits.slice(-this.n);
        pair.track.misses += 1;
        continue;
      }
      pair.track.prevVelocity = pair.track.velocityKnown ? [...pair.track.velocity] : null;
      pair.track.prevVelocityIntervalSeconds = pair.track.velocityIntervalSeconds;
      pair.track.velocity = pair.velocity; pair.track.velocityKnown = true;
      pair.track.velocityIntervalSeconds = pair.dt;
      pair.track.point = pair.point;
      pair.track.timestamp = timestamp; pair.track.misses = 0;
      if (evClass === 'independent') {
        pair.track.independentTimestamp = timestamp;
        pair.track.slidingOnlyCount = 0;
        pair.track.missesSinceIndependent = 0;
        pair.track.hits.push(true);
        pair.track.hits = pair.track.hits.slice(-this.n);
        recordSequences(pair.track, pair.hypothesis, {credit: true});
      } else {
        pair.track.slidingOnlyCount = (pair.track.slidingOnlyCount || 0) + 1;
        recordSequences(pair.track, pair.hypothesis, {credit: false});
      }
      pair.track.hypothesis = pair.hypothesis;
      const pairSup = pair.hypothesis.support || 0;
      const pairActSup = pair.hypothesis.active_support ?? pairSup;
      if (pairSup >= 4 && pairActSup >= 4) {
        pair.track.consecutiveFadeFrames = 0;
        if (pairSup > (pair.track.maxConfirmedSupport || 0)) pair.track.maxConfirmedSupport = pairSup;
        pair.track.overdeterminedContribs = new Set((pair.hypothesis.contributors || []).map(c => `${c.illuminator}:${c.track_id}`));
      } else if (pairActSup <= 3) {
        pair.track.consecutiveFadeFrames = (pair.track.consecutiveFadeFrames || 0) + 1;
      }
      const brMeta = branchMetaByIndex.get(pair.hypothesis.index);
      if (brMeta) pair.track.branchResolution = {method: brMeta.method, independent_hits: brMeta.independent_hits, doppler_verified_steps: brMeta.doppler_verified_steps, mean_doppler_discrepancy_sigma: brMeta.mean_doppler_discrepancy_sigma, overdetermined_tight: brMeta.overdetermined_tight};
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
      this.horizontalClutterQuarantine.updateTrackMeasurement(pair.track, pair.point, pair.hypothesis, timestamp);
    }
    // Confirmed-track fade continuation (N-channel general): once a 3D track is ALREADY confirmed
    // on 4+ sites, allow it to stay FUSED_ACTIVE across single-channel fades using a UNIQUE matching
    // 3+-site active hypothesis within its predicted 3D gate + validated witness + Doppler velocity
    // match, without stealing contributors from active tracks or drifting off verified contributors.
    // Never births new tracks.
    const lineageQualified = result.capture_epoch_verified === true ||
      (result.evidence_lineage_verified === true && result.alignment_qualified === true);
    if (lineageQualified && result.computation?.truncated !== true) {
      const locCfg = this.config?.process?.multi_illuminator?.localization || {};
      const maxH = numeric(locCfg.maximumHorizontalSigmaKm) && Number(locCfg.maximumHorizontalSigmaKm) > 0 ?
        Number(locCfg.maximumHorizontalSigmaKm) : DEFAULT_GEOMETRY.maximumHorizontalSigmaKm;
      const maxHDisp = numeric(locCfg.maximumHorizontalDisplaySigmaKm) && Number(locCfg.maximumHorizontalDisplaySigmaKm) > 0 ?
        Number(locCfg.maximumHorizontalDisplaySigmaKm) : Math.max(maxH, DEFAULT_GEOMETRY.maximumHorizontalDisplaySigmaKm);
      const maxV = numeric(locCfg.maximumVerticalSigmaKm) && Number(locCfg.maximumVerticalSigmaKm) > 0 ?
        Number(locCfg.maximumVerticalSigmaKm) : DEFAULT_GEOMETRY.maximumVerticalSigmaKm;
      const maxCond = numeric(locCfg.maximumCondition) && Number(locCfg.maximumCondition) > 0 ?
        Number(locCfg.maximumCondition) : DEFAULT_GEOMETRY.maximumCondition;
      const maxVertSpeedKmS = (numeric(locCfg.maximumVerticalSpeedMps) && Number(locCfg.maximumVerticalSpeedMps) > 0 ?
        Number(locCfg.maximumVerticalSpeedMps) : DEFAULT_GEOMETRY.maximumVerticalSpeedMps) / 1000;
      const claimedContribs = new Set();
      for (const tr of this.tracks.values()) {
        if (!usedTracks.has(tr.id)) continue;
        for (const c of (tr.hypothesis?.contributors || [])) claimedContribs.add(`${c.illuminator}:${c.track_id}`);
      }
      const rejectedOverdetSets = [...motionRejectedHypotheses]
        .filter(rh => (rh.support || 0) >= 4)
        .map(rh => new Set((rh.contributors || []).map(c => `${c.illuminator}:${c.track_id}`)));
      const contCandidates = hypotheses.filter(h => {
        if (usedHypotheses.has(h.index) || motionRejectedHypotheses.has(h)) return false;
        if (h.support < 3) return false;
        if (h.support === 3 && h.active_support !== undefined && h.active_support !== 3) return false;
        if (h.support >= 4 && h.active_support !== undefined && h.active_support < 3) return false;
        if (h.physically_admissible !== true || h.doppler_kinematics?.consistent === false) return false;
        if (!h.uncertainty || !finite(h.uncertainty.horizontal_sigma_km) || !finite(h.uncertainty.vertical_sigma_km)) return false;
        const hRngKm = Math.hypot(h.local_east_km || 0, h.local_north_km || 0);
        const hCap3 = Math.min(maxH, Math.max(Math.min(maxH, 1.25), 0.25 * hRngKm));
        const hCapWide = Math.min(maxHDisp, Math.max(Math.min(maxH, 1.25), 0.25 * hRngKm));
        if (h.uncertainty.horizontal_sigma_km > (h.support === 3 ? hCap3 : hCapWide)) return false;
        const h3dOk = h.uncertainty.horizontal_sigma_km <= maxH &&
          h.uncertainty.vertical_sigma_km <= maxV &&
          (!finite(h.uncertainty.jacobian_condition) || h.uncertainty.jacobian_condition <= maxCond);
        if (!h3dOk) {
          const cov = h.uncertainty.covariance_enu_km2;
          if (!Array.isArray(cov) || cov.length < 2) return false;
          const tr = cov[0][0] + cov[1][1], det = cov[0][0] * cov[1][1] - cov[0][1] * cov[1][0];
          const disc = Math.sqrt(Math.max(0, tr * tr - 4 * det));
          const lamMin = Math.max(0, (tr - disc) / 2), lamMax = (tr + disc) / 2;
          const hCond2d = lamMin > 0 ? Math.sqrt(lamMax / lamMin) : Infinity;
          if (hCond2d > maxCond) return false;
          const hvCheck = h.doppler_kinematics?.horizontal_velocity_enu_km_s;
          if (!Array.isArray(hvCheck) || !hvCheck.every(finite)) return false;
        }
        if (h.support >= 4) {
          const dof = h.support - 3;
          if (finite(h.normalized_range_score) && (h.normalized_range_score / dof) > 12.0) return false;
          const dopDof = Math.max(0, h.doppler_kinematics?.residual_dof || 0);
          if (dopDof > 0 && finite(h.doppler_kinematics?.residual_chi2) && (h.doppler_kinematics.residual_chi2 / dopDof) > 12.0) return false;
        }
        const hKeys = (h.contributors || []).map(c => `${c.illuminator}:${c.track_id}`);
        if (hKeys.some(k => claimedContribs.has(k))) return false;
        return true;
      });
      if (contCandidates.length) {
        const envelope = result.aircraft_envelope, receiver = this.config.location.rx;
        const contProposals = [];
        for (const track of this.tracks.values()) {
          if (usedTracks.has(track.id) || !track.confirmed || !track.velocityKnown) continue;
          if ((track.maxConfirmedSupport || track.hypothesis?.support || 0) < 4) continue;
          const trackIsHoriz = track.hypothesis?.horizontal_qualified === true && !track.hypothesis?.resolved;
          const dt = (timestamp - track.timestamp) / 1000;
          if (!(dt > 0) || dt > Math.min(5, this.maximumCoastSeconds)) continue;
          const trkKeys = new Set((track.hypothesis?.contributors || []).map(c => `${c.illuminator}:${c.track_id}`));
          if (trkKeys.size < 3) continue;
          const overdetKeys = track.overdeterminedContribs || trkKeys;
          const trackRejectedSets = rejectedOverdetSets.filter(rs => {
            let ov = 0;
            for (const k of overdetKeys) if (rs.has(k)) ov += 1;
            return ov >= 3;
          });
          const pred = track.point.map((v, i) => v + track.velocity[i] * dt);
          const matching = [];
          for (const h of contCandidates) {
            const hIs3d = h.uncertainty.horizontal_sigma_km <= maxH &&
              h.uncertainty.vertical_sigma_km <= maxV &&
              (!finite(h.uncertainty.jacobian_condition) || h.uncertainty.jacobian_condition <= maxCond);
            const isHorizCont = trackIsHoriz || !hIs3d;
            const hActSup = h.active_support ?? h.support ?? 0;
            if (hActSup <= 3 && (track.consecutiveFadeFrames || 0) >= 6) continue;
            const hKeys = (h.contributors || []).map(c => `${c.illuminator}:${c.track_id}`);
            const shared = hKeys.filter(k => trkKeys.has(k)).length;
            if (shared < 2) continue;
            if (hActSup <= 3) {
              const measuredKeys = (h.contributors || []).filter(c => c.state !== 'COASTING').map(c => `${c.illuminator}:${c.track_id}`);
              const overdetShared = measuredKeys.filter(k => overdetKeys.has(k)).length;
              // H1: Both 3-site and prediction-assisted 4-site fades must stay locked onto >=3 verified measured contributors.
              if (overdetShared < Math.min(3, overdetKeys.size)) continue;
            }
            if (trackRejectedSets.some(rs => hKeys.every(k => rs.has(k)))) continue;
            const hPos = [h.local_east_km, h.local_north_km, h.local_up_km];
            const dPred = sub(hPos, pred);
            const sigH = Math.hypot(track.hypothesis?.uncertainty?.horizontal_sigma_km || 0.25, h.uncertainty.horizontal_sigma_km) +
              0.5 * this.maxAccelerationKmS2 * dt * dt;
            const sigV = Math.hypot(track.hypothesis?.uncertainty?.vertical_sigma_km || 0.25, h.uncertainty.vertical_sigma_km) +
              0.5 * this.maxAccelerationKmS2 * dt * dt;
            const maxHorizJump = h.support === 3 ? Math.min(2.5, 3 * sigH + 0.35) : (3 * sigH + 0.35);
            if (Math.hypot(dPred[0], dPred[1]) > maxHorizJump) continue;
            if (!isHorizCont && Math.abs(dPred[2]) > 3 * sigV + 0.5) continue;
            const stepCheck = dopplerVelocityStepCheck(
              track.point, track.hypothesis?.uncertainty, track.hypothesis?.doppler_kinematics,
              hPos, h.uncertainty, h.doppler_kinematics, dt,
              {maxAccelerationKmS2: this.maxAccelerationKmS2, maxVerticalSpeedKmS: maxVertSpeedKmS}
            );
            if (stepCheck.checked && !stepCheck.consistent) continue;
            const hv = h.doppler_kinematics?.horizontal_velocity_enu_km_s;
            if (Array.isArray(hv) && hv.every(finite)) {
              const hvSig = (h.doppler_kinematics?.horizontal_speed_sigma_m_s ?? 25) / 1000;
              if (Math.hypot(hv[0] - track.velocity[0], hv[1] - track.velocity[1]) > 3 * hvSig + this.maxAccelerationKmS2 * dt + 0.05) continue;
            }
            if (!dopplerConsistentWithHistory(track, hPos, h, timestamp, isHorizCont)) continue;
            const history = [...track.motionHistory, observation(h)];
            const witness = boundedMotionTrajectory(history, {
              maxSpeedKmS: this.maxSpeedKmS,
              maxAccelerationKmS2: this.maxAccelerationKmS2,
              maxIterations: 64,
            });
            if (!witness) continue;
            const sigmaScale = 1 + (witness.currentMahalanobisDistance || 0);
            const hRngContKm = Math.hypot(h.local_east_km || 0, h.local_north_km || 0);
            const contHorizCap = isHorizCont
              ? (h.support === 3
                ? Math.min(maxH, Math.max(Math.min(maxH, 1.25), 0.25 * hRngContKm))
                : Math.min(maxHDisp, Math.max(Math.min(maxH, 1.25), 0.25 * hRngContKm)))
              : maxH;
            const covOk = h.uncertainty.horizontal_sigma_km * sigmaScale <= contHorizCap &&
              (isHorizCont || h.uncertainty.vertical_sigma_km * sigmaScale <= maxV);
            if (!covOk || !witness.points.every(value => {
              const altitude = geographicPoint3d(receiver, value).altitude;
              return altitude >= envelope.minimum_altitude_m && altitude <= envelope.maximum_altitude_m &&
                norm(value) <= envelope.maximum_receiver_range_km;
            })) continue;
            const effPoint = witness.points[witness.points.length - 1];
            const effVel = Array.isArray(witness.velocity) ? [...witness.velocity] : sub(effPoint, track.point).map(v => v / dt);
            if (isHorizCont) effVel[2] = 0;
            if ((isHorizCont ? Math.hypot(effVel[0], effVel[1]) : norm(effVel)) > this.maxSpeedKmS * 1.05) continue;
            matching.push({track, hypothesis: h, hKeys, isHorizCont, point: effPoint, velocity: effVel, dt, history, witness, shared, dist: isHorizCont ? Math.hypot(dPred[0], dPred[1]) : norm(dPred)});
          }
          // Filter out strict subsets of a higher-support match so a 3-site subset cannot block its own 4+-site superset,
          // while still refusing if >= 2 non-subset ambiguous candidates fit inside the gate.
          const nonSubset = matching.filter(m => !matching.some(other =>
            other !== m && other.hypothesis.support > m.hypothesis.support &&
            m.hKeys.every(k => other.hKeys.includes(k))
          ));
          if (nonSubset.length === 1) contProposals.push(nonSubset[0]);
        }
        contProposals.sort((a, b) => (b.hypothesis.support - a.hypothesis.support) || a.dist - b.dist || b.shared - a.shared);
        for (const pair of contProposals) {
          if (usedTracks.has(pair.track.id) || usedHypotheses.has(pair.hypothesis.index)) continue;
          if (pair.hKeys.some(k => claimedContribs.has(k))) continue;
          const evClass = classifyEvidence(pair.track, pair.hypothesis);
          if (evClass === 'duplicate') continue;
          usedTracks.add(pair.track.id);
          usedHypotheses.add(pair.hypothesis.index);
          for (const k of pair.hKeys) claimedContribs.add(k);
          pair.track.prevVelocity = pair.track.velocityKnown ? [...pair.track.velocity] : null;
          pair.track.prevVelocityIntervalSeconds = pair.track.velocityIntervalSeconds;
          pair.track.velocity = pair.velocity; pair.track.velocityKnown = true;
          pair.track.velocityIntervalSeconds = pair.dt;
          pair.track.point = pair.point;
          pair.track.timestamp = timestamp; pair.track.misses = 0;
          const contActSup = pair.hypothesis.active_support ?? pair.hypothesis.support ?? 0;
          if (pair.hypothesis.support >= 4 && contActSup >= 4) {
            pair.track.consecutiveFadeFrames = 0;
            if (pair.hypothesis.support > (pair.track.maxConfirmedSupport || 0)) pair.track.maxConfirmedSupport = pair.hypothesis.support;
            pair.track.overdeterminedContribs = new Set(pair.hKeys);
          } else {
            pair.track.consecutiveFadeFrames = (pair.track.consecutiveFadeFrames || 0) + 1;
          }
          if (evClass === 'independent') {
            pair.track.independentTimestamp = timestamp;
            pair.track.slidingOnlyCount = 0;
            pair.track.missesSinceIndependent = 0;
            pair.track.hits.push(true);
            pair.track.hits = pair.track.hits.slice(-this.n);
            recordSequences(pair.track, pair.hypothesis, {credit: true});
          } else {
            pair.track.slidingOnlyCount = (pair.track.slidingOnlyCount || 0) + 1;
            recordSequences(pair.track, pair.hypothesis, {credit: false});
          }
          if (pair.isHorizCont) {
            pair.hypothesis = {
              ...pair.hypothesis,
              resolved: false,
              horizontal_qualified: true,
              localization_mode: 'horizontal-only',
              altitude_resolved: false,
            };
          }
          pair.track.hypothesis = pair.hypothesis;
          pair.track.motionHistory = pair.history.map((item, idx) => ({...item,
            point: pair.witness ? pair.witness.points[idx] : (item.point ?? item.center)}));
          if (pair.track.motionHistory.length > 8) {
            pair.track.motionHistory = pair.track.motionHistory.slice(-8);
            pair.track.motionHistory[0].fixed = true; pair.track.motionHistory[1].fixed = true;
          }
          pair.track.motionAssociation = {
            method: pair.hypothesis.support === 3 ? 'confirmed-3site-fade-continuation' : 'confirmed-multisite-fade-continuation',
            ellipsoid_sigma: 3, calibrated: false,
            history_observations: pair.track.motionHistory.length,
            maximum_speed_m_s: this.maxSpeedKmS * 1000,
            maximum_secant_acceleration_m_s2: this.maxAccelerationKmS2 * 1000,
            witness_iterations: pair.witness?.iterations ?? 0,
            current_mahalanobis_distance: pair.witness?.currentMahalanobisDistance ?? 0,
          };
          this.horizontalClutterQuarantine.updateTrackMeasurement(pair.track, pair.point, pair.hypothesis, timestamp);
        }
      }
    }
    for (const hypothesis of motionRejectedHypotheses) if (!usedHypotheses.has(hypothesis.index)) {
      hypothesis.motion_rejected = true;
      hypothesis.diagnostic_reasons.push('no-certified-bounded-motion-continuation');
    }
    for (const track of this.tracks.values()) if (!usedTracks.has(track.id)) {
      track.misses += 1;
      track.missesSinceIndependent = (track.missesSinceIndependent || 0) + 1;
      if ((track.maxSupportSpan || 1) <= 1 || track.missesSinceIndependent >= 2) {
        track.hits.push(false); track.hits = track.hits.slice(-this.n);
        track.missesSinceIndependent = 0;
      }
    }
    for (const hypothesis of promotable) if (!hypothesis.motion_rejected && !usedHypotheses.has(hypothesis.index)) {
      const birthExplicit = (hypothesis.contributors || []).map(c => ({key: `${c.illuminator}:${c.track_id}`, seqs: extractSupportSeqs(c)})).filter(x => x.seqs);
      if (birthExplicit.some(x => x.seqs.invalid === true)) continue;
      if (birthExplicit.length && birthExplicit.every(x =>
        x.seqs.every(sq => ledgerHasEntry(this.observedSupportSeqs, x.key, sq))
      )) continue;
      usedHypotheses.add(hypothesis.index);
      const id = `F${String(this.nextId++).padStart(4, '0')}`;
      const brMeta = branchMetaByIndex.get(hypothesis.index);
      const hitsWindow = brMeta?.hits_window?.length ? brMeta.hits_window.slice(-this.n) : [true];
      const brHistLast = brMeta?.motion_history?.length ? brMeta.motion_history[brMeta.motion_history.length - 1] : null;
      const initPoint = (brHistLast?.point && brHistLast.point.every(finite))
        ? [...brHistLast.point]
        : [hypothesis.local_east_km, hypothesis.local_north_km, hypothesis.local_up_km];
      const birthActSup = hypothesis.active_support ?? hypothesis.support ?? 0;
      const newTrack = {id, point: initPoint,
        velocity: brMeta?.velocity ? [...brMeta.velocity] : [0, 0, 0],
        velocityKnown: Boolean(brMeta?.velocity_known),
        velocityIntervalSeconds: brMeta?.velocity_interval_seconds ?? null,
        timestamp, hits: hitsWindow, misses: 0,
        confirmed: Boolean(brMeta && hitsWindow.filter(Boolean).length >= this.m),
        lastMeasurementQualified: true, hypothesis,
        consecutiveFadeFrames: 0,
        maxConfirmedSupport: (hypothesis.support >= 4 && birthActSup >= 4) ? hypothesis.support : 0,
        overdeterminedContribs: (hypothesis.support >= 4 && birthActSup >= 4) ? new Set((hypothesis.contributors || []).map(c => `${c.illuminator}:${c.track_id}`)) : null,
        motionHistory: brMeta?.motion_history?.length ? brMeta.motion_history.map(m => ({...m})) : [observation(hypothesis)],
        motionAssociation: brMeta?.motion_association ?? null,
        branchResolution: brMeta ? {method: brMeta.method, independent_hits: brMeta.independent_hits, doppler_verified_steps: brMeta.doppler_verified_steps, mean_doppler_discrepancy_sigma: brMeta.mean_doppler_discrepancy_sigma, overdetermined_tight: brMeta.overdetermined_tight} : null,
        lineageEpoch: result.capture_epoch,
        observedSequences: brMeta?.observed_sequences ? new Map([...brMeta.observed_sequences].map(([k, v]) => [k, {set: new Set(v.set), floor: v.floor, opaque: new Set(v.opaque)}])) : new Map(),
        creditedSequences: brMeta?.credited_sequences ? new Map([...brMeta.credited_sequences].map(([k, v]) => [k, {set: new Set(v.set), floor: v.floor, opaque: new Set(v.opaque)}])) : new Map(), slidingOnlyCount: 0};
      if (brMeta?.observed_global_sequences) {
        for (const [fullKey, rec] of brMeta.observed_global_sequences) {
          let dst = this.observedSupportSeqs.get(fullKey);
          if (!dst) {
            dst = {set: new Set(), floor: null, opaque: new Set()};
            this.observedSupportSeqs.set(fullKey, dst);
            while (this.observedSupportSeqs.size > 1024) this.observedSupportSeqs.delete(this.observedSupportSeqs.keys().next().value);
          }
          if (rec.floor !== null && (dst.floor === null || rec.floor > dst.floor)) dst.floor = rec.floor;
          for (const sq of rec.set) if (dst.floor === null || sq > dst.floor) dst.set.add(sq);
          while (dst.set.size > 256) {
            let minVal = null;
            for (const val of dst.set) if (minVal === null || val < minVal) minVal = val;
            dst.set.delete(minVal);
            if (dst.floor === null || minVal > dst.floor) dst.floor = minVal;
          }
          for (const op of rec.opaque) dst.opaque.add(op);
          while (dst.opaque.size > 256) dst.opaque.delete(dst.opaque.values().next().value);
        }
      }
      recordSequences(newTrack, hypothesis, {credit: true});
      this.horizontalClutterQuarantine.initTrackState(newTrack, initPoint, timestamp, brMeta);
      this.tracks.set(id, newTrack);
    }
    for (const [id, track] of this.tracks) if (track.misses > this.deleteAfter) {
      this.horizontalClutterQuarantine.recordRetiredTrack(track, timestamp);
      this.tracks.delete(id);
    }
    const receiver = this.config?.location?.rx;
    let clutterSuppressedCount = 0;
    const tracks = [...this.tracks.values()].map(track => {
      const isHoriz = track.hypothesis.horizontal_qualified === true && !track.hypothesis.resolved;
      const elapsed = (timestamp - track.timestamp) / 1000;
      const effVel = isHoriz ? [track.velocity[0], track.velocity[1], 0] : track.velocity;
      const point = track.point.map((value, index) => value + effVel[index] * elapsed);
      const position = geographicPoint3d(receiver, point);
      const effSpeedKmS = isHoriz ? Math.hypot(effVel[0], effVel[1]) : norm(effVel);
      const motionEnvelope = (this.maxSpeedKmS + effSpeedKmS) * elapsed;
      const witnessScale = (1 + (track.motionAssociation?.current_mahalanobis_distance || 0)) ** 2;
      const covariance = track.hypothesis.uncertainty.covariance_enu_km2.map((row, rowIndex) => row.map((value, columnIndex) =>
        value * witnessScale + (rowIndex === columnIndex ? motionEnvelope ** 2 : 0)));
      const normal = basis(position)[2], altitudeGradient = basis(receiver).map(axis => dot(axis, normal));
      const uncertainty = {...track.hypothesis.uncertainty,
        kind: track.misses ? 'propagated' : 'estimated', covariance_enu_km2: covariance,
        horizontal_sigma_km: Math.sqrt(covariance[0][0] + covariance[1][1]), vertical_sigma_km: Math.sqrt(covariance[2][2]),
        altitude_sigma_m: 1000 * Math.sqrt(dot(altitudeGradient, covariance.map(row => dot(row, altitudeGradient)))),
        measurement_covariance_enu_km2: track.hypothesis.uncertainty.covariance_enu_km2,
        witness_recentring_covariance_scale: witnessScale,
        propagation_seconds: elapsed, propagation_model: 'constant-velocity-with-maximum-speed-position-envelope',
        additional_position_envelope_km: motionEnvelope};
      const pubRangeKm = Math.hypot(point[0], point[1]);
      const pubHorizCeiling = isHoriz
        ? Math.min(Math.max(maxHorizSigKm, maxHorizDisplaySigKm), Math.max(Math.min(maxHorizSigKm, 1.25), 0.25 * pubRangeKm))
        : maxHorizSigKm;
      if (!track.misses) {
        track.lastMeasurementQualified = finite(uncertainty.horizontal_sigma_km) &&
          uncertainty.horizontal_sigma_km <= pubHorizCeiling;
        this.horizontalClutterQuarantine.observePublicationQualification(track, track.lastMeasurementQualified);
      }
      // H3: Never resurrect an unqualified measurement as a qualified COASTING track when the next frame misses!
      const exceedsHorizCeiling = track.lastMeasurementQualified === false ||
        (!track.misses && (!finite(uncertainty.horizontal_sigma_km) || uncertainty.horizontal_sigma_km > pubHorizCeiling));
      let clutterCheck;
      if (!track.misses) {
        clutterCheck = (track.confirmed && !exceedsHorizCeiling && isHoriz)
          ? this.horizontalClutterQuarantine.shouldQuarantine(track, track.point, effSpeedKmS, timestamp)
          : {quarantined: false, episodes: 0};
        track.lastMeasurementQuarantined = clutterCheck.quarantined;
        track.lastMeasurementQuarantineEpisodes = clutterCheck.episodes;
      } else {
        // Mirror H3: never let coasting dead-reckoning un-quarantine a suppressed clutter track without a new measurement.
        const latched = track.lastMeasurementQuarantined === true && isHoriz;
        clutterCheck = {quarantined: latched, episodes: latched ? (track.lastMeasurementQuarantineEpisodes || 0) : 0};
      }
      if (clutterCheck.quarantined) clutterSuppressedCount += 1;
      const qualified = track.confirmed && !exceedsHorizCeiling && !clutterCheck.quarantined;
      const state = qualified ?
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
        bounded_coast: qualified && track.misses > 0 && elapsed <= 5,
        qualification: {qualified, mode: isHoriz ? 'horizontal-only' : '3d',
          ...(clutterCheck.quarantined ? {reason: 'horizontal-clutter-quarantine', hotspot_episodes: clutterCheck.episodes} : {})},
        ...(clutterCheck.quarantined ? {clutter_quarantined: true} : {}),
        velocity_east_km_s: effVel[0], velocity_north_km_s: effVel[1], velocity_up_km_s: isHoriz ? null : effVel[2],
        speed_m_s: effSpeedKmS * 1000,
        motion_association: track.motionAssociation ?? null,
        ...(track.branchResolution ? {branch_resolution: track.branchResolution} : {}),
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
    if (typeof result._buildEnvelopes === 'function') {
      const primaryClaimedKeys = new Set();
      for (const t of tracks) {
        if (t.state === 'FUSED_ACTIVE' || t.state === 'FUSED_HORIZONTAL_ACTIVE' ||
            (t.clutter_quarantined === true && !t.misses)) {
          for (const c of (t.contributors || [])) primaryClaimedKeys.add(`${c.illuminator}:${c.track_id}`);
        }
      }
      Object.assign(result, result._buildEnvelopes(primaryClaimedKeys));
      delete result._buildEnvelopes;
    }
    result.position_candidates = this.envelopePersistence.update(result.position_candidates || [], timestamp,
      (result.capture_epoch_verified === true ||
        result.evidence_lineage_verified === true && result.alignment_qualified === true) &&
        result.envelope_computation?.truncated === false);
    this.lastResult = {...result, operational_localization: tracks.some(item => item.state === 'FUSED_ACTIVE'),
      horizontal_localization: tracks.some(item => item.state === 'FUSED_HORIZONTAL_ACTIVE'),
      horizontal_clutter_quarantine: this.horizontalClutterQuarantine.summary(timestamp, clutterSuppressedCount),
      motion_association_computation: {covariance_feasibility_attempts: covarianceAttempts,
        attempt_limit: COVARIANCE_ATTEMPT_LIMIT, attempt_budget_exhausted: covarianceAttemptBudgetExhausted,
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
