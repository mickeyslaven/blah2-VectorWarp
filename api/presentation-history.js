'use strict';

// Invalid CPI configuration cannot provide a time coordinate for aligned
// presentation. Null means unavailable; zero remains a valid explicit lag.
function configuredPresentationDelay(config) {
  const cpi = config?.process?.data?.cpi;
  if (!Number.isFinite(cpi) || cpi <= 0) return null;
  const lag = Number.isInteger(config?.truth?.adsb?.association_lag_cpis) ?
    config.truth.adsb.association_lag_cpis : 0;
  const delay = Math.max(0, lag * cpi * 1000);
  return Number.isFinite(delay) ? delay : null;
}

function frameTimestamp(frame) {
  let value = frame;
  if (typeof frame === 'string') {
    try { value = JSON.parse(frame); } catch (_) { return null; }
  }
  const raw = value?.frameTimestamp ?? value?.timestamp;
  const timestamp = Array.isArray(raw) ? raw.at(-1) : raw;
  const number = timestamp instanceof Date ? timestamp.getTime() : Number(timestamp);
  return Number.isFinite(number) ? number : null;
}

class PresentationHistory {
  constructor({maxAgeMs = 15000, maxBytes = 48 * 1024 * 1024} = {}) {
    this.maxAgeMs = maxAgeMs;
    this.maxBytes = maxBytes;
    this.entries = [];
    this.bytes = 0;
  }
  add(frame, arrivedAt = Date.now(), input = frame, parsed = frame) {
    const timestamp = frameTimestamp(parsed);
    if (timestamp === null) return;
    const size = value => Buffer.byteLength(typeof value === 'string' ? value : JSON.stringify(value));
    const bytes = size(frame) + (input === frame ? 0 : size(input));
    const entry = {timestamp, arrivedAt, frame, input, bytes};
    this.entries.push(entry);
    this.bytes += bytes;
    const oldestArrival = arrivedAt - this.maxAgeMs;
    while (this.entries.length > 1 &&
      (this.entries[0].arrivedAt < oldestArrival || this.bytes > this.maxBytes)) {
      this.bytes -= this.entries.shift().bytes;
    }
    return entry;
  }
  entryAt(timestamp) {
    let match = null;
    for (const entry of this.entries) {
      if (entry.timestamp <= timestamp && (!match || entry.timestamp > match.timestamp)) match = entry;
    }
    return match;
  }
  at(timestamp) { return this.entryAt(timestamp)?.frame ?? null; }
  timestampAt(timestamp) { return this.entryAt(timestamp)?.timestamp ?? null; }
  exact(timestamp) {
    for (let index = this.entries.length - 1; index >= 0; index -= 1) {
      if (this.entries[index].timestamp === timestamp) return this.entries[index].frame;
    }
    return null;
  }
  diagnostics(expectedIntervalMs = null) {
    const timestamps = this.entries.map(entry => entry.timestamp);
    const intervals = timestamps.slice(1).map((value, index) => value - timestamps[index])
      .filter(value => Number.isFinite(value) && value > 0);
    const sorted = [...intervals].sort((left, right) => left - right);
    const percentile = fraction => sorted.length ?
      sorted[Math.min(sorted.length - 1, Math.floor((sorted.length - 1) * fraction))] : null;
    const toleranceMs = Number.isFinite(expectedIntervalMs) ? 100 : null;
    return {
      samples: timestamps.length,
      latest_timestamp: timestamps.at(-1) ?? null,
      interval_median_ms: percentile(.5),
      interval_p95_ms: percentile(.95),
      interval_max_ms: sorted.at(-1) ?? null,
      expected_interval_ms: Number.isFinite(expectedIntervalMs) ? expectedIntervalMs : null,
      within_100ms_fraction: toleranceMs === null || !intervals.length ? null :
        intervals.filter(value => Math.abs(value - expectedIntervalMs) <= toleranceMs).length /
          intervals.length
    };
  }
  clear() { this.entries = []; this.bytes = 0; }
}

