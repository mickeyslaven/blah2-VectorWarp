'use strict';

const crypto = require('crypto');
const {distanceM} = require('./cooperative-detection-tracker');
const {MultiIlluminatorTrackFuser, fuseTrackCohort} = require('./multi-illuminator-track-fusion');

const C_KM_S = 299792.458;
const finite = value => typeof value !== 'boolean' && value !== null && value !== '' && value !== undefined &&
  Number.isFinite(Number(value));
const digest = value => crypto.createHash('sha256').update(JSON.stringify(value)).digest('hex');
const validLocation = value => [value?.latitude, value?.longitude, value?.altitude].every(finite) &&
  Math.abs(Number(value.latitude)) <= 90 && Math.abs(Number(value.longitude)) <= 180;
const provenanceMode = (bundle, channel = null) => {
  const flags = [];
  const inspect = obj => {
    if (!obj || typeof obj !== 'object') return;
    if (obj.replay === true) flags.push('replay');
    else if (obj.replay === false) flags.push('live');
    const gp = obj.geographic_provenance;
    if (gp && typeof gp === 'object') {
      if (gp.replay === true || gp.mode === 'replay') flags.push('replay');
      else if (gp.replay === false || gp.mode === 'live') flags.push('live');
    }
  };
  inspect(bundle);
  inspect(channel);
  const hasReplay = flags.includes('replay');
  const hasLive = flags.includes('live');
  if (hasReplay && hasLive) return 'conflict';
  return hasReplay ? 'replay' : 'live';
};
const domainKey = item => `${item.provenance_mode || 'live'}:${item.server_session_id}:${item.config_revision}:${item.lineage.epoch}`;
const coClocked = (a, b) => a === b || (
  a.node_id === b.node_id &&
  a.server_session_id === b.server_session_id &&
  a.config_revision === b.config_revision &&
  String(a.lineage?.epoch) === String(b.lineage?.epoch) &&
  String(a.lineage?.first_sample) === String(b.lineage?.first_sample) &&
  String(a.lineage?.end_sample) === String(b.lineage?.end_sample) &&
  Number(a.timestamp) === Number(b.timestamp));
const sameSampleInterval = (a, b) => a === b || (
  a.node_id === b.node_id &&
  a.server_session_id === b.server_session_id &&
  a.config_revision === b.config_revision &&
  String(a.lineage?.epoch) === String(b.lineage?.epoch) &&
  a.lineage?.first_sample != null && a.lineage?.end_sample != null &&
  String(a.lineage.first_sample) === String(b.lineage?.first_sample) &&
  String(a.lineage.end_sample) === String(b.lineage?.end_sample));

