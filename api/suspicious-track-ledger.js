'use strict';

// Truth-blind, bounded retention of persistent moving tracks and their
// cross-illuminator coincidences. Truth assessment is deliberately a separate
// post-inference operation and cannot affect candidate creation or ranking.

const fs = require('fs');
const path = require('path');
const crypto = require('crypto');

const C_KM_S = 299792.458;
const OPERATIONAL_STATES = new Set(['ACTIVE', 'CONFIRMED', 'COASTING']);
const finite = value => typeof value === 'number' && Number.isFinite(value);
const clone = value => value === undefined ? undefined : JSON.parse(JSON.stringify(value));
const median = values => {
  const sorted = values.filter(finite).sort((a, b) => a - b);
  if (!sorted.length) return null;
  const middle = Math.floor(sorted.length / 2);
  return sorted.length % 2 ? sorted[middle] : (sorted[middle - 1] + sorted[middle]) / 2;
};
const locationKey = value => value && [value.latitude, value.longitude, value.altitude]
  .every(item => finite(Number(item))) ? [value.latitude, value.longitude, value.altitude]
    .map(item => Number(item).toFixed(6)).join(':') : null;
const eventId = keys => `suspicious-${crypto.createHash('sha256')
  .update(keys.slice().sort().join('|')).digest('hex').slice(0, 20)}`;

const DEFAULTS = Object.freeze({gapMs: 3000, coincidenceSlopMs: 3000,
  minimumDurationMs: 5000, minimumMeasuredSamples: 6, minimumMeasuredFraction: .5,
  minimumAbsoluteDopplerHz: 10, minimumDelayMotionKm: .03,
  minimumDopplerMotionHz: 3, sameSiteDelayToleranceKm: .35,
  sameSiteNormalizedDopplerToleranceHz: 8, maximumSamplesPerTrack: 4096,
  maximumActiveTracks: 512, maximumRetainedTracks: 512,
  maximumEvents: 256, maximumTrackKeysPerEvent: 512,
  maximumTotalSamples: 100000, maximumCandidateTracks: 128,
  maximumFileBytes: 32 * 1024 * 1024, coincidenceIntervalMs: 1000,
  persistIntervalMs: 300000});

const sameSitePairKey = (leftChannel, rightChannel) =>
  leftChannel < rightChannel ? `${leftChannel}\0${rightChannel}` : `${rightChannel}\0${leftChannel}`;

function trackKeyTimestamp(key) {
  if (typeof key !== 'string') return -Infinity;
  const separator = key.lastIndexOf(':');
  if (separator < 0 || separator === key.length - 1) return -Infinity;
  const parsed = Number(key.slice(separator + 1));
  return Number.isFinite(parsed) ? parsed : -Infinity;
}

const SAMPLE_FIELDS = ['timestamp', 'state', 'measured', 'delay_km', 'doppler_hz',
  'association_count', 'confidence', 'snr_db', 'capture_epoch',
  'capture_first_sample', 'capture_end_sample'];

function encodeTrackSamples(samples) {
  if (!Array.isArray(samples) || !samples.length) return [];
  const out = new Array(samples.length);
  for (let i = 0; i < samples.length; ++i) {
    const s = samples[i];
    out[i] = [s.timestamp, s.state, s.measured ? 1 : 0, s.delay_km, s.doppler_hz,
      s.association_count ?? null, s.confidence ?? null, s.snr_db ?? null,
      s.capture_epoch ?? null, s.capture_first_sample ?? null, s.capture_end_sample ?? null];
  }
  return out;
}

function decodeTrackSamples(samples) {
  if (!Array.isArray(samples) || !samples.length) return [];
  if (!Array.isArray(samples[0])) return samples;
  const out = new Array(samples.length);
  for (let i = 0; i < samples.length; ++i) {
    const row = samples[i];
    if (!Array.isArray(row)) { out[i] = row; continue; }
    out[i] = {timestamp: row[0], state: row[1], measured: row[2] === 1 || row[2] === true,
      delay_km: row[3], doppler_hz: row[4], association_count: row[5] ?? null,
      confidence: row[6] ?? null, snr_db: row[7] ?? null, capture_epoch: row[8] ?? null,
      capture_first_sample: row[9] ?? null, capture_end_sample: row[10] ?? null};
  }
  return out;
}

