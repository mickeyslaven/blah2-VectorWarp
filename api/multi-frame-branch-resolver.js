'use strict';

const {boundedMotionTrajectory, continuousSequenceFeasible} = require('./bounded-motion-feasibility');

const finite = value => typeof value === 'number' && Number.isFinite(value);
const norm = a => Math.hypot(...a);
const sub = (a, b) => a.map((value, index) => value - b[index]);

const MAX_BRANCH_TRACKS = 256;
const MAX_BRANCH_MISSES = 4;
const MAX_HISTORY = 8;

function contributorKeys(hypothesis) {
  return new Set((hypothesis?.contributors || []).map(c => `${c.illuminator}:${c.track_id}`));
}

function sharedKeyCount(keysA, keysB) {
  let n = 0;
  for (const k of keysA) if (keysB.has(k)) n += 1;
  return n;
}

// Signed 3x3 Jacobian determinant of 3 bistatic range gradients at pt.
// Distinct 3-ellipsoid intersection roots have opposite orientation (or det crosses 0 between them).
function jacobianDet3(pt, contributors) {
  if (!Array.isArray(contributors) || contributors.length < 3) return null;
  const rxR = norm(pt);
  if (!(rxR > 1e-6)) return null;
  const uniqueBySite = new Map();
  for (const c of contributors) {
    const site = String(c.transmitter_site || c.illuminator || '');
    if (!site || uniqueBySite.has(site) || !Array.isArray(c.transmitter_enu)) continue;
    uniqueBySite.set(site, c);
  }
  const ordered = [...uniqueBySite.entries()].sort((a, b) => a[0].localeCompare(b[0])).slice(0, 3);
  if (ordered.length < 3) return null;
  const rows = [];
  for (const [, c] of ordered) {
    const dTx = sub(pt, c.transmitter_enu);
    const txR = norm(dTx);
    if (!(txR > 1e-6)) return null;
    rows.push([
      pt[0] / rxR + dTx[0] / txR,
      pt[1] / rxR + dTx[1] / txR,
      pt[2] / rxR + dTx[2] / txR,
    ]);
  }
  if (rows.length < 3) return null;
  const [a, b, c] = rows;
  return a[0] * (b[1] * c[2] - b[2] * c[1]) -
    a[1] * (b[0] * c[2] - b[2] * c[0]) +
    a[2] * (b[0] * c[1] - b[1] * c[0]);
}

function horizontalCondition2d(unc) {
  const cov = unc?.covariance_enu_km2;
  if (!Array.isArray(cov) || cov.length < 2) return Infinity;
  const a = cov[0]?.[0], b = cov[0]?.[1], c = cov[1]?.[0], d = cov[1]?.[1];
  if (![a, b, c, d].every(finite)) return Infinity;
  const tr = a + d, det = a * d - b * c;
  const disc = Math.sqrt(Math.max(0, tr * tr - 4 * det));
  const lamMin = Math.max(0, (tr - disc) / 2), lamMax = (tr + disc) / 2;
  return lamMin > 0 ? Math.sqrt(lamMax / lamMin) : Infinity;
}

function is3dBoundedHypothesis(hypothesis, {maxHorizSigKm = 2, maxVertSigKm, maxCondition = 100}) {
  if (hypothesis?.physically_admissible !== true) return false;
  const reasons = hypothesis?.diagnostic_reasons || [];
  if (reasons.includes('ill-conditioned-or-unbounded-uncertainty') ||
      reasons.includes('outside-aircraft-envelope')) return false;
  const unc = hypothesis?.uncertainty;
  if (!unc || !finite(unc.vertical_sigma_km) || unc.vertical_sigma_km > maxVertSigKm) return false;
  if (!finite(unc.horizontal_sigma_km) || unc.horizontal_sigma_km > maxHorizSigKm) return false;
  if (finite(unc.jacobian_condition) && unc.jacobian_condition > maxCondition) return false;
  return true;
}

function rangeScaledHorizDisplayCap(rangeKm, maxHorizSigKm, maxHorizDisplaySigKm) {
  const wideCap = Math.max(maxHorizSigKm, maxHorizDisplaySigKm);
  const closeFloor = Math.min(maxHorizSigKm, 1.25);
  return Math.min(wideCap, Math.max(closeFloor, 0.25 * Math.max(0, rangeKm)));
}

function isOverdeterminedTight(hypothesis, maxRangePerDof = 16.0, maxDopPerDof = 12.0) {
  const sup = hypothesis?.support || 0;
  if (sup < 4) return false;
  const dof = Math.max(1, sup - 3);
  const rangeOk = !finite(hypothesis.normalized_range_score) || (hypothesis.normalized_range_score / dof) <= maxRangePerDof;
  const dk = hypothesis.doppler_kinematics;
  const dopDof = Math.max(0, dk?.residual_dof || 0);
  const dopOk = !dk?.available || (dk.consistent !== false && (dopDof === 0 || (dk.residual_chi2 / dopDof) <= maxDopPerDof));
  return rangeOk && dopOk;
}

function isBranchOnlyCandidate(hypothesis, {maxHorizSigKm, maxHorizDisplaySigKm = 5.0, maxVertSigKm, maxCondition = 100, maxReceiverRangeKm = 250}) {
  if (!hypothesis || hypothesis.resolved === true || hypothesis.horizontal_qualified === true) return false;
  if (hypothesis.uncertainty_overlaps_aircraft_envelope !== true) return false;
  if (hypothesis.doppler_kinematics?.consistent === false) return false;
  const sup = hypothesis.support || 0;
  if (sup < 4 || !isOverdeterminedTight(hypothesis)) return false;
  const reasons = hypothesis.diagnostic_reasons || [];
  const allowedReasons = new Set([
    'mutually-exclusive-contributor-branches',
    'ill-conditioned-or-unbounded-uncertainty',
    'outside-aircraft-envelope',
  ]);
  if (!reasons.length || reasons.some(r => !allowedReasons.has(r))) return false;
  if (![hypothesis.local_east_km, hypothesis.local_north_km, hypothesis.local_up_km].every(finite)) return false;
  const horizRangeKm = Math.hypot(hypothesis.local_east_km, hypothesis.local_north_km);
  if (horizRangeKm > maxReceiverRangeKm) return false;
  const unc = hypothesis.uncertainty;
  if (!unc || !finite(unc.horizontal_sigma_km) || !finite(unc.vertical_sigma_km)) return false;
  const bounded3d = is3dBoundedHypothesis(hypothesis, {maxHorizSigKm, maxVertSigKm, maxCondition});
  const effectiveHorizCap = bounded3d ? maxHorizSigKm : rangeScaledHorizDisplayCap(horizRangeKm, maxHorizSigKm, maxHorizDisplaySigKm);
  if (unc.horizontal_sigma_km > effectiveHorizCap) return false;
  if (!bounded3d) {
    // First-class 2D horizontal track (VDOP-only, flat-geometry altitude flip, or wider 2-5 km honest horizontal sigma):
    // For outside-aircraft-envelope, require genuinely degraded vertical conditioning (flat geometry / high VDOP)
    // so confidently-underground tight-vertical mirrors (vS <= maxVertSigKm) are never rescued as 2D tracks.
    const vertDegraded = unc.vertical_sigma_km > maxVertSigKm;
    if (reasons.includes('outside-aircraft-envelope') && !vertDegraded) return false;
    if (horizontalCondition2d(unc) > maxCondition) return false;
    if (!isOverdeterminedTight(hypothesis, 9.0, 12.0)) return false;
    const hv = hypothesis.doppler_kinematics?.horizontal_velocity_enu_km_s;
    if (!Array.isArray(hv) || !hv.every(finite)) return false;
  }
  return true;
}

