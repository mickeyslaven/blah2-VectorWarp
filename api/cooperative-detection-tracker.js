'use strict';

const C_KM_S = 299792.458;
const finite = value => typeof value === 'number' && Number.isFinite(value);
const numeric = value => value !== null && value !== '' && value !== undefined && finite(Number(value));
const radians = value => value * Math.PI / 180;

const DEFAULTS = Object.freeze({cpiSeconds: .5, m: 4, n: 6, deleteAfter: 3,
  maximumSkewMs: 750, coLocationRadiusM: 100, maximumDetectionsPerSource: 32,
  maximumTracks: 256, maximumPublishedTracks: 64,
  maximumAccelerationHzS: 10, maximumCoastSeconds: 10});

function validLocation(value) {
  return [value?.latitude, value?.longitude, value?.altitude].every(numeric) &&
    Math.abs(Number(value.latitude)) <= 90 && Math.abs(Number(value.longitude)) <= 180;
}

function distanceM(left, right) {
  if (!validLocation(left) || !validLocation(right)) return Infinity;
  const latitude = radians((Number(left.latitude) + Number(right.latitude)) / 2);
  const north = radians(Number(right.latitude) - Number(left.latitude)) * 6371008.8;
  const longitudeDelta = ((Number(right.longitude) - Number(left.longitude) + 540) % 360) - 180;
  const east = radians(longitudeDelta) *
    6371008.8 * Math.cos(latitude);
  return Math.hypot(north, east, Number(right.altitude) - Number(left.altitude));
}

function compatibleGeometry(left, right, radiusM) {
  const leftRx = left?.receiver, rightRx = right?.receiver;
  const leftTx = left?.transmitter, rightTx = right?.transmitter;
  if (![leftRx, rightRx, leftTx, rightTx].every(validLocation)) return false;
  const explicitRx = String(leftRx.site_id ?? left.receiver_site_id ?? '').trim();
  const otherRx = String(rightRx.site_id ?? right.receiver_site_id ?? '').trim();
  const explicitTx = String(leftTx.site_id ?? left.transmitter_site_id ?? '').trim();
  const otherTx = String(rightTx.site_id ?? right.transmitter_site_id ?? '').trim();
  if (explicitRx && otherRx && explicitRx !== otherRx || explicitTx && otherTx && explicitTx !== otherTx)
    return false;
  // Physical coordinates must ALWAYS agree within co-location radius even when explicit IDs match (F46).
  return distanceM(leftRx, rightRx) <= radiusM && distanceM(leftTx, rightTx) <= radiusM;
}

function stableGeometryId(group, radiusM) {
  const rxLat = group.sources.reduce((s, x) => s + Number(x.receiver.latitude), 0) / group.sources.length;
  const rxLon = group.sources.reduce((s, x) => s + Number(x.receiver.longitude), 0) / group.sources.length;
  const txLat = group.sources.reduce((s, x) => s + Number(x.transmitter.latitude), 0) / group.sources.length;
  const txLon = group.sources.reduce((s, x) => s + Number(x.transmitter.longitude), 0) / group.sources.length;
  const rxId = group.sources.map(x => String(x.receiver?.site_id ?? x.receiver_site_id ?? '').trim()).find(Boolean) || '';
  const txId = group.sources.map(x => String(x.transmitter?.site_id ?? x.transmitter_site_id ?? '').trim()).find(Boolean) || '';
  const degStep = Math.max(1e-4, (radiusM / 111000) * 2);
  const q = v => Math.round(v / degStep);
  return `geom:${rxId || `${q(rxLat)},${q(rxLon)}`}:${txId || `${q(txLat)},${q(txLon)}`}`;
}