function publicTrack(track, includeSamples = true) {
  const measured = track.samples.filter(sample => sample.measured !== false);
  return {track_key: track.key, channel: track.channel, track_id: track.id,
    frequency_hz: track.frequency_hz, transmitter_site: track.transmitter_site,
    started_at: track.started_at, last_at: track.last_at,
    duration_ms: Math.max(0, track.last_at - track.started_at),
    observations: track.samples.length, measured_observations: measured.length,
    measured_fraction: track.samples.length ? measured.length / track.samples.length : null,
    delay_motion_km: track.delay_motion_km, doppler_motion_hz: track.doppler_motion_hz,
    median_delay_km: median(measured.map(sample => sample.delay_km)),
    median_doppler_hz: median(measured.map(sample => sample.doppler_hz)),
    ...(includeSamples ? {samples: clone(track.samples)} : {})};
}

class SuspiciousTrackLedger {
  constructor(definitions = [], options = {}) {
    this.options = {...DEFAULTS, ...options};
    this.filename = options.filename || null;
    this.now = options.now || Date.now;
    this.definitions = new Map(definitions.map(item => [String(item.id), clone(item)]));
    this.active = new Map();
    this.retained = [];
    this.events = [];
    this.assessments = new Map();
    this.counters = {accepted_frames: 0, accepted_samples: 0, invalid_frames: 0,
      invalid_samples: 0, truncated_track_samples: 0, evicted_active_tracks: 0,
      evicted_retained_tracks: 0, evicted_events: 0, evicted_event_track_keys: 0,
      persistence_errors: 0};
    this.lastPersistAt = 0;
    this.lastCoincidenceAt = 0;
    this._dirty = false;
    this._persisting = false;
    this.closed = false;
    this.load();
  }

  load() {
    if (!this.filename) return;
    try {
      const value = JSON.parse(fs.readFileSync(this.filename, 'utf8'));
      if (value?.schema !== 'vectorwarp-suspicious-track-ledger-v1') return;
      this.retained = Array.isArray(value.retained_tracks) ?
        value.retained_tracks.map(track => track && Array.isArray(track.samples) ?
          {...track, samples: decodeTrackSamples(track.samples)} : track) : [];
      this.events = Array.isArray(value.events) ? value.events : [];
      this.assessments = new Map((value.assessments || []).map(item => [item.event_id, item]));
      Object.assign(this.counters, value.counters || {});
      this.enforceBounds();
    } catch (error) {
      if (error.code !== 'ENOENT') this.counters.persistence_errors += 1;
    }
  }

  trackKey(channel, id, startedAt) { return `${channel}:${id}:${startedAt}`; }

  eligible(track) {
    const measured = track.samples.filter(sample => sample.measured !== false);
    const duration = track.last_at - track.started_at;
    const fraction = measured.length / Math.max(1, track.samples.length);
    const doppler = median(measured.map(sample => Math.abs(sample.doppler_hz))) || 0;
    return duration >= this.options.minimumDurationMs &&
      measured.length >= this.options.minimumMeasuredSamples &&
      fraction >= this.options.minimumMeasuredFraction &&
      doppler >= this.options.minimumAbsoluteDopplerHz &&
      (track.delay_motion_km >= this.options.minimumDelayMotionKm ||
       track.doppler_motion_hz >= this.options.minimumDopplerMotionHz);
  }