function dopplerVelocityStepCheck(prevPoint, prevUnc, prevDk, currPoint, currUnc, currDk, dt, {maxAccelerationKmS2, maxVerticalSpeedKmS}) {
  if (!(dt >= 0.01) || dt > 15.0) return {checked: false, observable: false, consistent: true, sigma: null};
  const dp = sub(currPoint, prevPoint);
  const dpRate = dp.map(v => v / dt);
  const posSigH = Math.hypot(prevUnc?.horizontal_sigma_km || 0.25, currUnc?.horizontal_sigma_km || 0.25);
  const posSigV = Math.hypot(prevUnc?.vertical_sigma_km || 0.25, currUnc?.vertical_sigma_km || 0.25);
  // By the Mean Value Theorem, average vertical speed over dt is bounded by maxVerticalSpeedKmS;
  // only measurement position noise (3*posSigV/dt) expands the observational gate.
  if (Math.abs(dpRate[2]) > maxVerticalSpeedKmS + (3 * posSigV) / dt) {
    return {checked: true, observable: true, consistent: false, sigma: Infinity};
  }
  const hvPrev = Array.isArray(prevDk?.horizontal_velocity_enu_km_s) && prevDk.horizontal_velocity_enu_km_s.every(finite) ?
    prevDk.horizontal_velocity_enu_km_s :
    (Array.isArray(prevDk?.velocity_enu_km_s) && prevDk.velocity_enu_km_s.every(finite) ? prevDk.velocity_enu_km_s.slice(0, 2) : null);
  const hvCurr = Array.isArray(currDk?.horizontal_velocity_enu_km_s) && currDk.horizontal_velocity_enu_km_s.every(finite) ?
    currDk.horizontal_velocity_enu_km_s :
    (Array.isArray(currDk?.velocity_enu_km_s) && currDk.velocity_enu_km_s.every(finite) ? currDk.velocity_enu_km_s.slice(0, 2) : null);
  if (!hvPrev && !hvCurr) return {checked: false, observable: false, consistent: true, sigma: null};

  const hvAvg = hvPrev && hvCurr ? [0.5 * (hvPrev[0] + hvCurr[0]), 0.5 * (hvPrev[1] + hvCurr[1])] : (hvCurr || hvPrev);
  const hvSigPrev = ((prevDk?.horizontal_speed_sigma_m_s ?? prevDk?.speed_sigma_m_s ?? 25) / 1000);
  const hvSigCurr = ((currDk?.horizontal_speed_sigma_m_s ?? currDk?.speed_sigma_m_s ?? 25) / 1000);
  const hvSig = hvPrev && hvCurr ? 0.5 * Math.hypot(hvSigPrev, hvSigCurr) : (hvCurr ? hvSigCurr : hvSigPrev);

  const errHoriz = Math.hypot(dp[0] - hvAvg[0] * dt, dp[1] - hvAvg[1] * dt);
  const oneSigmaH = Math.hypot(posSigH, hvSig * dt) + 0.25 * maxAccelerationKmS2 * dt * dt;
  const tolH = 3 * Math.hypot(posSigH, hvSig * dt) + 0.5 * maxAccelerationKmS2 * dt * dt + 0.05;
  let sigma = errHoriz / Math.max(0.03, oneSigmaH);
  let consistent = errHoriz <= tolH;

  // Separate vertical Doppler check using vertical velocity & vertical sigma when observable.
  const vzPrev = finite(prevDk?.vertical_speed_m_s) ? prevDk.vertical_speed_m_s / 1000 : null;
  const vzCurr = finite(currDk?.vertical_speed_m_s) ? currDk.vertical_speed_m_s / 1000 : null;
  if (vzPrev !== null || vzCurr !== null) {
    const vzAvg = vzPrev !== null && vzCurr !== null ? 0.5 * (vzPrev + vzCurr) : (vzCurr ?? vzPrev);
    const vzSigPrev = (prevDk?.vertical_speed_sigma_m_s ?? 60) / 1000;
    const vzSigCurr = (currDk?.vertical_speed_sigma_m_s ?? 60) / 1000;
    const vzSig = vzPrev !== null && vzCurr !== null ? 0.5 * Math.hypot(vzSigPrev, vzSigCurr) : (vzCurr !== null ? vzSigCurr : vzSigPrev);
    const errVert = Math.abs(dp[2] - vzAvg * dt);
    const oneSigmaV = Math.hypot(posSigV, vzSig * dt) + 0.25 * maxAccelerationKmS2 * dt * dt;
    const tolV = 3 * Math.hypot(posSigV, vzSig * dt) + 0.5 * maxAccelerationKmS2 * dt * dt + 0.08;
    if (errVert > tolV) consistent = false;
    if (oneSigmaV <= 0.8) sigma = Math.max(sigma, errVert / Math.max(0.04, oneSigmaV));
  }

  // Count as Doppler-observable when either position+Doppler step uncertainty discriminates motion,
  // or (for wide 2-5 km honest-uncertainty 2D tracks) overdetermined Doppler itself has tight residual_dof >= 1.
  const overdeterminedDopplerOk = currDk?.available === true && currDk?.consistent !== false &&
    (currDk?.residual_dof || 0) >= 1 && ((currDk?.residual_chi2 || 0) / currDk.residual_dof) <= 4.0 &&
    hvSig <= 0.06 && oneSigmaH <= 8.0;
  const observable = oneSigmaH <= Math.max(0.6, 0.5 * dt) || overdeterminedDopplerOk;
  return {checked: true, observable, consistent, sigma};
}

function sameOrientationConvexBasin(candH, otherH) {
  if (!Array.isArray(otherH.contributors) || otherH.contributors.length < 3) return false;
  const p4 = [candH.local_east_km, candH.local_north_km, candH.local_up_km];
  const po = [otherH.local_east_km || 0, otherH.local_north_km || 0, otherH.local_up_km || 0];
  const d3d = norm(sub(p4, po));
  if (d3d > 2.5) return false;
  const mid = [0.5 * (p4[0] + po[0]), 0.5 * (p4[1] + po[1]), 0.5 * (p4[2] + po[2])];

  // Orientation test: distinct mirror roots of 3 bistatic ellipsoids have opposite-sign Jacobian
  // determinant (or det J passes through 0 along the connecting segment).
  const detP4 = jacobianDet3(p4, otherH.contributors);
  const detMid = jacobianDet3(mid, otherH.contributors);
  const detPo = jacobianDet3(po, otherH.contributors);
  if (!finite(detP4) || !finite(detMid) || !finite(detPo)) return false;
  if (Math.abs(detP4) < 1e-6 || Math.abs(detMid) < 1e-6 || Math.abs(detPo) < 1e-6) return false;
  if (Math.sign(detP4) !== Math.sign(detPo) || Math.sign(detMid) !== Math.sign(detPo)) return false;

  const scoreOnOther = pt => {
    const rR = norm(pt);
    let sum = 0;
    for (const c of otherH.contributors) {
      if (!Array.isArray(c.transmitter_enu) || !finite(c.excess_path_km)) return Infinity;
      const tx = c.transmitter_enu;
      const pred = rR + norm(sub(pt, tx)) - norm(tx);
      const sig = finite(c.range_sigma_km) && c.range_sigma_km > 0 ? c.range_sigma_km : 0.055;
      const r = (pred - c.excess_path_km) / sig;
      sum += r * r;
    }
    return sum;
  };
  const sP4 = scoreOnOther(p4);
  const sMid = scoreOnOther(mid);
  const sPo = finite(otherH.normalized_range_score) ? otherH.normalized_range_score : 0;
  // Strictly convex descent from p4 -> mid -> po with no potential barrier.
  return sP4 <= 25 && sMid < Math.max(0.25, 0.75 * Math.max(sP4, sPo)) && sMid <= sP4 + 0.05;
}

// Exact, permutation-invariant global S-D Assignment / MHT component solver (R6):
// Partitions temporally persistent verified trajectories V into connected components by shared
// physical contributor keys. Each trajectory v has joint multi-CPI likelihood score:
//   w(v) = 100 * |keys(v)| - penalty(v)
// where penalty(v) = min(45, 4 * rPerDof + 8 * meanDopSigma) reflects range + Doppler fit quality.
// Uses exact branch-and-bound with BigInt bitmasks, exact dominance reduction, greedy warm-start,
// disconnected sub-component splitting, and the exact per-key max-density upper bound:
//   For any disjoint I <= avail: sum_{v in I} w(v) <= sum_{k in Union keys(avail)} max_{v: k in v} (w(v)/|keys(v)|).
// Safety margin DELTA = 25 guarantees:
//   - C1 symmetric mirrors (gap=0 < 25): 0 confirmations under all permutations!
//   - Real equal-fit twin pairs (gap<25): stay honestly ambiguous!
//   - Poor-fit cross-target ghosts (gap>=25..100+): certified suboptimal in ~0 nodes (< 0.5 ms)!
// Strictly fails closed on oversized (> 256) or budget-exceeded components.
const ASSIGNMENT_MARGIN = 25;

