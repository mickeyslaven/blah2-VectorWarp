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

class FederatedGeographicFusion {
  constructor(config, {coLocationRadiusM = 5, maximumSkewMs = 1250} = {}) {
    this.baseConfig = config; this.coLocationRadiusM = coLocationRadiusM;
    this.maximumSkewMs = maximumSkewMs; this.fuser = null; this.fingerprint = null;
    this.catalogMeta = new Map(); this.sourceDomains = new Map();
    this.activeProvenanceMode = null; this.lineageGeneration = 0;
    this.lastTokens = new Map(); this.lastResult = null; this.lastQualifiedTimestamp = null; this.lastError = null;
    this.sourceWatermarks = new Map();
    this.retiredDomains = new Map(); this.sourceCatalog = new Map();
    this.lastUpdateAt = null; this.sourceStatus = {accepted: [], rejected: []};
  }
  reset() {
    this.fuser = null; this.fingerprint = null; this.catalogMeta.clear();
    this.sourceDomains.clear(); this.activeProvenanceMode = null; this.lastTokens.clear();
    this.lastResult = null; this.lastQualifiedTimestamp = null; this.lastError = null; this.lastUpdateAt = null;
    this.sourceWatermarks.clear();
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
        const maximumSourceAgeMs = Math.max(2500, 5 * Number(channel.cpi_seconds) * 1000);
        const effectiveTimestamp = receiptMidpoint - sourceAgeMs;
        if (sourceAgeMs < -250 || sourceAgeMs > maximumSourceAgeMs ||
            effectiveTimestamp > now + this.maximumSkewMs || now - effectiveTimestamp > maximumSourceAgeMs) {
          rejected.push({source: key, reason: 'stale-or-future-source-observation'}); continue;
        }
        accepted.push({...channel, server_session_id: bundle.server_session_id,
          config_revision: bundle.config_revision, federation_local: bundle.federation_local === true,
          provenance_mode: bundleMode,
          effective_timestamp: effectiveTimestamp, receipt_uncertainty_ms: receiptUncertaintyMs,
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
    const tokens = eligible.map(item => `${item.source_key}:${item.server_session_id}:` +
      `${item.config_revision}:${item.lineage.epoch}:${item.lineage.first_sample}:` +
      `${item.lineage.end_sample}`);
    const tokenBySource = new Map(eligible.map((item, index) => [item.source_key, tokens[index]]));
    // Establish non-replayed advancing eligibility BEFORE choosing alignment target or CPI skew window (Astra #16).
    let pool = eligible.filter(item => {
      if (this.lastTokens.get(item.source_key) === tokenBySource.get(item.source_key)) return false;
      const lineage = item.lineage, prior = this.sourceWatermarks.get(item.source_key);
      const sameSession = prior && prior.session === item.server_session_id &&
        prior.revision === item.config_revision && prior.epoch === String(lineage.epoch);
      if (sameSession && BigInt(lineage.first_sample) < BigInt(prior.end_sample)) {
        rejected.push({source: item.source_key, reason: 'overlapping-or-replayed-source-interval'}); return false;
      }
      return true;
    });
    if (pool.length < 2)
      return rejected.some(item => item.reason === 'overlapping-or-replayed-source-interval') ?
        this.unavailable('New observations overlap or replay already consumed source intervals.') : this.snapshot(now);
    // Only drop unbounded sources when >= 3 timing-bounded advancing sources survive (Astra #16 / Subagent #13).
    const boundedPool = pool.filter(item => item.timing_bounded === true);
    if (boundedPool.length >= 3 && boundedPool.length < pool.length) {
      for (const item of pool) if (item.timing_bounded !== true)
        rejected.push({source: item.source_key, reason: 'unbounded-timing-excluded-to-preserve-qualified-cohort'});
      pool = boundedPool;
    }
    // Evaluate every chronologically advancing candidate alignment target so neither a single
    // advancing timing outlier (Astra #12) nor a larger non-advancing lagged group (Astra H7)
    // can displace a valid advancing cohort.
    const minAdvancingTs = finite(this.lastQualifiedTimestamp) ?
      Number(this.lastQualifiedTimestamp) : -Infinity;
    let bestCohort = null;
    let hadNonAdvancingCohort = false;
    for (const anchor of pool) {
      const anchorTs = Number(anchor.effective_timestamp);
      let subset = pool.filter(item => Number(item.effective_timestamp) <= anchorTs);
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
      const boundedCount = subset.filter(item => item.timing_bounded === true).length;
      const cand = {anchor, subset, limit, boundedCount, targetTs: anchorTs};
      if (!bestCohort ||
          cand.subset.length > bestCohort.subset.length ||
          (cand.subset.length === bestCohort.subset.length && cand.boundedCount > bestCohort.boundedCount) ||
          (cand.subset.length === bestCohort.subset.length && cand.boundedCount === bestCohort.boundedCount &&
            cand.targetTs > bestCohort.targetTs)) {
        bestCohort = cand;
      }
    }
    if (!bestCohort) {
      if (hadNonAdvancingCohort)
        return this.unavailable('New source intervals have non-advancing observation time.');
      for (const item of pool) rejected.push({source: item.source_key, reason: 'outside-bounded-alignment-window'});
      return this.unavailable('Fewer than two radar sources are inside the bounded alignment window.');
    }
    const advancing = bestCohort.subset;
    const advancingSet = new Set(advancing);
    for (const item of pool) if (!advancingSet.has(item))
      rejected.push({source: item.source_key, reason: 'outside-bounded-alignment-window'});
    const consumedTarget = bestCohort.anchor;
    const targetTimestamp = bestCohort.targetTs;
    const targetTimingUncertaintyMs = Number(consumedTarget.receipt_uncertainty_ms) +
      Number(consumedTarget.measurement_uncertainty_ms);
    const effectiveMaximumSkewMs = bestCohort.limit;
    const batchMode = advancing[0]?.provenance_mode || 'live';
    const cohortAlignmentQualified = consumedTarget.timing_bounded === true &&
      advancing.every(item => item.timing_bounded === true);
    const metaFor = item => digest({receiver: item.receiver, transmitter: item.transmitter,
      frequency_hz: item.frequency_hz, sample_rate_hz: item.delay_reference_sample_rate_hz});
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
      }
      capMap(this.sourceCatalog); capMap(this.sourceDomains); capMap(this.sourceWatermarks);
      capMap(this.retiredDomains); capMap(this.lastTokens); capMap(this.catalogMeta);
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