function geometryCatalog(sources, radiusM = DEFAULTS.coLocationRadiusM) {
  const groups = [];
  const ordered = sources.filter(item => validLocation(item?.receiver) &&
    validLocation(item?.transmitter)).sort((a, b) => String(a.key || '').localeCompare(String(b.key || '')));
  for (const source of ordered) {
    let group = groups.find(item => item.sources.every(member =>
      compatibleGeometry(member, source, radiusM)));
    if (!group) {
      group = {representative: source, sources: []};
      groups.push(group);
    }
    group.sources.push(source);
  }
  const output = new Map();
  const usedIds = new Map();
  for (const group of groups) {
    const base = stableGeometryId(group, radiusM);
    const seq = (usedIds.get(base) || 0) + 1;
    usedIds.set(base, seq);
    const id = seq === 1 ? base : `${base}#${seq}`;
    for (const source of group.sources) output.set(source.key, id);
  }
  return output;
}

function normalizeFrame(source, frame, options = DEFAULTS) {
  const delay = frame?.delay, doppler = frame?.doppler, snr = frame?.snr;
  const timestamp = Number(frame?.timestamp), carrierHz = Number(source?.frequency_hz);
  const sampleRateHz = Number(source?.sample_rate_hz);
  if (!source?.node || !source?.key || !numeric(timestamp) || timestamp < 0 ||
      !finite(carrierHz) || carrierHz <= 0 || !finite(sampleRateHz) || sampleRateHz <= 0 ||
      ![delay, doppler, snr].every(Array.isArray) || delay.length !== doppler.length ||
      delay.length !== snr.length) return null;
  const rows = [];
  for (let index = 0; index < delay.length; index += 1) {
    if (![delay[index], doppler[index], snr[index]].every(numeric) || Number(delay[index]) <= 0)
      continue;
    rows.push({source: source.key, node: source.node, channel: source.channel,
      detectionIndex: index, timestamp, excessKm: Number(delay[index]),
      dopplerHz: Number(doppler[index]), snrDb: Number(snr[index]),
      carrierHz, sampleRateHz,
      rangeRateKmS: -Number(doppler[index]) * C_KM_S / carrierHz,
      delayResolutionKm: Math.max(C_KM_S / sampleRateHz, .01),
      rangeRateResolutionKmS: C_KM_S / carrierHz /
        Math.max(.05, Number(options.cpiSeconds) || DEFAULTS.cpiSeconds),
      provenance: {node: source.node, channel: source.channel,
        detection_index: index, timestamp, excess_path_km: Number(delay[index]),
        doppler_hz: Number(doppler[index]), snr_db: Number(snr[index]),
        bistatic_range_rate_km_s: -Number(doppler[index]) * C_KM_S / carrierHz,
        event_time: frame.eventTime ? {
          source: frame.eventTime.source ?? null, exact: frame.eventTime.exact === true,
          uncertainty_bounded: frame.eventTime.uncertaintyBounded === true,
          uncertainty_ns: frame.eventTime.uncertaintyNs ?? null,
          epoch: frame.eventTime.epoch ?? null,
          first_sample: frame.eventTime.firstSample ?? null,
          end_sample: frame.eventTime.endSample ?? null} : null}});
  }
  return {source, timestamp, rows: rows.sort((a, b) => b.snrDb - a.snrDb)
    .slice(0, options.maximumDetectionsPerSource)};
}

function median(values) {
  const sorted = [...values].sort((a, b) => a - b);
  if (!sorted.length) return null;
  const middle = Math.floor(sorted.length / 2);
  return sorted.length % 2 ? sorted[middle] : (sorted[middle - 1] + sorted[middle]) / 2;
}

class CooperativeDetectionTracker {
  constructor(options = {}) {
    this.options = {...DEFAULTS, ...options};
    this.options.m = Math.max(2, Math.floor(Number(this.options.m) || DEFAULTS.m));
    this.options.n = Math.max(this.options.m, Math.floor(Number(this.options.n) || DEFAULTS.n));
    this.options.deleteAfter = Math.max(1, Math.floor(Number(this.options.deleteAfter) || DEFAULTS.deleteAfter));
    this.tracks = new Map(); this.nextId = 1; this.lastSourceTimestamp = new Map();
    this.lastGeometryTimestamp = new Map(); this.lastPublishedTimestamp = -Infinity;
    this.geometryGroups = []; this.nextGeomId = 1; this.geomUseSeq = 0;
    this.lastResult = null; this.lastUpdateAt = null;
  }

