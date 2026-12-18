'use strict';

const dot = (a, b) => a.reduce((sum, value, axis) => sum + value * b[axis], 0);
const subtract = (a, b) => a.map((value, axis) => value - b[axis]);
const norm = point => Math.hypot(...point);
const vector = value => Array.isArray(value) && value.length === 3 && value.every(Number.isFinite);

// Orthogonal axes of the full covariance, including its off-diagonal terms.
function ellipsoid(covariance) {
  if (!Array.isArray(covariance) || covariance.length !== 3 || !covariance.every(vector)) return null;
  const matrix = covariance.map(row => [...row]);
  const scale = Math.max(...matrix.flat().map(Math.abs));
  if (!(scale > 0) || matrix.some((row, i) => row.some((value, j) =>
    Math.abs(value - matrix[j][i]) > scale * 1e-10))) return null;
  const axes = [[1, 0, 0], [0, 1, 0], [0, 0, 1]];
  for (let iteration = 0; iteration < 32; iteration += 1) {
    let p = 0, q = 1;
    for (const [i, j] of [[0, 2], [1, 2]])
      if (Math.abs(matrix[i][j]) > Math.abs(matrix[p][q])) { p = i; q = j; }
    if (Math.abs(matrix[p][q]) < scale * 1e-14) break;
    const angle = .5 * Math.atan2(2 * matrix[p][q], matrix[q][q] - matrix[p][p]);
    const c = Math.cos(angle), s = Math.sin(angle);
    const pp = matrix[p][p], qq = matrix[q][q], pq = matrix[p][q];
    matrix[p][p] = c * c * pp - 2 * s * c * pq + s * s * qq;
    matrix[q][q] = s * s * pp + 2 * s * c * pq + c * c * qq;
    matrix[p][q] = matrix[q][p] = 0;
    for (let i = 0; i < 3; i += 1) {
      if (i !== p && i !== q) {
        const ip = matrix[i][p], iq = matrix[i][q];
        matrix[i][p] = matrix[p][i] = c * ip - s * iq;
        matrix[i][q] = matrix[q][i] = s * ip + c * iq;
      }
      const ip = axes[i][p], iq = axes[i][q];
      axes[i][p] = c * ip - s * iq; axes[i][q] = s * ip + c * iq;
    }
  }
  const values = matrix.map((row, i) => row[i]);
  if (values.some(value => !(value > scale * 1e-12))) return null;
  const coordinates = point => values.map((_, axis) => dot(point, axes.map(row => row[axis])));
  const distanceSquared = point => coordinates(point).reduce((sum, value, axis) => sum + value ** 2 / values[axis], 0);
  return {distanceSquared, project(point, sigma) {
    const local = coordinates(point), distance = Math.sqrt(distanceSquared(point));
    if (distance <= sigma) return point;
    let low = 0, high = values.reduce((sum, value) => sum + value, 0) * (distance / sigma - 1);
    // Euclidean projection onto an ellipsoid: y_i = x_i * d_i/(d_i+lambda).
    for (let iteration = 0; iteration < 40; iteration += 1) {
      const middle = (low + high) / 2;
      const squared = local.reduce((sum, value, axis) =>
        sum + value ** 2 * values[axis] / (values[axis] + middle) ** 2, 0);
      if (squared > sigma ** 2) low = middle; else high = middle;
    }
    return axes.map(row => row.reduce((sum, value, axis) =>
      sum + value * local[axis] * values[axis] / (values[axis] + high), 0));
  }};
}

