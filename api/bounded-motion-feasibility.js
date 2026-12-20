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
const TIME_GRID_FACTOR_CACHE = new Map();
const MAX_TIME_GRID_CACHE = 128;

function getTimeGridFactors(dts, S) {
  const K = dts.length;
  let key = String(S);
  for (let k = 0; k < K; k += 1) key += ',' + dts[k];
  const cached = TIME_GRID_FACTOR_CACHE.get(key);
  if (cached) return cached;
  const M = K * S;
  const N = M + 1;
  const h = new Float64Array(M);
  let meanH = 0;
  for (let k = 0; k < K; k += 1) {
    const hk = dts[k] / S;
    for (let s = 0; s < S; s += 1) { h[k * S + s] = hk; meanH += hk; }
  }
  meanH /= M;
  const rhoV = 1.0, rhoA = 1.0;
  const wScale = new Float64Array(M);
  for (let j = 0; j < M; j += 1) wScale[j] = meanH / h[j];
  const diag = new Float64Array(N);
  const off = new Float64Array(M);
  diag.fill(rhoV);
  for (let j = 0; j < M; j += 1) {
    const c = rhoA * wScale[j] * wScale[j];
    diag[j] += c; diag[j + 1] += c; off[j] = -c;
  }
  const lDiag = new Float64Array(N);
  const lSub = new Float64Array(M);
  lDiag[0] = Math.sqrt(diag[0]);
  for (let i = 0; i < M; i += 1) {
    lSub[i] = off[i] / lDiag[i];
    lDiag[i + 1] = Math.sqrt(Math.max(1e-18, diag[i + 1] - lSub[i] * lSub[i]));
  }
  const yTmp = new Float64Array(N);
  const solveHInto = (rhs, out) => {
    yTmp[0] = rhs[0] / lDiag[0];
    for (let i = 1; i < N; i += 1) yTmp[i] = (rhs[i] - lSub[i - 1] * yTmp[i - 1]) / lDiag[i];
    out[N - 1] = yTmp[N - 1] / lDiag[N - 1];
    for (let i = N - 2; i >= 0; i -= 1) out[i] = (yTmp[i] - lSub[i] * out[i + 1]) / lDiag[i];
    return out;
  };
  const applyEInto = (x, out) => {
    for (let k = 0; k < K; k += 1) {
      const base = k * S;
      let sum = 0.5 * (x[base] + x[base + S]);
      for (let s = 1; s < S; s += 1) sum += x[base + s];
      out[k] = sum / S;
    }
    return out;
  };
  const Y = Array.from({length: K}, (_, k) => {
    const e = new Float64Array(N);
    const base = k * S;
    e[base] = 0.5 / S;
    for (let s = 1; s < S; s += 1) e[base + s] = 1.0 / S;
    e[base + S] = 0.5 / S;
    return solveHInto(e, new Float64Array(N));
  });
  const G = Array.from({length: K}, () => new Float64Array(K));
  const colTmp = new Float64Array(K);
  for (let k = 0; k < K; k += 1) {
    applyEInto(Y[k], colTmp);
    for (let r = 0; r < K; r += 1) G[r][k] = colTmp[r];
  }
  const LG = Array.from({length: K}, () => new Float64Array(K));
  for (let i = 0; i < K; i += 1) {
    for (let j = 0; j <= i; j += 1) {
      let sum = G[i][j];
      for (let p = 0; p < j; p += 1) sum -= LG[i][p] * LG[j][p];
      LG[i][j] = i === j ? Math.sqrt(Math.max(1e-18, sum)) : sum / LG[j][j];
    }
  }
  const factors = {
    K, S, M, N, h, meanH, rhoV, rhoA, wScale, lDiag, lSub, Y, LG,
    // Reusable scratch buffers for zero-allocation ADMM solves
    w: [new Float64Array(N), new Float64Array(N), new Float64Array(N)],
    zV: [new Float64Array(N), new Float64Array(N), new Float64Array(N)],
    uV: [new Float64Array(N), new Float64Array(N), new Float64Array(N)],
    zA: [new Float64Array(M), new Float64Array(M), new Float64Array(M)],
    uA: [new Float64Array(M), new Float64Array(M), new Float64Array(M)],
    rhs: new Float64Array(N),
    w0: new Float64Array(N),
    yH: new Float64Array(N),
    ew0: new Float64Array(K),
    diffB: new Float64Array(K),
    yG: new Float64Array(K),
    lam: new Float64Array(K),
  };
  if (TIME_GRID_FACTOR_CACHE.size >= MAX_TIME_GRID_CACHE) {
    TIME_GRID_FACTOR_CACHE.delete(TIME_GRID_FACTOR_CACHE.keys().next().value);
  }
  TIME_GRID_FACTOR_CACHE.set(key, factors);
  return factors;
}