  resolvePersistentCatalog(sources) {
    // Persistent physical-geometry registry: every incoming member must satisfy
    // compatibleGeometry against ALL recorded members of the group so an unlabelled
    // midpoint cannot bridge incompatible sources or conflicting explicit site IDs
    // (Astra #19 / Subagent #4).
    const output = new Map();
    const ordered = sources.filter(item => validLocation(item?.receiver) &&
      validLocation(item?.transmitter)).sort((a, b) => String(a.key || '').localeCompare(String(b.key || '')));
    for (const source of ordered) {
      const rxSiteId = String(source.receiver?.site_id ?? source.receiver_site_id ?? '').trim() || null;
      const txSiteId = String(source.transmitter?.site_id ?? source.transmitter_site_id ?? '').trim() || null;
      const sig = JSON.stringify([
        Math.round(Number(source.receiver.latitude) * 1e6),
        Math.round(Number(source.receiver.longitude) * 1e6),
        Math.round(Number(source.receiver.altitude)),
        Math.round(Number(source.transmitter.latitude) * 1e6),
        Math.round(Number(source.transmitter.longitude) * 1e6),
        Math.round(Number(source.transmitter.altitude)),
        rxSiteId, txSiteId
      ]);
      // Retain explicit site identity constraints independently of member capacity, and refuse
      // to assign unrecorded distinct geometries into a full group (Astra R4-H11).
      let group = this.geometryGroups.find(g => {
        if (rxSiteId && g.rxSiteId && rxSiteId !== g.rxSiteId) return false;
        if (txSiteId && g.txSiteId && txSiteId !== g.txSiteId) return false;
        if (!g.memberSigs.has(sig) && g.members.length >= 32) return false;
        return g.members.every(member => compatibleGeometry(member, source, this.options.coLocationRadiusM));
      });
      if (!group) {
        group = {id: `geometry-${this.nextGeomId++}`, members: [], memberSigs: new Set(),
          rxSiteId: null, txSiteId: null, lastUsedAt: 0};
        this.geometryGroups.push(group);
      }
      group.lastUsedAt = ++this.geomUseSeq;
      if (rxSiteId && !group.rxSiteId) group.rxSiteId = rxSiteId;
      if (txSiteId && !group.txSiteId) group.txSiteId = txSiteId;
      if (!group.memberSigs.has(sig)) {
        group.memberSigs.add(sig);
        group.members.push({
          receiver: {...source.receiver}, transmitter: {...source.transmitter},
          receiver_site_id: source.receiver_site_id, transmitter_site_id: source.transmitter_site_id
        });
      }
      output.set(source.key, group.id);
    }
    const MAX_GEOM_GROUPS = 256;
    if (this.geometryGroups.length > MAX_GEOM_GROUPS) {
      const activeGeoms = new Set([...this.tracks.values()].map(t => t.geometry));
      this.geometryGroups.sort((a, b) =>
        Number(activeGeoms.has(b.id)) - Number(activeGeoms.has(a.id)) ||
        (b.lastUsedAt || 0) - (a.lastUsedAt || 0));
      const evicted = this.geometryGroups.splice(MAX_GEOM_GROUPS);
      for (const g of evicted) this.lastGeometryTimestamp.delete(g.id);
    }
    return output;
  }