  accept(frame) {
    const channel = String(frame?.id || '');
    const definition = this.definitions.get(channel);
    const tracks = frame?.tracks;
    if (!definition || !finite(frame?.timestamp) || !Array.isArray(tracks?.data)) {
      this.counters.invalid_frames += 1; return false;
    }
    this.counters.accepted_frames += 1;
    const seen = new Set();
    const kmPerBin = C_KM_S / Number(definition.output_sample_rate_hz);
    for (const item of tracks.data) {
      if (!item || !OPERATIONAL_STATES.has(String(item.state).toUpperCase()) ||
          item.id === null || item.id === undefined || !finite(item.delay) ||
          !finite(item.doppler) || !finite(kmPerBin)) {
        this.counters.invalid_samples += 1; continue;
      }
      const id = String(item.id), activeKey = `${channel}:${id}`;
      seen.add(activeKey);
      let track = this.active.get(activeKey);
      if (!track || frame.timestamp - track.last_at > this.options.gapMs ||
          (Number.isInteger(item.n) && Number.isInteger(track.last_n) && item.n < track.last_n)) {
        if (track) this.finalize(activeKey);
        track = {key: this.trackKey(channel, id, frame.timestamp), channel, id,
          frequency_hz: Number(definition.frequency_hz),
          transmitter_site: locationKey(definition.transmitter),
          started_at: frame.timestamp, last_at: frame.timestamp, last_n: null,
          delay_motion_km: 0, doppler_motion_hz: 0, samples: []};
        this.active.set(activeKey, track);
      }
      if (track.samples.at(-1)?.timestamp === frame.timestamp) continue;
      const delayKm = item.delay * kmPerBin;
      let prior = null;
      for (let i = track.samples.length - 1; i >= 0; i -= 1) {
        if (track.samples[i].measured !== false) { prior = track.samples[i]; break; }
      }
      if (item.measured !== false && prior) {
        track.delay_motion_km += Math.abs(delayKm - prior.delay_km);
        track.doppler_motion_hz += Math.abs(item.doppler - prior.doppler_hz);
      }
      track.last_at = frame.timestamp;
      track.last_n = Number.isInteger(item.n) ? item.n : track.last_n;
      const sample = {timestamp: frame.timestamp, state: String(item.state).toUpperCase(),
        measured: item.measured !== false, delay_km: delayKm, doppler_hz: item.doppler,
        association_count: Number.isInteger(item.n) ? item.n : null,
        confidence: finite(item.confidence) ? item.confidence : null,
        snr_db: finite(item.snr_db) ? item.snr_db : null,
        capture_epoch: Number.isSafeInteger(frame.capture_epoch) ? frame.capture_epoch : null,
        capture_first_sample: Number.isSafeInteger(frame.capture_first_input_sample) ?
          frame.capture_first_input_sample : null,
        capture_end_sample: Number.isSafeInteger(frame.capture_end_input_sample) ?
          frame.capture_end_input_sample : null};
      track.samples.push(sample); this.counters.accepted_samples += 1;
      if (track.samples.length > this.options.maximumSamplesPerTrack) {
        track.samples.shift(); this.counters.truncated_track_samples += 1;
      }
    }
    for (const [key, track] of this.active)
      if (!seen.has(key) && frame.timestamp - track.last_at > this.options.gapMs)
        this.finalize(key);
    this.enforceBounds();
    if (frame.timestamp - this.lastCoincidenceAt >= this.options.coincidenceIntervalMs) {
      this.findCoincidences(); this.lastCoincidenceAt = frame.timestamp;
    }
    this.maybePersist();
    return true;
  }

  finalize(key) {
    const track = this.active.get(key);
    if (!track) return;
    this.active.delete(key);
    if (this.eligible(track)) {
      this.retained.push(publicTrack(track));
      this._dirty = true;
    }
  }

  sameSiteEvidence(left, right) {
    if (!left.transmitter_site || left.transmitter_site !== right.transmitter_site) return null;
    const delayResidualKm = Math.abs(left.median_delay_km - right.median_delay_km);
    const normalizedLeft = left.median_doppler_hz / left.frequency_hz;
    const normalizedRight = right.median_doppler_hz / right.frequency_hz;
    const referenceFrequency = Math.min(left.frequency_hz, right.frequency_hz);
    const dopplerResidualHz = Math.abs(normalizedLeft - normalizedRight) * referenceFrequency;
    return {delay_residual_km: delayResidualKm,
      frequency_normalized_doppler_residual_hz: dopplerResidualHz,
      consistent: delayResidualKm <= this.options.sameSiteDelayToleranceKm &&
        dopplerResidualHz <= this.options.sameSiteNormalizedDopplerToleranceHz};
  }

