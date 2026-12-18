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
function continuousReachable(v0, v1, dt0, dt1, maxSpeed, maxAccel, tol = 1e-6) {
  const s0 = norm(v0), s1 = norm(v1);
  const vLim = maxSpeed + tol * Math.max(1, maxSpeed);
  if (s0 > vLim || s1 > vLim) return false;
  const aTol = maxAccel * (1 + tol);
  // Exact scalar braking lower bound on vector average magnitude ||vbar_next|| allowing
  // signed deceleration through zero (fixes Astra #8 / Subagent #3).
  const checkScalar = (fast, slow, dtFast, dtSlow) => {
    if (fast <= maxSpeed - .5 * aTol * dtFast) return true;
    const deficit = Math.max(0, maxSpeed - fast);
    const minExit = Math.max(0, maxSpeed - Math.sqrt(2 * aTol * dtFast * deficit));
    const minNextAvg = Math.max(0, minExit - .5 * aTol * dtSlow);
    return slow + tol * Math.max(1, maxSpeed) >= minNextAvg;
  };
  if (!checkScalar(s0, s1, dt0, dt1) || !checkScalar(s1, s0, dt1, dt0)) return false;
  // Exact zero-mean + Cauchy-Schwarz variance lower bound for boundary velocity deviation d (Astra #6):
  // Var(v) >= d^3 / (3 * A * T) + d^4 / (4 * A^2 * T * (T - d / A)) <= V^2 - ||vbar||^2.
  const boundaryRadius = (s, dt) => {
    const varBound = Math.max(0, vLim * vLim - s * s);
    const hiMax = .5 * aTol * dt;
    const minVar = d => {
      if (d <= 0) return 0;
      const rem = dt - d / aTol;
      if (rem <= 1e-12) return Infinity;
      return (d * d * d) / (3 * aTol * dt) + (d * d * d * d) / (4 * aTol * aTol * dt * rem);
    };
    if (minVar(hiMax) <= varBound) return hiMax;
    let lo = 0, hi = hiMax;
    for (let it = 0; it < 24; it += 1) {
      const mid = .5 * (lo + hi);
      if (minVar(mid) <= varBound) lo = mid; else hi = mid;
    }
    return hi;
  };
  const r0 = boundaryRadius(s0, dt0), r1 = boundaryRadius(s1, dt1);
  return norm(subtract(v1, v0)) <= r0 + r1 + tol * Math.max(1, maxSpeed);
}

// Exact overlapping triangular-kernel inequality for three consecutive secants (Astra #7):
// ||v2 - 2*v1 + v0|| <= 0.5 * A * (dt0 + dt1 + dt2) (gives 1.5*A*T for equal intervals).
function continuousTripleReachable(v0, v1, v2, dt0, dt1, dt2, maxAccel, tol = 1e-6) {
  const aTol = maxAccel * (1 + tol);
  const diff = [v2[0] - 2 * v1[0] + v0[0], v2[1] - 2 * v1[1] + v0[1], v2[2] - 2 * v1[2] + v0[2]];
  return norm(diff) <= .5 * aTol * (dt0 + dt1 + dt2) + tol * aTol * (dt0 + dt1 + dt2);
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
    for (let i = 1; i < intervals.length; i += 1) {
      const v0 = subtract(pts[i], pts[i - 1]).map(x => x / intervals[i - 1]);
      const v1 = subtract(pts[i + 1], pts[i]).map(x => x / intervals[i]);
      if (!continuousReachable(v0, v1, intervals[i - 1], intervals[i], maxSpeedKmS, maxAccelerationKmS2, 1e-4))
        return false;
      if (i >= 2) {
        const vPrev = subtract(pts[i - 1], pts[i - 2]).map(x => x / intervals[i - 2]);
        if (!continuousTripleReachable(vPrev, v0, v1, intervals[i - 2], intervals[i - 1], intervals[i], maxAccelerationKmS2, 1e-4))
          return false;
      }
    }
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

module.exports = {ellipsoid, boundedMotionTrajectory, continuousReachable, continuousTripleReachable};
