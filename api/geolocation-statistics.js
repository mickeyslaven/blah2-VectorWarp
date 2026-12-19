'use strict';

const fs = require('fs');
const path = require('path');

const HOUR_MS = 3600 * 1000;
const HORIZ_BINS_KM = Object.freeze([0.25, 0.5, 1.0, 2.0, 3.5, 5.0, 10.0, 25.0, 50.0, Infinity]);
const ALT_BINS_M = Object.freeze([50, 100, 250, 500, 1000, 2000, 5000, 10000, Infinity]);
const KNOWN_REASONS = Object.freeze([
  'mutually-exclusive-contributor-branches',
  'outside-aircraft-envelope',
  'kinematically-inconsistent-doppler',
  'ill-conditioned-or-unbounded-uncertainty',
  'incomplete-bounded-search',
  'no-certified-bounded-motion-continuation',
  'unverified-evidence-lineage',
  'other',
]);
const ACTIVE_STATES = new Set(['FUSED_ACTIVE', 'FUSED_HORIZONTAL_ACTIVE']);
const COAST_STATES = new Set(['FUSED_COASTING', 'FUSED_HORIZONTAL_COASTING']);
const VALID_TRACK_TARGET_KINDS = new Set(['operational-fused-tracks']);

const finite = v => typeof v === 'number' && Number.isFinite(v);
let tmpSeq = 0;

function emptyBucket(hourIndex) {
  return {
    hour: hourIndex,
    frames: 0,
    frames_active_3d: 0,
    frames_active_horizontal: 0,
    frames_coasting: 0,
    frames_candidate: 0,
    frames_env_truncated: 0,
    frames_hyp_truncated: 0,
    confirmed_tracks_started: 0,
    confirmed_3d_tracks_started: 0,
    confirmed_horizontal_tracks_started: 0,
    confirmed_4plus_site_tracks_started: 0,
    multi_frame_branch_promotions: 0,
    sup4_hypotheses: 0,
    resolved_hypotheses: 0,
    rejections: {},
    val_frames: 0,
    val_matched_tracks: 0,
    val_unmatched_tracks: 0,
    val_horiz_sum_km: 0,
    val_horiz_count: 0,
    val_horiz_bins: new Array(HORIZ_BINS_KM.length).fill(0),
    val_alt_sum_m: 0,
    val_alt_count: 0,
    val_alt_bins: new Array(ALT_BINS_M.length).fill(0),
  };
}

function binIndex(edges, value) {
  for (let i = 0; i < edges.length; i += 1) if (value <= edges[i]) return i;
  return edges.length - 1;
}

function approxQuantileFromBins(counts, edges, q) {
  const total = counts.reduce((s, c) => s + c, 0);
  if (!total) return {value: null, overflow: false};
  const target = Math.ceil(total * q);
  let acc = 0;
  for (let i = 0; i < counts.length; i += 1) {
    acc += counts[i];
    if (acc >= target) {
      if (Number.isFinite(edges[i])) return {value: edges[i], overflow: false};
      return {value: null, overflow: true};
    }
  }
  return {value: null, overflow: false};
}

class GeolocationStatistics {
  constructor({stateFile = null, windowHours = 24, flushIntervalMs = 60000} = {}) {
    this.stateFile = stateFile || null;
    this.windowHours = Math.max(1, Math.min(48, Math.floor(Number(windowHours) || 24)));
    this.flushIntervalMs = Math.max(5000, Number(flushIntervalMs) || 60000);
    this.buckets = new Map();
    this.seenConfirmedTrackKeys = new Set();
    this.lastRecordedFrameKey = null;
    this.dirty = false;
    this.flushing = false;
    this.lastFlushAt = 0;
    this.updatedAt = null;
    if (this.stateFile) this._load();
  }

