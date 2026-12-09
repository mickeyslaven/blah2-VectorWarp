// Shared evaluation-only interval mathematics for the API and statistics view.
// ADS-B identifies the denominator; none of these values feed radar inference.
(function(root, factory) {
  if (typeof module !== 'undefined' && module.exports) module.exports = factory();
  else root.VectorWarpMeasuredCoverage = factory();
})(typeof globalThis !== 'undefined' ? globalThis : this, function() {
  'use strict';
  const valid = interval => Array.isArray(interval) && interval.length === 2 &&
    typeof interval[0] === 'number' && typeof interval[1] === 'number' &&
    Number.isFinite(interval[0]) && Number.isFinite(interval[1]) && interval[1] > interval[0];
  function intervalsEqual(a, b) {
    if (a === b) return true;
    if (!Array.isArray(a) || !Array.isArray(b) || a.length !== b.length) return false;
    for (let i = 0; i < a.length; ++i)
      if (a[i][0] !== b[i][0] || a[i][1] !== b[i][1]) return false;
    return true;
  }
  function unionValidated(list) {
    const n = list.length;
    if (n === 0) return [];
    if (n === 1) return [[list[0][0], list[0][1]]];
    let sorted = true;
    for (let i = 1; i < n; ++i) {
      const pa = list[i - 1], ca = list[i];
      if (ca[0] < pa[0] || (ca[0] === pa[0] && ca[1] < pa[1])) { sorted = false; break; }
    }
    const ordered = sorted ? list : [...list].sort((a, b) => a[0] - b[0] || a[1] - b[1]);
    const result = [[ordered[0][0], ordered[0][1]]];
    for (let i = 1; i < n; ++i) {
      const start = ordered[i][0], end = ordered[i][1];
      const last = result[result.length - 1];
      if (start <= last[1]) { if (end > last[1]) last[1] = end; }
      else result.push([start, end]);
    }
    return result;
  }
  function union(intervals = []) {
    const filtered = [];
    for (let i = 0; i < intervals.length; ++i) {
      const item = intervals[i];
      if (valid(item)) filtered.push(item);
    }
    return unionValidated(filtered);
  }
  // Extend a canonical sorted union in place. Live CPI ingestion normally
  // touches only its tail; temporal support can reach back a few intervals.
  function extendUnion(intervals, additions = []) {
    for (const interval of additions) {
      if (!valid(interval)) continue;
      let [start, end] = interval, lower = 0, upper = intervals.length;
      while (lower < upper) {
        const middle = (lower + upper) >>> 1;
        if (intervals[middle][1] < start) lower = middle + 1;
        else upper = middle;
      }
      let next = lower;
      while (next < intervals.length && intervals[next][0] <= end) {
        start = Math.min(start, intervals[next][0]); end = Math.max(end, intervals[next][1]); ++next;
      }
      intervals.splice(lower, next - lower, [start, end]);
    }
    return intervals;
  }
  function intersect(left, right) {
    const result = []; let i = 0, j = 0;
    while (i < left.length && j < right.length) {
      const start = Math.max(left[i][0], right[j][0]), end = Math.min(left[i][1], right[j][1]);
      if (end > start) result.push([start, end]);
      if (left[i][1] < right[j][1]) ++i; else ++j;
    }
    return result;
  }
  const milliseconds = intervals => intervals.reduce((sum, [start, end]) => sum + end - start, 0);
  const quantile = (sorted, fraction) => sorted.length ? sorted[Math.ceil(sorted.length * fraction) - 1] : null;

  // Lossless wire projection for portrait dashboards. Sparse exposure breaks
  // remain breaks: no time rounding, gap filling, interval sampling or row cap.
  function compactBasis(source) {
    if (source?.version !== 1 || !Array.isArray(source.aircraft)) return source;
    const fields = ['eligible', 'scored', 'measured'];
    const aircraft = new Array(source.aircraft.length);
    for (let r = 0; r < source.aircraft.length; ++r) {
      const row = source.aircraft[r];
      if (!row || !Array.isArray(row.eligible) || !Array.isArray(row.scored) || !Array.isArray(row.measured))
        return source;
      const origin = row.eligible[0]?.[0] ?? row.scored[0]?.[0] ?? row.measured[0]?.[0] ?? 0;
      const encoded = {hex: row.hex, origin};
      for (let f = 0; f < 3; ++f) {
        const field = fields[f];
        const list = row[field];
        if (field === 'scored' && intervalsEqual(list, row.eligible)) {
          encoded.scored = 'eligible'; continue;
        }
        let previous = origin;
        const out = new Array(list.length * 2);
        for (let i = 0; i < list.length; ++i) {
          const item = list[i];
          if (!valid(item)) return source;
          const start = item[0], end = item[1];
          const gap = start - previous, duration = end - start;
          // Preserve IEEE-754 values exactly, including fractional endpoints.
          if (previous + gap !== start || start + duration !== end) return source;
          out[i * 2] = gap; out[i * 2 + 1] = duration; previous = end;
        }
        encoded[field] = out;
      }
      aircraft[r] = encoded;
    }
    return {...source, version: 2, encoding: 'delta-duration-ms-v1', aircraft};
  }

  function expandBasis(source) {
    if (source?.version !== 2 || source.encoding !== 'delta-duration-ms-v1') return source;
    if (!Array.isArray(source.aircraft)) return null;
    const aircraft = [];
    for (const row of source.aircraft) {
      if (!Number.isFinite(row?.origin)) return null;
      const decoded = {hex: row.hex};
      for (const field of ['eligible', 'scored', 'measured']) {
        if (field === 'scored' && row.scored === 'eligible') {
          decoded.scored = decoded.eligible; continue;
        }
        const values = row[field];
        if (!Array.isArray(values) || values.length % 2 || !values.every(Number.isFinite)) return null;
        let previous = row.origin;
        decoded[field] = [];
        for (let index = 0; index < values.length; index += 2) {
          const start = previous + values[index], end = start + values[index + 1];
          if (!valid([start, end])) return null;
          decoded[field].push([start, end]); previous = end;
        }
      }
      aircraft.push(decoded);
    }
    const {encoding, ...metadata} = source;
    return {...metadata, version: 1, aircraft};
  }

  // Lossless per-pass storage encoding matching delta-duration-ms-v1.
  function compactPassCoverage(coverage) {
    if (!coverage || typeof coverage !== 'object') return coverage;
    if (coverage.v === 2) return coverage;
    const {eligible, scored, measured} = coverage;
    if (!Array.isArray(eligible) || !Array.isArray(scored) || !Array.isArray(measured)) return coverage;
    const origin = eligible[0]?.[0] ?? scored[0]?.[0] ?? measured[0]?.[0] ?? 0;
    const encode = list => {
      let previous = origin;
      const out = new Array(list.length * 2);
      for (let i = 0; i < list.length; ++i) {
        const item = list[i];
        if (!valid(item)) return null;
        const start = item[0], end = item[1];
        const gap = start - previous, duration = end - start;
        if (previous + gap !== start || start + duration !== end) return null;
        out[i * 2] = gap; out[i * 2 + 1] = duration; previous = end;
      }
      return out;
    };
    const e = encode(eligible);
    if (!e) return coverage;
    const s = intervalsEqual(scored, eligible) ? 'e' : encode(scored);
    if (s === null) return coverage;
    const m = encode(measured);
    if (!m) return coverage;
    return {v: 2, c: coverage.complete === true, o: origin, e, s, m};
  }

  function expandPassCoverage(coverage) {
    if (!coverage || typeof coverage !== 'object' || coverage.v !== 2) return coverage;
    if (!Number.isFinite(coverage.o)) return null;
    const decode = values => {
      if (!Array.isArray(values) || values.length % 2) return null;
      let previous = coverage.o;
      const out = new Array(values.length / 2);
      for (let i = 0; i < values.length; i += 2) {
        const gap = values[i], dur = values[i + 1];
        if (!Number.isFinite(gap) || !Number.isFinite(dur)) return null;
        const start = previous + gap, end = start + dur;
        if (!valid([start, end])) return null;
        out[i / 2] = [start, end]; previous = end;
      }
      return out;
    };
    const eligible = decode(coverage.e);
    if (!eligible) return null;
    const scored = coverage.s === 'e' ? eligible.map(item => [item[0], item[1]]) : decode(coverage.s);
    if (!scored) return null;
    const measured = decode(coverage.m);
    if (!measured) return null;
    return {complete: coverage.c === true, eligible, scored, measured};
  }

  // Sources carry actual intervals, never additive per-channel percentages or
  // guessed timestamps reconstructed from historical CPI counts.
  // This same union is used for aggregation and compact node transport. Keep
  // the three interval sets separate until the final aggregate: pre-clipping
  // measured time to one channel's scored time would change cross-node unions.
  const HEX_RE = /^[0-9a-f]{6}$/i;
  const COVERAGE_FIELDS = ['eligible', 'scored', 'measured'];
  function unionBasis(sources = [], {from = -Infinity, to = Infinity} = {}) {
    const aircraft = new Map(); let available = sources.length > 0, complete = available, excluded = 0;
    const unbounded = from === -Infinity && to === Infinity;
    for (let s = 0; s < sources.length; ++s) {
      const source = expandBasis(sources[s]);
      if (source?.version !== 1 || !Array.isArray(source.aircraft)) { available = complete = false; continue; }
      if (source.available === false) available = complete = false;
      complete &&= source.complete === true;
      excluded += source.excluded_passes || 0;
      const rows = source.aircraft;
      for (let r = 0; r < rows.length; ++r) {
        const row = rows[r];
        if (!row || !HEX_RE.test(row.hex || '')) { available = complete = false; continue; }
        const hex = row.hex.toLowerCase();
        let value = aircraft.get(hex);
        if (!value) { value = {eligible: [], scored: [], measured: []}; aircraft.set(hex, value); }
        for (let f = 0; f < 3; ++f) {
          const field = COVERAGE_FIELDS[f];
          const list = row[field];
          if (!Array.isArray(list)) { available = complete = false; continue; }
          const dst = value[field];
          for (let i = 0; i < list.length; ++i) {
            const interval = list[i];
            if (!valid(interval)) { available = complete = false; continue; }
            if (unbounded) { dst.push(interval); continue; }
            const start = interval[0] > from ? interval[0] : from;
            const end = interval[1] < to ? interval[1] : to;
            if (Number.isFinite(start) && Number.isFinite(end) && end > start)
              dst.push(start === interval[0] && end === interval[1] ? interval : [start, end]);
          }
        }
      }
    }
    const merged = [];
    for (const [hex, value] of aircraft) {
      const eligible = unionValidated(value.eligible);
      const scored = intervalsEqual(value.scored, value.eligible) ? eligible : unionValidated(value.scored);
      const measured = unionValidated(value.measured);
      merged.push({hex, eligible, scored, measured});
    }
    return {version: 1, available, complete, excluded_passes: excluded, aircraft: merged};
  }
  function aggregate(sources = [], options = {}) {
    const basis = unionBasis(sources, options);
    const {available, complete, excluded_passes: excluded} = basis;
    let eligibleMs = 0, scoredMs = 0, measuredMs = 0; const gaps = [];
    for (const value of basis.aircraft) {
      const eligible = value.eligible;
      const scored = intervalsEqual(eligible, value.scored) ? eligible : intersect(eligible, value.scored);
      const measured = intersect(scored, value.measured);
      eligibleMs += milliseconds(eligible); scoredMs += milliseconds(scored); measuredMs += milliseconds(measured);
      // Only fully observed internal gaps count. Eligibility breaks, unscored
      // time, and left/right-censored edges cannot become continuity claims.
      // Both unions are sorted, and measured is already intersected with
      // scored. Visit each measured interval once; restarting at its beginning
      // for every sparse scored interval made retained history quadratic.
      let measuredIndex = 0;
      for (const interval of scored) {
        let previousEnd = null;
        while (measuredIndex < measured.length && measured[measuredIndex][0] < interval[1]) {
          const support = measured[measuredIndex++];
          if (previousEnd !== null) gaps.push((support[0] - previousEnd) / 1000);
          previousEnd = support[1];
        }
      }
    }
    gaps.sort((a, b) => a - b);
    const fullyScored = complete && eligibleMs === scoredMs;
    const continuityComplete = fullyScored && scoredMs > 0;
    const result = {schema: 'vectorwarp-measured-track-coverage-v1', available,
      scope: 'retained-eligible-aircraft-time', aggregation: 'aircraft-time-interval-union',
      eligible_seconds: eligibleMs / 1000, scored_seconds: scoredMs / 1000,
      unscored_seconds: (eligibleMs - scoredMs) / 1000, measured_seconds: measuredMs / 1000,
      untracked_seconds: (scoredMs - measuredMs) / 1000,
      fraction: fullyScored && eligibleMs ? measuredMs / eligibleMs : null,
      scored_fraction: scoredMs ? measuredMs / scoredMs : null,
      complete: fullyScored, excluded_passes: excluded,
      continuity_complete: continuityComplete,
      observed_internal_gap_count: gaps.length,
      gap_count: continuityComplete ? gaps.length : null,
      gap_p50_seconds: continuityComplete ? quantile(gaps, .5) : null,
      gap_p95_seconds: continuityComplete ? quantile(gaps, .95) : null,
      gap_max_seconds: continuityComplete && gaps.length ? gaps[gaps.length - 1] : null,
      gap_semantics: 'internal-unmeasured-intervals-within-contiguous-scored-exposure;nearest-rank-quantiles'};
    return available ? result : Object.fromEntries(Object.entries(result).map(([key, value]) =>
      [key, typeof value === 'number' ? null : value]));
  }
  // Keep every pass and exact interval while omitting display-unused diagnostics.
  function kioskAssociationChannel(channel) {
    if (channel.measured_track_coverage || channel.cpi_exposure)
      return {...Object.fromEntries(['identity', 'selected_channel', 'updated_at',
        'association_statistics', 'measured_track_coverage', 'cpi_exposure']
        .filter(key => key in channel).map(key => [key, channel[key]]))};
    const exposureFields = ['eligible_cpis', 'association_eligible_cpis',
      'detected_cpis', 'operationally_tracked_cpis', 'eligible_seconds',
      'association_eligible_seconds'];
    const cpiExposure = (channel.passes || []).reduce((sum, pass) => {
      for (const field of exposureFields)
        sum[field] += Number(pass?.cpi_exposure?.[field]) || 0;
      return sum;
    }, Object.fromEntries(exposureFields.map(field => [field, 0])));
    return {...Object.fromEntries(['identity', 'selected_channel', 'updated_at',
      'association_statistics'].filter(key => key in channel).map(key => [key, channel[key]])),
    measured_track_coverage: aggregate([channel.measured_track_basis]),
    cpi_exposure: cpiExposure};
  }
  return {union, extendUnion, intersect, unionBasis, aggregate, compactBasis, expandBasis,
    compactPassCoverage, expandPassCoverage, kioskAssociationChannel};
});