// Necessary continuous-time reachability check for consecutive secants under
// bounded speed and acceleration: if average speed over dt0 approaches vmax,
// minimum possible velocity at the boundary limits how fast the object can
// decelerate over dt1 (and symmetrically in reverse).
function continuousReachable(v0, v1, dt0, dt1, maxSpeed, maxAccel, tol = 1e-7) {
  const s0 = norm(v0), s1 = norm(v1);
  const vLim = maxSpeed * (1 + tol);
  if (s0 > vLim || s1 > vLim) return false;
  const aTol = maxAccel * (1 + tol);
  // Exact scalar braking lower bound on vector average magnitude ||vbar_next|| allowing
  // signed deceleration through zero (fixes Astra #8 / Subagent #3).
  const checkScalar = (fast, slow, dtFast, dtSlow) => {
    if (fast <= maxSpeed - .5 * aTol * dtFast) return true;
    const deficit = Math.max(0, maxSpeed - fast);
    const minExit = Math.max(0, maxSpeed - Math.sqrt(2 * aTol * dtFast * deficit));
    const minNextAvg = Math.max(0, minExit - .5 * aTol * dtSlow);
    return slow + tol * maxSpeed >= minNextAvg;
  };
  if (!checkScalar(s0, s1, dt0, dt1) || !checkScalar(s1, s0, dt1, dt0)) return false;
  // Exact acceleration-constrained minimum variance for zero-mean deviation with boundary value d (Astra H3):
  // Optimal w(t) = max(d - A*t, -b) with b = A*T - d - sqrt(A*T*(A*T - 2*d)),
  // Var(w) = (d^3 + b^3) / (3*A*T) + b^2 * (1 - (d + b) / (A*T)) <= V^2 - ||vbar||^2.
  const boundaryRadius = (s, dt) => {
    const varBound = Math.max(0, vLim * vLim - s * s);
    const aT = aTol * dt;
    const hiMax = .5 * aT;
    const minVar = d => {
      if (d <= 0) return 0;
      if (d > hiMax) return Infinity;
      const b = Math.max(0, aT - d - Math.sqrt(Math.max(0, aT * (aT - 2 * d))));
      const frac = Math.min(1, (d + b) / aT);
      return (d * d * d + b * b * b) / (3 * aT) + b * b * (1 - frac);
    };
    if (minVar(hiMax) <= varBound) return hiMax;
    let lo = 0, hi = hiMax;
    for (let it = 0; it < 32; it += 1) {
      const mid = .5 * (lo + hi);
      if (minVar(mid) <= varBound) lo = mid; else hi = mid;
    }
    return hi;
  };
  const r0 = boundaryRadius(s0, dt0), r1 = boundaryRadius(s1, dt1);
  return norm(subtract(v1, v0)) <= r0 + r1 + tol * maxSpeed;
}

// Exact overlapping triangular-kernel inequality for three consecutive secants (Astra #7):
// ||v2 - 2*v1 + v0|| <= 0.5 * A * (dt0 + dt1 + dt2) (gives 1.5*A*T for equal intervals).
function continuousTripleReachable(v0, v1, v2, dt0, dt1, dt2, maxAccel, tol = 1e-6) {
  const aTol = maxAccel * (1 + tol);
  const diff = [v2[0] - 2 * v1[0] + v0[0], v2[1] - 2 * v1[1] + v0[1], v2[2] - 2 * v1[2] + v0[2]];
  return norm(diff) <= .5 * aTol * (dt0 + dt1 + dt2) + tol * aTol * (dt0 + dt1 + dt2);
}