class FederatedGeographicFusion {
  constructor(config, {coLocationRadiusM = 5, maximumSkewMs = 1250} = {}) {
    this.baseConfig = config; this.coLocationRadiusM = coLocationRadiusM;
    this.maximumSkewMs = maximumSkewMs; this.fuser = null; this.fingerprint = null;
    this.catalogMeta = new Map(); this.sourceDomains = new Map();
    this.activeProvenanceMode = null; this.lineageGeneration = 0;
    this.lastTokens = new Map(); this.lastResult = null; this.lastQualifiedTimestamp = null; this.lastError = null;
    this.sourceWatermarks = new Map();
    this.sourceBuffers = new Map();
    this.holdbackSince = null;
    this.holdbackCooldownUntil = new Map();
    this.retiredDomains = new Map(); this.sourceCatalog = new Map();
    this.lastUpdateAt = null; this.sourceStatus = {accepted: [], rejected: []};
  }
  reset() {
    this.fuser = null; this.fingerprint = null; this.catalogMeta.clear();
    this.sourceDomains.clear(); this.activeProvenanceMode = null; this.lastTokens.clear();
    this.lastResult = null; this.lastQualifiedTimestamp = null; this.lastError = null; this.lastUpdateAt = null;
    this.sourceWatermarks.clear();
    this.sourceBuffers.clear();
    this.holdbackSince = null;
    this.holdbackCooldownUntil.clear();
    this.retiredDomains.clear(); this.sourceCatalog.clear();
  }
  update(bundles, now = Date.now()) {
    const receiver = this.baseConfig?.location?.rx, accepted = [], rejected = [];
    if (!validLocation(receiver)) return this.unavailable('Coordinator receiver geometry is invalid.');
    for (const bundle of bundles || []) {
      const transport = bundle?.federation_transport || {};
      const requestStartedAt = Number(transport.request_started_at);
      const receivedAt = Number(transport.received_at);
      const generatedAt = Number(bundle?.generated_at);
      if (bundle?.schema !== 'vectorwarp-radar-observation-bundle-v1' ||
          !bundle.node_id || !bundle.server_session_id || !bundle.config_revision ||
          !Array.isArray(bundle.channels) || !finite(generatedAt) ||
          !finite(requestStartedAt) || !finite(receivedAt) || receivedAt < requestStartedAt ||
          receivedAt - requestStartedAt > 3000) { rejected.push({node: bundle?.node_id || null,
            reason: 'invalid-observation-bundle'}); continue; }
      const receiptMidpoint = (requestStartedAt + receivedAt) / 2;
      const receiptUncertaintyMs = Math.max(1, (receivedAt - requestStartedAt) / 2);
      for (const channel of bundle.channels) {
        const key = String(channel?.source_key || '');
        if (channel?.node_id !== bundle.node_id || !key.startsWith(`${bundle.node_id}:`) ||
            !validLocation(channel.receiver) || !validLocation(channel.transmitter) ||
            !finite(channel.frequency_hz) || Number(channel.frequency_hz) <= 0 ||
            !finite(channel.delay_reference_sample_rate_hz) ||
            Number(channel.delay_reference_sample_rate_hz) <= 0 ||
            !finite(channel.cpi_seconds) || Number(channel.cpi_seconds) <= 0 ||
            Number(channel.cpi_seconds) > 60 ||
            !['producer-bounded-event-time', 'producer-unbounded-event-time'].includes(
              channel.measurement_time?.basis) ||
            channel.measurement_time?.basis === 'producer-bounded-event-time' &&
              (!finite(channel.measurement_time?.uncertainty_ms) ||
               Number(channel.measurement_time.uncertainty_ms) < 0 ||
               Number(channel.measurement_time.uncertainty_ms) > Number(channel.cpi_seconds) * 1000) ||
            channel.altitude_datum !== 'WGS84-ellipsoid' ||
            channel.delay_units !== 'bins-at-delay-reference-sample-rate' ||
            channel.doppler_units !== 'hz-positive-closing' ||
            !finite(channel.timestamp) || Number(channel.tracks?.timestamp) !== Number(channel.timestamp) ||
            !Array.isArray(channel.tracks?.data) || channel.tracks.data.some(track =>
              !track || track.id === null || track.id === undefined ||
              !['ACTIVE', 'CONFIRMED', 'COASTING', 'ASSOCIATED'].includes(
                String(track.state || '').toUpperCase()) ||
              !finite(track.delay) || !finite(track.doppler) ||
              track.delay_sigma_bins !== undefined &&
                (!finite(track.delay_sigma_bins) || Number(track.delay_sigma_bins) < 0))) {
          rejected.push({source: key || null, reason: 'invalid-channel-observation'}); continue;
        }
        const receiverSeparationM = distanceM(receiver, channel.receiver);
        if (receiverSeparationM > this.coLocationRadiusM) {
          rejected.push({source: key, reason: 'distinct-receiver-geographic-solver-not-qualified'}); continue;
        }
        const lineage = channel.lineage || {};
        const UINT64_LIMIT = 1n << 64n;
        const unsafeNumericLineage =
          (typeof lineage.epoch === 'number' && (!Number.isSafeInteger(lineage.epoch) || lineage.epoch < 0)) ||
          (typeof lineage.first_sample === 'number' && (!Number.isSafeInteger(lineage.first_sample) || lineage.first_sample < 0)) ||
          (typeof lineage.end_sample === 'number' && (!Number.isSafeInteger(lineage.end_sample) || lineage.end_sample < 0));
        const epochStr = lineage.epoch === undefined || lineage.epoch === null ? '' : String(lineage.epoch).trim();
        const epochValid = !unsafeNumericLineage && epochStr.length > 0 && (!/^\d+$/.test(epochStr) || BigInt(epochStr) < UINT64_LIMIT);
        if (!epochValid ||
            lineage.first_sample === undefined || lineage.first_sample === null ||
            lineage.end_sample === undefined || lineage.end_sample === null ||
            !/^\d+$/.test(String(lineage.first_sample)) ||
            !/^\d+$/.test(String(lineage.end_sample)) ||
            BigInt(lineage.first_sample) >= UINT64_LIMIT ||
            BigInt(lineage.end_sample) >= UINT64_LIMIT ||
            BigInt(lineage.end_sample) <= BigInt(lineage.first_sample)) {
          rejected.push({source: key, reason: 'missing-source-lineage'}); continue;
        }
        const bundleMode = provenanceMode(bundle, channel);
        const coordinatorReplay = this.baseConfig?.capture?.replay?.state === true;
        if (bundleMode === 'conflict' ||
            (coordinatorReplay && bundleMode !== 'replay') ||
            (!coordinatorReplay && bundleMode === 'replay')) {
          rejected.push({source: key, reason: 'mixed-live-and-replay-provenance'}); continue;
        }
        const sourceAgeMs = generatedAt - Number(channel.timestamp);
        const maximumSourceAgeMs = Math.max(4000, 8 * Number(channel.cpi_seconds) * 1000);
        const effectiveTimestamp = receiptMidpoint - sourceAgeMs;
        if (sourceAgeMs < -250 || sourceAgeMs > maximumSourceAgeMs ||
            effectiveTimestamp > now + this.maximumSkewMs || now - effectiveTimestamp > maximumSourceAgeMs) {
          rejected.push({source: key, reason: 'stale-or-future-source-observation'}); continue;
        }
        accepted.push({...channel, server_session_id: bundle.server_session_id,
          config_revision: bundle.config_revision, federation_local: bundle.federation_local === true,
          provenance_mode: bundleMode,
          effective_timestamp: effectiveTimestamp, receipt_uncertainty_ms: receiptUncertaintyMs, transport_received_at: receivedAt,
          timing_bounded: channel.measurement_time.basis === 'producer-bounded-event-time',
          measurement_uncertainty_ms: channel.measurement_time.basis === 'producer-bounded-event-time' ?
            Number(channel.measurement_time.uncertainty_ms) : Number(channel.cpi_seconds) * 500,
          receiver_separation_m: receiverSeparationM});
      }
    }
    accepted.sort((a, b) => a.source_key.localeCompare(b.source_key));
    const eligible = accepted.filter(item => {
      if ((this.retiredDomains.get(item.source_key) || new Set()).has(domainKey(item))) {
        rejected.push({source: item.source_key, reason: 'retired-source-domain'}); return false;
      }
      return true;
    });
    this.sourceStatus = {accepted: eligible.map(item => item.source_key), rejected};
    if (eligible.length < 3) return this.unavailable('At least three co-located-receiver radar sources are required.');
    const relativeAlignmentBoundMs = (ref, item) => {
      if (coClocked(ref, item)) return 0;
      const refUnc = Number(ref.receipt_uncertainty_ms) + Number(ref.measurement_uncertainty_ms);
      const itemUnc = Number(item.receipt_uncertainty_ms) + Number(item.measurement_uncertainty_ms);
      return Math.abs(Number(ref.effective_timestamp) - Number(item.effective_timestamp)) + refUnc + itemUnc;
    };
    const skewLimitFor = list => Math.max(this.maximumSkewMs,
      2.5 * Math.max(...list.map(item => Number(item.cpi_seconds) * 1000)));
    const tokenOf = item => `${item.source_key}:${item.server_session_id}:` +
      `${item.config_revision}:${item.lineage.epoch}:${item.lineage.first_sample}:` +
      `${item.lineage.end_sample}`;
    const isConsumedOrOverlapping = item => {
      const tok = tokenOf(item);
      if (this.lastTokens.get(item.source_key) === tok) return 'consumed';
      const lineage = item.lineage, prior = this.sourceWatermarks.get(item.source_key);
      const sameSession = prior && prior.session === item.server_session_id &&
        prior.revision === item.config_revision && prior.epoch === String(lineage.epoch);
      if (sameSession && BigInt(lineage.first_sample) < BigInt(prior.end_sample)) return 'overlap';
      return null;
    };
    const metaFor = item => digest({receiver: item.receiver, transmitter: item.transmitter,
      frequency_hz: item.frequency_hz, sample_rate_hz: item.delay_reference_sample_rate_hz});
    const eligibleBySource = new Map(eligible.map(item => [item.source_key, item]));
    const overlappedSources = new Set();
    const latestPool = [];
    // Establish non-replayed advancing eligibility BEFORE choosing alignment target or CPI skew window (Astra #16).
    for (const item of eligible) {
      const status = isConsumedOrOverlapping(item);
      if (status === 'overlap') {
        rejected.push({source: item.source_key, reason: 'overlapping-or-replayed-source-interval'});
        overlappedSources.add(item.source_key);
        continue;
      }
      if (status === 'consumed') continue;
      latestPool.push(item);
    }
    // Maintain a bounded per-source observation buffer so nodes with different pipeline
    // latencies (e.g. wideband 4ch vs single-channel Kraken) align their matching CPIs
    // causally instead of dropping faster nodes as outside-bounded-alignment-window.
    const eligibleCpisMs = eligible.map(item => Number(item.cpi_seconds) * 1000).filter(v => finite(v) && v > 0);
    const bufferCpiMs = Math.max(250, ...(eligibleCpisMs.length ? eligibleCpisMs : [500]));
    const minBufferCpiMs = Math.max(100, ...(eligibleCpisMs.length ? [Math.min(...eligibleCpisMs)] : [500]));
    const maxBufferAgeMs = Math.max(6000, 12 * bufferCpiMs);
    const maxBufferDepth = Math.min(32, Math.max(12, Math.ceil(maxBufferAgeMs / minBufferCpiMs) + 2));
    const coordinatorReplayMode = this.baseConfig?.capture?.replay?.state === true ? 'replay' : 'live';
    for (const item of latestPool) {
      const key = item.source_key;
      const tok = tokenOf(item);
      // If a source transitions to unbounded timing on its latest observation, do not
      // substitute older buffered bounded observations (preserves fail-closed transitions).
      if (item.timing_bounded !== true) {
        this.sourceBuffers.set(key, [{item, token: tok}]);
        continue;
      }
      let buf = this.sourceBuffers.get(key) || [];
      buf = buf.filter(entry => entry.item.timing_bounded === true);
      if (!buf.some(entry => entry.token === tok)) {
        buf.push({item, token: tok});
        buf.sort((a, b) => Number(a.item.effective_timestamp) - Number(b.item.effective_timestamp));
        if (buf.length > maxBufferDepth) buf = buf.slice(-maxBufferDepth);
      }
      this.sourceBuffers.delete(key);
      this.sourceBuffers.set(key, buf);
    }
    // Unconditionally cap & age-prune offline buffers (#11) and exclude any source with an
    // anti-replay overlap violation on this update (#4).
    while (this.sourceBuffers.size > 256) this.sourceBuffers.delete(this.sourceBuffers.keys().next().value);
    const activeBuffers = new Map();
    for (const [key, buf] of [...this.sourceBuffers.entries()]) {
      if (overlappedSources.has(key)) continue;
      if (!eligibleBySource.has(key)) {
        const fresh = buf.filter(({item}) => now - Number(item.effective_timestamp) <= maxBufferAgeMs);
        if (fresh.length) this.sourceBuffers.set(key, fresh);
        else this.sourceBuffers.delete(key);
        continue;
      }
      const latestItem = eligibleBySource.get(key);
      const latestDom = domainKey(latestItem);
      const latestMeta = metaFor(latestItem);
      const activeDom = this.sourceDomains.get(key);
      const retiredSet = this.retiredDomains.get(key) || new Set();
      const kept = buf.filter(({item}) => {
        if (retiredSet.has(domainKey(item))) return false;
        if (item.provenance_mode !== coordinatorReplayMode) return false;
        if (now - Number(item.effective_timestamp) > maxBufferAgeMs) return false;
        if (isConsumedOrOverlapping(item) !== null) return false;
        if (metaFor(item) !== latestMeta) return false;
        const dom = domainKey(item);
        if (dom !== latestDom && (activeDom === undefined || dom !== activeDom)) return false;
        if (latestItem.timing_bounded !== true && item.timing_bounded === true) return false;
        return true;
      });
      if (kept.length) {
        this.sourceBuffers.set(key, kept);
        activeBuffers.set(key, kept);
      } else {
        this.sourceBuffers.delete(key);
      }
    }
    if (activeBuffers.size < 2)
      return rejected.some(item => item.reason === 'overlapping-or-replayed-source-interval') ?
        this.unavailable('New observations overlap or replay already consumed source intervals.') : this.snapshot(now);
    // Only drop unbounded sources when >= 3 timing-bounded advancing sources survive (Astra #16 / Subagent #13).
    const boundedSourceKeys = [...activeBuffers.keys()].filter(k =>
      activeBuffers.get(k).some(entry => entry.item.timing_bounded === true));
    if (boundedSourceKeys.length >= 3 && boundedSourceKeys.length < activeBuffers.size) {
      for (const key of [...activeBuffers.keys()]) {
        if (!boundedSourceKeys.includes(key)) {
          rejected.push({source: key, reason: 'unbounded-timing-excluded-to-preserve-qualified-cohort'});
          activeBuffers.delete(key);
        }
      }
    }
    const minAdvancingTs = finite(this.lastQualifiedTimestamp) ?
      Number(this.lastQualifiedTimestamp) : -Infinity;
    let bestCohort = null;
    let hadNonAdvancingCohort = false;
    const allBufferedCandidates = [];
    for (const buf of activeBuffers.values()) for (const entry of buf) allBufferedCandidates.push(entry.item);
    for (const anchor of allBufferedCandidates) {
      const anchorTs = Number(anchor.effective_timestamp);
      // For each other source, pick its single closest-in-time causal observation (eff <= anchorTs).
      const perSource = [anchor];
      for (const [key, buf] of activeBuffers) {
        if (key === anchor.source_key) continue;
        let bestForSource = null;
        let bestBound = Infinity;
        for (const {item} of buf) {
          if (Number(item.effective_timestamp) > anchorTs) continue;
          const b = relativeAlignmentBoundMs(anchor, item);
          if (b < bestBound || (b === bestBound && Number(item.effective_timestamp) > Number(bestForSource?.effective_timestamp || -Infinity))) {
            bestBound = b;
            bestForSource = item;
          }
        }
        if (bestForSource) perSource.push(bestForSource);
      }
      let subset = perSource;
      let limit = skewLimitFor(subset);
      for (;;) {
        limit = skewLimitFor(subset);
        const next = subset.filter(item => relativeAlignmentBoundMs(anchor, item) <= limit);
        if (next.length === subset.length) break;
        subset = next;
        if (subset.length < 2) break;
      }
      if (subset.length < 2 || !subset.includes(anchor)) continue;
      if (anchorTs <= minAdvancingTs) {
        hadNonAdvancingCohort = true;
        continue;
      }
      subset.sort((a, b) => a.source_key.localeCompare(b.source_key));
      const boundedCount = subset.filter(item => item.timing_bounded === true).length;
      const maxBound = Math.max(0, ...subset.map(item => relativeAlignmentBoundMs(anchor, item)));
      const domainMatches = subset.filter(item => {
        const d = this.sourceDomains.get(item.source_key);
        return d === undefined || d === domainKey(item);
      }).length;
      const boundKey = Math.round(maxBound);
      const cand = {anchor, subset, limit, boundedCount, targetTs: anchorTs, maxBound, boundKey, domainMatches};
      if (!bestCohort ||
          cand.subset.length > bestCohort.subset.length ||
          (cand.subset.length === bestCohort.subset.length && cand.boundedCount > bestCohort.boundedCount) ||
          (cand.subset.length === bestCohort.subset.length && cand.boundedCount === bestCohort.boundedCount &&
            cand.domainMatches > bestCohort.domainMatches) ||
          (cand.subset.length === bestCohort.subset.length && cand.boundedCount === bestCohort.boundedCount &&
            cand.domainMatches === bestCohort.domainMatches && cand.boundKey < bestCohort.boundKey) ||
          (cand.subset.length === bestCohort.subset.length && cand.boundedCount === bestCohort.boundedCount &&
            cand.domainMatches === bestCohort.domainMatches && cand.boundKey === bestCohort.boundKey &&
            cand.targetTs > bestCohort.targetTs)) {
        bestCohort = cand;
      }
    }
    if (!bestCohort) {
      if (hadNonAdvancingCohort)
        return this.unavailable('New source intervals have non-advancing observation time.');
      for (const key of activeBuffers.keys()) rejected.push({source: key, reason: 'outside-bounded-alignment-window'});
      return this.unavailable('Fewer than two radar sources are inside the bounded alignment window.');
    }
    // Hardware-agnostic N-node causal holdback: when a subset of faster live sources aligns at
    // bestCohort.targetTs while other live, alignable, timing-bounded sources in activeBuffers
    // have not yet caught up to bestCohort.targetTs (higher pipeline latency), hold back briefly
    // instead of greedily consuming bestCohort.targetTs and permanently starving slower nodes.
    // Guaranteed livelock-free via: (1) minimum-bound alignability check against skewLimit,
    // (2) monotonic wall-clock holdbackSince elapsed check capped below snapshot staleness, and
    // (3) per-source cooldown when a lagging source fails to align before waitBudgetMs expires.
    const subsetKeys = new Set(bestCohort.subset.map(item => item.source_key));
    for (const k of subsetKeys) this.holdbackCooldownUntil.delete(k);
    for (const [k, until] of [...this.holdbackCooldownUntil.entries()]) {
      if (now >= until || !activeBuffers.has(k)) this.holdbackCooldownUntil.delete(k);
    }
    if (bestCohort.subset.length < activeBuffers.size &&
        bestCohort.anchor?.timing_bounded === true) {
      const baseCpiMs = Math.max(50, (Number(this.baseConfig?.process?.data?.cpi) || 0.5) * 1000);
      const staleWindowMs = Math.max(3000, 6 * baseCpiMs);
      const maxHoldbackMs = Math.min(
        maxBufferAgeMs * 0.75,
        Math.max(2500, Math.min(Math.max(3000, 6 * bufferCpiMs), 0.85 * staleWindowMs))
      );
      const anchorUncMs = Number(bestCohort.anchor.receipt_uncertainty_ms) +
        Number(bestCohort.anchor.measurement_uncertainty_ms);
      const waitCandidates = [];
      for (const [key, buf] of activeBuffers) {
        if (subsetKeys.has(key) || !buf.length) continue;
        if ((this.holdbackCooldownUntil.get(key) || 0) > now) continue;
        const latestEntry = buf[buf.length - 1]?.item;
        if (!latestEntry || latestEntry.timing_bounded !== true) continue;
        const latestTs = Number(latestEntry.effective_timestamp);
        if (!(latestTs < bestCohort.targetTs)) continue;
        // Skip if transport delivery itself is stale (not a fresh live poll) or if this source already delivered the same co-clocked sample interval.
        const transportAgeMs = Math.max(0, now - Number(latestEntry.transport_received_at ?? now));
        if (transportAgeMs > Math.max(500, bufferCpiMs)) continue;
        if (bestCohort.subset.some(sItem => sameSampleInterval(sItem, latestEntry))) continue;
        // Skip sources that can never align with anchor even at zero timestamp skew (e.g. high WAN RTT).
        const slowUncMs = Number(latestEntry.receipt_uncertainty_ms) +
          Number(latestEntry.measurement_uncertainty_ms);
        const jointLimit = skewLimitFor([...bestCohort.subset, latestEntry]);
        if (anchorUncMs + slowUncMs > jointLimit) continue;
        const srcLagMs = Math.max(0, now - latestTs);
        if (srcLagMs > maxHoldbackMs) continue;
        const waitBudgetMs = Math.min(maxHoldbackMs, srcLagMs + 0.5 * bufferCpiMs);
        waitCandidates.push({key, waitBudgetMs});
      }
      if (waitCandidates.length) {
        if (this.holdbackSince === null || now < this.holdbackSince) this.holdbackSince = now;
        const heldMs = now - this.holdbackSince;
        const maxBudgetMs = Math.max(...waitCandidates.map(c => c.waitBudgetMs));
        if (heldMs < maxBudgetMs) {
          return this.snapshot(now);
        }
        // Holdback budget expired without slower sources aligning: put them on bounded cooldown
        // and release bestCohort immediately so healthy fast nodes never livelock.
        for (const c of waitCandidates) this.holdbackCooldownUntil.set(c.key, now + maxHoldbackMs);
        while (this.holdbackCooldownUntil.size > 256) {
          this.holdbackCooldownUntil.delete(this.holdbackCooldownUntil.keys().next().value);
        }
        this.holdbackSince = null;
      } else {
        this.holdbackSince = null;
      }
    } else {
      this.holdbackSince = null;
    }
    const advancing = bestCohort.subset;
    const advancingKeys = new Set(advancing.map(item => item.source_key));
    const tokenBySource = new Map(advancing.map(item => [item.source_key, tokenOf(item)]));
    for (const key of activeBuffers.keys()) if (!advancingKeys.has(key))
      rejected.push({source: key, reason: 'outside-bounded-alignment-window'});
    const consumedTarget = bestCohort.anchor;
    const targetTimestamp = bestCohort.targetTs;
    const targetTimingUncertaintyMs = Number(consumedTarget.receipt_uncertainty_ms) +
      Number(consumedTarget.measurement_uncertainty_ms);
    const effectiveMaximumSkewMs = bestCohort.limit;
    const batchMode = advancing[0]?.provenance_mode || 'live';
    const cohortAlignmentQualified = consumedTarget.timing_bounded === true &&
      advancing.every(item => item.timing_bounded === true);

    const buildFusionConfig = cat => {
      const cfg = JSON.parse(JSON.stringify(this.baseConfig));
      cfg.location = {...cfg.location, rx: receiver};
      cfg.process = cfg.process || {};
      cfg.process.multi_illuminator = {
        ...(cfg.process.multi_illuminator || {}), enabled: true,
        illuminators: cat.map(item => ({id: item.source_key, enabled: true,
          frequency_hz: Number(item.frequency_hz),
          output_sample_rate_hz: Number(item.delay_reference_sample_rate_hz),
          transmitter: item.transmitter}))};
      return cfg;
    };
    let diagFusionConfig = null;
    if (cohortAlignmentQualified) {
      // Only alignment-qualified evidence may mutate persistent catalog, domains, or watermarks (Astra H8).
      for (const item of advancing) this.sourceCatalog.set(item.source_key, item);
      const catalog = [...this.sourceCatalog.values()].sort((a, b) =>
        a.source_key.localeCompare(b.source_key));
      const existingDomainChanged = advancing.some(item => {
        const prevDom = this.sourceDomains.get(item.source_key);
        return prevDom !== undefined && prevDom !== domainKey(item);
      });
      const sourceFingerprint = digest({mode: batchMode, sources: catalog.map(item => [item.source_key, metaFor(item)])});
      if (sourceFingerprint !== this.fingerprint || existingDomainChanged) {
        const fusionConfig = buildFusionConfig(catalog);
        const existingMetaChanged = this.activeProvenanceMode !== batchMode ||
          [...this.catalogMeta.entries()].some(([k, h]) => {
            const cur = this.sourceCatalog.get(k);
            return !cur || metaFor(cur) !== h;
          });
        if (!this.fuser || existingMetaChanged || existingDomainChanged) {
          this.fuser = new MultiIlluminatorTrackFuser(fusionConfig);
          this.lineageGeneration += 1;
          if (existingMetaChanged) this.lastTokens.clear();
        } else {
          this.fuser.updateConfig(fusionConfig);
        }
        this.catalogMeta = new Map(catalog.map(item => [item.source_key, metaFor(item)]));
        this.activeProvenanceMode = batchMode;
        this.fingerprint = sourceFingerprint;
      }
      for (const item of advancing) this.sourceDomains.set(item.source_key, domainKey(item));
    } else {
      const diagMap = new Map(this.sourceCatalog);
      for (const item of advancing) diagMap.set(item.source_key, item);
      const diagCatalog = [...diagMap.values()].sort((a, b) => a.source_key.localeCompare(b.source_key));
      diagFusionConfig = buildFusionConfig(diagCatalog);
    }
    const cpiSeconds = Math.max(.05, Number(this.baseConfig?.process?.data?.cpi) || .5);
    const maximumAccelerationHzS = Math.max(0,
      Number(this.baseConfig?.process?.tracker?.initiate?.maxAcc) || 10);
    const lineageEpoch = digest({mode: batchMode, generation: this.lineageGeneration});
    const cohortKey = digest(advancing.map(item => tokenBySource.get(item.source_key)));
    const frames = advancing.map(item => {
      const carrier = Number(item.frequency_hz), sampleRate = Number(item.delay_reference_sample_rate_hz);
      const resolutionKm = C_KM_S / sampleRate;
      const isCoClocked = coClocked(consumedTarget, item);
      const dt = isCoClocked ? 0 : (targetTimestamp - Number(item.effective_timestamp)) / 1000;
      const alignmentUncertaintyMs = isCoClocked ? 0 : targetTimingUncertaintyMs +
        Number(item.receipt_uncertainty_ms) + Number(item.measurement_uncertainty_ms);
      const tracks = item.tracks.data.map(track => {
        const doppler = Number(track.doppler), rangeRate = -doppler * C_KM_S / carrier;
        const propagatedKm = Number(track.delay) * resolutionKm + rangeRate * dt;
        const sourceCpiSeconds = Number(item.cpi_seconds);
        const rangeRateResolution = C_KM_S / carrier / sourceCpiSeconds;
        const acceleration = C_KM_S / carrier * maximumAccelerationHzS;
        return {...track, delay: propagatedKm / resolutionKm,
          federated_propagation_sigma_km: Math.hypot(rangeRateResolution * dt,
            .5 * acceleration * dt * dt,
            Math.abs(rangeRate) * alignmentUncertaintyMs / 1000,
            2 * Number(item.receiver_separation_m) / 1000),
          provenance: {...(track.provenance || {}), federated_alignment: {
            source_timestamp: Number(item.effective_timestamp), target_timestamp: targetTimestamp,
            propagated_seconds: dt, method: 'doppler-range-rate'}}};
      });
      return {id: item.source_key, frequency_hz: carrier, sample_rate_hz: sampleRate,
        timestamp: targetTimestamp, tracks: {timestamp: targetTimestamp, data: tracks},
        federated_lineage: {schema: 'vectorwarp-federated-radar-lineage-v1',
          cohort_key: cohortKey, lineage_epoch: lineageEpoch, target_timestamp: targetTimestamp,
          maximum_skew_ms: effectiveMaximumSkewMs,
          evidence_token: tokenBySource.get(item.source_key),
          source_timestamp: Number(item.effective_timestamp),
          alignment_qualified: cohortAlignmentQualified,
          alignment_uncertainty_ms: cohortAlignmentQualified ? alignmentUncertaintyMs : null,
          nominal_alignment_uncertainty_ms: alignmentUncertaintyMs,
          alignment_basis: cohortAlignmentQualified ?
            'receipt-relative-source-age-with-bounded-rtt-and-doppler-propagation' :
            'diagnostic-receipt-relative-unbounded-producer-time'}};
    });
    if (!cohortAlignmentQualified) {
      const diag = fuseTrackCohort(frames, diagFusionConfig);
      this.lastResult = {...diag, operational_localization: false, horizontal_localization: false,
        alignment_qualified: false, tracks: [],
        replay: batchMode === 'replay',
        geographic_provenance: {mode: batchMode, replay: batchMode === 'replay'}};
    } else {
      this.lastResult = this.fuser.update(frames);
    }
    const contributingSources = new Set([
      ...(this.lastResult?.hypotheses || []), ...(this.lastResult?.tracks || []),
      ...(this.lastResult?.position_candidates || [])
    ].flatMap(item => [...(item?.contributors || []),
      ...(item?.corroborating_contributors || [])]).map(item => item.illuminator));
    this.lastResult = {...this.lastResult, replay: batchMode === 'replay',
      geographic_provenance: {mode: batchMode, replay: batchMode === 'replay'},
      federation: {coordinator_receiver: receiver,
      source_count: eligible.length, sources: eligible.map(item => item.source_key),
      maximum_source_skew_ms: targetTimestamp - Math.min(...advancing.map(item => Number(item.effective_timestamp))),
      external_source_contributing: advancing.some(item =>
        item.federation_local !== true && contributingSources.has(item.source_key)),
      rejected_sources: rejected, adsb_used_by_solver: false}};
    if (cohortAlignmentQualified && this.lastResult?.available !== false) {
      if (finite(this.lastResult?.timestamp)) this.lastQualifiedTimestamp = Number(this.lastResult.timestamp);
      const capMap = (map, cap = 256) => { while (map.size > cap) map.delete(map.keys().next().value); };
      for (const item of advancing) {
        const prior = this.sourceWatermarks.get(item.source_key);
        const priorDomain = prior && `${prior.mode || 'live'}:${prior.session}:${prior.revision}:${prior.epoch}`;
        if (priorDomain && priorDomain !== domainKey(item)) {
          if (!this.retiredDomains.has(item.source_key)) this.retiredDomains.set(item.source_key, new Set());
          const retired = this.retiredDomains.get(item.source_key);
          retired.add(priorDomain);
          while (retired.size > 32) retired.delete(retired.values().next().value);
        }
        this.lastTokens.set(item.source_key, tokenBySource.get(item.source_key));
        this.sourceWatermarks.set(item.source_key, {mode: item.provenance_mode || 'live',
          session: item.server_session_id,
          revision: item.config_revision, epoch: String(item.lineage.epoch),
          end_sample: String(item.lineage.end_sample)});
        const buf = this.sourceBuffers.get(item.source_key);
        if (buf) {
          const consumedEnd = BigInt(item.lineage.end_sample);
          const rem = buf.filter(entry => {
            if (entry.token === tokenBySource.get(item.source_key)) return false;
            const same = entry.item.server_session_id === item.server_session_id &&
              entry.item.config_revision === item.config_revision &&
              String(entry.item.lineage.epoch) === String(item.lineage.epoch);
            return !(same && BigInt(entry.item.lineage.first_sample) < consumedEnd);
          });
          if (rem.length) this.sourceBuffers.set(item.source_key, rem);
          else this.sourceBuffers.delete(item.source_key);
        }
      }
      capMap(this.sourceCatalog); capMap(this.sourceDomains); capMap(this.sourceWatermarks);
      capMap(this.retiredDomains); capMap(this.lastTokens); capMap(this.catalogMeta); capMap(this.sourceBuffers);
    }
    this.lastUpdateAt = now; this.lastError = null;
    return this.lastResult;
  }
  unavailable(reason) {
    this.lastError = reason;
    this.lastResult = {...(this.lastResult || {}), schema: 'vectorwarp-multi-illuminator-track-fusion-v1',
      available: false, operational_localization: false, horizontal_localization: false,
      reason, hypotheses: [], tracks: [],
      position_candidates: [], federation: {...this.sourceStatus, adsb_used_by_solver: false}};
    return this.lastResult;
  }
  snapshot(now = Date.now()) {
    if (this.lastError) return this.unavailable(this.lastError);
    if (!this.fuser || !this.lastResult) return this.unavailable(this.lastError ||
      'Waiting for aligned federated radar observations.');
    const cpiSeconds = Number(this.baseConfig?.process?.data?.cpi) || .5;
    const staleAfterSeconds = Math.max(3, 6 * cpiSeconds);
    const inputAgeSeconds = this.lastUpdateAt === null ? Infinity :
      Math.max(0, (now - this.lastUpdateAt) / 1000);
    if (inputAgeSeconds > staleAfterSeconds) return {...this.lastResult,
      available: false, operational_localization: false, horizontal_localization: false,
      reason: 'Federated radar observations are stale; local fusion remains authoritative.',
      tracks: [], hypotheses: [], position_candidates: [],
      federation: {...this.lastResult.federation, input_age_seconds: inputAgeSeconds}};
    const value = this.lastResult.alignment_qualified === false ? this.lastResult :
      (this.fuser.snapshot(now) || this.lastResult);
    return {...value, federation: {...this.lastResult.federation,
      input_age_seconds: inputAgeSeconds}};
  }
}

module.exports = {FederatedGeographicFusion};