class IlluminatorFrameHistory {
  constructor({maxFramesPerIlluminator = 8, maxBytes = 32 * 1024 * 1024} = {}) {
    if (!Number.isInteger(maxFramesPerIlluminator) || maxFramesPerIlluminator < 1 ||
        !Number.isInteger(maxBytes) || maxBytes < 1)
      throw new Error('Invalid illuminator history limits');
    this.maxFrames = maxFramesPerIlluminator; this.maxBytes = maxBytes;
    this.frames = new Map(); this.bytes = 0; this.sequence = 0;
    this.epochOrder = new Map(); this.epochCounter = 0; this.highWaterCohort = null;
  }
  add(frame, bytes = Buffer.byteLength(JSON.stringify(frame))) {
    const previous = this.latest(frame.id);
    if (frame?.map?.data_omitted === true) {
      frame.presentation_frame = previous?.presentation_frame || null;
    } else if (typeof frame?.map_json === 'string') {
      frame.presentation_frame = {timestamp: frame.map?.timestamp ?? frame.timestamp,
        first_input_sample: frame.first_input_sample, end_input_sample: frame.end_input_sample,
        map_json: frame.map_json, detections: frame.detections, tracks: frame.tracks};
    }
    // Charge retained display bytes after their original frame is evicted.
    const retainedMap = frame.presentation_frame?.map_json;
    const retainedBytes = retainedMap && retainedMap !== frame.map_json ? Buffer.byteLength(retainedMap) : 0;
    const accountedBytes = bytes + retainedBytes;
    // Register capture epoch order at accepted ingestion time (Astra #22 / Subagent #5).
    this.extractPosition(frame, true);
    const lane = this.frames.get(frame.id) || [];
    const duplicate = lane.findIndex(item => item.frame.timestamp === frame.timestamp &&
      item.frame.first_input_sample === frame.first_input_sample &&
      item.frame.end_input_sample === frame.end_input_sample);
    if (duplicate >= 0) { this.bytes -= lane[duplicate].bytes; lane.splice(duplicate, 1); }
    lane.push({frame, bytes: accountedBytes, sequence: ++this.sequence});
    this.bytes += accountedBytes;
    while (lane.length > this.maxFrames) { this.bytes -= lane[0].bytes; lane.shift(); }
    this.frames.set(frame.id, lane);
    while (this.bytes > this.maxBytes) {
      let oldestId = null, oldest = null;
      for (const [id, values] of this.frames) if (values.length &&
          (!oldest || values[0].sequence < oldest.sequence)) {
        oldestId = id; oldest = values[0];
      }
      if (!oldest) break;
      const values = this.frames.get(oldestId); values.shift(); this.bytes -= oldest.bytes;
      if (!values.length) this.frames.delete(oldestId);
    }
  }
  latest(id) { return this.frames.get(id)?.at(-1)?.frame || null; }
  clear() {
    this.frames.clear(); this.bytes = 0; this.sequence = 0;
    this.epochOrder.clear(); this.epochCounter = 0; this.highWaterCohort = null;
  }
  extractPosition(frame, registerEpoch = false) {
    const parseUint64 = v => {
      if (typeof v !== 'string' || !/^\d+$/.test(v)) return null;
      const bi = BigInt(v);
      return bi >= 0n && bi < (1n << 64n) ? bi : null;
    };
    const parseNat = nat => {
      if (!nat || nat.available !== true) return {present: false};
      const ep = parseUint64(nat.captureEpochExact);
      const first = parseUint64(nat.firstInputSampleExact);
      const end = parseUint64(nat.endInputSampleExact);
      if (ep === null || first === null || end === null || end <= first) return {present: true, valid: false};
      return {present: true, valid: true, epochStr: ep.toString(), first, end};
    };
    const pTop = parseNat(frame?.input_lineage), pTrk = parseNat(frame?.tracks?.input_lineage);
    if ((pTop.present && !pTop.valid) || (pTrk.present && !pTrk.valid)) return null;
    if (pTop.present && pTrk.present &&
        (pTop.epochStr !== pTrk.epochStr || pTop.first !== pTrk.first || pTop.end !== pTrk.end)) return null;
    const registerEpochKey = epochStr => {
      if (!registerEpoch || this.epochOrder.has(epochStr)) return;
      this.epochOrder.set(epochStr, ++this.epochCounter);
      if (this.epochOrder.size > 256) {
        const retained = new Set();
        for (const lane of this.frames.values()) for (const it of lane) {
          const ep = it.frame?.input_lineage?.captureEpochExact ?? it.frame?.tracks?.input_lineage?.captureEpochExact ??
            (it.frame?.capture_sample_position_available ? String(it.frame.capture_epoch) : null);
          if (ep !== null) retained.add(String(ep));
        }
        for (const key of this.epochOrder.keys()) {
          if (this.epochOrder.size <= 256) break;
          if (!retained.has(key) && key !== epochStr) this.epochOrder.delete(key);
        }
        while (this.epochOrder.size > 256) this.epochOrder.delete(this.epochOrder.keys().next().value);
      }
    };
    const nat = pTop.present ? pTop : (pTrk.present ? pTrk : null);
    if (nat) {
      let alignFirst = nat.first, alignEnd = nat.end;
      if (frame?.capture_sample_position_available === true) {
        const MAX_SAFE_BIG = BigInt(Number.MAX_SAFE_INTEGER);
        const parseCompat = v => {
          if (typeof v === 'string' && /^\d+$/.test(v.trim())) {
            const bi = BigInt(v.trim()); return bi >= 0n && bi < (1n << 64n) ? bi : null;
          }
          if (Number.isSafeInteger(v) && v >= 0) return BigInt(v);
          return null;
        };
        if (frame.capture_epoch !== undefined && frame.capture_epoch !== null) {
          if (BigInt(nat.epochStr) <= MAX_SAFE_BIG || typeof frame.capture_epoch === 'string') {
            const capEp = parseCompat(frame.capture_epoch);
            if (capEp === null || capEp.toString() !== nat.epochStr) return null;
          } else if (typeof frame.capture_epoch === 'number' && frame.capture_epoch !== Number(BigInt(nat.epochStr))) {
            return null;
          }
        }
        const hasCapBounds = frame.capture_first_input_sample !== undefined || frame.capture_end_input_sample !== undefined;
        if (hasCapBounds) {
          const rawDecim = frame?.input_lineage?.input_samples_per_output ??
            frame?.tracks?.input_lineage?.input_samples_per_output ??
            frame?.input_samples_per_output ?? frame?.tracks?.input_samples_per_output;
          const decim = (Number.isSafeInteger(rawDecim) && rawDecim >= 1) ? BigInt(rawDecim) : 1n;
          if (nat.end <= MAX_SAFE_BIG ||
              typeof frame.capture_first_input_sample === 'string' || typeof frame.capture_end_input_sample === 'string') {
            const capSt = parseCompat(frame.capture_first_input_sample);
            const capEn = parseCompat(frame.capture_end_input_sample);
            if (capSt === null || capEn === null || capEn <= capSt) return null;
            if ((nat.end - nat.first) !== (capEn - capSt) ||
                nat.first < capSt || (nat.first - capSt) >= decim) return null;
            alignFirst = capSt;
            alignEnd = capEn;
          } else if (typeof frame.capture_first_input_sample === 'number' && typeof frame.capture_end_input_sample === 'number') {
            const capSt = frame.capture_first_input_sample, capEn = frame.capture_end_input_sample;
            if (!Number.isFinite(capSt) || !Number.isFinite(capEn) ||
                !Number.isInteger(capSt) || !Number.isInteger(capEn) ||
                capSt < 0 || capEn <= capSt) return null;
            const len = nat.end - nat.first;
            const lo = nat.first >= (decim - 1n) ? nat.first - (decim - 1n) : 0n;
            const hi = nat.first;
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
            if (decim > 1n) {
              const capStBig = BigInt(capSt);
              alignFirst = (capStBig >= loInt && capStBig <= hiInt) ? capStBig : loInt;
              alignEnd = alignFirst + len;
            }
          }
        }
      }
      registerEpochKey(nat.epochStr);
      const epochRank = this.epochOrder.get(nat.epochStr) ?? 0;
      return {epochStr: nat.epochStr, epochRank, first: alignFirst, end: alignEnd, key: `${nat.epochStr}:${alignFirst}:${alignEnd}`};
    }
    if (frame?.capture_sample_position_available === true &&
        Number.isSafeInteger(frame.capture_epoch) && frame.capture_epoch >= 0 &&
        Number.isSafeInteger(frame.capture_first_input_sample) && frame.capture_first_input_sample >= 0 &&
        Number.isSafeInteger(frame.capture_end_input_sample) &&
        frame.capture_end_input_sample > frame.capture_first_input_sample) {
      const epochStr = String(frame.capture_epoch);
      const first = BigInt(frame.capture_first_input_sample);
      const end = BigInt(frame.capture_end_input_sample);
      registerEpochKey(epochStr);
      const epochRank = this.epochOrder.get(epochStr) ?? 0;
      return {epochStr, epochRank, first, end, key: `${epochStr}:${first}:${end}`};
    }
    return null;
  }
  latestCohort(ids, {allowPartialWhenLagged = false, minLanes = null} = {}) {
    const requested = [...new Set((ids || []).map(String))];
    if (requested.length < 2) return null;
    // Order epochs by accepted ingestion rank (Astra #21/#22) and numerically by sample position.
    const cmpPos = (a, b) => a.epochRank !== b.epochRank ? (a.epochRank > b.epochRank ? -1 : 1) :
      a.end !== b.end ? (a.end > b.end ? -1 : 1) :
      a.first !== b.first ? (a.first > b.first ? -1 : 1) : 0;
    const laneMaps = requested.map(id => {
      const map = new Map();
      for (const item of this.frames.get(id) || []) {
        const pos = this.extractPosition(item.frame, true);
        if (pos) map.set(pos.key, {item, pos});
      }
      return map;
    });
    const activeLaneCount = laneMaps.filter(m => m.size > 0).length;
    // Determine advancing membership within each epoch (highest viable epoch first) so a single
    // isolated lane jumping to a newer epoch cannot stall surviving lanes in the active epoch (Astra M2).
    const epochsByRank = new Map();
    for (const m of laneMaps) for (const [k, v] of m) {
      let bucket = epochsByRank.get(v.pos.epochRank);
      if (!bucket) { bucket = new Map(); epochsByRank.set(v.pos.epochRank, bucket); }
      if (!bucket.has(k)) bucket.set(k, v.pos);
    }
    const sortedEpochs = [...epochsByRank.keys()].sort((a, b) => b - a);
    let freshLaneCount = 0;
    for (const epRank of sortedEpochs) {
      const epPos = [...epochsByRank.get(epRank).values()].sort(cmpPos);
      const epIdx = new Map(epPos.map((p, i) => [p.key, i]));
      let count = 0;
      for (const m of laneMaps) {
        let newestInEp = null;
        for (const v of m.values()) {
          if (v.pos.epochRank !== epRank) continue;
          if (!newestInEp || cmpPos(v.pos, newestInEp) < 0) newestInEp = v.pos;
        }
        if (newestInEp && (epIdx.get(newestInEp.key) ?? Infinity) < 2) count += 1;
      }
      if (count >= 2) { freshLaneCount = count; break; }
    }
    const effectiveActiveLanes = freshLaneCount >= 2 ? freshLaneCount : activeLaneCount;
    const requiredPartial = minLanes !== null ? Math.max(2, minLanes) :
      Math.max(2, Math.min(3, effectiveActiveLanes));
    const fullAvailable = activeLaneCount === requested.length;
    let chosenPos = null, chosenFrames = null;
    if (fullAvailable) {
      const common = [...laneMaps[0].entries()]
        .filter(([key]) => laneMaps.every(m => m.has(key)))
        .sort((a, b) => cmpPos(a[1].pos, b[1].pos) ||
          Math.min(...laneMaps.map(m => m.get(b[0]).item.sequence)) -
          Math.min(...laneMaps.map(m => m.get(a[0]).item.sequence)));
      if (common.length) {
        chosenPos = common[0][1].pos;
        chosenFrames = laneMaps.map(m => m.get(common[0][0]).item.frame);
        if (allowPartialWhenLagged && requested.length >= 3) {
          const byKey = new Map();
          for (const m of laneMaps) for (const [k, v] of m) {
            if (cmpPos(v.pos, chosenPos) < 0) {
              if (!byKey.has(k)) byKey.set(k, {pos: v.pos, frames: []});
              byKey.get(k).frames.push(v.item.frame);
            }
          }
          const newerMulti = [...byKey.values()].filter(g => g.frames.length >= requiredPartial)
            .sort((a, b) => cmpPos(a.pos, b.pos));
          if (newerMulti.length >= 2) {
            chosenPos = newerMulti[1].pos;
            chosenFrames = newerMulti[1].frames;
          }
        }
      }
    }
    if (!chosenFrames && allowPartialWhenLagged) {
      // Never emit the newest partial interval prematurely (even when a configured lane is offline
      // from startup): wait until a newer CPI arrives on >= requiredPartial healthy lanes so all
      // healthy lanes finish arriving for the settled interval first (Astra #17 / Subagent #1).
      const byKey = new Map();
      for (const m of laneMaps) for (const [k, v] of m) {
        if (!byKey.has(k)) byKey.set(k, {pos: v.pos, frames: []});
        byKey.get(k).frames.push(v.item.frame);
      }
      const candidates = [...byKey.values()].filter(g => g.frames.length >= requiredPartial)
        .sort((a, b) => cmpPos(a.pos, b.pos));
      if (candidates.length >= 2) {
        chosenPos = candidates[1].pos;
        chosenFrames = candidates[1].frames;
      }
    }
    if (!chosenFrames) return null;
    if (allowPartialWhenLagged) {
      if (this.highWaterCohort && cmpPos(chosenPos, this.highWaterCohort) > 0) return null;
      this.highWaterCohort = chosenPos;
    }
    return chosenFrames;
  }
  exact(id, {timestamp, firstInputSample, endInputSample} = {}) {
    const values = this.frames.get(id) || [];
    for (let index = values.length - 1; index >= 0; --index) {
      const frame = values[index].frame;
      if (timestamp !== undefined && frame.timestamp !== timestamp) continue;
      if (firstInputSample !== undefined && frame.first_input_sample !== firstInputSample) continue;
      if (endInputSample !== undefined && frame.end_input_sample !== endInputSample) continue;
      return frame;
    }
    return null;
  }
}