// Fast constructive continuous C^{1,1} positive witness (piecewise constant acceleration):
// Given initial boundary velocity v_0, recurrence v_{k+1} = 2*u_k - v_k yields an exact
// displacement-preserving piecewise-linear velocity trajectory whose speed is bounded by
// max_k ||v_k||_2 and whose acceleration on interval k is ||v_{k+1} - v_k||_2 / dt_k.
// Sound positive certificate only: failure falls through to the full ADMM primal solver.
function fastPiecewiseConstAccelWitness(secants, dts, vLim, aLim) {
  const K = secants.length;
  const tryV0 = (vx0, vy0, vz0) => {
    if (Math.hypot(vx0, vy0, vz0) > vLim) return false;
    let vx = vx0, vy = vy0, vz = vz0;
    for (let k = 0; k < K; k += 1) {
      const u = secants[k];
      const nx = 2 * u[0] - vx, ny = 2 * u[1] - vy, nz = 2 * u[2] - vz;
      if (Math.hypot(nx, ny, nz) > vLim) return false;
      if (Math.hypot(nx - vx, ny - vy, nz - vz) > aLim * dts[k]) return false;
      vx = nx; vy = ny; vz = nz;
    }
    return true;
  };
  if (tryV0(secants[0][0], secants[0][1], secants[0][2])) return true;
  if (K >= 2) {
    const dt0 = dts[0], dt1 = dts[1], denom = dt0 + dt1;
    // Exact quadratic-in-position initial velocity matching first two secants
    const w0 = (2 * dt0 + dt1) / denom, w1 = -dt0 / denom;
    if (tryV0(
      w0 * secants[0][0] + w1 * secants[1][0],
      w0 * secants[0][1] + w1 * secants[1][1],
      w0 * secants[0][2] + w1 * secants[1][2]
    )) return true;
  }
  let mx = 0, my = 0, mz = 0;
  for (let k = 0; k < K; k += 1) { mx += secants[k][0]; my += secants[k][1]; mz += secants[k][2]; }
  return tryV0(mx / K, my / K, mz / K);
}