  _load() {
    try {
      if (!fs.existsSync(this.stateFile)) return;
      const parsed = JSON.parse(fs.readFileSync(this.stateFile, 'utf8'));
      if (parsed?.schema !== 'vectorwarp-multichannel-geolocation-state-v1' || !Array.isArray(parsed.buckets)) return;
      for (const b of parsed.buckets) {
        if (!Number.isInteger(b?.hour)) continue;
        const clean = emptyBucket(b.hour);
        for (const k of Object.keys(clean)) {
          if (k === 'rejections' && b.rejections && typeof b.rejections === 'object') {
            for (const rk of KNOWN_REASONS) if (finite(b.rejections[rk])) clean.rejections[rk] = Math.max(0, Math.floor(b.rejections[rk]));
          } else if (Array.isArray(clean[k]) && Array.isArray(b[k]) && b[k].length === clean[k].length) {
            clean[k] = b[k].map(v => finite(v) ? Math.max(0, Math.floor(v)) : 0);
          } else if (finite(b[k])) {
            clean[k] = Math.max(0, b[k]);
          }
        }
        this.buckets.set(clean.hour, clean);
      }
      if (finite(parsed.updated_at)) {
        this.updatedAt = parsed.updated_at;
        this._prune(parsed.updated_at);
      }
    } catch (_) {
      // Ignore corrupt or missing optional state file cleanly.
    }
  }

  _prune(now) {
    const curHour = Math.floor(now / HOUR_MS);
    const minHour = curHour - this.windowHours + 1;
    for (const hr of this.buckets.keys()) {
      if (hr < minHour || hr > curHour + 1) this.buckets.delete(hr);
    }
  }

  _bucket(now) {
    this._prune(now);
    const hr = Math.floor(now / HOUR_MS);
    let b = this.buckets.get(hr);
    if (!b) { b = emptyBucket(hr); this.buckets.set(hr, b); }
    return b;
  }

  record(result, adsbValidation = null, now = Date.now()) {
    if (!result || result.available !== true) return false;
    // H5: Deduplicate repeated calls for the same snapshot/timestamp.
    const frameKey = `${result.key ?? ''}:${result.timestamp ?? ''}`;
    if (frameKey !== ':' && frameKey === this.lastRecordedFrameKey) {
      if (adsbValidation) this.recordValidation(adsbValidation, now);
      return false;
    }
    this.lastRecordedFrameKey = frameKey;

    // H5: Bucket and prune strictly by monotonic/wall-clock receipt time `now`
    // (never prune live 24h history by an untrusted or historical replay `result.timestamp`).
    const receiptMs = finite(now) && now > 0 ? now : Date.now();
    const b = this._bucket(receiptMs);
    b.frames += 1;
    if (result.envelope_computation?.truncated === true) b.frames_env_truncated += 1;
    if (result.computation?.truncated === true) b.frames_hyp_truncated += 1;

    let has3d = false, hasHoriz = false, hasCoast = false, hasCand = false;
    for (const t of (result.tracks || [])) {
      const st = t?.state;
      if (st === 'FUSED_ACTIVE') has3d = true;
      else if (st === 'FUSED_HORIZONTAL_ACTIVE') hasHoriz = true;
      else if (COAST_STATES.has(st)) hasCoast = true;
      else if (st === 'FUSED_CANDIDATE') hasCand = true;

      if (ACTIVE_STATES.has(st)) {
        const key = String(t.track_key || t.id || '');
        if (key && !this.seenConfirmedTrackKeys.has(key)) {
          this.seenConfirmedTrackKeys.add(key);
          // M5: FIFO eviction keeps currently coasting tracks from being double-counted.
          while (this.seenConfirmedTrackKeys.size > 512) {
            this.seenConfirmedTrackKeys.delete(this.seenConfirmedTrackKeys.values().next().value);
          }
          b.confirmed_tracks_started += 1;
          if (st === 'FUSED_ACTIVE') b.confirmed_3d_tracks_started += 1;
          else b.confirmed_horizontal_tracks_started += 1;
          if ((t.last_measured_support || t.support || 0) >= 4) b.confirmed_4plus_site_tracks_started += 1;
          if (t.branch_resolution) b.multi_frame_branch_promotions += 1;
        }
      }
    }

    if (has3d) b.frames_active_3d += 1;
    if (hasHoriz) b.frames_active_horizontal += 1;
    if (hasCoast) b.frames_coasting += 1;
    if (hasCand) b.frames_candidate += 1;

    for (const h of (result.hypotheses || [])) {
      if ((h?.support || 0) >= 4) b.sup4_hypotheses += 1;
      if (h?.resolved === true) b.resolved_hypotheses += 1;
      for (const reason of (h?.diagnostic_reasons || [])) {
        const rk = KNOWN_REASONS.includes(reason) ? reason : 'other';
        b.rejections[rk] = (b.rejections[rk] || 0) + 1;
      }
    }