// The API's only owner of admitted products, retained frames and connection
// generations. Renderers, evidence consumers and hardware validators are adapters.
const stashFactories = require('./stash/frame-history');
class RadarSessionStore extends IlluminatorFrameHistory {
  constructor({config = {}, now = Date.now, onProduct = () => {}, onReset = () => {},
      projectProduct = (_name, frame) => frame,
      ...limits} = {}) {
    super(limits);
    this.config = config; this.now = now;
    this.onProduct = onProduct; this.onReset = onReset;
    this.projectProduct = projectProduct;
    this.products = Object.fromEntries(['map', 'detection', 'tracker', 'bearing',
      'timestamp', 'timing', 'iqdata'].map(name => [name, '']));
    this.histories = Object.fromEntries(Object.keys(this.products)
      .filter(name => name !== 'timestamp').map(name => [name, new PresentationHistory()]));
    this.stashes = Object.fromEntries(['map', 'detection', 'timing', 'iqdata']
      .map(name => [name, stashFactories[name === 'map' ? 'maxhold' : name]()]));
    this.connections = {};
    this.restartGeneration = 0;
    this.processorStatus = null;
    this.planProducts = new Map();
  }
  get lastFrameAt() { return this.channel('timestamp').receivedAt; }
  get timestampConnections() { return this.channel('timestamp').sequence; }
  channel(name) {
    return this.connections[name] ||= {generation: 0, sequence: 0, active: 0, receivedAt: null};
  }
  open(name) {
    const channel = this.channel(name);
    return {name, restart: this.restartGeneration, generation: channel.generation,
      id: ++channel.sequence, firstFrame: true};
  }
  eligible(connection) {
    return connection.restart === this.restartGeneration &&
      connection.generation === this.channel(connection.name).generation;
  }
  activate(connection) {
    if (!this.eligible(connection)) return false;
    this.channel(connection.name).active = connection.id;
    return true;
  }
  close(connection) {
    const channel = this.channel(connection.name);
    if (!this.eligible(connection) || channel.active !== connection.id) return false;
    channel.active = 0; channel.receivedAt = null;
    this.products[connection.name] = '';
    if (connection.name === 'timestamp') this.planProducts.clear();
    return true;
  }
  invalidate(name) {
    const channel = this.channel(name);
    channel.generation += 1; channel.active = 0; channel.receivedAt = null;
    this.products[name] = '';
    if (name === 'timestamp') this.planProducts.clear();
  }
  restart() {
    this.restartGeneration += 1;
    this.processorStatus = null;
    for (const name of ['timestamp', 'timing']) this.invalidate(name);
  }
  clear() { super.clear(); this.planProducts?.clear(); }
  retainPlanProduct(name, frame, connection) {
    if (!['map', 'detection', 'tracker', 'bearing'].includes(name) ||
        (connection?.name && !this.eligible(connection))) return;
    const value = typeof frame === 'string' ? JSON.parse(frame) : frame;
    const lane = value?.illuminator_id || 'primary';
    // Bound snapshots to configured lanes; there is no independent history or
    // stale fallback. Reset and connection ownership remain in this store.
    const ids = this.config.process?.multi_illuminator?.enabled === true ?
      (this.config.process.multi_illuminator.illuminators || []).filter(item => item.enabled).map(item => item.id) : ['primary'];
    if (!ids.includes(lane)) return;
    this.planProducts.set(`${lane}:${name}`, {lane_id: lane, product: name,
      received_at: this.now(), generation: this.restartGeneration,
      frame: {resolved_product_plan: value?.resolved_product_plan,
        resolved_frontend_plan: value?.resolved_frontend_plan,
        input_lineage: value?.input_lineage, product_stage_execution: value?.product_stage_execution}});
  }
  planObservation() {
    const processor = this.currentProcessor();
    return {schema: 'vectorwarp-runtime-plan-observation-v1', observed_at: this.now(),
      generation: this.restartGeneration, input: processor?.input,
      processor_fresh: !!processor && ['playing', 'draining', 'live'].includes(processor.state),
      products: [...this.planProducts.values()]};
  }
  generation(name) {
    const channel = this.channel(name);
    return `${this.restartGeneration}:${channel.generation}:${channel.active}`;
  }
  fresh(name, maxAgeMs, now = this.now(), inclusive = false) {
    return fresh(this.channel(name), now, maxAgeMs, inclusive);
  }
  acceptProduct(name, frame, options = {}) {
    const history = this.histories[name];
    this.products[name] = frame;
    this.channel(name).receivedAt = this.now();
    const published = this.projectProduct(name, frame);
    // Exact bytes preserve uint64 identities and equal-time CPIs.
    if (options.duplicate === true || options.history !== false && history?.entries
        .some(entry => entry.input === frame)) return false;
    const parsed = options.parsed ?? frame;
    // Channelized products are admitted once from their authoritative envelope,
    // never refreshed by the legacy primary aliases.
    if (this.config.process?.multi_illuminator?.enabled !== true)
      this.retainPlanProduct(name, parsed, options.connection);
    const publishedParsed = published === frame ? parsed : published;
    this.stashes[name]?.update_data(parsed);
    this.onProduct(name, frame, {...options, parsed, publishedParsed}, published);
    if (options.history !== false) history?.add(published, this.now(), frame, publishedParsed);
    return true;
  }
  acceptIlluminator(frame, connection = {}, parsed) {
    const {value, map} = parseIlluminatorFrame(frame, parsed);
    if (value?.schema !== 'vectorwarp-multi-illuminator-frame-v1' ||
        typeof value.id !== 'string' ||
        !/^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$/.test(value.id) ||
        !Number.isSafeInteger(value.frequency_hz) || value.frequency_hz < 1 ||
        !Number.isSafeInteger(value.sample_rate_hz) || value.sample_rate_hz < 1 ||
        (value.doppler_window !== undefined &&
          !['rectangular', 'hann', 'tukey25'].includes(value.doppler_window)) ||
        (!this.extractPosition(value, false) && (
          !Number.isSafeInteger(value.first_input_sample) || value.first_input_sample < 0 ||
          !Number.isSafeInteger(value.end_input_sample) ||
          value.end_input_sample < value.first_input_sample ||
          (value.capture_sample_position_available === true &&
            (!Number.isSafeInteger(value.capture_epoch) || value.capture_epoch < 0 ||
             !Number.isSafeInteger(value.capture_first_input_sample) ||
             value.capture_first_input_sample < 0 ||
             !Number.isSafeInteger(value.capture_end_input_sample) ||
             value.capture_end_input_sample <= value.capture_first_input_sample)))) ||
        !Number.isSafeInteger(value.timestamp) || value.timestamp < 0 ||
        !value.map || typeof value.map !== 'object' ||
        !value.detections || typeof value.detections !== 'object' ||
        !value.tracks || typeof value.tracks !== 'object')
      throw new Error('Invalid multi-illuminator frame');
    const configured = (this.config.process?.multi_illuminator?.illuminators || [])
      .find(item => item?.enabled === true && item.id === value.id);
    if (!configured || configured.frequency_hz !== value.frequency_hz ||
        configured.output_sample_rate_hz !== value.sample_rate_hz)
      throw new Error('Multi-illuminator frame does not match the active configuration');
    const previous = this.latest(value.id);
    // A reconnect alone is not a restart; retain in-flight capture cohorts.
    if (connection.firstFrame === true && previous &&
        (value.first_input_sample < previous.first_input_sample ||
         value.timestamp > previous.timestamp &&
         value.first_input_sample < previous.end_input_sample)) {
      this.clear();
      this.onReset();
    }
    const duplicate = this.exact(value.id, {timestamp: value.timestamp,
      firstInputSample: value.first_input_sample, endInputSample: value.end_input_sample});
    this.add(value, Buffer.byteLength(frame));
    if (!duplicate)
      for (const [name, product] of [['map', value.map], ['detection', value.detections],
        ['tracker', value.tracks], ['bearing', value.bearing]])
        if (product?.illuminator_id === value.id) this.retainPlanProduct(name, product, connection);
    return {value, map, duplicate: !!duplicate};
  }
  publishPrimary(value, duplicate = false, map = value.map) {
    const primary = (this.config.process?.multi_illuminator?.illuminators || [])
      .find(item => item?.enabled === true);
    if (primary?.id !== value.id) return false;
    if (value.map?.data_omitted !== true)
      this.acceptProduct('map', value.map_json || JSON.stringify(value.map),
        {parsed: map?.data ? map : undefined});
    this.acceptProduct('detection', JSON.stringify(value.detections),
      {admitHealth: false, duplicate, parsed: value.detections});
    this.acceptProduct('tracker', JSON.stringify(value.tracks),
      {admitHealth: false, duplicate, parsed: value.tracks});
    return true;
  }
  acceptProcessorStatus(checked, payload) {
    if (checked.valid) this.processorStatus = {value: checked.value, receivedAt: this.now()};
    else if (payload?.receiverHealth !== undefined || payload?.replayProvenance !== undefined)
      this.processorStatus = null;
  }
  currentProcessor() { return this.processorFresh() ? this.processorStatus.value : null; }
  processorFresh(now = this.now(), maxAgeMs = 5000) {
    return fresh(this.processorStatus, now, maxAgeMs);
  }
}