function primalContinuousWitness(secants, dts, maxSpeed, maxAccel, tol = 1e-6, subSteps = 8, maxIter = 500) {
  const K = secants.length;
  if (K < 1) return true;
  const vLim = maxSpeed * (1 + tol) + 1e-12;
  const aLim = maxAccel * (1 + tol) + 1e-12;
  for (let k = 0; k < K; k += 1) {
    if (!(dts[k] > 0) || norm(secants[k]) > vLim) return false;
    // Exact 3D triangular-kernel necessary condition: ||u_{k+1} - u_k||_2 <= 0.5 * aLim * (dt_k + dt_{k+1})
    if (k > 0) {
      const du = Math.hypot(
        secants[k][0] - secants[k - 1][0],
        secants[k][1] - secants[k - 1][1],
        secants[k][2] - secants[k - 1][2]
      );
      if (du > 0.5 * aLim * (dts[k - 1] + dts[k])) return false;
    }
  }
  if (fastPiecewiseConstAccelWitness(secants, dts, vLim, aLim)) return true;

  const f = getTimeGridFactors(dts, subSteps);
  const {S, M, N, h, meanH, rhoV, rhoA, wScale, lDiag, lSub, Y, LG,
    w, zV, uV, zA, uA, rhs, w0, yH, ew0, diffB, yG, lam} = f;

  for (let ax = 0; ax < 3; ax += 1) {
    uV[ax].fill(0);
    uA[ax].fill(0);
    for (let k = 0; k < K; k += 1) {
      const vk = secants[k][ax];
      const base = k * S;
      for (let s = 1; s < S; s += 1) w[ax][base + s] = vk;
      w[ax][base] = k === 0 ? vk : 0.5 * (secants[k - 1][ax] + vk);
      if (k === K - 1) w[ax][base + S] = vk;
    }
    zV[ax].set(w[ax]);
    for (let j = 0; j < M; j += 1) zA[ax][j] = wScale[j] * (w[ax][j + 1] - w[ax][j]);
  }

  const checkWitness = () => {
    for (let j = 0; j < N; j += 1) {
      if (Math.hypot(w[0][j], w[1][j], w[2][j]) > vLim) return false;
    }
    for (let j = 0; j < M; j += 1) {
      const aNorm = Math.hypot(w[0][j + 1] - w[0][j], w[1][j + 1] - w[1][j], w[2][j + 1] - w[2][j]) / h[j];
      if (aNorm > aLim) return false;
    }
    const dispTol = 1e-7 * Math.max(1, maxSpeed);
    for (let k = 0; k < K; k += 1) {
      const base = k * S;
      for (let ax = 0; ax < 3; ax += 1) {
        let sum = 0.5 * (w[ax][base] + w[ax][base + S]);
        for (let s = 1; s < S; s += 1) sum += w[ax][base + s];
        if (Math.abs(sum / S - secants[k][ax]) > dispTol) return false;
      }
    }
    return true;
  };

  const aRad = maxAccel * meanH;
  const alpha = 1.6;
  for (let it = 0; it < maxIter; it += 1) {
    for (let ax = 0; ax < 3; ax += 1) {
      const zv = zV[ax], uv = uV[ax], za = zA[ax], ua = uA[ax];
      for (let i = 0; i < N; i += 1) rhs[i] = rhoV * (zv[i] - uv[i]);
      for (let j = 0; j < M; j += 1) {
        const term = rhoA * wScale[j] * (za[j] - ua[j]);
        rhs[j] -= term; rhs[j + 1] += term;
      }
      yH[0] = rhs[0] / lDiag[0];
      for (let i = 1; i < N; i += 1) yH[i] = (rhs[i] - lSub[i - 1] * yH[i - 1]) / lDiag[i];
      w0[N - 1] = yH[N - 1] / lDiag[N - 1];
      for (let i = N - 2; i >= 0; i -= 1) w0[i] = (yH[i] - lSub[i] * w0[i + 1]) / lDiag[i];
      for (let k = 0; k < K; k += 1) {
        const base = k * S;
        let sum = 0.5 * (w0[base] + w0[base + S]);
        for (let s = 1; s < S; s += 1) sum += w0[base + s];
        diffB[k] = sum / S - secants[k][ax];
      }
      for (let i = 0; i < K; i += 1) {
        let sum = diffB[i];
        for (let q = 0; q < i; q += 1) sum -= LG[i][q] * yG[q];
        yG[i] = sum / LG[i][i];
      }
      for (let i = K - 1; i >= 0; i -= 1) {
        let sum = yG[i];
        for (let q = i + 1; q < K; q += 1) sum -= LG[q][i] * lam[q];
        lam[i] = sum / LG[i][i];
      }
      const wax = w[ax];
      for (let i = 0; i < N; i += 1) {
        let val = w0[i];
        for (let k = 0; k < K; k += 1) val -= Y[k][i] * lam[k];
        wax[i] = val;
      }
    }
    if ((it < 24 || (it & 7) === 7) && checkWitness()) return true;

    for (let i = 0; i < N; i += 1) {
      const r0 = alpha * w[0][i] + (1 - alpha) * zV[0][i] + uV[0][i];
      const r1 = alpha * w[1][i] + (1 - alpha) * zV[1][i] + uV[1][i];
      const r2 = alpha * w[2][i] + (1 - alpha) * zV[2][i] + uV[2][i];
      const nm = Math.hypot(r0, r1, r2);
      const sc = nm > maxSpeed ? maxSpeed / nm : 1.0;
      const n0 = r0 * sc, n1 = r1 * sc, n2 = r2 * sc;
      uV[0][i] = r0 - n0; uV[1][i] = r1 - n1; uV[2][i] = r2 - n2;
      zV[0][i] = n0; zV[1][i] = n1; zV[2][i] = n2;
    }
    for (let j = 0; j < M; j += 1) {
      const ws = wScale[j];
      const d0 = ws * (w[0][j + 1] - w[0][j]);
      const d1 = ws * (w[1][j + 1] - w[1][j]);
      const d2 = ws * (w[2][j + 1] - w[2][j]);
      const r0 = alpha * d0 + (1 - alpha) * zA[0][j] + uA[0][j];
      const r1 = alpha * d1 + (1 - alpha) * zA[1][j] + uA[1][j];
      const r2 = alpha * d2 + (1 - alpha) * zA[2][j] + uA[2][j];
      const nm = Math.hypot(r0, r1, r2);
      const sc = nm > aRad ? aRad / nm : 1.0;
      const n0 = r0 * sc, n1 = r1 * sc, n2 = r2 * sc;
      uA[0][j] = r0 - n0; uA[1][j] = r1 - n1; uA[2][j] = r2 - n2;
      zA[0][j] = n0; zA[1][j] = n1; zA[2][j] = n2;
    }
  }
  return checkWitness();
}

// Certified continuous-time bounded speed & Euclidean acceleration feasibility (Astra R5-C4 / R6 CRITICAL-4):
// Fast 1D necessary screen rejects obvious violations in O(K), then constructive 2-block ADMM
// certifies feasibility ONLY when an explicit continuous C^{1,1} velocity/acceleration witness
// satisfying ||v(t)||_2 <= V and ||a(t)||_2 <= A at every instant t is independently verified.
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
  return primalContinuousWitness(secants, dts, maxSpeed, maxAccel, tol);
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