    if (adsbValidation) this._applyValidation(b, adsbValidation);

    this.updatedAt = Math.max(this.updatedAt || 0, receiptMs);
    this.dirty = true;
    if (this.stateFile && receiptMs - this.lastFlushAt >= this.flushIntervalMs) {
      this._scheduleAsyncFlush(receiptMs);
    }
    return true;
  }

  recordValidation(adsbValidation, now = Date.now()) {
    if (!adsbValidation) return false;
    const receiptMs = finite(now) && now > 0 ? now : Date.now();
    const b = this._bucket(receiptMs);
    const applied = this._applyValidation(b, adsbValidation);
    if (applied) {
      this.updatedAt = Math.max(this.updatedAt || 0, receiptMs);
      this.dirty = true;
      if (this.stateFile && receiptMs - this.lastFlushAt >= this.flushIntervalMs) {
        this._scheduleAsyncFlush(receiptMs);
      }
    }
    return applied;
  }

  _applyValidation(b, adsbValidation) {
    // C1: Match real validateFusionAgainstAdsb() output ('operational-fused-tracks').
    if (!adsbValidation || !VALID_TRACK_TARGET_KINDS.has(adsbValidation.target_kind)) return false;
    if (!finite(adsbValidation.candidate_count) || adsbValidation.candidate_count <= 0) return false;
    b.val_frames += 1;
    b.val_matched_tracks += Math.max(0, Math.floor(adsbValidation.matched_candidates || 0));
    b.val_unmatched_tracks += Math.max(0, Math.floor(adsbValidation.unmatched_candidates || 0));
    for (const m of (adsbValidation.matches || [])) {
      if (finite(m?.error_km) && m.error_km >= 0) {
        b.val_horiz_sum_km += m.error_km;
        b.val_horiz_count += 1;
        b.val_horiz_bins[binIndex(HORIZ_BINS_KM, m.error_km)] += 1;
      }
      if (finite(m?.altitude_error_m) && m.altitude_error_m >= 0) {
        b.val_alt_sum_m += m.altitude_error_m;
        b.val_alt_count += 1;
        b.val_alt_bins[binIndex(ALT_BINS_M, m.altitude_error_m)] += 1;
      }
    }
    return true;
  }

  _serialize(now) {
    this._prune(now);
    return JSON.stringify({
      schema: 'vectorwarp-multichannel-geolocation-state-v1',
      updated_at: this.updatedAt || now,
      window_hours: this.windowHours,
      buckets: [...this.buckets.values()].sort((a, b) => a.hour - b.hour),
    });
  }

  _scheduleAsyncFlush(now) {
    if (!this.stateFile || !this.dirty || this.flushing) return;
    this.flushing = true;
    this.lastFlushAt = now; // M5: always advance backoff so errors never storm disk I/O
    const payload = this._serialize(now);
    this.dirty = false;
    const dir = path.dirname(this.stateFile);
    const tmp = `${this.stateFile}.tmp.${process.pid}.${++tmpSeq}`;
    fs.promises.mkdir(dir, {recursive: true})
      .then(() => fs.promises.writeFile(tmp, payload, {mode: 0o640}))
      .then(() => fs.promises.rename(tmp, this.stateFile))
      .catch(() => {
        this.dirty = true;
        fs.promises.unlink(tmp).catch(() => {});
      })
      .finally(() => { this.flushing = false; });
  }

  flush(now = Date.now()) {
    if (!this.stateFile || (!this.dirty && !this.flushing)) return false;
    const tmp = `${this.stateFile}.tmp.${process.pid}.${++tmpSeq}`;
    try {
      const dir = path.dirname(this.stateFile);
      fs.mkdirSync(dir, {recursive: true});
      fs.writeFileSync(tmp, this._serialize(now), {mode: 0o640});
      fs.renameSync(tmp, this.stateFile);
      this.dirty = false;
      return true;
    } catch (_) {
      try { fs.unlinkSync(tmp); } catch (_e) {}
      return false;
    } finally {
      this.lastFlushAt = now;
    }
  }