// Exact multi-interval 1D knot-velocity propagation along candidate unit directions (Astra H4):
// Subsumes all weighted overlapping triangular-kernel inequalities of any order and arbitrary
// unequal intervals by propagating the exact feasible knot-velocity interval [lo_k, hi_k]
// under |v'(t)| <= A and |v(t)| <= V across the entire sequence simultaneously.
function continuousSequenceFeasible(secants, dts, maxSpeed, maxAccel, tol = 1e-6) {
  if (!Array.isArray(secants) || secants.length < 2) return true;
  const vLim = maxSpeed * (1 + tol) + tol;
  const aTol = maxAccel * (1 + tol);
  const eps = tol * Math.max(1, maxSpeed, maxAccel);
  const dirs = [[1, 0, 0], [0, 1, 0], [0, 0, 1]];
  const addDir = v => {
    const m = norm(v);
    if (m > 1e-12) dirs.push([v[0] / m, v[1] / m, v[2] / m]);
  };
  for (let i = 0; i < secants.length; i += 1) {
    addDir(secants[i]);
    if (i + 1 < secants.length) addDir(subtract(secants[i + 1], secants[i]));
    if (i + 2 < secants.length) {
      addDir([
        secants[i + 2][0] - 2 * secants[i + 1][0] + secants[i][0],
        secants[i + 2][1] - 2 * secants[i + 1][1] + secants[i][1],
        secants[i + 2][2] - 2 * secants[i + 1][2] + secants[i][2]
      ]);
    }
  }
  for (const dir of dirs) {
    let lo = -vLim, hi = vLim;
    for (let k = 0; k < secants.length; k += 1) {
      const s = secants[k][0] * dir[0] + secants[k][1] * dir[1] + secants[k][2] * dir[2];
      const aT = aTol * dts[k];
      if (!(aT > 0)) return false;
      const uMin = Math.max(lo, s - 0.5 * aT);
      const uMax = Math.min(hi, s + 0.5 * aT);
      if (uMin > uMax + eps) return false;
      const radLo = Math.max(0, aT * (uMax + 0.5 * aT - s));
      const radHi = Math.max(0, aT * (s + 0.5 * aT - uMin));
      const nextLo = Math.max(-vLim, lo - aT, uMax + aT - 2 * Math.sqrt(radLo));
      const nextHi = Math.min(vLim, hi + aT, uMin - aT + 2 * Math.sqrt(radHi));
      if (nextLo > nextHi + eps) return false;
      lo = nextLo;
      hi = nextHi;
    }
  }
  // Exact 3D Euclidean bounded-acceleration convex-dual check (Astra R4-H4):
  // For any dual weights w_0..w_{m-2} in R^3, sum(w_k . d_k) <= A * int ||sum w_k K_k(t)||_2 dt.
  // Because the dual ratio is concave over w, projected gradient ascent certifies whether ANY
  // continuous 3D acceleration with ||a(t)||_2 <= A exists for arbitrary vector turning sequences.
  const mDiff = secants.length - 1;
  const diffs = Array.from({length: mDiff}, (_, k) => subtract(secants[k + 1], secants[k]));
  // 5-point Gauss-Legendre nodes/weights on [0, 1] (exact to < 1e-8 for piecewise smooth norms).
  const GL_U = [0.04691007703066802, 0.23076534494715845, 0.5, 0.7692346550528415, 0.9530899229693319];
  const GL_W = [0.11846344252809454, 0.23931433524968324, 0.28444444444444444, 0.23931433524968324, 0.11846344252809454];
  const evalDual = W => {
    let lhs = 0;
    for (let k = 0; k < mDiff; k += 1)
      lhs += W[k][0] * diffs[k][0] + W[k][1] * diffs[k][1] + W[k][2] * diffs[k][2];
    let rhsInt = 0;
    const gRhs = Array.from({length: mDiff}, () => [0, 0, 0]);
    for (let j = 0; j < secants.length; j += 1) {
      const dtJ = dts[j];
      const wL = j > 0 ? W[j - 1] : null;
      const wR = j < mDiff ? W[j] : null;
      if (!wL && !wR) continue;
      if (!wL) {
        const nm = norm(wR);
        rhsInt += 0.5 * dtJ * nm;
        if (nm > 1e-15) {
          const s = 0.5 * dtJ / nm;
          gRhs[j][0] += s * wR[0]; gRhs[j][1] += s * wR[1]; gRhs[j][2] += s * wR[2];
        }
        continue;
      }
      if (!wR) {
        const nm = norm(wL);
        rhsInt += 0.5 * dtJ * nm;
        if (nm > 1e-15) {
          const s = 0.5 * dtJ / nm;
          gRhs[j - 1][0] += s * wL[0]; gRhs[j - 1][1] += s * wL[1]; gRhs[j - 1][2] += s * wL[2];
        }
        continue;
      }
      // Exact elementary closed-form integral of int_0^1 ||(1-u) wL + u wR||_2 du
      // (eliminates Gauss-Legendre V-kink underestimation when wL and wR are anti-parallel).
      const dx = wR[0] - wL[0], dy = wR[1] - wL[1], dz = wR[2] - wL[2];
      const a = dx * dx + dy * dy + dz * dz;
      const b = wL[0] * dx + wL[1] * dy + wL[2] * dz;
      const c = wL[0] * wL[0] + wL[1] * wL[1] + wL[2] * wL[2];
      if (a <= 1e-24 * Math.max(1, c)) {
        const nm = Math.sqrt(c);
        rhsInt += dtJ * nm;
        if (nm > 1e-15) {
          const s = 0.5 * dtJ / nm;
          gRhs[j - 1][0] += s * wL[0]; gRhs[j - 1][1] += s * wL[1]; gRhs[j - 1][2] += s * wL[2];
          gRhs[j][0] += s * wL[0]; gRhs[j][1] += s * wL[1]; gRhs[j][2] += s * wL[2];
        }
      } else {
        const sqrtA = Math.sqrt(a);
        const s0 = b / a, s1 = (a + b) / a;
        const cx = wL[1] * dz - wL[2] * dy, cy = wL[2] * dx - wL[0] * dz, cz = wL[0] * dy - wL[1] * dx;
        const d2 = (cx * cx + cy * cy + cz * cz) / (a * a);
        const d = Math.sqrt(Math.max(0, d2));
        const r0 = Math.sqrt(s0 * s0 + d2), r1 = Math.sqrt(s1 * s1 + d2);
        const logTerm = d > 1e-15 ? d2 * (Math.asinh(s1 / d) - Math.asinh(s0 / d)) : 0;
        rhsInt += dtJ * 0.5 * sqrtA * (s1 * r1 - s0 * r0 + logTerm);
        // Split quadrature at u* = clamp(-b/a, 0, 1) so gradient is smooth on each half.
        const uSplit = Math.max(0, Math.min(1, -b / a));
        const segs = (uSplit > 1e-6 && uSplit < 1 - 1e-6) ? [[0, uSplit], [uSplit, 1]] : [[0, 1]];
        for (const [loU, hiU] of segs) {
          const span = hiU - loU;
          for (let q = 0; q < 5; q += 1) {
            const u = loU + span * GL_U[q], v = 1 - u, wt = dtJ * span * GL_W[q];
            const px = v * wL[0] + u * wR[0], py = v * wL[1] + u * wR[1], pz = v * wL[2] + u * wR[2];
            const nm = Math.hypot(px, py, pz);
            if (nm > 1e-15) {
              const inv = wt / nm;
              gRhs[j - 1][0] += inv * v * px; gRhs[j - 1][1] += inv * v * py; gRhs[j - 1][2] += inv * v * pz;
              gRhs[j][0] += inv * u * px; gRhs[j][1] += inv * u * py; gRhs[j][2] += inv * u * pz;
            }
          }
        }
      }
    }
    return {lhs, rhs: aTol * rhsInt, gRhs};
  };
  const unitVec = v => { const m = norm(v); return m > 1e-15 ? [v[0] / m, v[1] / m, v[2] / m] : [0, 0, 0]; };
  const seedsW = [
    diffs.map(d => unitVec(d)),
    diffs.map(d => [...d]),
    diffs.map((d, k) => { const u = unitVec(d); return k % 2 ? [-u[0], -u[1], -u[2]] : u; })
  ];
  // Orthogonalized adjacent-pair seeds capture out-of-plane / curved turning dual certificates (Astra R5-C4).
  for (let k = 0; k + 1 < mDiff; k += 1) {
    const u0 = unitVec(diffs[k]), u1 = unitVec(diffs[k + 1]);
    const proj01 = u1[0] * u0[0] + u1[1] * u0[1] + u1[2] * u0[2];
    const perp1 = unitVec([u1[0] - proj01 * u0[0], u1[1] - proj01 * u0[1], u1[2] - proj01 * u0[2]]);
    const proj10 = u0[0] * u1[0] + u0[1] * u1[1] + u0[2] * u1[2];
    const perp0 = unitVec([u0[0] - proj10 * u1[0], u0[1] - proj10 * u1[1], u0[2] - proj10 * u1[2]]);
    const sA = diffs.map(() => [0, 0, 0]);
    sA[k] = u0; sA[k + 1] = [0.35 * perp1[0], 0.35 * perp1[1], 0.35 * perp1[2]];
    seedsW.push(sA);
    const sB = diffs.map(() => [0, 0, 0]);
    sB[k] = [0.35 * perp0[0], 0.35 * perp0[1], 0.35 * perp0[2]]; sB[k + 1] = u1;
    seedsW.push(sB);
  }
  const normalizeW = W => {
    let nSq = 0;
    for (let k = 0; k < mDiff; k += 1) nSq += W[k][0] * W[k][0] + W[k][1] * W[k][1] + W[k][2] * W[k][2];
    if (!(nSq > 1e-24)) return null;
    const inv = 1 / Math.sqrt(nSq);
    return W.map(w => [w[0] * inv, w[1] * inv, w[2] * inv]);
  };
  for (const initW of seedsW) {
    let W = normalizeW(initW);
    if (!W) continue;
    let cur = evalDual(W);
    let curVal = cur.lhs - cur.rhs;
    if (curVal > eps) return false;
    let step = 0.5;
    for (let iter = 0; iter < 120; iter += 1) {
      let gDotW = 0;
      const G = W.map((w, k) => {
        const g = [diffs[k][0] - aTol * cur.gRhs[k][0], diffs[k][1] - aTol * cur.gRhs[k][1], diffs[k][2] - aTol * cur.gRhs[k][2]];
        gDotW += g[0] * w[0] + g[1] * w[1] + g[2] * w[2];
        return g;
      });
      let tanNormSq = 0;
      const tan = G.map((g, k) => {
        const t = [g[0] - gDotW * W[k][0], g[1] - gDotW * W[k][1], g[2] - gDotW * W[k][2]];
        tanNormSq += t[0] * t[0] + t[1] * t[1] + t[2] * t[2];
        return t;
      });
      if (!(tanNormSq > 1e-20)) break;
      const invTan = 1 / Math.sqrt(tanNormSq);
      let improved = false;
      let tryStep = step;
      for (let ls = 0; ls < 16; ls += 1) {
        const candW = normalizeW(W.map((w, k) => [
          w[0] + tryStep * tan[k][0] * invTan,
          w[1] + tryStep * tan[k][1] * invTan,
          w[2] + tryStep * tan[k][2] * invTan
        ]));
        if (!candW) break;
        const next = evalDual(candW);
        const nextVal = next.lhs - next.rhs;
        if (nextVal > eps) return false;
        if (nextVal > curVal + 1e-12) {
          W = candW; cur = next; curVal = nextVal;
          step = Math.min(1.0, tryStep * 1.4);
          improved = true;
          break;
        }
        tryStep *= 0.5;
      }
      if (!improved) break;
    }
  }
  return true;
}