// Receiver-status envelopes deliberately keep their inclusive expiry boundary;
// stream freshness uses a strict bound. Neither predicate attests hardware.
function fresh(entry, now = Date.now(), maxAgeMs = 5000, inclusive = true) {
  return !!entry && Number.isFinite(entry.receivedAt) && (inclusive ?
    now - entry.receivedAt <= maxAgeMs : now - entry.receivedAt < maxAgeMs);
}

function parseIlluminatorFrame(frame, parsed = JSON.parse(frame)) {
  // Retain large matrices as JSON; evidence/fusion consume compact metadata.
  const mapKey = '"map":', detectionsKey = ',"detections":{';
  // Map precedes top-level detections.
  const detectionsStart = frame.indexOf(detectionsKey);
  const productionMapStart = detectionsStart < 0 ? -1 :
    frame.lastIndexOf(`,${mapKey}{`, detectionsStart);
  const mapStart = productionMapStart < 0 ? -1 : productionMapStart + 1;
  const map = parsed.map;
  if (mapStart < 0 || detectionsStart < 0) return {value: parsed, map};
  const mapJson = frame.slice(mapStart + mapKey.length, detectionsStart);
  // The framing owner has already validated every matrix value. Retain only
  // its metadata here; the primary maxhold consumer receives the parsed matrix
  // transiently, while exact publication continues to use the original bytes.
  const value = {...parsed, map};
  if (map && typeof map === 'object' && !Array.isArray(map)) {
    value.map = {...map}; delete value.map.data;
  }
  value.map_json = mapJson;
  if (value.map && typeof value.map === 'object' && value.map.eventTime === undefined)
    value.map.eventTime = value.detections?.eventTime || value.tracks?.eventTime || null;
  return {value, map};
}

module.exports = {RadarSessionStore, PresentationHistory, IlluminatorFrameHistory,
  frameTimestamp, configuredPresentationDelay, fresh};