  update(sources, frames, receivedAt = Date.now()) {
    const catalog = this.resolvePersistentCatalog(sources);
    const sourceByKey = new Map(sources.map(item => [item.key, item]));
    const normalized = [];
    for (const entry of frames) {
      const source = sourceByKey.get(entry?.source);
      const frame = normalizeFrame(source, entry?.frame, this.options);
      if (!frame || frame.timestamp <= (this.lastSourceTimestamp.get(source.key) ?? -Infinity)) continue;
      const geom = catalog.get(source.key);
      // Enforce monotonic event time per geometry (Astra #21).
      if (geom && frame.timestamp < (this.lastGeometryTimestamp.get(geom) ?? -Infinity)) continue;
      this.lastSourceTimestamp.set(source.key, frame.timestamp);
      while (this.lastSourceTimestamp.size > 256)
        this.lastSourceTimestamp.delete(this.lastSourceTimestamp.keys().next().value);
      normalized.push(frame);
    }
    if (!normalized.length) return this.snapshot(receivedAt);
    // Use per-geometry observation clocks so an unrelated geometry poll at a different
    // timestamp never skew-excludes detections or charges false misses (Astra H11).
    const geomTimestamps = new Map();
    for (const frame of normalized) {
      const geom = catalog.get(frame.source.key);
      if (!geom) continue;
      const prevGeom = geomTimestamps.get(geom) ?? -Infinity;
      if (frame.timestamp > prevGeom) geomTimestamps.set(geom, frame.timestamp);
    }
    for (const [geom, gTs] of geomTimestamps) {
      const prev = this.lastGeometryTimestamp.get(geom) ?? -Infinity;
      if (gTs > prev) this.lastGeometryTimestamp.set(geom, gTs);
    }
    if (this.lastGeometryTimestamp.size > 256) {
      const liveGeomIds = new Set(this.geometryGroups.map(g => g.id));
      for (const id of this.lastGeometryTimestamp.keys()) {
        if (this.lastGeometryTimestamp.size <= 256) break;
        if (!liveGeomIds.has(id)) this.lastGeometryTimestamp.delete(id);
      }
      while (this.lastGeometryTimestamp.size > 256)
        this.lastGeometryTimestamp.delete(this.lastGeometryTimestamp.keys().next().value);
    }
    const timestamp = Math.max(...normalized.map(item => item.timestamp));
    const publishedTimestamp = Math.max(timestamp, this.lastPublishedTimestamp);
    this.lastPublishedTimestamp = publishedTimestamp;

    const observations = [];
    const updatedGeometries = new Set();
    for (const frame of normalized) {
      const geometry = catalog.get(frame.source.key);
      if (!geometry) continue;
      const geomTs = geomTimestamps.get(geometry);
      if (geomTs - frame.timestamp > this.options.maximumSkewMs) continue;
      updatedGeometries.add(geometry);
      const dtCluster = (geomTs - frame.timestamp) / 1000;
      for (const rawRow of frame.rows) {
        // Propagate bistatic excess path to the common cohort timestamp before clustering (F48).
        const accelKmS2 = C_KM_S / rawRow.carrierHz * this.options.maximumAccelerationHzS;
        const propExcessKm = rawRow.excessKm + rawRow.rangeRateKmS * dtCluster;
        const propDelayGateExtra = Math.abs(rawRow.rangeRateResolutionKmS * dtCluster) +
          .5 * accelKmS2 * dtCluster * dtCluster;
        const propRateGateExtra = accelKmS2 * Math.abs(dtCluster);
        const row = {...rawRow, excessKm: propExcessKm,
          delayResolutionKm: rawRow.delayResolutionKm + propDelayGateExtra,
          rangeRateResolutionKmS: rawRow.rangeRateResolutionKmS + propRateGateExtra};
        let cluster = observations.find(item => {
          if (item.geometry !== geometry) return false;
          const representative = item.representative;
          const delayGate = Math.max(representative.delayResolutionKm, row.delayResolutionKm);
          const rateGate = Math.max(representative.rangeRateResolutionKmS, row.rangeRateResolutionKmS);
          return Math.abs(representative.excessKm - row.excessKm) <= delayGate &&
            Math.abs(representative.rangeRateKmS - row.rangeRateKmS) <= rateGate;
        });
        if (cluster) cluster.contributors.push(row);
        else observations.push({geometry, timestamp: geomTs, representative: row, contributors: [row]});
      }
    }
    for (const observation of observations) {
      observation.excessKm = median(observation.contributors.map(item => item.excessKm));
      observation.rangeRateKmS = median(observation.contributors.map(item => item.rangeRateKmS));
      observation.nodes = [...new Set(observation.contributors.map(item => item.node))].sort();
      observation.delayResolutionKm = Math.max(...observation.contributors.map(item => item.delayResolutionKm));
      observation.rangeRateResolutionKmS = Math.max(...observation.contributors.map(item => item.rangeRateResolutionKmS));
    }
    const cpiMs = Math.max(50, (Number(this.options.cpiSeconds) || DEFAULTS.cpiSeconds) * 1000);
    const pairs = [];
    for (const track of this.tracks.values()) for (let index = 0; index < observations.length; index += 1) {
      const observation = observations[index];
      if (track.geometry !== observation.geometry) continue;
      const obsTs = observation.timestamp ?? timestamp;
      const dt = (obsTs - track.timestamp) / 1000;
      if (dt < 0 || dt > this.options.maximumCoastSeconds) continue;
      const predicted = track.excessKm + track.rangeRateKmS * dt;
      const acceleration = C_KM_S / Math.min(...observation.contributors.map(item => item.carrierHz)) *
        this.options.maximumAccelerationHzS;
      const delayGate = Math.max(track.delayResolutionKm, observation.delayResolutionKm) +
        .5 * acceleration * dt * dt;
      const rateGate = Math.max(track.rangeRateResolutionKmS, observation.rangeRateResolutionKmS) +
        acceleration * dt;
      const delayResidual = Math.abs(observation.excessKm - predicted);
      const rateResidual = Math.abs(observation.rangeRateKmS - track.rangeRateKmS);
      if (delayResidual <= delayGate && rateResidual <= rateGate)
        pairs.push({track, index, observation,
          score: delayResidual / delayGate + rateResidual / rateGate});
    }
    pairs.sort((a, b) => a.score - b.score || a.track.id.localeCompare(b.track.id));
    const usedTracks = new Set(), usedObservations = new Set();
    const sameCpiWindowMs = cpiMs * 0.9;
    const nodeAliveAt = (seen, obsClockMs, rcptClockMs) => {
      const obsTs = typeof seen === 'number' ? seen : seen.obsTs;
      const rcptTs = typeof seen === 'number' ? null : seen.receivedAt;
      if ((obsClockMs - obsTs) / 1000 > this.options.maximumCoastSeconds) return false;
      if (rcptTs !== null && Number.isFinite(rcptClockMs) &&
          (rcptClockMs - rcptTs) / 1000 > this.options.maximumCoastSeconds) return false;
      return true;
    };
    const recentDistinctNodes = (track, obsClockMs, rcptClockMs = receivedAt) => {
      if (!track.nodeLastSeen) return 0;
      let count = 0;
      for (const seen of track.nodeLastSeen.values())
        if (nodeAliveAt(seen, obsClockMs, rcptClockMs)) count += 1;
      return count;
    };
    const apply = (track, observation) => {
      const obsTs = observation.timestamp ?? timestamp;
      const sameCpiHit = track.hits.length > 0 && track.lastHitTimestamp !== undefined &&
        (obsTs - track.lastHitTimestamp) < sameCpiWindowMs;
      const replacingProvisionalMiss = !sameCpiHit && track.hits.length > 0 &&
        track.hits.at(-1) === false && track.lastMissTimestamp !== undefined &&
        (obsTs - track.lastMissTimestamp) < sameCpiWindowMs;
      track.excessKm = observation.excessKm; track.rangeRateKmS = observation.rangeRateKmS;
      track.delayResolutionKm = observation.delayResolutionKm;
      track.rangeRateResolutionKmS = observation.rangeRateResolutionKmS;
      track.timestamp = obsTs; track.lastReceivedAt = receivedAt; track.misses = 0;
      if (!track.nodeLastSeen) track.nodeLastSeen = new Map();
      for (const n of observation.nodes) track.nodeLastSeen.set(n, {obsTs, receivedAt});
      // Prune expired and excess per-track nodeLastSeen entries (Astra R5 Medium / R6 HIGH-9).
      const geomClock = Math.max(obsTs, this.lastGeometryTimestamp.get(track.geometry) ?? obsTs);
      for (const [nKey, seen] of track.nodeLastSeen) {
        if (!nodeAliveAt(seen, geomClock, receivedAt)) track.nodeLastSeen.delete(nKey);
      }
      if (track.nodeLastSeen.size > 64) {
        const sortedNodes = [...track.nodeLastSeen.entries()]
          .sort((a, b) => (b[1].obsTs - a[1].obsTs) || (b[1].receivedAt - a[1].receivedAt))
          .slice(0, 64);
        track.nodeLastSeen = new Map(sortedNodes);
      }
      if (sameCpiHit) {
        // One CPI vote per geometry per CPI across staggered 3+ node polls (F47 / Subagent #14).
        const lastIdx = track.nodeHistory.length - 1;
        track.nodeHistory[lastIdx] = [...new Set([...(track.nodeHistory[lastIdx] || []), ...observation.nodes])].sort();
        const existingProv = new Map((track.contributors || []).map(p => [`${p.node}:${p.channel}`, p]));
        for (const c of observation.contributors) existingProv.set(`${c.provenance.node}:${c.provenance.channel}`, c.provenance);
        track.contributors = [...existingProv.values()];
      } else if (replacingProvisionalMiss) {
        // Late hit in same CPI replaces earlier provisional miss (Astra #31).
        const lastIdx = track.hits.length - 1;
        track.hits[lastIdx] = true;
        track.nodeHistory[lastIdx] = [...observation.nodes];
        track.lastHitTimestamp = obsTs;
        track.lastCpiTimestamp = obsTs;
        track.contributors = observation.contributors.map(item => item.provenance);
      } else {
        track.lastHitTimestamp = obsTs;
        track.lastCpiTimestamp = obsTs;
        track.hits.push(true);
        track.nodeHistory.push(observation.nodes);
        track.hits = track.hits.slice(-this.options.n);
        track.nodeHistory = track.nodeHistory.slice(-this.options.n);
        track.contributors = observation.contributors.map(item => item.provenance);
      }
      // Require two unexpired independently observed nodes for BOTH initial confirmation
      // and continuing qualification (Astra #20).
      const evalObsClock = Math.max(obsTs, this.lastGeometryTimestamp.get(track.geometry) ?? obsTs);
      const recentNodes = recentDistinctNodes(track, evalObsClock, receivedAt);
      if (track.hits.filter(Boolean).length >= this.options.m && recentNodes >= 2) {
        track.confirmed = true;
        const liveNodes = [...(track.nodeLastSeen?.entries() || [])]
          .filter(([, seen]) => nodeAliveAt(seen, evalObsClock, receivedAt))
          .sort((a, b) => (b[1].obsTs - a[1].obsTs) || (b[1].receivedAt - a[1].receivedAt))
          .map(([node]) => node);
        const mergedQual = [...new Set([...liveNodes, ...(track.qualificationNodes || [])])].slice(0, 64);
        track.qualificationNodes = mergedQual.sort();
      } else if (recentNodes < 2) {
        track.confirmed = false;
      }
    };
    for (const pair of pairs) {
      if (usedTracks.has(pair.track.id) || usedObservations.has(pair.index)) continue;
      usedTracks.add(pair.track.id); usedObservations.add(pair.index); apply(pair.track, pair.observation);
    }
    for (const track of this.tracks.values()) if (!usedTracks.has(track.id)) {
      const lastCpi = track.lastCpiTimestamp ?? track.timestamp;
      // Charge misses ONLY when the track's own geometry had an observation opportunity (Astra #21).
      if (!updatedGeometries.has(track.geometry)) continue;
      const geomTs = geomTimestamps.get(track.geometry) ?? timestamp;
      if ((geomTs - lastCpi) < sameCpiWindowMs) continue;
      track.lastCpiTimestamp = geomTs;
      track.lastMissTimestamp = geomTs;
      track.hits.push(false); track.nodeHistory.push([]); track.hits = track.hits.slice(-this.options.n);
      track.nodeHistory = track.nodeHistory.slice(-this.options.n); track.misses += 1; track.contributors = [];
      if (recentDistinctNodes(track, geomTs) < 2) track.confirmed = false;
    }
    for (let index = 0; index < observations.length; index += 1) if (!usedObservations.has(index)) {
      if (this.tracks.size >= this.options.maximumTracks) break;
      const observation = observations[index], id = `C${String(this.nextId++).padStart(4, '0')}`;
      const obsTs = observation.timestamp ?? timestamp;
      const track = {id, geometry: observation.geometry, excessKm: observation.excessKm,
        rangeRateKmS: observation.rangeRateKmS, delayResolutionKm: observation.delayResolutionKm,
        rangeRateResolutionKmS: observation.rangeRateResolutionKmS, timestamp: obsTs, hits: [],
        nodeHistory: [], misses: 0, confirmed: false, qualificationNodes: [], contributors: []};
      apply(track, observation); this.tracks.set(id, track);
    }
    // Re-evaluate corroboration and coast expiry using per-geometry observation clock
    // AND receipt wall-clock elapsed time so delayed inputs cannot resurrect expired tracks
    // AND a stray future timestamp on one geometry cannot poison another (Astra R5-H10 / R6 HIGH-9).
    for (const [id, track] of this.tracks) {
      const geomClock = Math.max(track.timestamp, this.lastGeometryTimestamp.get(track.geometry) ?? track.timestamp);
      if (track.nodeLastSeen) {
        for (const [nKey, seen] of track.nodeLastSeen) {
          if (!nodeAliveAt(seen, geomClock, receivedAt)) track.nodeLastSeen.delete(nKey);
        }
      }
      if (recentDistinctNodes(track, geomClock, receivedAt) < 2) track.confirmed = false;
      const obsExpired = (geomClock - track.timestamp) / 1000 > this.options.maximumCoastSeconds;
      const rcptExpired = Number.isFinite(track.lastReceivedAt) &&
        (receivedAt - track.lastReceivedAt) / 1000 > this.options.maximumCoastSeconds;
      if (track.misses > this.options.deleteAfter || obsExpired || rcptExpired)
        this.tracks.delete(id);
    }
    this.lastUpdateAt = receivedAt;
    const allTracks = [...this.tracks.values()].map(track => {
      const nodes = [...new Set(track.nodeHistory.flat())].sort();
      const currentNodes = [...new Set(track.contributors.map(item => item.node))].sort();
      return {id: track.id, state: track.confirmed ?
        (track.misses ? 'COOPERATIVE_COASTING' : 'COOPERATIVE_ACTIVE') : 'COOPERATIVE_CANDIDATE',
      timestamp: publishedTimestamp, measurement_timestamp: track.timestamp, geometry_group: track.geometry,
      excess_path_km: track.excessKm, bistatic_range_rate_km_s: track.rangeRateKmS,
      supporting_cpis: track.hits.filter(Boolean).length, required_supporting_cpis: this.options.m,
      contributing_nodes: currentNodes, recent_supporting_nodes: nodes,
      qualification_nodes: track.qualificationNodes || [], required_nodes_for_qualification: 2,
      misses: track.misses,
      contributors: track.misses ? [] : track.contributors};
    });
    const rank = track => track.state === 'COOPERATIVE_ACTIVE' ? 4 :
      track.state === 'COOPERATIVE_COASTING' ? 3 : track.contributing_nodes.length >= 2 ? 2 : 1;
    allTracks.sort((a, b) => rank(b) - rank(a) ||
      b.supporting_cpis - a.supporting_cpis || b.measurement_timestamp - a.measurement_timestamp ||
      a.id.localeCompare(b.id));
    const tracks = allTracks.slice(0, this.options.maximumPublishedTracks);
    const operational = allTracks.some(track => track.state === 'COOPERATIVE_ACTIVE');
    this.lastResult = {schema: 'vectorwarp-cooperative-detection-tracks-v1', available: true,
      timestamp: publishedTimestamp, definition: 'Same-geometry detections from local VectorWarp nodes tracked in canonical excess-path and bistatic-range-rate coordinates.',
      operational_track_claim: operational, aircraft_claim: false,
      geometry_policy: {receiver_colocation_radius_m: this.options.coLocationRadiusM,
        transmitter_colocation_radius_m: this.options.coLocationRadiusM,
        separate_geometries_merged: false},
      evidence_policy: {one_hit_per_geometry_per_cpi: true, minimum_distinct_nodes: 2,
        source_probabilities_multiplied: false, provenance_preserved: true},
      source_count: sources.length, computation: {internal_tracks: allTracks.length,
        published_tracks: tracks.length, publication_truncated: allTracks.length > tracks.length}, tracks};
    return this.lastResult;
  }

