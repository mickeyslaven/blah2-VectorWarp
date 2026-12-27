'use strict';

// Causal, truth-blind spatial recurrence quarantine for intermittent
// horizontal-only (altitude-unresolved) clutter hotspots in multi-illuminator
// track fusion.
//
// Learns solely from retired, confirmed, publication-qualified horizontal-only
// tracks whose entire measured lifetime stayed confined within a small ENU
// footprint for at least `learnMinActiveDurationSec` without ever resolving 3D
// altitude. Once a site accumulates at least `minEpisodes` genuinely
// time-separated episodes (separated by >= `episodeGapSec` of quiet time)
// within `radiusKm` over `windowSec`, new horizontal-only tracks inside that
// hotspot are held back as FUSED_CANDIDATE only while they remain confined
// within `maxExcursionKm` and below `maxSpeedMps`. Any track that moves outside
// the confinement radius, exceeds `maxSpeedMps`, or resolves 3D altitude is
// immediately and permanently released.

const DEFAULTS = Object.freeze({
  enabled: true,
  learnMinActiveDurationSec: 6.0,
  radiusKm: 0.45,
  maxExcursionKm: 0.35,
  episodeGapSec: 60.0,
  minEpisodes: 3,
  windowSec: 24 * 3600,
  maxSpeedMps: 61.73, // ~120 kt
  maxEpisodes: 512,
});

function finite(value) {
  return typeof value === 'number' && Number.isFinite(value);
}

function isHorizontalOnly(hypothesis) {
  return hypothesis?.horizontal_qualified === true && !hypothesis?.resolved;
}

function enu2d(point) {
  return Array.isArray(point) && finite(point[0]) && finite(point[1]) ? [point[0], point[1]] : null;
}

function velocitySpeedMps(track, hypothesis) {
  let maxMps = 0;
  if (track?.velocityKnown && Array.isArray(track.velocity) && finite(track.velocity[0]) && finite(track.velocity[1])) {
    maxMps = Math.max(maxMps, Math.hypot(track.velocity[0], track.velocity[1]) * 1000);
  }
  const dk = hypothesis?.doppler_kinematics;
  if (dk && dk.consistent !== false) {
    if (finite(dk.minimum_plausible_horizontal_speed_m_s) && dk.minimum_plausible_horizontal_speed_m_s >= 0) {
      maxMps = Math.max(maxMps, dk.minimum_plausible_horizontal_speed_m_s);
    } else {
      const horizMps = finite(dk.horizontal_speed_m_s) && dk.horizontal_speed_m_s >= 0 ? dk.horizontal_speed_m_s :
        (Array.isArray(dk.horizontal_velocity_enu_km_s) &&
          finite(dk.horizontal_velocity_enu_km_s[0]) && finite(dk.horizontal_velocity_enu_km_s[1])
          ? Math.hypot(dk.horizontal_velocity_enu_km_s[0], dk.horizontal_velocity_enu_km_s[1]) * 1000 : null);
      const sigmaMps = finite(dk.horizontal_speed_sigma_m_s) && dk.horizontal_speed_sigma_m_s >= 0
        ? dk.horizontal_speed_sigma_m_s
        : (finite(dk.speed_sigma_m_s) && dk.speed_sigma_m_s >= 0 ? dk.speed_sigma_m_s : null);
      if (horizMps !== null && sigmaMps !== null) {
        maxMps = Math.max(maxMps, Math.max(0, horizMps - 3 * sigmaMps));
      }
    }
  }
  return maxMps;
}

class HorizontalClutterQuarantine {
  constructor(options = {}) {
    const cfg = options === false ? {enabled: false} : (options && typeof options === 'object' ? options : {});
    this.enabled = cfg.enabled !== false;
    this.learnMinActiveDurationSec = finite(cfg.learnMinActiveDurationSec) && cfg.learnMinActiveDurationSec > 0
      ? cfg.learnMinActiveDurationSec : DEFAULTS.learnMinActiveDurationSec;
    this.radiusKm = finite(cfg.radiusKm) && cfg.radiusKm > 0 ? cfg.radiusKm : DEFAULTS.radiusKm;
    this.maxExcursionKm = finite(cfg.maxExcursionKm) && cfg.maxExcursionKm > 0
      ? cfg.maxExcursionKm : DEFAULTS.maxExcursionKm;
    this.episodeGapMs = (finite(cfg.episodeGapSec) && cfg.episodeGapSec > 0
      ? cfg.episodeGapSec : DEFAULTS.episodeGapSec) * 1000;
    this.minEpisodes = Number.isInteger(cfg.minEpisodes) && cfg.minEpisodes >= 1
      ? cfg.minEpisodes : DEFAULTS.minEpisodes;
    this.windowMs = (finite(cfg.windowSec) && cfg.windowSec > 0 ? cfg.windowSec : DEFAULTS.windowSec) * 1000;
    this.maxSpeedMps = finite(cfg.maxSpeedMps) && cfg.maxSpeedMps >= 0
      ? cfg.maxSpeedMps : DEFAULTS.maxSpeedMps;
    this.maxEpisodes = Number.isInteger(cfg.maxEpisodes) && cfg.maxEpisodes >= 1
      ? cfg.maxEpisodes : DEFAULTS.maxEpisodes;
    this.episodes = [];
  }