// Weighted linear-trend warm start inside the covariance ellipsoids avoids the
// O(N^4) convergence stall of cyclic POCS on noisy coplanar vertical coordinates
// and keeps interior witnesses centered rather than pinned on the speed/accel wall.
function linearWarmStart(observations, shapes, sigma, maxAccel) {
  const n = observations.length;
  const t0 = observations[0].timestamp;
  const ts = observations.map(item => (item.timestamp - t0) / 1000);
  const fixedIdx = [];
  for (let i = 0; i < n; i += 1) if (observations[i].fixed) fixedIdx.push(i);
  const fit = Array.from({length: n}, (_, i) => [...(observations[i].point ?? observations[i].center)]);
  if (fixedIdx.length >= 2) {
    const i0 = fixedIdx[0], i1 = fixedIdx[1], dt = ts[i1] - ts[i0];
    if (dt > 0) {
      const p0 = observations[i0].point ?? observations[i0].center;
      const p1 = observations[i1].point ?? observations[i1].center;
      const v = subtract(p1, p0).map(x => x / dt);
      // Fit constant acceleration anchored at fixed (p0, p1): p(t) = p0 + v*(t-t0) + 0.5*a*(t-t0)*(t-t1)
      const acc = [0, 0, 0];
      for (let ax = 0; ax < 3; ax += 1) {
        let num = 0, den = 0;
        for (let i = 0; i < n; i += 1) {
          if (observations[i].fixed) continue;
          const phi = 0.5 * (ts[i] - ts[i0]) * (ts[i] - ts[i1]);
          const w = 1 / Math.max(1e-9, observations[i].covariance[ax][ax]);
          const res = observations[i].center[ax] - (p0[ax] + v[ax] * (ts[i] - ts[i0]));
          num += w * phi * res;
          den += w * phi * phi;
        }
        if (den > 1e-12) acc[ax] = num / den;
      }
      const aNorm = norm(acc);
      if (aNorm > maxAccel * 0.95) for (let ax = 0; ax < 3; ax += 1) acc[ax] *= (maxAccel * 0.95) / aNorm;
      for (let i = 0; i < n; i += 1) {
        if (observations[i].fixed) continue;
        const phi = 0.5 * (ts[i] - ts[i0]) * (ts[i] - ts[i1]);
        const pred = p0.map((x, ax) => x + v[ax] * (ts[i] - ts[i0]) + acc[ax] * phi);
        const delta = shapes[i].project(subtract(pred, observations[i].center), sigma);
        fit[i] = observations[i].center.map((x, ax) => x + delta[ax]);
      }
      return fit;
    }
  }
  for (let ax = 0; ax < 3; ax += 1) {
    let sw = 0, st = 0, stt = 0, sy = 0, sty = 0;
    for (let i = 0; i < n; i += 1) {
      const varAx = Math.max(1e-9, observations[i].covariance[ax][ax]);
      const w = observations[i].fixed ? 1e6 / varAx : 1 / varAx;
      const y = (observations[i].point ?? observations[i].center)[ax];
      sw += w; st += w * ts[i]; stt += w * ts[i] * ts[i]; sy += w * y; sty += w * ts[i] * y;
    }
    const det = sw * stt - st * st;
    if (det > 1e-12) {
      const a = (stt * sy - st * sty) / det;
      const b = (sw * sty - st * sy) / det;
      for (let i = 0; i < n; i += 1) if (!observations[i].fixed) fit[i][ax] = a + b * ts[i];
    }
  }
  for (let i = 0; i < n; i += 1) {
    if (observations[i].fixed) continue;
    const delta = shapes[i].project(subtract(fit[i], observations[i].center), sigma);
    fit[i] = observations[i].center.map((x, ax) => x + delta[ax]);
  }
  return fit;
}