  findCoincidences() {
    const tracks = [...this.retained, ...[...this.active.values()]
      // Coincidence formation needs summary statistics, not another deep copy
      // of every retained IQ-derived sample on every one-second pass.
      .filter(track => this.eligible(track)).map(track => publicTrack(track, false))]
      .sort((left, right) => right.last_at - left.last_at)
      .slice(0, this.options.maximumCandidateTracks);
    // The former implementation scanned every event and every event track key
    // for every candidate pair.  At the documented bounds that was millions of
    // string comparisons per second and could starve the API event loop.  Build
    // the inverse index once, then preserve the same connected-component merge
    // semantics with constant-time lookups.
    const eventByTrackKey = new Map();
    const eventOrder = new Map();
    for (let index = 0; index < this.events.length; index += 1) {
      const event = this.events[index];
      eventOrder.set(event, index);
      for (const key of event.track_keys || []) eventByTrackKey.set(key, event);
    }
    const eventSets = new Map();
    const sameSitePairsMap = new Map();
    const touched = new Set();
    const removedEvents = new Set();
    const sameSitePairsFor = event => {
      let pairs = sameSitePairsMap.get(event);
      if (!pairs) {
        pairs = new Set();
        for (const item of event.same_site_consistency || []) {
          if (Array.isArray(item?.channels) && item.channels.length >= 2)
            pairs.add(sameSitePairKey(item.channels[0], item.channels[1]));
        }
        sameSitePairsMap.set(event, pairs);
      }
      return pairs;
    };
    const stateFor = event => {
      let state = eventSets.get(event);
      if (!state) {
        state = {
          trackKeys: new Set(event.track_keys || []),
          channels: new Set(event.channels || []),
          sites: new Set((event.distinct_transmitter_sites || []).filter(Boolean)),
        };
        eventSets.set(event, state);
      }
      return state;
    };
    const preferredMergeTarget = (first, second) => {
      const firstAssessed = this.assessments.has(first.event_id);
      const secondAssessed = this.assessments.has(second.event_id);
      if (firstAssessed !== secondAssessed) return firstAssessed ? [first, second] : [second, first];
      const firstCreated = finite(first.created_at) ? first.created_at : Infinity;
      const secondCreated = finite(second.created_at) ? second.created_at : Infinity;
      if (firstCreated !== secondCreated) return firstCreated < secondCreated ? [first, second] : [second, first];
      const firstOrd = eventOrder.get(first) ?? Infinity;
      const secondOrd = eventOrder.get(second) ?? Infinity;
      return firstOrd <= secondOrd ? [first, second] : [second, first];
    };
    const mergeEvents = (event, other) => {
      if (!other || event === other) return event;
      const targetState = stateFor(event);
      const targetSameSite = sameSitePairsFor(event);
      const otherState = eventSets.get(other);
      const otherKeys = otherState ? otherState.trackKeys : (other.track_keys || []);
      const otherChannels = otherState ? otherState.channels : (other.channels || []);
      const otherSites = otherState ? otherState.sites : (other.distinct_transmitter_sites || []);
      for (const key of otherKeys) {
        targetState.trackKeys.add(key);
        eventByTrackKey.set(key, event);
      }
      for (const channel of otherChannels) targetState.channels.add(channel);
      for (const site of otherSites) if (site) targetState.sites.add(site);
      for (const item of other.same_site_consistency || []) {
        if (!Array.isArray(item?.channels) || item.channels.length < 2) continue;
        const pairKey = sameSitePairKey(item.channels[0], item.channels[1]);
        if (!targetSameSite.has(pairKey)) {
          targetSameSite.add(pairKey);
          event.same_site_consistency.push(item);
        }
      }
      if (this.assessments.has(other.event_id)) {
        if (!this.assessments.has(event.event_id)) {
          const transferred = {...this.assessments.get(other.event_id), event_id: event.event_id};
          this.assessments.set(event.event_id, transferred);
        }
        if (other.event_id !== event.event_id) this.assessments.delete(other.event_id);
      }
      removedEvents.add(other);
      touched.delete(other);
      eventSets.delete(other);
      sameSitePairsMap.delete(other);
      touched.add(event);
      return event;
    };
    for (let leftIndex = 0; leftIndex < tracks.length; leftIndex += 1)
      for (let rightIndex = leftIndex + 1; rightIndex < tracks.length; rightIndex += 1) {
        const left = tracks[leftIndex], right = tracks[rightIndex];
        if (left.channel === right.channel ||
            left.last_at + this.options.coincidenceSlopMs < right.started_at ||
            right.last_at + this.options.coincidenceSlopMs < left.started_at) continue;
        const sameSite = this.sameSiteEvidence(left, right);
        if (sameSite && !sameSite.consistent) continue;
        const leftEvent = eventByTrackKey.get(left.track_key);
        const rightEvent = eventByTrackKey.get(right.track_key);
        if (leftEvent && leftEvent === rightEvent) {
          // Both tracks are already members of this connected component. Avoid
          // copying event.track_keys on every pair inside the O(N^2) loop.
          if (sameSite) {
            const pairs = sameSitePairsFor(leftEvent);
            const pairKey = sameSitePairKey(left.channel, right.channel);
            if (!pairs.has(pairKey)) {
              pairs.add(pairKey);
              leftEvent.same_site_consistency.push({channels: [left.channel, right.channel], ...sameSite});
              leftEvent.updated_at = this.now();
              this._dirty = true;
            }
          }
          continue;
        }
        let event = leftEvent || rightEvent;
        if (!event) {
          event = {event_id: eventId([left.track_key, right.track_key]),
            created_at: this.now(), updated_at: this.now(),
            status: 'radar-only-candidate', truth_used_for_selection: false,
            track_keys: [], channels: [], distinct_transmitter_sites: [],
            same_site_consistency: []};
          eventOrder.set(event, this.events.length);
          this.events.push(event);
        } else if (leftEvent && rightEvent && leftEvent !== rightEvent) {
          const [keeper, absorbed] = preferredMergeTarget(leftEvent, rightEvent);
          event = mergeEvents(keeper, absorbed);
        }
        const state = stateFor(event);
        event.updated_at = this.now();
        state.trackKeys.add(left.track_key);
        state.trackKeys.add(right.track_key);
        state.channels.add(left.channel);
        state.channels.add(right.channel);
        if (left.transmitter_site) state.sites.add(left.transmitter_site);
        if (right.transmitter_site) state.sites.add(right.transmitter_site);
        eventByTrackKey.set(left.track_key, event);
        eventByTrackKey.set(right.track_key, event);
        if (sameSite) {
          const pairs = sameSitePairsFor(event);
          const pairKey = sameSitePairKey(left.channel, right.channel);
          if (!pairs.has(pairKey)) {
            pairs.add(pairKey);
            event.same_site_consistency.push({channels: [left.channel, right.channel], ...sameSite});
          }
        }
        touched.add(event);
        this._dirty = true;
      }
    if (removedEvents.size) {
      this.events = this.events.filter(event => !removedEvents.has(event));
    }
    for (const event of touched) {
      const state = eventSets.get(event);
      if (!state) continue;
      event.track_keys = [...state.trackKeys];
      event.channels = [...state.channels];
      event.distinct_transmitter_sites = [...state.sites];
      event.evidence_class = event.distinct_transmitter_sites.length >= 2 ?
        'multiple-distinct-bistatic-geometries' : 'co-sited-frequency-corroboration';
    }
    this.enforceBounds(new Set(tracks.map(track => track.track_key)));
  }