  snapshot(now = Date.now()) {
    if (!this.lastResult) return {schema: 'vectorwarp-cooperative-detection-tracks-v1',
      available: false, reason: 'Waiting for node detection frames.', tracks: []};
    const elapsedMs = this.lastUpdateAt === null ? Infinity : Math.max(0, now - this.lastUpdateAt);
    const age = elapsedMs / 1000;
    if (age > this.options.maximumCoastSeconds) return {...this.lastResult, available: false,
      operational_track_claim: false,
      reason: 'Cooperative detection input is stale.', tracks: []};
    // Expire stale corroboration and tracks via per-geometry observation clock + receipt clock (Astra R4-H12 / R5-H10 / R6 HIGH-9).
    const recentNodesAt = (track, geomClockMs) => {
      if (!track.nodeLastSeen) return 0;
      let count = 0;
      for (const seen of track.nodeLastSeen.values()) {
        const obsTs = typeof seen === 'number' ? seen : seen.obsTs;
        const rcptTs = typeof seen === 'number' ? null : seen.receivedAt;
        if ((geomClockMs - obsTs) / 1000 > this.options.maximumCoastSeconds) continue;
        if (rcptTs !== null && (now - rcptTs) / 1000 > this.options.maximumCoastSeconds) continue;
        count += 1;
      }
      return count;
    };
    const allTracks = [];
    for (const track of this.tracks.values()) {
      const geomClock = Math.max(track.timestamp, this.lastGeometryTimestamp.get(track.geometry) ?? track.timestamp);
      const rcptExpired = Number.isFinite(track.lastReceivedAt) &&
        (now - track.lastReceivedAt) / 1000 > this.options.maximumCoastSeconds;
      if (track.misses > this.options.deleteAfter ||
          (geomClock - track.timestamp) / 1000 > this.options.maximumCoastSeconds ||
          rcptExpired) continue;
      const confirmedNow = track.confirmed && recentNodesAt(track, geomClock) >= 2;
      const nodes = [...new Set(track.nodeHistory.flat())].sort();
      const currentNodes = [...new Set(track.contributors.map(item => item.node))].sort();
      allTracks.push({
        id: track.id,
        state: confirmedNow ? (track.misses ? 'COOPERATIVE_COASTING' : 'COOPERATIVE_ACTIVE') : 'COOPERATIVE_CANDIDATE',
        timestamp: this.lastResult.timestamp,
        measurement_timestamp: track.timestamp,
        geometry_group: track.geometry,
        excess_path_km: track.excessKm,
        bistatic_range_rate_km_s: track.rangeRateKmS,
        supporting_cpis: track.hits.filter(Boolean).length,
        required_supporting_cpis: this.options.m,
        contributing_nodes: currentNodes,
        recent_supporting_nodes: nodes,
        qualification_nodes: track.qualificationNodes || [],
        required_nodes_for_qualification: 2,
        misses: track.misses,
        contributors: track.misses ? [] : track.contributors
      });
    }
    const rank = track => track.state === 'COOPERATIVE_ACTIVE' ? 4 :
      track.state === 'COOPERATIVE_COASTING' ? 3 : track.contributing_nodes.length >= 2 ? 2 : 1;
    allTracks.sort((a, b) => rank(b) - rank(a) ||
      b.supporting_cpis - a.supporting_cpis || b.measurement_timestamp - a.measurement_timestamp ||
      a.id.localeCompare(b.id));
    const tracks = allTracks.slice(0, this.options.maximumPublishedTracks);
    const operational = allTracks.some(track => track.state === 'COOPERATIVE_ACTIVE');
    return {...this.lastResult, operational_track_claim: operational,
      computation: {...(this.lastResult.computation || {}), internal_tracks: allTracks.length,
        published_tracks: tracks.length, publication_truncated: allTracks.length > tracks.length},
      tracks, age_seconds: age};
  }
}

module.exports = {C_KM_S, distanceM, compatibleGeometry, geometryCatalog, normalizeFrame,
  CooperativeDetectionTracker};