  summary(now = Date.now()) {
    this._prune(now);
    const list = [...this.buckets.values()].sort((a, b) => a.hour - b.hour);
    const totals = {
      frames_evaluated: 0,
      frames_active_3d: 0,
      frames_active_horizontal: 0,
      frames_coasting: 0,
      frames_candidate: 0,
      frames_env_truncated: 0,
      frames_hyp_truncated: 0,
      confirmed_tracks_started: 0,
      confirmed_3d_tracks_started: 0,
      confirmed_horizontal_tracks_started: 0,
      confirmed_4plus_site_tracks_started: 0,
      multi_frame_branch_promotions: 0,
      sup4_hypotheses: 0,
      resolved_hypotheses: 0,
    };
    const rejections = {};
    const hBins = new Array(HORIZ_BINS_KM.length).fill(0);
    const aBins = new Array(ALT_BINS_M.length).fill(0);
    let valFrames = 0, valMatched = 0, valUnmatched = 0, hSum = 0, hCnt = 0, aSum = 0, aCnt = 0;

    for (const b of list) {
      totals.frames_evaluated += b.frames;
      totals.frames_active_3d += b.frames_active_3d;
      totals.frames_active_horizontal += b.frames_active_horizontal;
      totals.frames_coasting += b.frames_coasting;
      totals.frames_candidate += b.frames_candidate;
      totals.frames_env_truncated += b.frames_env_truncated;
      totals.frames_hyp_truncated += b.frames_hyp_truncated;
      totals.confirmed_tracks_started += b.confirmed_tracks_started;
      totals.confirmed_3d_tracks_started += b.confirmed_3d_tracks_started;
      totals.confirmed_horizontal_tracks_started += b.confirmed_horizontal_tracks_started;
      totals.confirmed_4plus_site_tracks_started += b.confirmed_4plus_site_tracks_started;
      totals.multi_frame_branch_promotions += b.multi_frame_branch_promotions;
      totals.sup4_hypotheses += b.sup4_hypotheses;
      totals.resolved_hypotheses += b.resolved_hypotheses;
      for (const [k, v] of Object.entries(b.rejections || {})) rejections[k] = (rejections[k] || 0) + v;
      valFrames += b.val_frames;
      valMatched += b.val_matched_tracks;
      valUnmatched += b.val_unmatched_tracks;
      hSum += b.val_horiz_sum_km;
      hCnt += b.val_horiz_count;
      aSum += b.val_alt_sum_m;
      aCnt += b.val_alt_count;
      for (let i = 0; i < hBins.length; i += 1) hBins[i] += b.val_horiz_bins[i] || 0;
      for (let i = 0; i < aBins.length; i += 1) aBins[i] += b.val_alt_bins[i] || 0;
    }

    const totalValObs = valMatched + valUnmatched;
    const hp50 = approxQuantileFromBins(hBins, HORIZ_BINS_KM, 0.5);
    const hp90 = approxQuantileFromBins(hBins, HORIZ_BINS_KM, 0.9);
    const ap50 = approxQuantileFromBins(aBins, ALT_BINS_M, 0.5);
    const ap90 = approxQuantileFromBins(aBins, ALT_BINS_M, 0.9);

    return {
      schema: 'vectorwarp-multichannel-geolocation-statistics-v1',
      window_hours: this.windowHours,
      retained_hours: list.length,
      started_at: list.length ? list[0].hour * HOUR_MS : null,
      updated_at: this.updatedAt,
      totals,
      adsb_validation: {
        held_out_truth: true,
        validated_frames: valFrames,
        matched_track_observations: valMatched,
        unmatched_track_observations: valUnmatched,
        match_rate: totalValObs ? Number((valMatched / totalValObs).toFixed(4)) : null,
        mean_horizontal_error_km: hCnt ? Number((hSum / hCnt).toFixed(3)) : null,
        approx_p50_horizontal_error_km: hp50.value,
        approx_p90_horizontal_error_km: hp90.value,
        horizontal_quantile_overflow: hp50.overflow || hp90.overflow,
        mean_altitude_error_m: aCnt ? Math.round(aSum / aCnt) : null,
        approx_p50_altitude_error_m: ap50.value,
        approx_p90_altitude_error_m: ap90.value,
        altitude_quantile_overflow: ap50.overflow || ap90.overflow,
      },
      rejections,
    };
  }
}

module.exports = {GeolocationStatistics, HORIZ_BINS_KM, ALT_BINS_M};