  attachTruthAssessment(eventIdValue, assessment) {
    if (!this.events.some(event => event.event_id === eventIdValue)) return false;
    const row = {event_id: eventIdValue, assessed_at: this.now(),
      role: 'post-inference-evaluation-only', assessment: clone(assessment)};
    this.assessments.set(eventIdValue, row); this._dirty = true; this.maybePersist(true); return true;
  }

  enforceBounds(protectedKeys = null) {
    while (this.active.size > this.options.maximumActiveTracks) {
      const oldest = [...this.active.entries()].sort((a, b) => a[1].last_at - b[1].last_at)[0];
      this.active.delete(oldest[0]); this.counters.evicted_active_tracks += 1;
    }
    while (this.retained.length > this.options.maximumRetainedTracks) {
      this.retained.shift(); this.counters.evicted_retained_tracks += 1;
    }
    const sampleCount = () => this.retained.reduce((sum, track) => sum + track.samples.length, 0) +
      [...this.active.values()].reduce((sum, track) => sum + track.samples.length, 0);
    while (this.retained.length && sampleCount() > this.options.maximumTotalSamples) {
      this.retained.shift(); this.counters.evicted_retained_tracks += 1;
    }
    while (this.active.size && sampleCount() > this.options.maximumTotalSamples) {
      const oldest = [...this.active.entries()].sort((a, b) => a[1].last_at - b[1].last_at)[0];
      this.active.delete(oldest[0]); this.counters.evicted_active_tracks += 1;
    }
    while (this.events.length > this.options.maximumEvents) {
      const removed = this.events.shift(); this.assessments.delete(removed.event_id);
      this.counters.evicted_events += 1;
    }
    const maxTrackKeysPerEvent = Number.isInteger(this.options.maximumTrackKeysPerEvent) &&
      this.options.maximumTrackKeysPerEvent >= 2 ?
      this.options.maximumTrackKeysPerEvent : DEFAULTS.maximumTrackKeysPerEvent;
    let resolvedProtected = protectedKeys;
    const getProtected = () => {
      if (resolvedProtected !== null) return resolvedProtected;
      resolvedProtected = new Set();
      for (const track of this.active.values()) resolvedProtected.add(track.key);
      const topRetained = this.retained
        .slice()
        .sort((left, right) => right.last_at - left.last_at)
        .slice(0, this.options.maximumCandidateTracks);
      for (const track of topRetained) resolvedProtected.add(track.track_key);
      return resolvedProtected;
    };
    for (const event of this.events) {
      if (!Array.isArray(event?.track_keys) || event.track_keys.length <= maxTrackKeysPerEvent) continue;
      const prot = getProtected();
      // Deduplicate legacy duplicate keys (keeping latest occurrence) before
      // measuring excess so duplicates cannot displace distinct retained keys.
      const deduped = [];
      const seenKey = new Set();
      for (let index = event.track_keys.length - 1; index >= 0; index -= 1) {
        const key = event.track_keys[index];
        if (seenKey.has(key)) continue;
        seenKey.add(key);
        deduped.push({key, index, ts: trackKeyTimestamp(key), protected: prot.has(key) ? 1 : 0});
      }
      deduped.reverse();
      if (deduped.length <= maxTrackKeysPerEvent) {
        if (deduped.length !== event.track_keys.length) {
          event.track_keys = deduped.map(item => item.key);
          this._dirty = true;
        }
        continue;
      }
      const excess = deduped.length - maxTrackKeysPerEvent;
      deduped.sort((left, right) =>
        (left.protected - right.protected) || (left.ts - right.ts) || (left.index - right.index));
      const kept = deduped.slice(-maxTrackKeysPerEvent).sort((left, right) => left.index - right.index);
      event.track_keys = kept.map(item => item.key);
      this.counters.evicted_event_track_keys += excess;
      this._dirty = true;
    }
  }