// Find an explicit trajectory witness inside the measured covariance ellipsoids.
// Combines a smooth linear-trend warm start with over-relaxed convex projections
// and checks discrete speed, secant-midpoint acceleration, and continuous-time
// braking reachability before accepting any witness.
function boundedMotionTrajectory(observations, {maxSpeedKmS = .45, maxAccelerationKmS2 = .08,
  sigma = 3, maxIterations = 128} = {}) {
  if (!Array.isArray(observations) || observations.length < 2 || observations.length > 9 ||
      ![maxSpeedKmS, maxAccelerationKmS2, sigma].every(value => Number.isFinite(value) && value > 0)) return null;
  const shapes = observations.map(item => ellipsoid(item.covariance));
  if (shapes.some(item => !item) || observations.some(item => !vector(item.center) ||
      !vector(item.point ?? item.center) || !Number.isFinite(item.timestamp))) return null;
  const intervals = observations.slice(1).map((item, index) => (item.timestamp - observations[index].timestamp) / 1000);
  if (intervals.some(value => !(value > 0))) return null;
  const constraints = [];
  intervals.forEach((dt, index) => {
    constraints.push({indices: [index, index + 1], coefficients: [-1 / dt, 1 / dt], limit: maxSpeedKmS});
    if (index > 0) {
      const previous = intervals[index - 1], separation = (previous + dt) / 2;
      constraints.push({indices: [index - 1, index, index + 1],
        coefficients: [1 / (previous * separation), -(1 / previous + 1 / dt) / separation, 1 / (dt * separation)],
        limit: maxAccelerationKmS2});
    }
  });
  const feasible = pts => {
    for (let i = 0; i < observations.length; i += 1)
      if (Math.sqrt(shapes[i].distanceSquared(subtract(pts[i], observations[i].center))) > sigma * (1 + 1e-4))
        return false;
    for (const c of constraints) {
      const val = [0, 1, 2].map(ax => c.indices.reduce((s, idx, k) => s + c.coefficients[k] * pts[idx][ax], 0));
      if (norm(val) > c.limit * (1 + 1e-4)) return false;
    }
    const secants = intervals.map((dt, i) => subtract(pts[i + 1], pts[i]).map(x => x / dt));
    for (let i = 1; i < secants.length; i += 1) {
      if (!continuousReachable(secants[i - 1], secants[i], intervals[i - 1], intervals[i], maxSpeedKmS, maxAccelerationKmS2, 1e-7))
        return false;
      if (i >= 2 && !continuousTripleReachable(secants[i - 2], secants[i - 1], secants[i],
          intervals[i - 2], intervals[i - 1], intervals[i], maxAccelerationKmS2, 1e-7))
        return false;
    }
    if (!continuousSequenceFeasible(secants, intervals, maxSpeedKmS, maxAccelerationKmS2, 1e-7)) return false;
    return true;
  };
  const runSolver = (initialPoints, budget) => {
    const points = initialPoints.map(p => [...p]);
    for (let iteration = 0; iteration < budget; iteration += 1) {
      let violation = 0;
      const relax = iteration < budget * 0.7 ? 1.35 : 1.0;
      for (const constraint of constraints) {
        const value = [0, 1, 2].map(axis => constraint.indices.reduce((sum, pointIndex, k) =>
          sum + constraint.coefficients[k] * points[pointIndex][axis], 0));
        const magnitude = norm(value);
        if (magnitude > constraint.limit) {
          violation = Math.max(violation, (magnitude - constraint.limit) / constraint.limit);
          const denom = constraint.indices.reduce((sum, pointIndex, k) =>
            observations[pointIndex].fixed ? sum : sum + constraint.coefficients[k] ** 2, 0);
          if (!(denom > 0)) return null;
          const factor = relax * (magnitude - constraint.limit) / (magnitude * denom);
          constraint.indices.forEach((pointIndex, k) => {
            if (!observations[pointIndex].fixed)
              for (let axis = 0; axis < 3; axis += 1) points[pointIndex][axis] -= factor * constraint.coefficients[k] * value[axis];
          });
        }
      }
      for (let index = 0; index < observations.length; index += 1) {
        if (observations[index].fixed) continue;
        const offset = subtract(points[index], observations[index].center);
        const distance = Math.sqrt(shapes[index].distanceSquared(offset));
        if (distance > sigma) {
          violation = Math.max(violation, (distance - sigma) / sigma);
          const projected = shapes[index].project(offset, sigma);
          points[index] = observations[index].center.map((value, axis) => value + projected[axis]);
        }
      }
      if (violation <= 1e-4 && feasible(points)) return {points, iterations: iteration + 1};
    }
    return feasible(points) ? {points, iterations: budget} : null;
  };

  // Try smooth linear-trend warm start first (fast convergence + interior witness),
  // falling back to raw-center initialization if fixed boundary constraints prefer it.
  let solved = null;
  if (maxIterations >= 2) {
    const warm = linearWarmStart(observations, shapes, sigma, maxAccelerationKmS2);
    solved = feasible(warm) ? {points: warm, iterations: 1} : runSolver(warm, maxIterations);
  }
  if (!solved) {
    const raw = observations.map(item => [...(item.point ?? item.center)]);
    solved = runSolver(raw, maxIterations);
  }
  if (!solved) return null;
  const {points, iterations} = solved;
  const distances = points.map((point, index) => Math.sqrt(shapes[index].distanceSquared(subtract(point, observations[index].center))));
  const last = points.length - 1, dt = intervals[last - 1];
  const velocity = subtract(points[last], points[last - 1]).map(value => value / dt);
  return {points, iterations, mahalanobisDistances: distances,
    maximumMahalanobisDistance: Math.max(...distances), currentMahalanobisDistance: distances[last],
    velocity, speedKmS: norm(velocity)};
}

module.exports = {ellipsoid, boundedMotionTrajectory, continuousReachable, continuousTripleReachable, continuousSequenceFeasible};