  reset() {
    this.episodes = [];
  }

  initTrackState(track, initPoint, timestamp, brMeta = null) {
    if (!this.enabled || !track) return null;
    const history = Array.isArray(track.motionHistory) ? track.motionHistory : [];
    let origin = enu2d(brMeta?.origin_enu);
    let birthTs = finite(brMeta?.birth_timestamp) ? brMeta.birth_timestamp : (finite(timestamp) ? timestamp : null);
    for (const obs of history) {
      const pt = enu2d(obs?.point) || enu2d(obs?.center);
      if (pt && !origin) origin = pt;
      if (finite(obs?.timestamp) && (birthTs === null || obs.timestamp < birthTs)) birthTs = obs.timestamp;
    }
    const current = enu2d(initPoint);
    if (!origin) origin = current;
    let maxExcursionKm = finite(brMeta?.max_excursion_km) && brMeta.max_excursion_km >= 0 ? brMeta.max_excursion_km : 0;
    if (origin) {
      for (const obs of history) {
        const pt = enu2d(obs?.point) || enu2d(obs?.center);
        if (!pt) continue;
        const d = Math.hypot(pt[0] - origin[0], pt[1] - origin[1]);
        if (finite(d) && d > maxExcursionKm) maxExcursionKm = d;
      }
      if (current) {
        const d = Math.hypot(current[0] - origin[0], current[1] - origin[1]);
        if (finite(d) && d > maxExcursionKm) maxExcursionKm = d;
      }
    }
    const state = {
      originEnu: origin,
      birthTimestamp: birthTs,
      lastActiveTimestamp: finite(timestamp) ? timestamp : birthTs,
      maxExcursionKm,
      ever3d: !isHorizontalOnly(track.hypothesis),
      everFast: velocitySpeedMps(track, track.hypothesis) > this.maxSpeedMps,
      everConfirmed: Boolean(track.confirmed),
      everQualified: false,
      recorded: false,
    };
    track.clutterState = state;
    return state;
  }

  updateTrackMeasurement(track, point, hypothesis, timestamp) {
    if (!this.enabled || !track) return;
    const cs = track.clutterState || this.initTrackState(track, point, timestamp);
    if (!cs) return;
    if (!isHorizontalOnly(hypothesis)) cs.ever3d = true;
    if (track.confirmed) cs.everConfirmed = true;
    if (velocitySpeedMps(track, hypothesis) > this.maxSpeedMps) cs.everFast = true;
    const pt = enu2d(point);
    if (pt) {
      if (!cs.originEnu) cs.originEnu = pt;
      const d = Math.hypot(pt[0] - cs.originEnu[0], pt[1] - cs.originEnu[1]);
      if (finite(d) && d > cs.maxExcursionKm) cs.maxExcursionKm = d;
    }
    if (finite(timestamp)) {
      if (cs.birthTimestamp === null || timestamp < cs.birthTimestamp) cs.birthTimestamp = timestamp;
      if (cs.lastActiveTimestamp === null || timestamp > cs.lastActiveTimestamp) cs.lastActiveTimestamp = timestamp;
    }
  }

  observePublicationQualification(track, qualified) {
    if (!this.enabled || !track?.clutterState) return;
    if (track.confirmed && qualified === true) track.clutterState.everQualified = true;
  }

  prune(nowMs) {
    if (!finite(nowMs) || !this.episodes.length) return;
    const minTs = nowMs - this.windowMs;
    let write = 0;
    for (let i = 0; i < this.episodes.length; i += 1) {
      const ep = this.episodes[i];
      if (ep.lastTimestamp >= minTs && ep.firstTimestamp <= nowMs) {
        this.episodes[write++] = ep;
      }
    }
    this.episodes.length = write;
  }