  snapshot({includeSamples = false} = {}) {
    const tracks = [...this.retained, ...[...this.active.values()]
      .filter(track => this.eligible(track)).map(track => publicTrack(track, includeSamples))];
    const compact = track => {
      if (includeSamples) return clone(track);
      const {samples: _omit, ...rest} = track;
      return clone(rest);
    };
    return {schema: 'vectorwarp-suspicious-track-ledger-v1',
      selection_policy: 'truth-blind-radar-kinematics-and-cross-illuminator-consistency',
      decision_effect: 'observation-only', bounds: clone(this.options),
      counters: clone(this.counters), active_track_lifecycles: this.active.size,
      retained_tracks: tracks.map(compact), events: clone(this.events),
      assessments: clone([...this.assessments.values()])};
  }

  serializeForDisk() {
    const encodeTrack = track => ({...track, samples: encodeTrackSamples(track.samples)});
    const buildPayload = () => {
      const tracks = [];
      for (let i = 0; i < this.retained.length; ++i) tracks.push(encodeTrack(this.retained[i]));
      for (const track of this.active.values())
        if (this.eligible(track)) tracks.push(encodeTrack(publicTrack(track, true)));
      return `${JSON.stringify({schema: 'vectorwarp-suspicious-track-ledger-v1',
        sample_format: 'tuple-v1', sample_fields: SAMPLE_FIELDS,
        selection_policy: 'truth-blind-radar-kinematics-and-cross-illuminator-consistency',
        decision_effect: 'observation-only', bounds: this.options,
        counters: this.counters, active_track_lifecycles: this.active.size,
        retained_tracks: tracks, events: this.events,
        assessments: [...this.assessments.values()]})}\n`;
    };
    let serialized = buildPayload();
    while (Buffer.byteLength(serialized) > this.options.maximumFileBytes &&
        (this.retained.length || this.active.size)) {
      if (this.retained.length) {
        this.retained.shift(); this.counters.evicted_retained_tracks += 1;
      } else {
        const oldest = [...this.active.entries()]
          .sort((a, b) => a[1].last_at - b[1].last_at)[0];
        this.active.delete(oldest[0]); this.counters.evicted_active_tracks += 1;
      }
      serialized = buildPayload();
    }
    return serialized;
  }