function computeComponentOptimality(verifiedItems, maxCompSize = 256, maxNodes = 24576) {
  const uniqueIds = new Set();
  const excludedIds = new Set();
  const n = verifiedItems.length;
  if (n === 0) return {uniqueIds, excludedIds};
  const byKey = new Map();
  for (let i = 0; i < n; i += 1) {
    for (const k of verifiedItems[i].keys) {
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
    const queue = [start];
    visited[start] = 1;
    while (queue.length) {
      const u = queue.pop();
      comp.push(u);
      for (const v of adj[u]) if (!visited[v]) { visited[v] = 1; queue.push(v); }
    }
    if (comp.length === 1) {
      uniqueIds.add(verifiedItems[comp[0]].id);
      continue;
    }
    if (comp.length > maxCompSize) continue;
    const m = comp.length;
    const localIdx = new Map();
    const weights = new Float64Array(m);
    const densities = new Float64Array(m);
    const bits = new Array(m);
    for (let i = 0; i < m; i += 1) {
      localIdx.set(comp[i], i);
      const item = verifiedItems[comp[i]];
      const kCnt = Math.max(1, item.keys.size);
      const pen = Math.min(45, 4 * (item.rPerDof || 0) + 8 * Math.min(2.5, item.meanDopSigma || 0));
      weights[i] = 100 * kCnt - pen;
      densities[i] = weights[i] / kCnt;
      bits[i] = 1n << BigInt(i);
    }
    const openMasks = new Array(m);
    const closedMasks = new Array(m);
    for (let i = 0; i < m; i += 1) {
      let om = 0n;
      for (const nb of adj[comp[i]]) {
        const li = localIdx.get(nb);
        if (li !== undefined) om |= bits[li];
      }
      openMasks[i] = om;
      closedMasks[i] = om | bits[i];
    }

    // Exact weighted dominance reduction (N[u] <= N[v] && w[u] >= w[v] + ASSIGNMENT_MARGIN => v strictly suboptimal!)
    let fullMask = (1n << BigInt(m)) - 1n;
    let reduced = true;
    while (reduced) {
      reduced = false;
      for (let v = 0; v < m; v += 1) {
        if ((fullMask & bits[v]) === 0n) continue;
        const nv = closedMasks[v] & fullMask;
        for (let u = 0; u < m; u += 1) {
          if (u === v || (fullMask & bits[u]) === 0n) continue;
          if (weights[u] < weights[v] + ASSIGNMENT_MARGIN) continue;
          if (((closedMasks[u] & fullMask) & ~nv) === 0n) {
            fullMask &= ~bits[v];
            excludedIds.add(verifiedItems[comp[v]].id);
            reduced = true;
            break;
          }
        }
      }
      for (let i = 0; i < m; i += 1) {
        if ((fullMask & bits[i]) === 0n) continue;
        if ((openMasks[i] & fullMask) === 0n) {
          fullMask &= ~bits[i];
          uniqueIds.add(verifiedItems[comp[i]].id);
          reduced = true;
        }
      }
    }
    if (fullMask === 0n) continue;

    // Build per-key incidence entries sorted by density desc for exact density-packing upper bound:
    // Each key k contributes at most max_{v in avail: k in v} (w(v) / |keys(v)|).
    const keyEntries = [];
    for (const arr of byKey.values()) {
      let km = 0n;
      const members = [];
      for (let ai = 0; ai < arr.length; ai += 1) {
        const li = localIdx.get(arr[ai]);
        if (li !== undefined && (fullMask & bits[li]) !== 0n) { km |= bits[li]; members.push(li); }
      }
      if (km !== 0n) {
        members.sort((a, b) => densities[b] - densities[a]);
        keyEntries.push({mask: km, members});
      }
    }

    const densityUpperBound = (avail) => {
      let ub = 0;
      for (let ki = 0; ki < keyEntries.length; ki += 1) {
        const ke = keyEntries[ki];
        if ((avail & ke.mask) === 0n) continue;
        const mem = ke.members;
        for (let mi = 0; mi < mem.length; mi += 1) {
          const idx = mem[mi];
          if ((avail & bits[idx]) !== 0n) { ub += densities[idx]; break; }
        }
      }
      return ub + 1e-6;
    };

    const greedyWarmStart = (avail) => {
      let rem = avail, cur = 0, chosen = 0n;
      const order = [];
      for (let i = 0; i < m; i += 1) if ((rem & bits[i]) !== 0n) order.push(i);
      order.sort((a, b) => weights[b] - weights[a]);
      for (let oi = 0; oi < order.length; oi += 1) {
        const i = order[oi];
        if ((rem & bits[i]) === 0n) continue;
        chosen |= bits[i];
        cur += weights[i];
        rem &= ~closedMasks[i];
      }
      return {val: cur, mask: chosen};
    };

    let compNodes = 0;
    const solveConnected = (mask, stopAt, callBudget, priorityMask = 0n) => {
      const ws = greedyWarmStart(mask);
      let best = ws.val, bestMask = ws.mask;
      if (best >= stopAt) return {val: best, mask: bestMask, aborted: false};
      let callNodes = 0, aborted = false;
      const dfs = (avail, cur, chosen) => {
        if (aborted || best >= stopAt) return;
        while (avail !== 0n) {
          let iso = 0n, bestV = -1, bestScore = -1, firstV = -1;
          const hasPrio = (avail & priorityMask) !== 0n;
          for (let i = 0; i < m; i += 1) {
            if ((avail & bits[i]) === 0n) continue;
            if (firstV < 0) firstV = i;
            const nb = avail & openMasks[i];
            if (nb === 0n) { iso |= bits[i]; cur += weights[i]; chosen |= bits[i]; }
            else {
              if (hasPrio && (priorityMask & bits[i]) === 0n) continue;
              let d = 0, t = nb;
              while (t !== 0n) { t &= t - 1n; d += 1; }
              const sc = d * 1000 + weights[i];
              if (sc > bestScore) { bestScore = sc; bestV = i; }
            }
          }
          if (iso !== 0n) {
            avail &= ~iso;
            if (cur > best) { best = cur; bestMask = chosen; if (best >= stopAt) return; }
            if (avail === 0n) return;
            continue;
          }
          if (cur > best) { best = cur; bestMask = chosen; if (best >= stopAt) return; }
          const pruneThresh = Number.isFinite(stopAt) ? Math.max(best, stopAt - 1e-4) : best;
          if (cur + densityUpperBound(avail) <= pruneThresh) return;
          // Exact disconnected sub-component split
          let cMask = bits[firstV], frontier = bits[firstV];
          while (frontier !== 0n) {
            let nextF = 0n;
            for (let i = 0; i < m; i += 1) {
              if ((frontier & bits[i]) !== 0n) nextF |= (openMasks[i] & avail & ~cMask);
            }
            cMask |= nextF;
            frontier = nextF;
          }
          if (cMask !== avail) {
            const sub1 = solveExactMask(cMask, Infinity, Math.max(64, callBudget - callNodes), priorityMask & cMask);
            if (sub1.aborted) { aborted = true; return; }
            const remMask = avail & ~cMask;
            if (cur + sub1.val + densityUpperBound(remMask) <= pruneThresh) return;
            const sub2 = solveExactMask(remMask, Math.max(0, stopAt - cur - sub1.val), Math.max(64, callBudget - callNodes), priorityMask & remMask);
            if (sub2.aborted) { aborted = true; return; }
            const tot = cur + sub1.val + sub2.val;
            if (tot > best) { best = tot; bestMask = chosen | sub1.mask | sub2.mask; }
            return;
          }
          callNodes += 1;
          compNodes += 1;
          if (callNodes > callBudget || compNodes > maxNodes) { aborted = true; return; }
          dfs(avail & ~closedMasks[bestV], cur + weights[bestV], chosen | bits[bestV]);
          dfs(avail & ~bits[bestV], cur, chosen);
          return;
        }
        if (cur > best) { best = cur; bestMask = chosen; }
      };
      dfs(mask, 0, 0n);
      return {val: best, mask: bestMask, aborted};
    };
    const solveExactMask = (mask, stopAt = Infinity, callBudget = 1024, priorityMask = 0n) => {
      if (mask === 0n) return {val: 0, mask: 0n, aborted: false};
      let rem = mask, totalVal = 0, totalMask = 0n;
      while (rem !== 0n) {
        let firstV = -1;
        for (let i = 0; i < m; i += 1) if ((rem & bits[i]) !== 0n) { firstV = i; break; }
        let cMask = bits[firstV], frontier = bits[firstV];
        while (frontier !== 0n) {
          let nextF = 0n;
          for (let i = 0; i < m; i += 1) {
            if ((frontier & bits[i]) !== 0n) nextF |= (openMasks[i] & rem & ~cMask);
          }
          cMask |= nextF;
          frontier = nextF;
        }
        rem &= ~cMask;
        if (cMask === bits[firstV]) {
          totalVal += weights[firstV];
          totalMask |= bits[firstV];
        } else {
          const sub = solveConnected(cMask, rem === 0n ? Math.max(0, stopAt - totalVal) : Infinity, callBudget, priorityMask & cMask);
          if (sub.aborted) return {val: totalVal, mask: totalMask, aborted: true};
          totalVal += sub.val;
          totalMask |= sub.mask;
          if (totalVal >= stopAt) return {val: totalVal, mask: totalMask, aborted: false};
        }
      }
      return {val: totalVal, mask: totalMask, aborted: false};
    };

    // Exact permutation-invariant root optimization (stopAt = Infinity so valid optimal
    // branches are never pruned against a loose density upper bound).
    const optRes = solveExactMask(fullMask, Infinity, 2048);
    if (optRes.aborted) continue;
    const opt = optRes.val;
    const optMask = optRes.mask;
    const reqThreshold = opt - ASSIGNMENT_MARGIN;
    // Pass A: Zero-node exact exclusion check for all non-optMask vertices (0 DFS nodes!)
    const remainingRivals = [];
    for (let i = 0; i < m; i += 1) {
      if ((fullMask & bits[i]) === 0n || (optMask & bits[i]) !== 0n) continue;
      if (weights[i] + densityUpperBound(fullMask & ~closedMasks[i]) < reqThreshold) {
        excludedIds.add(verifiedItems[comp[i]].id);
      } else {
        remainingRivals.push(i);
      }
    }
    // Pass B: Certify all optMask members (wo) FIRST so rival DFS can never starve real aircraft!
    for (let i = 0; i < m; i += 1) {
      if ((fullMask & bits[i]) === 0n || (optMask & bits[i]) === 0n || compNodes > maxNodes) continue;
      const wo = solveExactMask(fullMask & ~bits[i], reqThreshold, 512, openMasks[i] & fullMask);
      if (!wo.aborted && wo.val < reqThreshold) uniqueIds.add(verifiedItems[comp[i]].id);
    }
    // Pass C: Certify remaining non-optMask rivals that touch at least one uniquely-required optMask member
    for (let ri = 0; ri < remainingRivals.length && compNodes <= maxNodes; ri += 1) {
      const i = remainingRivals[ri];
      let dist2 = 0n;
      const killedOpt = openMasks[i] & optMask;
      for (let j = 0; j < m; j += 1) if ((killedOpt & bits[j]) !== 0n) dist2 |= openMasks[j];
      const wi = solveExactMask(fullMask & ~closedMasks[i], Math.max(0, reqThreshold - weights[i]), 512, dist2 & fullMask);
      if (!wi.aborted && weights[i] + wi.val < reqThreshold) excludedIds.add(verifiedItems[comp[i]].id);
    }
  }
  return {uniqueIds, excludedIds};
}

class MultiFrameBranchResolver {
  constructor({maxSpeedKmS = 0.45, maxAccelerationKmS2 = 0.08, maxVerticalSpeedMps = 75,
      requiredHits = 3, windowSize = 6, maximumCoastSeconds = 10} = {}) {
    this.maxSpeedKmS = maxSpeedKmS;
    this.maxAccelerationKmS2 = maxAccelerationKmS2;
    this.maxVerticalSpeedKmS = maxVerticalSpeedMps / 1000;
    this.requiredHits = Math.max(3, Math.floor(Number(requiredHits) || 3));
    this.windowSize = Math.max(this.requiredHits, Math.floor(Number(windowSize) || 6));
    this.maximumCoastSeconds = Math.max(2, Number(maximumCoastSeconds) || 10);
    this.tracks = new Map();
    this.nextId = 1;
  }

  configure({maxSpeedKmS, maxAccelerationKmS2, maxVerticalSpeedMps, requiredHits, windowSize, maximumCoastSeconds} = {}) {
    if (finite(maxSpeedKmS) && maxSpeedKmS > 0) this.maxSpeedKmS = maxSpeedKmS;
    if (finite(maxAccelerationKmS2) && maxAccelerationKmS2 > 0) this.maxAccelerationKmS2 = maxAccelerationKmS2;
    if (finite(maxVerticalSpeedMps) && maxVerticalSpeedMps > 0) this.maxVerticalSpeedKmS = maxVerticalSpeedMps / 1000;
    if (finite(requiredHits) && requiredHits > 0) this.requiredHits = Math.max(3, Math.floor(requiredHits));
    if (finite(windowSize) && windowSize > 0) this.windowSize = Math.max(this.requiredHits, Math.floor(windowSize));
    if (finite(maximumCoastSeconds) && maximumCoastSeconds > 0) this.maximumCoastSeconds = Math.max(2, maximumCoastSeconds);
  }

  reset() {
    this.tracks.clear();
    this.nextId = 1;
  }

  resolveFrame({
    hypotheses,
    timestamp,
    truncated,
    lineageVerified,
    maxHorizSigKm = 2.0,
    maxHorizDisplaySigKm = 5.0,
    maxVertSigKm = 2.0,
    maxCondition = 100,
    minimumAltitudeM = 0,
    maxReceiverRangeKm = 250,
    activeTracks = [],
    classifyEvidence = () => 'independent',
    recordLocalSequences = () => {},
    isAllConsumedGlobally = null,
    observation = (h) => ({timestamp, center: [h.local_east_km, h.local_north_km, h.local_up_km], covariance: h.uncertainty?.covariance_enu_km2 || [[0.04, 0, 0], [0, 0.04, 0], [0, 0, 0.04]]}),
    isContinuationKinematicallyConsistent = () => true,
  }) {
    if (!lineageVerified || !Array.isArray(hypotheses)) {
      this.reset();
      return {promotedHypotheses: [], branchMetaByIndex: new Map()};
    }
    if (truncated) {
      // R10: Computational overload preserves compatible branch history and ages without awarding hits or promoting.
      for (const [id, bt] of this.tracks) {
        const ageS = (timestamp - bt.timestamp) / 1000;
        bt.misses += 1;
        if (ageS < 0 || ageS > this.maximumCoastSeconds || bt.misses > MAX_BRANCH_MISSES) {
          this.tracks.delete(id);
        }
      }
      return {promotedHypotheses: [], branchMetaByIndex: new Map()};
    }

    // Purge age-expired branch tracks immediately (L2).
    for (const [id, bt] of this.tracks) {
      const ageS = (timestamp - bt.timestamp) / 1000;
      if (ageS < 0 || ageS > this.maximumCoastSeconds) this.tracks.delete(id);
    }

    const candidates = hypotheses.filter(h => !h?.disjoint_subset_competitor && isBranchOnlyCandidate(h, {maxHorizSigKm, maxHorizDisplaySigKm, maxVertSigKm, maxCondition, maxReceiverRangeKm}));
    const candsByKey = new Map();
    for (const h of candidates) {
      const hk = contributorKeys(h);
      for (const k of hk) {
        let arr = candsByKey.get(k);
        if (!arr) { arr = []; candsByKey.set(k, arr); }
        arr.push(h);
      }
    }
    const usedTracks = new Set();
    const usedHypIndices = new Set();
    const pairScores = [];

    for (const bt of this.tracks.values()) {
      const dt = (timestamp - bt.timestamp) / 1000;
      if (!(dt > 0) || dt > Math.min(8, this.maximumCoastSeconds)) continue;
      const btKeys = contributorKeys(bt.hypothesis);
      const btPos = bt.point;
      const sharedCounts = new Map();
      for (const k of btKeys) {
        const list = candsByKey.get(k);
        if (!list) continue;
        for (const h of list) sharedCounts.set(h, (sharedCounts.get(h) || 0) + 1);
      }
      for (const [h, shared] of sharedCounts) {
        if (shared < 3) continue;
        if (classifyEvidence(bt, h) === 'duplicate') continue;
        const hPos = [h.local_east_km, h.local_north_km, h.local_up_km];
        const posSigH = Math.hypot(
          bt.hypothesis.uncertainty?.horizontal_sigma_km || 0.25,
          h.uncertainty?.horizontal_sigma_km || 0.25
        );
        const posSigV = Math.hypot(
          bt.hypothesis.uncertainty?.vertical_sigma_km || 0.25,
          h.uncertainty?.vertical_sigma_km || 0.25
        );
        const isHorizStep = !is3dBoundedHypothesis(bt.hypothesis, {maxHorizSigKm, maxVertSigKm, maxCondition}) ||
          !is3dBoundedHypothesis(h, {maxHorizSigKm, maxVertSigKm, maxCondition});
        const dpStep = sub(hPos, btPos);
        if (Math.hypot(dpStep[0], dpStep[1]) > this.maxSpeedKmS * dt + 3 * posSigH + 0.1) continue;
        if (!isHorizStep && Math.abs(dpStep[2]) > this.maxVerticalSpeedKmS * dt + 3 * posSigV + 0.1) continue;
        const currObs = observation(h);
        if (!isContinuationKinematicallyConsistent(bt, h, hPos, isHorizStep)) continue;
        const stepCheck = dopplerVelocityStepCheck(
          btPos, bt.hypothesis.uncertainty, bt.hypothesis.doppler_kinematics,
          hPos, h.uncertainty, h.doppler_kinematics, dt,
          {maxAccelerationKmS2: this.maxAccelerationKmS2, maxVerticalSpeedKmS: this.maxVerticalSpeedKmS}
        );
        if (stepCheck.checked && !stepCheck.consistent) continue;

        const history = [...bt.motionHistory, currObs];
        let witness = null;
        if (history.length >= 3) {
          let rawOk = true;
          const rawSecants = [], rawDts = [];
          for (let hi = 1; hi < history.length; hi += 1) {
            const dtH = (history[hi].timestamp - history[hi - 1].timestamp) / 1000;
            if (!(dtH > 0)) { rawOk = false; break; }
            const pA = history[hi - 1].point ?? history[hi - 1].center;
            const pB = history[hi].point ?? history[hi].center;
            const sec = isHorizStep
              ? [(pB[0] - pA[0]) / dtH, (pB[1] - pA[1]) / dtH, 0]
              : [(pB[0] - pA[0]) / dtH, (pB[1] - pA[1]) / dtH, (pB[2] - pA[2]) / dtH];
            if (norm(sec) > this.maxSpeedKmS) { rawOk = false; break; }
            rawSecants.push(sec); rawDts.push(dtH);
          }
          if (rawOk) rawOk = continuousSequenceFeasible(rawSecants, rawDts, this.maxSpeedKmS, this.maxAccelerationKmS2);
          if (!rawOk) {
            witness = boundedMotionTrajectory(history, {
              maxSpeedKmS: this.maxSpeedKmS,
              maxAccelerationKmS2: this.maxAccelerationKmS2,
              maxIterations: 64,
            });
            if (!witness) continue;
            const witnessScale = (1 + (witness.currentMahalanobisDistance || 0)) ** 2;
            const hRangeKm = Math.hypot(h.local_east_km || 0, h.local_north_km || 0);
            const witnessHorizLimit = isHorizStep ? rangeScaledHorizDisplayCap(hRangeKm, maxHorizSigKm, maxHorizDisplaySigKm) : maxHorizSigKm;
            if ((h.uncertainty?.horizontal_sigma_km || 0) * Math.sqrt(witnessScale) > witnessHorizLimit) continue;
          }
        }
        const effPoint = witness ? witness.points[witness.points.length - 1] : hPos;
        const rawVel = sub(effPoint, btPos).map(v => v / dt);
        let effVel = witness && Array.isArray(witness.velocity) ? [...witness.velocity] : [...rawVel];
        if (isHorizStep) effVel[2] = 0;
        const effSpeed = isHorizStep ? Math.hypot(effVel[0], effVel[1]) : norm(effVel);
        if (witness) {
          if (effSpeed > this.maxSpeedKmS * 1.05) continue;
        } else if (effSpeed > this.maxSpeedKmS * 1.05) {
          // Only allow 2-point noisy-z fallback when anisotropic H/V gates AND Doppler velocity
          // step check both confirmed kinematic consistency (prevents unphysical jumps without Doppler).
          if (!(stepCheck.checked && stepCheck.consistent)) continue;
          const dkVel = isHorizStep
            ? (Array.isArray(h.doppler_kinematics?.horizontal_velocity_enu_km_s) &&
               h.doppler_kinematics.horizontal_velocity_enu_km_s.every(finite)
               ? [h.doppler_kinematics.horizontal_velocity_enu_km_s[0], h.doppler_kinematics.horizontal_velocity_enu_km_s[1], 0]
               : null)
            : (Array.isArray(h.doppler_kinematics?.velocity_enu_km_s) &&
               h.doppler_kinematics.velocity_enu_km_s.every(finite)
               ? h.doppler_kinematics.velocity_enu_km_s : null);
          if (dkVel && norm(dkVel) <= this.maxSpeedKmS * 1.05) {
            effVel = dkVel;
          } else {
            const scale = this.maxSpeedKmS / Math.max(1e-6, norm(effVel));
            effVel = effVel.map(v => v * scale);
          }
        }

        const predicted = bt.velocityKnown ? btPos.map((v, i) => v + bt.velocity[i] * dt) : btPos;
        const predDist = isHorizStep
          ? Math.hypot(effPoint[0] - predicted[0], effPoint[1] - predicted[1])
          : norm(sub(effPoint, predicted));
        const score = predDist - 0.5 * shared + (finite(stepCheck.sigma) ? 0.25 * stepCheck.sigma : 0) - 0.3 * (h.support || 0);
        pairScores.push({bt, h, hPos: effPoint, velocity: effVel, dt, history, witness, stepCheck, shared, score});
      }
    }

    pairScores.sort((a, b) => a.score - b.score || (b.h.support - a.h.support));
    const updatedOnFrame = new Set();

    for (const pair of pairScores) {
      if (usedTracks.has(pair.bt.id) || usedHypIndices.has(pair.h.index)) continue;
      const evClass = classifyEvidence(pair.bt, pair.h);
      if (evClass === 'duplicate') continue;
      usedTracks.add(pair.bt.id);
      usedHypIndices.add(pair.h.index);
      pair.bt.prevVelocity = pair.bt.velocityKnown ? [...pair.bt.velocity] : null;
      pair.bt.prevVelocityIntervalSeconds = pair.bt.velocityIntervalSeconds;
      pair.bt.velocity = pair.velocity;
      pair.bt.velocityKnown = true;
      pair.bt.velocityIntervalSeconds = pair.dt;
      pair.bt.point = pair.hPos;
      pair.bt.timestamp = timestamp;
      pair.bt.misses = 0;
      pair.bt.hypothesis = pair.h;
      pair.bt.maxSupport = Math.max(pair.bt.maxSupport, pair.h.support || 0);
      if (evClass === 'independent') {
        pair.bt.slidingOnlyCount = 0;
        pair.bt.missesSinceIndependent = 0;
        pair.bt.hits.push(true);
        pair.bt.hits = pair.bt.hits.slice(-this.windowSize);
        if (!pair.bt.contributorHitCount) pair.bt.contributorHitCount = new Map();
        for (const ck of contributorKeys(pair.h)) {
          pair.bt.contributorHitCount.set(ck, (pair.bt.contributorHitCount.get(ck) || 0) + 1);
        }
        if (!Array.isArray(pair.bt.measuredHits)) pair.bt.measuredHits = [];
        pair.bt.measuredHits.push((pair.h.active_support ?? pair.h.support) >= 4);
        pair.bt.measuredHits = pair.bt.measuredHits.slice(-this.windowSize);
        if (!Array.isArray(pair.bt.measured3Hits)) pair.bt.measured3Hits = [];
        pair.bt.measured3Hits.push((pair.h.active_support ?? pair.h.support) >= 3);
        pair.bt.measured3Hits = pair.bt.measured3Hits.slice(-Math.max(this.windowSize, 8));
        recordLocalSequences(pair.bt, pair.h, {credit: true});
        if (pair.stepCheck.checked && pair.stepCheck.observable && pair.stepCheck.consistent && finite(pair.stepCheck.sigma)) {
          pair.bt.dopplerSteps += 1;
          pair.bt.dopplerSigmaSum += pair.stepCheck.sigma;
          pair.bt.lastDopplerStepTs = timestamp;
        }
      } else {
        pair.bt.slidingOnlyCount = (pair.bt.slidingOnlyCount || 0) + 1;
        recordLocalSequences(pair.bt, pair.h, {credit: false});
        const sinceDopMs = timestamp - (pair.bt.lastDopplerStepTs ?? pair.bt.firstTimestamp);
        if (pair.dt >= 0.45 && sinceDopMs >= 900 &&
            pair.stepCheck.checked && pair.stepCheck.observable && pair.stepCheck.consistent && finite(pair.stepCheck.sigma)) {
          pair.bt.dopplerSteps += 1;
          pair.bt.dopplerSigmaSum += pair.stepCheck.sigma;
          pair.bt.lastDopplerStepTs = timestamp;
        }
      }
      pair.bt.motionHistory = pair.history.map((item, idx) => ({
        ...item,
        point: pair.witness ? pair.witness.points[idx] : (item.point ?? item.center),
      }));
      if (Array.isArray(pair.bt.originEnu) && Array.isArray(pair.point)) {
        const brExc = Math.hypot(pair.point[0] - pair.bt.originEnu[0], pair.point[1] - pair.bt.originEnu[1]);
        if (finite(brExc) && brExc > (pair.bt.maxExcursionKm || 0)) pair.bt.maxExcursionKm = brExc;
      }
      if (pair.bt.motionHistory.length > MAX_HISTORY) {
        pair.bt.motionHistory = pair.bt.motionHistory.slice(-MAX_HISTORY);
        pair.bt.motionHistory[0].fixed = true;
        pair.bt.motionHistory[1].fixed = true;
      }
      if (pair.witness) {
        pair.bt.motionAssociation = {
          method: 'covariance-ellipsoid-trajectory-witness',
          ellipsoid_sigma: 3, calibrated: false,
          history_observations: pair.bt.motionHistory.length,
          maximum_speed_m_s: this.maxSpeedKmS * 1000,
          maximum_secant_acceleration_m_s2: this.maxAccelerationKmS2 * 1000,
          witness_iterations: pair.witness.iterations ?? 0,
          current_mahalanobis_distance: pair.witness.currentMahalanobisDistance ?? 0,
        };
      }
      updatedOnFrame.add(pair.bt.id);
    }

    for (const bt of this.tracks.values()) {
      if (!usedTracks.has(bt.id)) {
        bt.misses += 1;
        bt.missesSinceIndependent = (bt.missesSinceIndependent || 0) + 1;
        if ((bt.maxSupportSpan || 1) <= 1 || bt.missesSinceIndependent >= 2) {
          bt.hits.push(false);
          bt.hits = bt.hits.slice(-this.windowSize);
          if (Array.isArray(bt.measuredHits)) {
            bt.measuredHits.push(false);
            bt.measuredHits = bt.measuredHits.slice(-this.windowSize);
          }
          if (Array.isArray(bt.measured3Hits)) {
            bt.measured3Hits.push(false);
            bt.measured3Hits = bt.measured3Hits.slice(-Math.max(this.windowSize, 8));
          }
          bt.missesSinceIndependent = 0;
        }
      }
    }

    // Spawn new branch tracks for unmatched overdetermined hypotheses (preserve distinct z-mirrors).
    for (const h of candidates) {
      if (usedHypIndices.has(h.index)) continue;
      if (typeof isAllConsumedGlobally === 'function' && isAllConsumedGlobally(h)) continue;
      const hPosNew = [h.local_east_km, h.local_north_km, h.local_up_km];
      const alreadyTracked = [...this.tracks.values()].some(bt =>
        bt.hypothesis?.signature === h.signature &&
        Math.sign(bt.point[2]) === Math.sign(hPosNew[2]) &&
        norm(sub(bt.point, hPosNew)) <= 0.2);
      if (alreadyTracked) continue;
      if (this.tracks.size >= MAX_BRANCH_TRACKS) {
        const newDof = Math.max(1, (h.support || 4) - 3);
        const newPerDof = finite(h.normalized_range_score) ? h.normalized_range_score / newDof : 0;
        const newRank = 100 + (h.support || 0) * 5 - Math.min(20, newPerDof);
        let worstId = null, worstRank = Infinity;
        for (const [id, bt] of this.tracks) {
          const wHits = bt.hits.filter(Boolean).length;
          const bDof = Math.max(1, (bt.hypothesis?.support || 4) - 3);
          const bPerDof = finite(bt.hypothesis?.normalized_range_score) ? bt.hypothesis.normalized_range_score / bDof : 0;
          const rank = wHits * 100 - bt.misses * 40 + (bt.hypothesis?.support || 0) * 5 - Math.min(20, bPerDof);
          if (rank < worstRank) { worstRank = rank; worstId = id; }
        }
        if (worstId !== null && newRank > worstRank) this.tracks.delete(worstId);
        else continue;
      }
      const id = `B${this.nextId++}`;
      const bt = {
        id,
        point: hPosNew,
        velocity: [0, 0, 0],
        velocityKnown: false,
        velocityIntervalSeconds: null,
        firstTimestamp: timestamp,
        originEnu: [hPosNew[0], hPosNew[1]],
        maxExcursionKm: 0,
        timestamp,
        hits: [true],
        measuredHits: [(h.active_support ?? h.support) >= 4],
        measured3Hits: [(h.active_support ?? h.support) >= 3],
        contributorHitCount: new Map([...contributorKeys(h)].map(k => [k, 1])),
        misses: 0,
        slidingOnlyCount: 0,
        dopplerSteps: 0,
        dopplerSigmaSum: 0,
        maxSupport: h.support || 0,
        hypothesis: h,
        motionHistory: [observation(h)],
        motionAssociation: null,
        observedSequences: new Map(),
        observedGlobalSequences: new Map(),
        creditedSequences: new Map(),
      };
      recordLocalSequences(bt, h, {credit: true});
      this.tracks.set(id, bt);
    }

    for (const [id, bt] of this.tracks) {
      if (bt.misses > MAX_BRANCH_MISSES) this.tracks.delete(id);
    }

    // Build contributor ownership index for active/coasting confirmed operational tracks (H1).
    const activeConfirmedTracks = (activeTracks || []).filter(t => t?.confirmed && t.misses <= 3 && t.hypothesis);
    const confirmedTrackKeys = activeConfirmedTracks.map(t => ({
      track: t,
      keys: contributorKeys(t.hypothesis),
    }));

    const liveBranchTracks = [...this.tracks.values()].filter(bt => updatedOnFrame.has(bt.id));
    const eligible = [];
    for (const bt of liveBranchTracks) {
      const h = bt.hypothesis;
      const spanS = (bt.timestamp - bt.firstTimestamp) / 1000;
      const windowedHits = bt.hits.filter(Boolean).length;
      const meanDopSigma = bt.dopplerSteps > 0 ? bt.dopplerSigmaSum / bt.dopplerSteps : Infinity;
      const measuredWindowHits = Array.isArray(bt.measuredHits) ? bt.measuredHits.filter(Boolean).length : windowedHits;
      const curActiveSup = h.active_support ?? h.support ?? 0;
      const hKeysElig = contributorKeys(h);
      const isContinuingConfirmed = confirmedTrackKeys.some(({track: ct, keys: ctKeys}) => {
        if (sharedKeyCount(hKeysElig, ctKeys) < 2) return false;
        const dtCt = Math.max(0.1, (timestamp - ct.timestamp) / 1000);
        return Math.hypot((ct.point?.[0] || 0) - h.local_east_km, (ct.point?.[1] || 0) - h.local_north_km) <= this.maxSpeedKmS * dtCt + 2.0;
      });
      // H4: Coasting predictions cannot establish the 4th geometric rank for a new confirmation.
      const measuredRankOk = isContinuingConfirmed || (curActiveSup >= 4 && measuredWindowHits >= 1);
      const cadenceS = finite(bt.velocityIntervalSeconds) && bt.velocityIntervalSeconds > 0 ? bt.velocityIntervalSeconds : 0.5;
      const minSpanS = Math.min(0.9, Math.max(0.08, (this.requiredHits - 1) * cadenceS * 0.9));
      if (isOverdeterminedTight(h) && measuredRankOk && windowedHits >= this.requiredHits && spanS >= minSpanS &&
          bt.dopplerSteps >= Math.min(2, this.requiredHits - 1) && meanDopSigma <= 2.5) {
        eligible.push({bt, h, windowedHits, meanDopSigma, keys: hKeysElig, isContinuingConfirmed});
      }
    }

    eligible.sort((a, b) =>
      (b.h.support - a.h.support) ||
      (b.windowedHits - a.windowedHits) ||
      (a.meanDopSigma - b.meanDopSigma) ||
      ((a.h.normalized_range_score || 0) - (b.h.normalized_range_score || 0))
    );

    // Verified multi-frame branch tracks (hits >= 2, Doppler-checked, AND tight overdetermined range fit <= 12/dof)
    // so genuine competing targets are never dismissed while poor-fit 4.5-6 sigma cross-term ghosts (rS=20-35)
    // cannot permanently veto a tight 0.1-2.0 rScore real aircraft.
    const verifiedBranchTracks = [...this.tracks.values()].filter(bt =>
      bt.misses <= 2 && bt.hits.filter(Boolean).length >= 2 && bt.dopplerSteps >= 1 &&
      bt.hypothesis && isOverdeterminedTight(bt.hypothesis, 12.0));
    const verifiedBranchKeySets = verifiedBranchTracks.map(bt => {
      const bSup = bt.hypothesis.support || 4;
      const bDof = Math.max(1, bSup - 3);
      const bScore = finite(bt.hypothesis.normalized_range_score) ? bt.hypothesis.normalized_range_score / bDof : 0;
      return {bt, keys: contributorKeys(bt.hypothesis), perDof: bScore};
    });

    // R6: Exact, permutation-invariant connected-component uniqueness over ALL temporally supported
    // trajectories (every live branch track with hits >= 2 & Doppler-consistent, plus active confirmed tracks).
    // Including every temporally supported rival ensures optWith(rival) < opt is mathematically certified
    // against ALL persistent alternatives: C1 (optWith=2===opt), C1-boundary (B/D not unique),
    // C4 (optWith=1===opt), and C5/RVSM (optWith=1===opt) ALL remain strictly ambiguous!
    const verifiedCompItems = [];
    const verifiedItemByBtId = new Map();
    const temporallySupportedHypToBtId = new Map();
    for (const bt of this.tracks.values()) {
      if (bt.timestamp !== timestamp || !bt.hypothesis) continue;
      const wHits = bt.hits.filter(Boolean).length;
      if (wHits >= 2 && (bt.dopplerSteps === 0 || (bt.dopplerSigmaSum / bt.dopplerSteps) <= 2.5)) {
        const allKeys = contributorKeys(bt.hypothesis);
        const pKeys = new Set();
        for (const k of allKeys) {
          if (!bt.contributorHitCount || (bt.contributorHitCount.get(k) || 0) >= 2) pKeys.add(k);
        }
        // Only treat a branch as temporally supported if >= 4 of its current contributors actually persisted >= 2 frames!
        if (pKeys.size >= 4 || (pKeys.size === 3 && (bt.hypothesis.support || 0) === 3 && wHits >= 5 && bt.dopplerSteps >= 4 && (bt.dopplerSigmaSum / bt.dopplerSteps) <= 1.5)) {
          temporallySupportedHypToBtId.set(bt.hypothesis.index, bt.id);
          const bDof = Math.max(1, (bt.hypothesis.support || 4) - 3);
          const rPerDof = finite(bt.hypothesis.normalized_range_score) ? bt.hypothesis.normalized_range_score / bDof : 0;
          const mDop = bt.dopplerSteps > 0 ? bt.dopplerSigmaSum / bt.dopplerSteps : 1.0;
          const item = {id: bt.id, bt, keys: pKeys, fullKeys: allKeys, wHits, rPerDof, meanDopSigma: mDop, weight: pKeys.size};
          verifiedCompItems.push(item);
          verifiedItemByBtId.set(bt.id, item);
        }
      }
    }
    for (const {track: ct, keys: ctKeys} of confirmedTrackKeys) {
      // Avoid duplicating a confirmed track that already has an identical live branch entry
      const dupConf = verifiedCompItems.some(v => sharedKeyCount(v.keys, ctKeys) === ctKeys.size && v.keys.size === ctKeys.size);
      if (!dupConf) verifiedCompItems.push({id: `CONF:${ct.id}`, bt: null, ct, keys: ctKeys, wHits: 10, rPerDof: 0, meanDopSigma: 0, weight: ct.hypothesis?.support || 4});
    }
    const {uniqueIds: uniquelyRequiredIds, excludedIds: subOptimalVerifiedIds} = computeComponentOptimality(verifiedCompItems);
    const uniquelyRequiredPeers = verifiedCompItems.filter(v => uniquelyRequiredIds.has(v.id));

    // Index admissible hypotheses by contributor key so exclusivity loop is O(H * deg) instead of O(H^2).
    const activeHypsByKey = new Map();
    for (const h of hypotheses) {
      if (!h.uncertainty_overlaps_aircraft_envelope) continue;
      if (h.doppler_kinematics?.consistent === false) continue;
      const hk = contributorKeys(h);
      h._brKeys = hk;
      for (const k of hk) {
        let arr = activeHypsByKey.get(k);
        if (!arr) { arr = []; activeHypsByKey.set(k, arr); }
        arr.push(h);
      }
    }

    const claimedKeys = new Set();
    const promotedHypotheses = [];
    const branchMetaByIndex = new Map();

    for (const cand of eligible) {
      if ([...cand.keys].some(k => claimedKeys.has(k))) continue;

      // H1: Never steal contributors from a DIFFERENT active/coasting confirmed track in this.tracks.
      // Continuation of the exact same confirmed track (spatially consistent within speed*dt + sigma) IS allowed.
      let stealsFromConfirmed = false;
      for (const {track: ct, keys: ctKeys} of confirmedTrackKeys) {
        const shared = sharedKeyCount(cand.keys, ctKeys);
        if (shared === 0) continue;
        const dtCt = Math.max(0.1, (timestamp - ct.timestamp) / 1000);
        const dH = Math.hypot((ct.point?.[0] || 0) - cand.h.local_east_km, (ct.point?.[1] || 0) - cand.h.local_north_km);
        const sameTrack = shared >= 2 && dH <= this.maxSpeedKmS * dtCt + 2.0;
        if (!sameTrack) { stealsFromConfirmed = true; break; }
      }
      if (stealsFromConfirmed) continue;

      const candVdopOnly = !is3dBoundedHypothesis(cand.h, {maxHorizSigKm, maxVertSigKm, maxCondition});
      let blockedCompletely = false;
      let verticalMirrorOnly = candVdopOnly;
      let maxVerticalMirrorDHoriz = 0;

      const candidateOthers = new Set();
      for (const k of cand.keys) {
        const arr = activeHypsByKey.get(k);
        if (arr) for (const oh of arr) if (oh.index !== cand.h.index) candidateOthers.add(oh);
      }
      for (const other of candidateOthers) {
        const oKeys = other._brKeys || contributorKeys(other);

        const oSup = other.support || 0;
        const isStrictSubset = oSup < cand.h.support && [...oKeys].every(k => cand.keys.has(k));
        if (isStrictSubset && sameOrientationConvexBasin(cand.h, other)) {
          const dHClone = Math.hypot((other.local_east_km || 0) - cand.h.local_east_km, (other.local_north_km || 0) - cand.h.local_north_km);
          const dZClone = Math.abs((other.local_up_km || 0) - cand.h.local_up_km);
          const sigHClone = Math.max(0.15, other.uncertainty?.horizontal_sigma_km || 0.25, cand.h.uncertainty?.horizontal_sigma_km || 0.25);
          const sigVClone = Math.max(0.15, other.uncertainty?.vertical_sigma_km || 0.25, cand.h.uncertainty?.vertical_sigma_km || 0.25);
          if (dHClone <= Math.min(1.0, 3 * sigHClone) && dZClone <= Math.min(1.0, 3 * sigVClone)) continue;
        }
        const dHoriz = Math.hypot(
          (other.local_east_km || 0) - cand.h.local_east_km,
          (other.local_north_km || 0) - cand.h.local_north_km
        );

        // Non-subset dof=0 (3-site) cross-term ghost cannot veto an overdetermined >=4-site tight track,
        // EXCEPT if other is backed by an already-confirmed operational track in this.tracks (H1).
        if (oSup === 3 && !isStrictSubset) {
          const backedByConfirmed = confirmedTrackKeys.some(({keys}) => sharedKeyCount(oKeys, keys) >= 3);
          if (!backedByConfirmed) continue;
          blockedCompletely = true;
          break;
        }

        // H1 & N-site generalization: when cand has >= oSup + 2 independent sites and other's
        // 3D point is strongly rejected by cand's >= 2 extra independent sites (extraScore > 9 * extraSites),
        // dismiss other if:
        // (a) other is a strict subset of cand (mirror dominance matching fuseTrackCohort), OR
        // (b) cand is tight (<= 4.0/dof) and other is either an unverified lower-support cross-term
        //     OR a cross-target ghost whose remaining contributors are 100% covered by confirmed tracks
        //     or disjoint higher-support (> oSup) tight eligible targets (scales to arbitrary N=6..16+ sites!).
        if (cand.h.support >= oSup + 2 && Array.isArray(cand.h.contributors)) {
          const otherPt = [other.local_east_km || 0, other.local_north_km || 0, other.local_up_km || 0];
          const otherRxR = norm(otherPt);
          const extraBySite = new Map();
          for (const c of cand.h.contributors) {
            if (oKeys.has(`${c.illuminator}:${c.track_id}`)) continue;
            const siteKey = c.transmitter_site || c.illuminator;
            if (!extraBySite.has(siteKey)) extraBySite.set(siteKey, c);
          }
          const extraRows = [...extraBySite.values()];
          const extraSites = extraRows.length;
          if (extraSites >= 2) {
            let extraScore = 0;
            let validExtra = true;
            for (const c of extraRows) {
              if (!Array.isArray(c.transmitter_enu) || !finite(c.excess_path_km)) { validExtra = false; break; }
              const tx = c.transmitter_enu;
              const pred = otherRxR + norm(sub(otherPt, tx)) - norm(tx);
              const sig = finite(c.range_sigma_km) && c.range_sigma_km > 0 ? c.range_sigma_km : 0.055;
              const r = (pred - c.excess_path_km) / sig;
              extraScore += r * r;
            }
            if (validExtra && extraScore > 9 * extraSites) {
              if (isStrictSubset) continue;
              const cDofHere = Math.max(1, cand.h.support - 3);
              const candTightHere = !finite(cand.h.normalized_range_score) || (cand.h.normalized_range_score / cDofHere) <= 4.0;
              if (candTightHere && oSup >= 4) {
                const remKeys = [...oKeys].filter(k => !cand.keys.has(k));
                const uncoveredRem = remKeys.filter(rk => !(
                  confirmedTrackKeys.some(({track: ct, keys}) =>
                    keys.has(rk) && (ct.hypothesis?.support || 0) > oSup && sharedKeyCount(cand.keys, keys) === 0
                  ) ||
                  eligible.some(peer => {
                    if (peer === cand || peer.h.support <= oSup) return false;
                    if (!peer.keys.has(rk) || sharedKeyCount(cand.keys, peer.keys) > 0) return false;
                    const pDof = Math.max(1, peer.h.support - 3);
                    const pPerDof = finite(peer.h.normalized_range_score) ? peer.h.normalized_range_score / pDof : 0;
                    return pPerDof <= 4.0;
                  })
                ));
                // At most 1 unexplained external track cannot define a separate 3D target when
                // cand explains >= oSup + 2 independent sites and rejects other on >= 2 extra sites.
                if (uncoveredRem.length <= 1) continue;
                const minOvHere = Math.max(3, oSup - 1);
                const backedConfHere = confirmedTrackKeys.some(({keys}) => sharedKeyCount(oKeys, keys) >= minOvHere);
                const backedBrHere = verifiedBranchKeySets.some(({bt}) =>
                  bt !== cand.bt && bt.timestamp === timestamp && bt.hypothesis?.index === other.index);
                if (!backedConfHere && !backedBrHere) continue;
              }
            }
          }
        }

        // C2: Same-orientation convex basin check (exact det J orientation + no midpoint barrier).
        if (isStrictSubset && sameOrientationConvexBasin(cand.h, other)) continue;

        // H3: Strict underground mirror on the EXACT SAME signature & tight horizontal agreement:
        // must be strictly below minimumAltitudeM (NOT above maximumAltitudeM!) and same signature;
        // OR if cand is ALREADY horizontal-only (low-altitude VDOP), same-signature vertical-ridge solutions
        // within tight dHoriz fold into mirror_horizontal_spread_km without claiming 3D altitude.
        if (other.signature === cand.h.signature && oSup >= cand.h.support &&
            dHoriz <= Math.min(0.75, maxHorizSigKm)) {
          if (!candVdopOnly && (other.physically_admissible === true || !(finite(other.altitude) && other.altitude < minimumAltitudeM))) {
            blockedCompletely = true;
            break;
          }
          verticalMirrorOnly = true;
          if (dHoriz > maxVerticalMirrorDHoriz) maxVerticalMirrorDHoriz = dHoriz;
          continue;
        }

        // Co-located same-target duplicate track IDs (e.g. multi-bank tracker emitting two active
        // track IDs on one channel for the same aircraft): agree on >= 3 contributors and solve to
        // the exact same 3D point with identical Jacobian orientation (cannot be a distinct mirror).
        const sharedCount = sharedKeyCount(cand.keys, oKeys);
        const d3d = Math.hypot(
          (other.local_east_km || 0) - cand.h.local_east_km,
          (other.local_north_km || 0) - cand.h.local_north_km,
          (other.local_up_km || 0) - cand.h.local_up_km
        );
        const jointSig3d = Math.hypot(
          cand.h.uncertainty?.horizontal_sigma_km || 0.2,
          cand.h.uncertainty?.vertical_sigma_km || 0.2,
          other.uncertainty?.horizontal_sigma_km || 0.2,
          other.uncertainty?.vertical_sigma_km || 0.2
        );
        const jointSigH = Math.hypot(
          cand.h.uncertainty?.horizontal_sigma_km || 0.2,
          other.uncertainty?.horizontal_sigma_km || 0.2
        );
        const dupPosOk = candVdopOnly
          ? dHoriz <= Math.min(0.75, Math.max(0.25, 3 * jointSigH))
          : d3d <= Math.min(0.75, Math.max(0.25, 3 * jointSig3d));
        if (other.physically_admissible === true && oSup >= 4 && oSup <= cand.h.support &&
            other.signature !== cand.h.signature && sharedCount >= Math.max(3, oSup - 1) &&
            dupPosOk) {
          const sharedContribs = (cand.h.contributors || []).filter(c => oKeys.has(`${c.illuminator}:${c.track_id}`));
          const pCand = [cand.h.local_east_km, cand.h.local_north_km, cand.h.local_up_km];
          const pOther = [other.local_east_km || 0, other.local_north_km || 0, other.local_up_km || 0];
          const pMid = [0.5 * (pCand[0] + pOther[0]), 0.5 * (pCand[1] + pOther[1]), 0.5 * (pCand[2] + pOther[2])];
          const detA = jacobianDet3(pCand, sharedContribs);
          const detM = jacobianDet3(pMid, sharedContribs);
          const detB = jacobianDet3(pOther, sharedContribs);
          const sameOrient = finite(detA) && finite(detM) && finite(detB) &&
            Math.abs(detA) > 1e-6 && Math.abs(detM) > 1e-6 && Math.abs(detB) > 1e-6 &&
            Math.sign(detA) === Math.sign(detB) && Math.sign(detM) === Math.sign(detB);
          // Require velocity/Doppler agreement so two RVSM crossing aircraft separated by 305 m
          // vertically with different headings/velocities are NEVER merged as same-target duplicates (#5).
          const hvA = cand.h.doppler_kinematics?.horizontal_velocity_enu_km_s;
          const hvB = other.doppler_kinematics?.horizontal_velocity_enu_km_s;
          let velConsistent = true;
          if (Array.isArray(hvA) && hvA.every(finite) && Array.isArray(hvB) && hvB.every(finite)) {
            const sA = (cand.h.doppler_kinematics?.horizontal_speed_sigma_m_s ?? 25) / 1000;
            const sB = (other.doppler_kinematics?.horizontal_speed_sigma_m_s ?? 25) / 1000;
            velConsistent = Math.hypot(hvA[0] - hvB[0], hvA[1] - hvB[1]) <= 3 * Math.hypot(sA, sB) + 0.03;
          }
          if ((sameOrient || candVdopOnly) && velConsistent) {
            if (candVdopOnly && dHoriz > maxVerticalMirrorDHoriz) maxVerticalMirrorDHoriz = dHoriz;
            continue;
          }
        }

        // Unverified poor-fit cross-combination (distinct signature, tight cand <= 4.0/dof,
        // other > max(5, 3*cand + 5) per dof, and unbacked by confirmed/verified branch tracks)
        // cannot veto a tight multi-frame Doppler-verified overdetermined track (#2).
        if (other.signature !== cand.h.signature && oSup <= cand.h.support && oSup >= 4 &&
            finite(other.normalized_range_score)) {
          const candScore = finite(cand.h.normalized_range_score) ? cand.h.normalized_range_score : 0;
          const oDof = Math.max(1, oSup - 3);
          const cDof = Math.max(1, cand.h.support - 3);
          const candPerDof = candScore / cDof;
          const otherPerDof = other.normalized_range_score / oDof;
          const muchWorseFit = candPerDof <= 4.0 && otherPerDof > Math.max(5.0, 3.0 * candPerDof + 5.0);
          if (muchWorseFit) {
            const minBackedOverlap = Math.max(3, oSup - 1);
            const backedByConfirmed = confirmedTrackKeys.some(({track: ct, keys}) => {
              if (sharedKeyCount(oKeys, keys) < minBackedOverlap) return false;
              const dtCt = Math.max(0.1, (timestamp - ct.timestamp) / 1000);
              const predCt = ct.point.map((v, i) => v + (ct.velocity?.[i] || 0) * dtCt);
              const sigCt = Math.hypot(ct.hypothesis?.uncertainty?.horizontal_sigma_km || 0.3,
                other.uncertainty?.horizontal_sigma_km || 0.3);
              const otherAtCt = Math.hypot((other.local_east_km || 0) - predCt[0], (other.local_north_km || 0) - predCt[1]) <=
                this.maxSpeedKmS * dtCt + 3 * sigCt + 0.5;
              if (!otherAtCt) return false;
              // Exclude cand own confirmed track continuation (same spatial gate as stealsFromConfirmed).
              const sigCand = Math.hypot(ct.hypothesis?.uncertainty?.horizontal_sigma_km || 0.3,
                cand.h.uncertainty?.horizontal_sigma_km || 0.3);
              const isCandOwnTrack = sharedKeyCount(cand.keys, keys) >= Math.max(3, cand.h.support - 1) &&
                Math.hypot(cand.h.local_east_km - predCt[0], cand.h.local_north_km - predCt[1]) <= this.maxSpeedKmS * dtCt + 3 * sigCand + 0.5;
              return !isCandOwnTrack;
            });
            const backedByBranch = verifiedBranchKeySets.some(({bt}) =>
              bt !== cand.bt && bt.timestamp === timestamp && bt.hypothesis?.index === other.index);
            if (!backedByConfirmed && !backedByBranch) continue;
          }
        }

        // R6: Exact permutation-invariant component uniqueness dismissal for UNVERIFIED 1-frame
        // cross-target ghosts only. NEVER dismisses same-signature mirrors, temporally supported
        // branches (hits >= 2) or confirmed tracks (C1/C4/C5/RVSM), or single-target mirrors (C3).
        const otherBtId = temporallySupportedHypToBtId.get(other.index);
        const otherProvedSuboptimalOrUnverified = !otherBtId || subOptimalVerifiedIds.has(otherBtId);
        if (uniquelyRequiredIds.has(cand.bt.id) &&
            other.signature !== cand.h.signature &&
            oSup >= 3 && oSup <= cand.h.support &&
            otherProvedSuboptimalOrUnverified) {
          const backedByConf = confirmedTrackKeys.some(({keys: ctKeys}) =>
            sharedKeyCount(oKeys, ctKeys) >= Math.min(3, oSup));
          if (!backedByConf) {
            const straddledPeers = [];
            for (const peer of uniquelyRequiredPeers) {
              if (peer.bt === cand.bt) continue;
              if (sharedKeyCount(cand.keys, peer.keys) > 0) continue;
              if (sharedKeyCount(oKeys, peer.keys) > 0) straddledPeers.push(peer.keys);
            }
            for (const {keys: ctKeys} of confirmedTrackKeys) {
              if (sharedKeyCount(cand.keys, ctKeys) > 0) continue;
              if (sharedKeyCount(oKeys, ctKeys) > 0) straddledPeers.push(ctKeys);
            }
            if (straddledPeers.length >= 1) {
              const uncovered = [...oKeys].filter(k =>
                !cand.keys.has(k) && !straddledPeers.some(pk => pk.has(k)));
              const maxUncovered = (!otherBtId && !isStrictSubset) ? Math.max(1, oSup - 2) :
                ((oSup === cand.h.support && oSup === 4 && straddledPeers.length === 1) ? 0 : 1);
              if (uncovered.length <= maxUncovered) continue;
            } else if (!otherBtId && !isStrictSubset && oSup <= cand.h.support) {
              // Temporal persistence on BOTH sides: a 1-CPI unverified cross-term mixing cand with
              // non-persistent clutter (0 temporal persistence, not a same-signature or strict-subset mirror)
              // cannot veto a multi-frame Doppler-verified uniquely-required aircraft or force an
              // already-confirmed track into coasting on a single transient crossing!
              const otherDofHere = Math.max(1, oSup - 3);
              const otherPerDofHere = finite(other.normalized_range_score) ? other.normalized_range_score / otherDofHere : 0;
              const candDofHere = Math.max(1, cand.h.support - 3);
              const candPerDofHere = finite(cand.h.normalized_range_score) ? cand.h.normalized_range_score / candDofHere : 0;
              if (candPerDofHere <= 2.0 && (cand.isContinuingConfirmed || oSup < cand.h.support || otherPerDofHere >= candPerDofHere + 1.5)) continue;
            }
          }
        }

        blockedCompletely = true;
        break;
      }
      if (blockedCompletely) continue;

      // H3/R2-5: Verify final horizontal sigma (including motion-witness recentering scale and mirror spread)
      // stays within the honest display ceiling (maxHorizDisplaySigKm for 2D, maxHorizSigKm for 3D).
      const baseHSig = cand.h.uncertainty?.horizontal_sigma_km || 0;
      const witnessLinScale = 1 + (cand.bt.motionAssociation?.current_mahalanobis_distance || 0);
      const inflatedHSig = Math.hypot(baseHSig * witnessLinScale, verticalMirrorOnly ? maxVerticalMirrorDHoriz : 0);
      const candRangeKm = Math.hypot(cand.h.local_east_km || 0, cand.h.local_north_km || 0);
      const horizLimit = rangeScaledHorizDisplayCap(candRangeKm, maxHorizSigKm, maxHorizDisplaySigKm);
      if (verticalMirrorOnly) {
        if (inflatedHSig > horizLimit || maxVerticalMirrorDHoriz > maxHorizSigKm) continue;
      } else if (inflatedHSig > maxHorizSigKm) {
        continue;
      }

      for (const k of cand.keys) claimedKeys.add(k);
      // C4: Do NOT mutate cand.h.horizontal_qualified here before promotable deduplication!
      promotedHypotheses.push(cand.h);
      branchMetaByIndex.set(cand.h.index, {
        method: verticalMirrorOnly ? 'multi-frame-overdetermined-horizontal-exclusivity' : 'multi-frame-overdetermined-3d-exclusivity',
        independent_hits: cand.windowedHits,
        hits_window: [...cand.bt.hits],
        doppler_verified_steps: cand.bt.dopplerSteps,
        mean_doppler_discrepancy_sigma: Number(cand.meanDopSigma.toFixed(3)),
        overdetermined_tight: true,
        horizontal_only: verticalMirrorOnly,
        mirror_horizontal_spread_km: verticalMirrorOnly ? Number(maxVerticalMirrorDHoriz.toFixed(4)) : 0,
        motion_history: cand.bt.motionHistory,
        origin_enu: cand.bt.originEnu,
        birth_timestamp: cand.bt.firstTimestamp,
        max_excursion_km: cand.bt.maxExcursionKm || 0,
        motion_association: cand.bt.motionAssociation,
        velocity: cand.bt.velocity,
        velocity_known: cand.bt.velocityKnown,
        velocity_interval_seconds: cand.bt.velocityIntervalSeconds,
        observed_sequences: cand.bt.observedSequences,
        observed_global_sequences: cand.bt.observedGlobalSequences,
        credited_sequences: cand.bt.creditedSequences,
      });
    }

    return {promotedHypotheses, branchMetaByIndex};
  }
}

module.exports = {
  MultiFrameBranchResolver,
  dopplerVelocityStepCheck,
  isOverdeterminedTight,
  isBranchOnlyCandidate,
  jacobianDet3,
  sameOrientationConvexBasin,
};