  recordRetiredTrack(track, nowMs) {
    if (!this.enabled || !track?.clutterState) return false;
    const cs = track.clutterState;
    if (cs.recorded) return false;
    cs.recorded = true;
    if (track.confirmed) cs.everConfirmed = true;
    if (!cs.everConfirmed || !cs.everQualified || cs.ever3d || cs.everFast || !cs.originEnu) return false;
    if (!finite(cs.maxExcursionKm) || cs.maxExcursionKm > this.maxExcursionKm) return false;
    if (!finite(cs.birthTimestamp) || !finite(cs.lastActiveTimestamp)) return false;
    const activeSpanSec = (cs.lastActiveTimestamp - cs.birthTimestamp) / 1000;
    if (!finite(activeSpanSec) || activeSpanSec < this.learnMinActiveDurationSec) return false;

    const lastPt = enu2d(track.point) || cs.originEnu;
    const east = (cs.originEnu[0] + lastPt[0]) / 2;
    const north = (cs.originEnu[1] + lastPt[1]) / 2;
    const epStart = cs.birthTimestamp;
    const epEnd = cs.lastActiveTimestamp;
    const refNow = finite(nowMs) ? Math.max(nowMs, epEnd) : epEnd;
    this.prune(refNow);
    if (refNow - epEnd > this.windowMs) return false;

    // Merge into an existing burst episode when the quiet gap between them is
    // < episodeGapMs so a single continuous or intermittent burst never splits
    // into multiple episodes.
    for (let i = this.episodes.length - 1; i >= 0; i -= 1) {
      const ep = this.episodes[i];
      if (Math.hypot(east - ep.east, north - ep.north) > this.radiusKm) continue;
      if (epStart < ep.lastTimestamp + this.episodeGapMs && epEnd > ep.firstTimestamp - this.episodeGapMs) {
        if (epStart < ep.firstTimestamp) ep.firstTimestamp = epStart;
        if (epEnd > ep.lastTimestamp) ep.lastTimestamp = epEnd;
        return false;
      }
    }
    this.episodes.push({east, north, firstTimestamp: epStart, lastTimestamp: epEnd});
    while (this.episodes.length > this.maxEpisodes) {
      let oldestIdx = 0;
      for (let i = 1; i < this.episodes.length; i += 1) {
        if (this.episodes[i].lastTimestamp < this.episodes[oldestIdx].lastTimestamp) oldestIdx = i;
      }
      this.episodes.splice(oldestIdx, 1);
    }
    return true;
  }

  countEpisodesNear(east, north, nowMs) {
    if (!this.enabled || !finite(east) || !finite(north) || !finite(nowMs)) return 0;
    this.prune(nowMs);
    if (!this.episodes.length) return 0;
    const matches = [];
    for (let i = 0; i < this.episodes.length; i += 1) {
      const ep = this.episodes[i];
      if (ep.firstTimestamp > nowMs || nowMs - ep.lastTimestamp > this.windowMs) continue;
      if (Math.hypot(east - ep.east, north - ep.north) <= this.radiusKm) {
        matches.push(ep);
      }
    }
    if (!matches.length) return 0;
    matches.sort((a, b) => (a.firstTimestamp - b.firstTimestamp) || (a.lastTimestamp - b.lastTimestamp));
    let count = 0;
    let lastEnd = -Infinity;
    for (let i = 0; i < matches.length; i += 1) {
      if (matches[i].firstTimestamp - lastEnd >= this.episodeGapMs) {
        count += 1;
        lastEnd = matches[i].lastTimestamp;
      } else if (matches[i].lastTimestamp > lastEnd) {
        lastEnd = matches[i].lastTimestamp;
      }
    }
    return count;
  }

  shouldQuarantine(track, measuredPoint, effSpeedKmS, nowMs) {
    if (!this.enabled || !track?.clutterState) return {quarantined: false, episodes: 0};
    const cs = track.clutterState;
    if (cs.ever3d || cs.everFast || !isHorizontalOnly(track.hypothesis) || !cs.originEnu) {
      return {quarantined: false, episodes: 0};
    }
    const pt = enu2d(measuredPoint);
    if (!pt) return {quarantined: false, episodes: 0};
    const liveExcursionKm = Math.hypot(pt[0] - cs.originEnu[0], pt[1] - cs.originEnu[1]);
    if (!finite(liveExcursionKm) || Math.max(cs.maxExcursionKm, liveExcursionKm) > this.maxExcursionKm) {
      return {quarantined: false, episodes: 0};
    }
    if ((track.velocityKnown && finite(effSpeedKmS) && effSpeedKmS * 1000 > this.maxSpeedMps) ||
        velocitySpeedMps(track, track.hypothesis) > this.maxSpeedMps) {
      cs.everFast = true;
      return {quarantined: false, episodes: 0};
    }
    const episodes = this.countEpisodesNear(pt[0], pt[1], nowMs);
    return {quarantined: episodes >= this.minEpisodes, episodes};
  }

  summary(nowMs, suppressedCount = 0) {
    if (finite(nowMs)) this.prune(nowMs);
    return {
      enabled: this.enabled,
      learned_episodes: this.episodes.length,
      suppressed_tracks: suppressedCount,
      min_episodes: this.minEpisodes,
      learn_min_active_seconds: this.learnMinActiveDurationSec,
      radius_km: this.radiusKm,
      max_excursion_km: this.maxExcursionKm,
      episode_gap_seconds: this.episodeGapMs / 1000,
      max_speed_m_s: this.maxSpeedMps,
      window_seconds: this.windowMs / 1000,
    };
  }
}

module.exports = {HorizontalClutterQuarantine, DEFAULTS};