  maybePersist(force = false) {
    if (!this.filename || this.closed) return;
    if (!force && (!this._dirty || this._persisting ||
        this.now() - this.lastPersistAt < this.options.persistIntervalMs)) return;
    if (!force && fs.promises?.writeFile) {
      this._persisting = true;
      this._dirty = false;
      this.lastPersistAt = this.now();
      let serialized;
      try { serialized = this.serializeForDisk(); }
      catch (_) { this._persisting = false; this.counters.persistence_errors += 1; return; }
      const temporary = `${this.filename}.${process.pid}.bg.tmp`;
      void (async () => {
        try {
          await fs.promises.mkdir(path.dirname(this.filename), {recursive: true});
          await fs.promises.writeFile(temporary, serialized, {encoding: 'utf8', mode: 0o600});
          if (this.closed) { await fs.promises.rm(temporary, {force: true}).catch(() => {}); return; }
          await fs.promises.rename(temporary, this.filename);
        } catch (_) { this.counters.persistence_errors += 1; }
        finally { this._persisting = false; }
      })();
      return;
    }
    try {
      fs.mkdirSync(path.dirname(this.filename), {recursive: true});
      const temporary = `${this.filename}.${process.pid}.tmp`;
      const serialized = this.serializeForDisk();
      fs.writeFileSync(temporary, serialized,
        {encoding: 'utf8', mode: 0o600});
      fs.renameSync(temporary, this.filename);
      this.lastPersistAt = this.now();
      this._dirty = false;
    } catch (_) { this.counters.persistence_errors += 1; }
  }

  close() {
    if (this.closed) return;
    for (const key of [...this.active.keys()]) this.finalize(key);
    this.findCoincidences(); this.maybePersist(true); this.closed = true;
  }
}

module.exports = {SuspiciousTrackLedger, DEFAULTS};
