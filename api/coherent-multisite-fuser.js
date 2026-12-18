'use strict';

const {localPoint3d, geographicPoint3d, excessPath3d, tripleRoots} =
  require('./multi-illuminator-track-fusion');
const {inverse} = require('./bistatic-geolocation');
const {intersectionEllipse} = require('./altitude-envelope-fusion');
const {geographicConfig, geographicContext} = require('./replay-geographic-sites');

const C_KM_S = 299792.458;
const DOUBLE_MIN = 2.2250738585072014e-308; // IEEE-754 double normal minimum (std::numeric_limits<double>::min)

const finite = value => typeof value === 'number' && Number.isFinite(value);
const numeric = value => typeof value !== 'boolean' && value !== null && value !== '' &&
  value !== undefined && Number.isFinite(Number(value));
const radians = deg => deg * Math.PI / 180;
const degrees = rad => rad * 180 / Math.PI;
const dot = (a, b) => a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
const norm = a => Math.hypot(a[0], a[1], a[2]);
const sub = (a, b) => [a[0] - b[0], a[1] - b[1], a[2] - b[2]];
const add = (a, b) => [a[0] + b[0], a[1] + b[1], a[2] + b[2]];
const scale = (a, s) => [a[0] * s, a[1] * s, a[2] * s];
const clone = value => value === undefined ? undefined : JSON.parse(JSON.stringify(value));

const validLocation = value => [value?.latitude, value?.longitude, value?.altitude].every(numeric) &&
  Math.abs(Number(value.latitude)) <= 90 && Math.abs(Number(value.longitude)) <= 180;

const angularDifferenceDeg = (a, b) => Math.abs((((a - b) % 360) + 540) % 360 - 180);
const wrapRadians = rad => {
  let x = (rad + Math.PI) % (2 * Math.PI);
  if (x < 0) x += 2 * Math.PI;
  return x - Math.PI;
};
const bearingDegOf = point => (Math.atan2(point[0], point[1]) * 180 / Math.PI + 360) % 360;

// Exact integer-beta Gamma(K) CA-CFAR survival matching src/process/detection/IntegratedCfar.h.
// Here alpha is the power-mean threshold: P((1/K) * sum_{i=1}^K X_i / (mean noise) > alpha),
// equivalently P(sum_{i=1}^K snr_linear_i > K * alpha) under H0.
function gammaCfarSurvival(alpha, trainingCells, k) {
  if (!Number.isInteger(trainingCells) || trainingCells < 1 ||
      !Number.isInteger(k) || k < 1 || k > 8 ||
      typeof alpha !== 'number' || !Number.isFinite(alpha) || alpha < 0) {
    throw new RangeError('Integrated CFAR parameters invalid');
  }
  const x = trainingCells / (trainingCells + alpha);
  if (!(x > 0) || x > 1) return 0;
  const total = trainingCells * k + k - 1;
  let term = Math.pow(x, total);
  let result = term;
  const ratio = (1 - x) / x;
  if (term < DOUBLE_MIN || !Number.isFinite(ratio)) {
    let logTerm = total * Math.log(x);
    const logRatio = Math.log1p(-x) - Math.log(x);
    result = Math.exp(logTerm);
    for (let j = 1; j < k; j += 1) {
      logTerm += Math.log((total - j + 1) / j) + logRatio;
      result += Math.exp(logTerm);
    }
    return result;
  }
  for (let j = 1; j < k; j += 1) {
    term *= ((total - j + 1) / j) * ratio;
    result += term;
  }
  return result;
}

// Exact analytic Gamma(K) CA-CFAR power-mean threshold alpha matching IntegratedCfar.h.
function gammaCfarAlpha(pfa, trainingCells, k) {
  if (typeof pfa !== 'number' || !(pfa > 0) || !(pfa < 1) || !Number.isFinite(pfa)) {
    throw new RangeError('Integrated CFAR probability invalid');
  }
  gammaCfarSurvival(0, trainingCells, k);
  let low = 0;
  let high = 1;
  while (gammaCfarSurvival(high, trainingCells, k) > pfa) {
    if (high === Number.MAX_VALUE) {
      throw new RangeError('Integrated CFAR threshold is not representable');
    }
    high = high > Number.MAX_VALUE / 2 ? Number.MAX_VALUE : high * 2;
  }
  for (let iteration = 0; iteration < 96; iteration += 1) {
    const middle = low + (high - low) * 0.5;
    if (middle === low || middle === high) break;
    if (gammaCfarSurvival(middle, trainingCells, k) > pfa) low = middle;
    else high = middle;
  }
  return high;
}

function gammaCfarSumThreshold(pfa, trainingCells, k) {
  return k * gammaCfarAlpha(pfa, trainingCells, k);
}

// 16-point Gauss-Legendre nodes and weights on [-1, 1] for exact independent-Lomax convolution.
const GL16_NODES = Object.freeze([
  -0.9894009349916499, -0.9445750230732326, -0.8656312023878318, -0.7554044083550030,
  -0.6178762444026438, -0.4580167776572274, -0.2816035507792589, -0.0950125098376374,
   0.0950125098376374,  0.2816035507792589,  0.4580167776572274,  0.6178762444026438,
   0.7554044083550030,  0.8656312023878318,  0.9445750230732326,  0.9894009349916499
]);
const GL16_WEIGHTS = Object.freeze([
  0.0271524594117541, 0.0622535239386479, 0.0951585116824928, 0.1246289712555339,
  0.1495959888165767, 0.1691565193950025, 0.1826034150449236, 0.1894506104550685,
  0.1894506104550685, 0.1826034150449236, 0.1691565193950025, 0.1495959888165767,
  0.1246289712555339, 0.0951585116824928, 0.0622535239386479, 0.0271524594117541
]);

const INDEPENDENT_CFAR_THRESHOLD_CACHE = new Map();
const INDEPENDENT_CFAR_CACHE_LIMIT = 4096;

function normalizeTrainingCellsList(trainingCellsList) {
  if (!Array.isArray(trainingCellsList) || trainingCellsList.length < 1 || trainingCellsList.length > 64) {
    throw new RangeError('Independent CFAR trainingCellsList must contain 1 to 64 entries');
  }
  const normalized = new Array(trainingCellsList.length);
  for (let i = 0; i < trainingCellsList.length; i += 1) {
    const m = trainingCellsList[i];
    if (!Number.isInteger(m) || m < 1) {
      throw new RangeError('Independent CFAR training cell count must be a positive integer');
    }
    normalized[i] = m;
  }
  normalized.sort((a, b) => a - b);
  return normalized;
}

const lomaxLogSurvival = (r, m) => (r <= 0 ? 0 : -m * Math.log1p(r / m));
const lomaxLogPdf = (r, m) => -(m + 1) * Math.log1p(r / m);
const lomaxSurvival = (r, m) => Math.exp(lomaxLogSurvival(r, m));

// Exact log-space non-negative survival recursion step (Astra M4):
// log P(U + R_m > x) = log(S_m(x) + integral_0^x f_m(v) * S_U(x - v) dv)
// evaluated via log-sum-exp so extreme tail probabilities (e.g. 1e-308 across K=3..16)
// never underflow or clamp at DOUBLE_MIN.
function convolveLomaxLogSurvivalStep(x, m, evalPrevLogSurvival) {
  if (x <= 0) return 0;
  const logTerms = [lomaxLogSurvival(x, m)];
  const half = 0.5 * x;
  const step = Math.min(half, Math.max(0.25, 1.5 / Math.sqrt(m)));
  const cuts = [];
  let p = half;
  while (p > step && cuts.length < 48) {
    cuts.push(p);
    p *= 0.5;
  }
  const left = [0];
  for (let i = cuts.length - 1; i >= 0; i -= 1) left.push(cuts[i]);
  if (left[left.length - 1] < half) left.push(half);
  const pts = [...left];
  for (let i = left.length - 2; i >= 0; i -= 1) pts.push(x - left[i]);

  for (let pIdx = 0; pIdx < pts.length - 1; pIdx += 1) {
    const a = pts[pIdx];
    const b = pts[pIdx + 1];
    const mid = 0.5 * (a + b);
    const rad = 0.5 * (b - a);
    if (!(rad > 0)) continue;
    const logRad = Math.log(rad);
    for (let q = 0; q < 16; q += 1) {
      const v = mid + rad * GL16_NODES[q];
      const lp = evalPrevLogSurvival(x - v);
      if (Number.isFinite(lp)) {
        logTerms.push(logRad + Math.log(GL16_WEIGHTS[q]) + lomaxLogPdf(v, m) + lp);
      }
    }
  }
  let maxLog = -Infinity;
  for (let i = 0; i < logTerms.length; i += 1) if (logTerms[i] > maxLog) maxLog = logTerms[i];
  if (!Number.isFinite(maxLog)) return -Infinity;
  let sumExp = 0;
  for (let i = 0; i < logTerms.length; i += 1) sumExp += Math.exp(logTerms[i] - maxLog);
  return Math.min(0, maxLog + Math.log(sumExp));
}

// Clamped cubic spline on uniform s = log1p(u) grid returning log S(u) directly.
function makeClampedCubicLogSurvival(sMax, nGrid, y) {
  const h = sMax / nGrid;
  const invH = 1 / h;
  const fpn = (11 * y[nGrid] - 18 * y[nGrid - 1] + 9 * y[nGrid - 2] - 2 * y[nGrid - 3]) / (6 * h);
  const c = new Float64Array(nGrid + 1);
  const alpha = new Float64Array(nGrid + 1);
  const l = new Float64Array(nGrid + 1);
  const mu = new Float64Array(nGrid + 1);
  const z = new Float64Array(nGrid + 1);
  alpha[0] = 3 * ((y[1] - y[0]) * invH);
  alpha[nGrid] = 3 * (fpn - (y[nGrid] - y[nGrid - 1]) * invH);
  for (let i = 1; i < nGrid; i += 1) {
    alpha[i] = 3 * invH * (y[i + 1] - 2 * y[i] + y[i - 1]);
  }
  l[0] = 2 * h;
  mu[0] = 0.5;
  z[0] = alpha[0] / l[0];
  for (let i = 1; i < nGrid; i += 1) {
    l[i] = 4 * h - h * mu[i - 1];
    mu[i] = h / l[i];
    z[i] = (alpha[i] - h * z[i - 1]) / l[i];
  }
  l[nGrid] = h * (2 - mu[nGrid - 1]);
  z[nGrid] = (alpha[nGrid] - h * z[nGrid - 1]) / l[nGrid];
  c[nGrid] = z[nGrid];
  for (let j = nGrid - 1; j >= 0; j -= 1) {
    c[j] = z[j] - mu[j] * c[j + 1];
  }
  const b = new Float64Array(nGrid);
  const d = new Float64Array(nGrid);
  for (let i = 0; i < nGrid; i += 1) {
    b[i] = (y[i + 1] - y[i]) * invH - h * (c[i + 1] + 2 * c[i]) / 3;
    d[i] = (c[i + 1] - c[i]) / (3 * h);
  }
  return u => {
    if (u <= 0) return 0;
    const s = Math.min(sMax, Math.log1p(u));
    const pos = s * invH;
    const idx = Math.min(nGrid - 1, Math.max(0, Math.floor(pos)));
    const dx = s - idx * h;
    const logVal = y[idx] + dx * (b[idx] + dx * (c[idx] + dx * d[idx]));
    return Math.min(0, logVal);
  };
}

function buildIndependentLomaxLogEvaluator(sortedM, tMax, nGrid = 192) {
  const k = sortedM.length;
  if (k === 1) return x => lomaxLogSurvival(x, sortedM[0]);
  if (k === 2) return x => convolveLomaxLogSurvivalStep(x, sortedM[1], u => lomaxLogSurvival(u, sortedM[0]));

  const sMax = Math.log1p(Math.max(tMax, 1e-6));
  const xs = new Float64Array(nGrid + 1);
  for (let i = 0; i <= nGrid; i += 1) {
    xs[i] = Math.expm1((sMax * i) / nGrid);
  }
  let evalPrevLog = u => lomaxLogSurvival(u, sortedM[0]);
  for (let stage = 1; stage < k - 1; stage += 1) {
    const m = sortedM[stage];
    const logVals = new Float64Array(nGrid + 1);
    logVals[0] = 0;
    for (let i = 1; i <= nGrid; i += 1) {
      logVals[i] = convolveLomaxLogSurvivalStep(xs[i], m, evalPrevLog);
    }
    evalPrevLog = makeClampedCubicLogSurvival(sMax, nGrid, logVals);
  }
  const mLast = sortedM[k - 1];
  return x => convolveLomaxLogSurvivalStep(x, mLast, evalPrevLog);
}

// Exact log-survival lower bound log(1 - prod(1 - S_i(val))) without linear underflow.
function lomaxMaxLogTail(val, sortedM) {
  let maxLogS = -Infinity;
  const logS = new Float64Array(sortedM.length);
  for (let i = 0; i < sortedM.length; i += 1) {
    const ls = lomaxLogSurvival(val, sortedM[i]);
    logS[i] = ls;
    if (ls > maxLogS) maxLogS = ls;
  }
  if (maxLogS >= 0) return 0;
  if (maxLogS < -25) {
    let sumExp = 0;
    for (let i = 0; i < sortedM.length; i += 1) sumExp += Math.exp(logS[i] - maxLogS);
    return Math.min(0, maxLogS + Math.log(sumExp));
  }
  let logComplement = 0;
  for (let i = 0; i < sortedM.length; i += 1) logComplement += Math.log1p(-Math.exp(logS[i]));
  return Math.log(-Math.expm1(logComplement));
}

function independentCfarSumSurvival(sumValue, trainingCellsList) {
  if (typeof sumValue !== 'number' || !Number.isFinite(sumValue) || sumValue < 0) {
    throw new RangeError('Independent CFAR sumValue must be a non-negative finite number');
  }
  const sortedM = normalizeTrainingCellsList(trainingCellsList);
  if (sumValue === 0) return 1;
  if (sortedM.length === 1) return lomaxSurvival(sumValue, sortedM[0]);
  if (sortedM.length === 2 && sortedM[0] === 1 && sortedM[1] === 1) {
    const denom = sumValue + 2;
    return Math.min(1, Math.max(0, 2 / denom + (2 * Math.log1p(sumValue) / denom) / denom));
  }
  const logEval = buildIndependentLomaxLogEvaluator(sortedM, sumValue);
  return Math.min(1, Math.exp(Math.max(logEval(sumValue), lomaxMaxLogTail(sumValue, sortedM))));
}

// Exact inverse threshold t such that P(sum_{i=1}^K R_i > t) = pfa for independent R_i ~ F(2, 2 M_i).
function independentCfarSumThreshold(pfa, trainingCellsList) {
  if (typeof pfa !== 'number' || !(pfa > 0) || !(pfa < 1) || !Number.isFinite(pfa)) {
    throw new RangeError('Independent CFAR probability invalid');
  }
  const sortedM = normalizeTrainingCellsList(trainingCellsList);
  const k = sortedM.length;
  const logPfa = Math.log(pfa);
  if (k === 1) {
    const m = sortedM[0];
    const threshold = m * Math.expm1(-logPfa / m);
    if (!Number.isFinite(threshold)) {
      throw new RangeError('Independent CFAR threshold is not representable');
    }
    return threshold;
  }
  const cacheKey = `${pfa}|${sortedM.join(',')}`;
  const cached = INDEPENDENT_CFAR_THRESHOLD_CACHE.get(cacheKey);
  if (cached !== undefined) return cached;

  const logK = Math.log(k);
  let low = 0;
  let high = 0;
  for (let i = 0; i < k; i += 1) {
    const m = sortedM[i];
    const singleLo = m * Math.expm1(-logPfa / m);
    const unionHi = k * m * Math.expm1(-(logPfa - logK) / m);
    if (singleLo > low) low = singleLo;
    if (unionHi > high) high = unionHi;
  }
  if (!Number.isFinite(low)) {
    throw new RangeError('Independent CFAR threshold is not representable');
  }
  if (!Number.isFinite(high)) high = Number.MAX_VALUE;

  const logEvaluator = (k === 2 && sortedM[0] === 1 && sortedM[1] === 1) ?
    (val => {
      const d = val + 2;
      const log2OverD = Math.log(2) - Math.log(d);
      const ratio = Math.log1p(val) / d;
      return log2OverD + Math.log1p(ratio);
    }) :
    buildIndependentLomaxLogEvaluator(sortedM, high);
  if (Math.max(logEvaluator(high), lomaxMaxLogTail(high, sortedM)) > logPfa) {
    throw new RangeError('Independent CFAR threshold is not representable');
  }
  for (let iteration = 0; iteration < 64; iteration += 1) {
    const middle = low + (high - low) * 0.5;
    if (middle === low || middle === high) break;
    const logSurv = Math.max(logEvaluator(middle), lomaxMaxLogTail(middle, sortedM));
    if (logSurv > logPfa) low = middle;
    else high = middle;
  }

  if (INDEPENDENT_CFAR_THRESHOLD_CACHE.size >= INDEPENDENT_CFAR_CACHE_LIMIT) {
    INDEPENDENT_CFAR_THRESHOLD_CACHE.delete(INDEPENDENT_CFAR_THRESHOLD_CACHE.keys().next().value);
  }
  INDEPENDENT_CFAR_THRESHOLD_CACHE.set(cacheKey, high);
  return high;
}

// Exact Sidak multiple-testing calibration: p_trial = 1 - (1 - familyPfa)^(1 / effectiveTrials).
function sidakCalibratedPfa(familyPfa, effectiveTrials = 1) {
  if (typeof familyPfa !== 'number' || !(familyPfa > 0) || !(familyPfa < 1) || !Number.isFinite(familyPfa)) {
    throw new RangeError('Family-wise false alarm probability invalid');
  }
  if (!numeric(effectiveTrials) || Number(effectiveTrials) < 1) {
    throw new RangeError('Effective trial count must be >= 1');
  }
  const trials = Math.max(1, Number(effectiveTrials));
  if (trials === 1) return familyPfa;
  const logRate = Math.log(-Math.log1p(-familyPfa)) - Math.log(trials);
  const pTrial = logRate < -30 ? Math.exp(logRate) : -Math.expm1(-Math.exp(logRate));
  return Math.max(Number.MIN_VALUE, Math.min(familyPfa, pTrial));
}

// Exact propagated uncertainty for a linear weighted average hat{x} = sum_i w_i x_i
// with normalized weights sum_i w_i = 1 and independent errors: sigma = sqrt(sum_i w_i^2 sigma_i^2).
function weightedCombinationUncertainty(weights, sigmas) {
  if (!Array.isArray(weights) || !Array.isArray(sigmas) ||
      weights.length === 0 || weights.length !== sigmas.length) {
    throw new RangeError('Weights and sigmas must be non-empty arrays of equal length');
  }
  let weightSum = 0;
  for (let i = 0; i < weights.length; i += 1) {
    const w = Number(weights[i]);
    const s = Number(sigmas[i]);
    if (!finite(w) || !(w > 0) || !finite(s) || s < 0) {
      throw new RangeError('Weights must be positive finite numbers and sigmas non-negative finite numbers');
    }
    weightSum += w;
  }
  let variance = 0;
  for (let i = 0; i < weights.length; i += 1) {
    const normW = Number(weights[i]) / weightSum;
    const s = Number(sigmas[i]);
    variance += normW * normW * s * s;
  }
  return Math.sqrt(Math.max(0, variance));
}

// Exact propagated uncertainty for a linear weighted average hat{x} = sum_i w_i x_i
// separating independent measurement errors (variance adds as sum w_i^2 sigma_indep_i^2)
// from 100%-correlated shared motion-model errors (std adds coherently as sum w_i sigma_shared_i).
function weightedCombinationWithSharedUncertainty(weights, independentSigmas, sharedSigmas) {
  if (!Array.isArray(weights) || !Array.isArray(independentSigmas) || !Array.isArray(sharedSigmas) ||
      weights.length === 0 || weights.length !== independentSigmas.length ||
      weights.length !== sharedSigmas.length) {
    throw new RangeError('Weights, independentSigmas, and sharedSigmas must be non-empty arrays of equal length');
  }
  let weightSum = 0;
  for (let i = 0; i < weights.length; i += 1) {
    const w = Number(weights[i]);
    const sInd = Number(independentSigmas[i]);
    const sShr = Number(sharedSigmas[i]);
    if (!finite(w) || !(w > 0) || !finite(sInd) || sInd < 0 || !finite(sShr) || sShr < 0) {
      throw new RangeError('Weights must be positive finite numbers and sigmas non-negative finite numbers');
    }
    weightSum += w;
  }
  let indepVariance = 0;
  let sharedSigma = 0;
  for (let i = 0; i < weights.length; i += 1) {
    const normW = Number(weights[i]) / weightSum;
    const sInd = Number(independentSigmas[i]);
    const sShr = Number(sharedSigmas[i]);
    indepVariance += normW * normW * sInd * sInd;
    sharedSigma += normW * sShr;
  }
  const independentSigma = Math.sqrt(Math.max(0, indepVariance));
  return {
    independent_sigma: independentSigma,
    shared_sigma: sharedSigma,
    combined_sigma: Math.hypot(independentSigma, sharedSigma)
  };
}

// Exact propagated 3x3 covariance for a weighted average hat{p} = sum_i w_i p_i:
// Sigma = sum_i w_i^2 Sigma_i (with normalized weights sum_i w_i = 1).
function weightedCovarianceCombination(weights, covariances) {
  if (!Array.isArray(weights) || !Array.isArray(covariances) ||
      weights.length === 0 || weights.length !== covariances.length) {
    throw new RangeError('Weights and covariances must be non-empty arrays of equal length');
  }
  let weightSum = 0;
  for (let i = 0; i < weights.length; i += 1) {
    const w = Number(weights[i]);
    if (!finite(w) || !(w > 0)) {
      throw new RangeError('Weights must be positive finite numbers');
    }
    weightSum += w;
  }
  const combined = [[0, 0, 0], [0, 0, 0], [0, 0, 0]];
  for (let i = 0; i < weights.length; i += 1) {
    const normW = Number(weights[i]) / weightSum;
    const w2 = normW * normW;
    const cov = covariances[i];
    if (!Array.isArray(cov) || cov.length !== 3) {
      throw new RangeError('Each covariance must be a 3x3 matrix');
    }
    for (let r = 0; r < 3; r += 1) {
      for (let c = 0; c < 3; c += 1) {
        const val = Number(cov[r][c]);
        if (!finite(val)) throw new RangeError('Covariance entries must be finite');
        combined[r][c] += w2 * val;
      }
    }
  }
  return {
    covariance_enu_km2: combined,
    horizontal_sigma_km: Math.sqrt(Math.max(0, combined[0][0] + combined[1][1])),
    vertical_sigma_km: Math.sqrt(Math.max(0, combined[2][2]))
  };
}

function inverse3(matrix) {
  const [[a, b, c], [d, e, f], [g, h, i]] = matrix;
  const determinant = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
  const scaleMax = Math.max(...matrix.flat().map(Math.abs));
  if (!finite(determinant) || Math.abs(determinant) < Math.max(1e-30, scaleMax ** 3 * 1e-12)) return null;
  return {
    determinant,
    matrix: [
      [e * i - f * h, c * h - b * i, b * f - c * e],
      [f * g - d * i, a * i - c * g, c * d - a * f],
      [d * h - e * g, b * g - a * h, a * e - b * d]
    ].map(row => row.map(value => value / determinant))
  };
}

function eigenvalues3(matrix) {
  const copy = matrix.map(row => [...row]);
  for (let iteration = 0; iteration < 30; iteration += 1) {
    let p = 0, q = 1;
    for (const [row, column] of [[0, 2], [1, 2]]) {
      if (Math.abs(copy[row][column]) > Math.abs(copy[p][q])) { p = row; q = column; }
    }
    if (Math.abs(copy[p][q]) < 1e-12) break;
    const theta = 0.5 * Math.atan2(2 * copy[p][q], copy[q][q] - copy[p][p]);
    const c = Math.cos(theta), s = Math.sin(theta);
    const pp = copy[p][p], qq = copy[q][q], pq = copy[p][q];
    copy[p][p] = c * c * pp - 2 * s * c * pq + s * s * qq;
    copy[q][q] = s * s * pp + 2 * s * c * pq + c * c * qq;
    copy[p][q] = copy[q][p] = 0;
    for (let index = 0; index < 3; index += 1) {
      if (index !== p && index !== q) {
        const ip = copy[index][p], iq = copy[index][q];
        copy[index][p] = copy[p][index] = c * ip - s * iq;
        copy[index][q] = copy[q][index] = s * ip + c * iq;
      }
    }
  }
  return [copy[0][0], copy[1][1], copy[2][2]].sort((a, b) => a - b);
}

function parseExactUint64(value) {
  if (typeof value === 'bigint') {
    if (value < 0n || value >= (1n << 64n)) return null;
    return value;
  }
  if (typeof value === 'string' && /^\d+$/.test(value.trim())) {
    const parsed = BigInt(value.trim());
    return parsed >= 0n && parsed < (1n << 64n) ? parsed : null;
  }
  if (Number.isSafeInteger(value) && value >= 0) return BigInt(value);
  return null;
}

function parseEpoch(value) {
  if (value === null || value === undefined) return null;
  const UINT64_LIMIT = 1n << 64n;
  if (typeof value === 'bigint') return value >= 0n && value < UINT64_LIMIT ? value.toString() : null;
  if (typeof value === 'number') return Number.isSafeInteger(value) && value >= 0 ? String(value) : null;
  if (typeof value === 'string') {
    const trimmed = value.trim();
    if (!trimmed.length || trimmed.length > 128) return null;
    if (/^\d+$/.test(trimmed)) {
      const bi = BigInt(trimmed);
      return bi >= 0n && bi < UINT64_LIMIT ? bi.toString() : null;
    }
    return trimmed;
  }
  return null;
}

function parseSessionToken(value) {
  if (value === null || value === undefined) return {ok: true, value: null};
  if (typeof value === 'bigint') {
    return value >= 0n ? {ok: true, value: value.toString()} : {ok: false, value: null};
  }
  if (typeof value === 'number') {
    return Number.isSafeInteger(value) && value >= 0 ?
      {ok: true, value: String(value)} :
      {ok: false, value: null};
  }
  if (typeof value === 'string') {
    const trimmed = value.trim();
    if (!trimmed) return {ok: true, value: null};
    if (trimmed.length > 128 || trimmed.includes('\u0000')) return {ok: false, value: null};
    return {ok: true, value: trimmed};
  }
  return {ok: false, value: null};
}

const VALID_INPUT_SELECTION_STAGES = new Set(['pre_threshold', 'mixed', 'post_cfar']);

function normalizeSelectionStage(raw, fallback = null) {
  if (typeof raw === 'string') {
    const trimmed = raw.trim().toLowerCase();
    if (VALID_INPUT_SELECTION_STAGES.has(trimmed)) return trimmed;
    if (trimmed === 'pre_cfar' || trimmed === 'pre-threshold' || trimmed === 'pre-cfar') {
      return 'pre_threshold';
    }
    if (trimmed === 'post-cfar' || trimmed === 'finalized' || trimmed === 'legacy_post_cfar') {
      return 'post_cfar';
    }
  }
  return fallback;
}

function combineSelectionStages(stages) {
  let hasPre = false;
  let hasPost = false;
  for (const stage of stages || []) {
    if (stage === 'pre_threshold') hasPre = true;
    else if (stage === 'post_cfar') hasPost = true;
    else if (stage === 'mixed') {
      hasPre = true;
      hasPost = true;
    }
  }
  if (hasPre && hasPost) return 'mixed';
  if (hasPre) return 'pre_threshold';
  if (hasPost) return 'post_cfar';
  return 'none';
}

function hasPreThresholdSupport(stage) {
  return stage === 'pre_threshold' || stage === 'mixed';
}

function resolveCandidateSelectionStage(raw, {
  channelSelectionStage = null,
  contributorMeta,
  coherentDepth = 1,
  singleChannelCfarPassed = false
} = {}) {
  const explicit = normalizeSelectionStage(raw?.selection_stage, null);
  if (explicit) return explicit;
  if (raw?.post_cfar === true || raw?.already_finalized === true) return 'post_cfar';
  if (raw?.pre_threshold === true) return 'pre_threshold';
  const channelStage = normalizeSelectionStage(channelSelectionStage, null);
  if (channelStage) return channelStage;
  const lanes = contributorMeta?.contributing_lanes ?? 1;
  const kind = contributorMeta?.statistic_kind ?? 'single_lane_cfar';
  if (!singleChannelCfarPassed || lanes > 1 || coherentDepth > 1 || kind !== 'single_lane_cfar') {
    return 'pre_threshold';
  }
  return 'post_cfar';
}

function addBoundedSetEntry(map, key, value, limit = 64) {
  if (!map.has(key)) map.set(key, new Set());
  const set = map.get(key);
  set.add(value);
  while (set.size > limit) set.delete(set.values().next().value);
}

function collectTrackProvenance(contributors, peersSet = new Set(), sourcesSet = new Set()) {
  for (const contrib of contributors || []) {
    for (const ch of contrib?.channels || []) {
      if (ch?.peer_id) peersSet.add(ch.peer_id);
      if (ch?.node_id) peersSet.add(ch.node_id);
      if (ch?.source_key) sourcesSet.add(ch.source_key);
    }
  }
  return {peers: peersSet, sources: sourcesSet};
}

function rangeGradient(point, txEnu, rxEnu = [0, 0, 0]) {
  const fromRx = sub(point, rxEnu);
  const fromTx = sub(point, txEnu);
  const rxRange = norm(fromRx);
  const txRange = norm(fromTx);
  if (!(rxRange > 1e-6) || !(txRange > 1e-6)) return null;
  return [
    fromRx[0] / rxRange + fromTx[0] / txRange,
    fromRx[1] / rxRange + fromTx[1] / txRange,
    fromRx[2] / rxRange + fromTx[2] / txRange
  ];
}

function bistaticExcessKm(point, txEnu, rxEnu = [0, 0, 0]) {
  if (rxEnu[0] === 0 && rxEnu[1] === 0 && rxEnu[2] === 0) {
    return excessPath3d(point, txEnu);
  }
  return norm(sub(point, rxEnu)) + norm(sub(point, txEnu)) - norm(sub(txEnu, rxEnu));
}

function normalizeBearingLobe(raw, sourceKey = null) {
  if (!raw || typeof raw !== 'object') return null;
  if (raw.resolved === false || raw.bearing_resolved === false ||
      raw.publishable === false || raw.bearing_publishable === false ||
      raw.stationary_clutter === true || raw.bearing_stationary_clutter === true) return null;
  const bearingRaw = raw.bearing_deg_true ?? raw.bearing_deg ?? raw.azimuth_deg ?? raw.bearing;
  const halfWidthRaw = raw.half_width_deg ?? raw.uncertainty_deg ?? raw.sigma_deg;
  if (!numeric(bearingRaw)) return null;
  const bearing = ((Number(bearingRaw) % 360) + 360) % 360;
  const halfWidth = numeric(halfWidthRaw) && Number(halfWidthRaw) > 0 ?
    Math.min(90, Number(halfWidthRaw)) : 5;
  return {
    bearing_deg_true: bearing,
    half_width_deg: halfWidth,
    source_key: raw.source_key || sourceKey || null,
    excess_km: numeric(raw.excess_km) && Number(raw.excess_km) > 0 ? Number(raw.excess_km) : null,
    range_rate_km_s: numeric(raw.range_rate_km_s) ? Number(raw.range_rate_km_s) : null,
    candidate_index: Number.isInteger(raw.candidate_index) ? raw.candidate_index : null
  };
}

const DEFAULT_OPTIONS = Object.freeze({
  coLocationRadiusM: 100,
  receiverCoLocationRadiusM: 100,
  singleChannelPfa: 1e-4,
  sitePfa: 1e-4,
  multisitePfa: 1e-4,
  continuationPfa: 1e-3,
  defaultTrainingCells: 32,
  m: 3,
  n: 5,
  deleteAfter: 3,
  maximumCoastSeconds: 10,
  maximumSkewMs: 1500,
  rangeNoiseSigmaKm: 0.05,
  minimumAltitudeM: 0,
  maximumAltitudeM: 20000,
  maximumReceiverRangeKm: 300,
  maximumSpeedMps: 450,
  maxAccelerationMps2: 80,
  maximumCondition: 100,
  maximumHorizontalSigmaKm: 5,
  maximumVerticalSigmaKm: 5,
  maxCandidatesPerChannel: 32,
  maxCandidatesPerSite: 24,
  maxCarriersPerSite: 64,
  maxTripleEvaluations: 2048,
  maxPairEvaluations: 512,
  maxHypotheses: 128,
  maxTracks: 128,
  // Birth admission policy: 'blind-3site' (default for compatibility),
  // 'seeded-or-4site' (requires >=4 overdetermined sites, >=1 track-seeded site,
  // or calibrated bearing lobe), or '4site-only'.
  birthPolicy: 'blind-3site',
  minimumHorizontalSpeedMps: 0,
  minimumPromotionDisplacementKm: 0
});

function resolveOptions(configOrOptions = {}, extraOptions = {}) {
  const isConfig = configOrOptions && typeof configOrOptions === 'object' &&
    ('location' in configOrOptions || 'process' in configOrOptions || 'capture' in configOrOptions);
  const config = isConfig ? configOrOptions : {};
  const rawOptions = isConfig ? extraOptions : {...(configOrOptions || {}), ...(extraOptions || {})};
  const loc = config?.process?.multi_illuminator?.localization || {};
  const tracker = config?.process?.tracker || {};
  const multi = config?.process?.multi_illuminator || {};
  const merged = {...DEFAULT_OPTIONS};
  if (numeric(multi.co_location_radius_m) && Number(multi.co_location_radius_m) >= 0)
    merged.coLocationRadiusM = Number(multi.co_location_radius_m);
  if (numeric(loc.rangeNoiseSigmaKm) && Number(loc.rangeNoiseSigmaKm) > 0)
    merged.rangeNoiseSigmaKm = Number(loc.rangeNoiseSigmaKm);
  if (numeric(loc.minimumAltitudeM)) merged.minimumAltitudeM = Number(loc.minimumAltitudeM);
  if (numeric(loc.maximumAltitudeM) && Number(loc.maximumAltitudeM) > 0)
    merged.maximumAltitudeM = Number(loc.maximumAltitudeM);
  if (numeric(loc.maximumReceiverRangeKm) && Number(loc.maximumReceiverRangeKm) > 0)
    merged.maximumReceiverRangeKm = Number(loc.maximumReceiverRangeKm);
  if (numeric(loc.maximumSpeedMps) && Number(loc.maximumSpeedMps) > 0)
    merged.maximumSpeedMps = Number(loc.maximumSpeedMps);
  if (numeric(loc.maximumCondition) && Number(loc.maximumCondition) > 0)
    merged.maximumCondition = Number(loc.maximumCondition);
  if (numeric(tracker?.initiate?.M) && Number(tracker.initiate.M) >= 2)
    merged.m = Math.floor(Number(tracker.initiate.M));
  if (numeric(tracker?.initiate?.N) && Number(tracker.initiate.N) >= merged.m)
    merged.n = Math.floor(Number(tracker.initiate.N));
  if (numeric(tracker?.delete) && Number(tracker.delete) >= 1)
    merged.deleteAfter = Math.floor(Number(tracker.delete));
  for (const [key, value] of Object.entries(rawOptions || {})) {
    if (value !== undefined) merged[key] = value;
  }
  merged.m = Math.max(2, Math.floor(Number(merged.m) || DEFAULT_OPTIONS.m));
  merged.n = Math.max(merged.m, Math.floor(Number(merged.n) || DEFAULT_OPTIONS.n));
  merged.deleteAfter = Math.max(1, Math.floor(Number(merged.deleteAfter) || DEFAULT_OPTIONS.deleteAfter));
  merged.defaultTrainingCells = Math.max(1, Math.floor(Number(merged.defaultTrainingCells) || DEFAULT_OPTIONS.defaultTrainingCells));
  return {config, options: merged};
}

function groupTransmitterSites(channels, receiverOrigin, coLocationRadiusM = 100) {
  const entries = channels.map((channel, index) => ({
    index,
    channel,
    txEnu: localPoint3d(receiverOrigin, channel.transmitter),
    explicitSiteId: String(channel.transmitter?.site_id ?? channel.transmitter_site_id ?? '').trim()
  }));
  const parents = entries.map((_, i) => i);
  const inconsistent = new Set();
  const find = i => parents[i] === i ? i : (parents[i] = find(parents[i]));
  for (let i = 0; i < entries.length; i += 1) {
    for (let j = i + 1; j < entries.length; j += 1) {
      const a = entries[i], b = entries[j];
      const horizontalM = inverse(a.channel.transmitter, b.channel.transmitter).distanceM;
      const altDiffM = Math.abs(Number(a.channel.transmitter.altitude) - Number(b.channel.transmitter.altitude));
      const distanceM = Math.hypot(horizontalM, altDiffM);
      const sharedExplicit = Boolean(a.explicitSiteId && a.explicitSiteId === b.explicitSiteId);
      const conflictingExplicit = Boolean(a.explicitSiteId && b.explicitSiteId &&
        a.explicitSiteId !== b.explicitSiteId);
      if (sharedExplicit && distanceM > coLocationRadiusM) {
        inconsistent.add(i);
        inconsistent.add(j);
      }
      if (!conflictingExplicit && (sharedExplicit || distanceM <= coLocationRadiusM)) {
        parents[find(j)] = find(i);
      }
    }
  }
  const groups = new Map();
  entries.forEach((entry, index) => {
    const root = find(index);
    if (!groups.has(root)) groups.set(root, []);
    groups.get(root).push(entry);
  });
  const sites = [];
  for (const members of groups.values()) {
    if (members.some(item => inconsistent.has(item.index))) continue;
    const explicitIds = [...new Set(members.map(item => item.explicitSiteId).filter(Boolean))].sort();
    const siteId = explicitIds.length ? `site:${explicitIds.join('+')}` :
      `site:${members.map(item => item.channel.source_key).sort().join('+')}`;
    const meanTxEnu = [0, 1, 2].map(axis =>
      members.reduce((sum, item) => sum + item.txEnu[axis], 0) / members.length);
    sites.push({
      site_id: siteId,
      tx_enu: meanTxEnu,
      transmitter: clone(members[0].channel.transmitter),
      channels: members.map(item => item.channel)
    });
  }
  sites.sort((a, b) => a.site_id.localeCompare(b.site_id));
  return sites;
}

function parsePositiveSafeInt(value, minValue = 1) {
  if (value === undefined || value === null || !numeric(value)) return null;
  const parsed = Number(value);
  return Number.isSafeInteger(parsed) && parsed >= minValue ? parsed : null;
}

function parseChannelUpstreamTrials(channel, rawCandidateCount) {
  const minCount = Math.max(1, rawCandidateCount);
  const raw = channel?.searched_cells ?? channel?.upstream_trials ?? channel?.search_space_cells;
  const valid = parsePositiveSafeInt(raw, minCount);
  if (valid !== null) {
    return {
      upstream_selection_known: true,
      searched_cells: valid,
      upstream_trials: valid
    };
  }
  return {
    upstream_selection_known: false,
    searched_cells: null,
    upstream_trials: minCount
  };
}

function parseChannelInGateTrials(channel) {
  const raw = channel?.in_gate_searched_cells ?? channel?.cue_searched_cells;
  return parsePositiveSafeInt(raw, 1);
}

function combineTrialCounts(values, gridAligned = false) {
  if (!values.length) return 1;
  if (gridAligned) return Math.max(1, ...values);
  let product = 1;
  for (const val of values) {
    const next = product * Math.max(1, Number(val));
    product = Number.isFinite(next) ? next : Number.MAX_VALUE;
  }
  return product;
}

function normalizeLaneId(rawId, nodeId) {
  if (rawId === undefined || rawId === null) return null;
  const trimmed = String(rawId).trim();
  if (!trimmed) return null;
  if (trimmed.includes(':')) return trimmed;
  return nodeId ? `${nodeId}:${trimmed}` : trimmed;
}

function normalizeCandidateContributorMeta(raw, {
  nodeId = null,
  sourceKey = null,
  defaultTrainingCells = 32
} = {}) {
  const parsedLaneIds = Array.isArray(raw?.lane_ids) ?
    raw.lane_ids.map(id => normalizeLaneId(id, nodeId)).filter(Boolean) : [];
  const uniqueLaneIds = [...new Set(parsedLaneIds)];

  const parsedLaneTraining = Array.isArray(raw?.lane_training_cells) ?
    raw.lane_training_cells
      .map(v => Number(v))
      .filter(v => Number.isInteger(v) && v >= 1) : [];

  const explicitLanes = parsePositiveSafeInt(raw?.contributing_lanes, 1);
  const contributingLanes = explicitLanes ??
    (parsedLaneTraining.length >= 1 ? parsedLaneTraining.length :
      (uniqueLaneIds.length >= 1 ? uniqueLaneIds.length : 1));

  const scalarTrainingExplicit = parsePositiveSafeInt(raw?.training_cells, 1);
  const scalarTraining = scalarTrainingExplicit ??
    (parsedLaneTraining.length >= 1 ? Math.min(...parsedLaneTraining) : defaultTrainingCells);

  const statisticKind = typeof raw?.statistic_kind === 'string' && raw.statistic_kind.trim() ?
    raw.statistic_kind.trim() :
    (contributingLanes > 1 ? 'independent_lomax_sum' : 'single_lane_cfar');

  const motionSearchTrials = parsePositiveSafeInt(raw?.motion_search_trials, 1) ?? 1;

  let contributorTrainingCells;
  let trainingCountsExact = false;
  let trainingCountsMismatch = false;
  if (Array.isArray(raw?.lane_training_cells) && raw.lane_training_cells.length > 0) {
    if (parsedLaneTraining.length === contributingLanes &&
        raw.lane_training_cells.length === contributingLanes) {
      contributorTrainingCells = parsedLaneTraining;
      trainingCountsExact = true;
    } else {
      contributorTrainingCells = Array.from({length: contributingLanes}, () => scalarTraining);
      trainingCountsMismatch = true;
    }
  } else if (contributingLanes === 1) {
    contributorTrainingCells = [scalarTraining];
    trainingCountsExact = true;
  } else {
    contributorTrainingCells = Array.from({length: contributingLanes}, () => scalarTraining);
    trainingCountsExact = scalarTrainingExplicit !== null;
  }

  let contributorLaneIds = [];
  let contributorIdentitiesKnown = false;
  if (contributingLanes === 1) {
    contributorIdentitiesKnown = true;
    if (uniqueLaneIds.length === 1) {
      contributorLaneIds = uniqueLaneIds;
    } else if (sourceKey) {
      contributorLaneIds = [sourceKey];
    } else {
      contributorIdentitiesKnown = false;
    }
  } else if (uniqueLaneIds.length === contributingLanes &&
      parsedLaneIds.length === contributingLanes) {
    contributorLaneIds = [...uniqueLaneIds].sort();
    contributorIdentitiesKnown = true;
  }

  const compatibleKind = statisticKind === 'single_lane_cfar' ||
    statisticKind === 'independent_lomax_sum';
  const distributionCompatible = compatibleKind && !trainingCountsMismatch &&
    (contributingLanes <= 64);

  return {
    contributing_lanes: contributingLanes,
    statistic_kind: statisticKind,
    motion_search_trials: motionSearchTrials,
    training_cells: Math.min(...contributorTrainingCells),
    contributor_training_cells: contributorTrainingCells,
    training_counts_exact: trainingCountsExact,
    contributor_lane_ids: contributorLaneIds,
    contributor_identities_known: contributorIdentitiesKnown,
    distribution_compatible: distributionCompatible
  };
}

function combineColocatedSites(channels, receiverOrigin, options, referenceTimestamp = null) {
  const sites = groupTransmitterSites(channels, receiverOrigin, options.coLocationRadiusM);
  const resolvedRefTimestamp = numeric(referenceTimestamp) ? Number(referenceTimestamp) :
    (channels.length ? Math.max(...channels.map(ch => Number(ch.timestamp))) : 0);
  const maxAccelKmS2 = Math.max(0, Number(options.maxAccelerationMps2 ?? DEFAULT_OPTIONS.maxAccelerationMps2)) / 1000;
  const combinedSites = [];
  for (const site of sites) {
    const normalizedCandidates = [];
    let siteCandidatesTruncated = false;
    const channelSearchMeta = [];
    for (const channel of site.channels) {
      const freqHz = Number(channel.frequency_hz);
      const sampleRateHz = Number(channel.sample_rate_hz);
      const cpiSeconds = Math.max(0.05, Number(channel.cpi_seconds) || 0.5);
      const channelTimestamp = Number(channel.timestamp);
      const dt = (resolvedRefTimestamp - channelTimestamp) / 1000;
      const delayResKm = Math.max(C_KM_S / sampleRateHz, 0.01);
      const rateResKmS = C_KM_S / freqHz / cpiSeconds;
      const defaultSigmaKm = Math.hypot(delayResKm / Math.sqrt(12), options.rangeNoiseSigmaKm);
      const defaultRateSigmaKmS = Math.max(rateResKmS, 0.002);
      const channelBearingVetoed = channel.resolved === false || channel.bearing_resolved === false ||
        channel.publishable === false || channel.bearing_publishable === false ||
        channel.stationary_clutter === true || channel.bearing_stationary_clutter === true;
      const channelLobes = (!channelBearingVetoed && Array.isArray(channel.bearing_lobes)) ?
        channel.bearing_lobes.map(l => normalizeBearingLobe(l, channel.source_key)).filter(Boolean) : [];
      const rawList = Array.isArray(channel.candidates) ? channel.candidates : [];
      const trackSeeds = Array.isArray(channel.track_seeds) ? channel.track_seeds : [];
      const searchMeta = parseChannelUpstreamTrials(channel, rawList.length);
      const channelInGateTrials = parseChannelInGateTrials(channel);
      channelSearchMeta.push({
        source_key: channel.source_key,
        ...searchMeta,
        in_gate_searched_cells: channelInGateTrials
      });
      const channelCands = [];
      for (let idx = 0; idx < rawList.length; idx += 1) {
        const raw = rawList[idx];
        if (!raw || typeof raw !== 'object') continue;
        if (!numeric(raw.excess_km) || Number(raw.excess_km) <= 0) continue;
        const measuredExcessKm = Number(raw.excess_km);
        let rangeRateKmS = null;
        let dopplerHz = null;
        if (numeric(raw.range_rate_km_s)) {
          rangeRateKmS = Number(raw.range_rate_km_s);
          dopplerHz = numeric(raw.doppler_hz) ? Number(raw.doppler_hz) : -rangeRateKmS * freqHz / C_KM_S;
        } else if (numeric(raw.doppler_hz)) {
          dopplerHz = Number(raw.doppler_hz);
          rangeRateKmS = -dopplerHz * C_KM_S / freqHz;
        } else {
          continue;
        }
        // Propagate bistatic excess range to the common reference timestamp while keeping
        // independent measurement uncertainty separate from common-mode target motion error.
        const excessKm = measuredExcessKm + rangeRateKmS * dt;
        if (!finite(excessKm) || !(excessKm > 0)) continue;
        const measuredSigmaKm = numeric(raw.sigma_km) && Number(raw.sigma_km) > 0 ?
          Number(raw.sigma_km) : defaultSigmaKm;
        const measuredRateSigmaKmS = numeric(raw.range_rate_sigma_km_s) && Number(raw.range_rate_sigma_km_s) > 0 ?
          Number(raw.range_rate_sigma_km_s) : defaultRateSigmaKmS;
        const independentSigmaKm = Math.hypot(measuredSigmaKm, measuredRateSigmaKmS * Math.abs(dt));
        const sharedMotionSigmaKm = 0.5 * maxAccelKmS2 * dt * dt;
        const sigmaKm = Math.hypot(independentSigmaKm, sharedMotionSigmaKm);
        const independentRateSigmaKmS = measuredRateSigmaKmS;
        const sharedMotionRateSigmaKmS = maxAccelKmS2 * Math.abs(dt);
        const rateSigmaKmS = Math.hypot(independentRateSigmaKmS, sharedMotionRateSigmaKmS);

        let snrLinear = null;
        if (numeric(raw.snr_linear) && Number(raw.snr_linear) > 0) {
          snrLinear = Number(raw.snr_linear);
        } else if (numeric(raw.snr_db)) {
          snrLinear = Math.pow(10, Number(raw.snr_db) / 10);
        } else {
          continue;
        }
        if (!finite(snrLinear) || !(snrLinear > 0)) continue;
        const snrDb = numeric(raw.snr_db) ? Number(raw.snr_db) : 10 * Math.log10(snrLinear);
        const contributorMeta = normalizeCandidateContributorMeta(raw, {
          nodeId: channel.node_id,
          sourceKey: channel.source_key,
          defaultTrainingCells: options.defaultTrainingCells
        });
        const trainingCells = contributorMeta.training_cells;
        const coherentDepth = Number.isInteger(Number(raw.coherent_depth)) && Number(raw.coherent_depth) >= 1 ?
          Math.min(8, Math.floor(Number(raw.coherent_depth))) : 1;
        const coherence = numeric(raw.coherence) ? Math.max(0, Math.min(1, Number(raw.coherence))) : null;
        const candLobes = [];
        const candBearingVetoed = channelBearingVetoed || raw.resolved === false || raw.bearing_resolved === false ||
          raw.publishable === false || raw.bearing_publishable === false ||
          raw.stationary_clutter === true || raw.bearing_stationary_clutter === true;
        if (!candBearingVetoed) {
          if (Array.isArray(raw.bearing_lobes)) {
            for (const lobe of raw.bearing_lobes) {
              const parsed = normalizeBearingLobe(lobe, channel.source_key);
              if (parsed) candLobes.push(parsed);
            }
          } else if (numeric(raw.bearing_deg_true ?? raw.bearing_deg)) {
            const parsed = normalizeBearingLobe({
              bearing_deg_true: raw.bearing_deg_true ?? raw.bearing_deg,
              half_width_deg: raw.bearing_half_width_deg ?? raw.half_width_deg,
              resolved: raw.bearing_resolved ?? raw.resolved,
              publishable: raw.bearing_publishable ?? raw.publishable,
              stationary_clutter: raw.bearing_stationary_clutter ?? raw.stationary_clutter
            }, channel.source_key);
            if (parsed) candLobes.push(parsed);
          }
          for (const lobe of channelLobes) {
            const matchesIndex = lobe.candidate_index === null || lobe.candidate_index === idx;
            const matchesDelay = lobe.excess_km === null || Math.abs(lobe.excess_km - measuredExcessKm) <= delayResKm * 1.5;
            const matchesRate = lobe.range_rate_km_s === null ||
              Math.abs(lobe.range_rate_km_s - rangeRateKmS) <= rateResKmS * 1.5;
            if (matchesIndex && matchesDelay && matchesRate) candLobes.push(lobe);
          }
        }
        const singleAlpha = contributorMeta.distribution_compatible ?
          independentCfarSumThreshold(options.singleChannelPfa, contributorMeta.contributor_training_cells) :
          Infinity;
        const seededByTrack = raw.seeded_by_track === true || trackSeeds.some(seed => {
          if (!seed || !numeric(seed.excess_km) || (!numeric(seed.doppler_hz) && !numeric(seed.range_rate_km_s))) {
            return false;
          }
          const seedDopplerHz = numeric(seed.doppler_hz) ? Number(seed.doppler_hz) :
            -Number(seed.range_rate_km_s) * freqHz / C_KM_S;
          const seedRateKmS = numeric(seed.range_rate_km_s) ? Number(seed.range_rate_km_s) :
            -seedDopplerHz * C_KM_S / freqHz;
          const seedTs = numeric(seed.timestamp) ? Number(seed.timestamp) : channelTimestamp;
          const seedDt = (resolvedRefTimestamp - seedTs) / 1000;
          const seedExcessAtRef = Number(seed.excess_km) + seedRateKmS * seedDt;
          const seedDelayGate = Math.max(0.35, delayResKm * 2.5, 3 * sigmaKm) +
            0.5 * maxAccelKmS2 * seedDt * seedDt;
          const seedDopplerGate = Math.max(6.0, 2.5 / cpiSeconds) +
            (maxAccelKmS2 * Math.abs(seedDt) * freqHz / C_KM_S);
          return Math.abs(seedExcessAtRef - excessKm) <= seedDelayGate &&
            Math.abs(seedDopplerHz - dopplerHz) <= seedDopplerGate;
        });
        const rawCellId = raw.joint_cell_id ?? raw.grid_cell_id ?? raw.cell_id ?? null;
        const jointCellId = (rawCellId !== null && rawCellId !== undefined && String(rawCellId).trim() !== '') ?
          String(rawCellId).trim() : null;
        const singleChannelCfarPassed = contributorMeta.distribution_compatible && snrLinear > singleAlpha;
        const selectionStage = resolveCandidateSelectionStage(raw, {
          channelSelectionStage: channel.selection_stage,
          contributorMeta,
          coherentDepth,
          singleChannelCfarPassed
        });
        channelCands.push({
          site_id: site.site_id,
          source_key: channel.source_key,
          node_id: channel.node_id,
          peer_id: channel.peer_id || channel.node_id,
          server_session_id: channel.server_session_id ?? null,
          config_revision: channel.config_revision ?? null,
          carrier_key: `${channel.node_id}:${Math.round(freqHz)}`,
          frequency_hz: freqHz,
          sample_rate_hz: sampleRateHz,
          cpi_seconds: cpiSeconds,
          timestamp: resolvedRefTimestamp,
          measured_timestamp: channelTimestamp,
          reference_timestamp: resolvedRefTimestamp,
          time_offset_s: dt,
          candidate_index: idx,
          joint_cell_id: jointCellId,
          excess_km: excessKm,
          measured_excess_km: measuredExcessKm,
          range_rate_km_s: rangeRateKmS,
          doppler_hz: dopplerHz,
          snr_linear: snrLinear,
          snr_db: snrDb,
          coherent_depth: coherentDepth,
          coherence,
          training_cells: trainingCells,
          contributing_lanes: contributorMeta.contributing_lanes,
          statistic_kind: contributorMeta.statistic_kind,
          selection_stage: selectionStage,
          motion_search_trials: contributorMeta.motion_search_trials,
          contributor_training_cells: contributorMeta.contributor_training_cells,
          training_counts_exact: contributorMeta.training_counts_exact,
          contributor_lane_ids: contributorMeta.contributor_lane_ids,
          contributor_identities_known: contributorMeta.contributor_identities_known,
          distribution_compatible: contributorMeta.distribution_compatible,
          delay_resolution_km: delayResKm,
          range_rate_resolution_km_s: rateResKmS,
          measured_sigma_km: measuredSigmaKm,
          independent_sigma_km: independentSigmaKm,
          shared_motion_sigma_km: sharedMotionSigmaKm,
          sigma_km: sigmaKm,
          measured_rate_sigma_km_s: measuredRateSigmaKmS,
          independent_rate_sigma_km_s: independentRateSigmaKmS,
          shared_motion_rate_sigma_km_s: sharedMotionRateSigmaKmS,
          range_rate_sigma_km_s: rateSigmaKmS,
          searched_cells: searchMeta.searched_cells,
          upstream_selection_known: searchMeta.upstream_selection_known,
          single_channel_alpha: singleAlpha,
          single_channel_cfar_passed: singleChannelCfarPassed,
          seeded_by_track: seededByTrack,
          bearing_lobes: candLobes,
          bearing_vetoed: candBearingVetoed
        });
      }
      channelCands.sort((a, b) => b.snr_linear - a.snr_linear || a.excess_km - b.excess_km ||
        a.range_rate_km_s - b.range_rate_km_s);
      if (channel.candidates_truncated === true ||
          (Number.isInteger(channel.raw_candidate_count) && Array.isArray(channel.candidates) &&
            channel.raw_candidate_count > channel.candidates.length) ||
          channelCands.length > options.maxCandidatesPerChannel) {
        siteCandidatesTruncated = true;
      }
      normalizedCandidates.push(...channelCands.slice(0, options.maxCandidatesPerChannel));
    }

    normalizedCandidates.sort((a, b) => b.snr_linear - a.snr_linear ||
      a.excess_km - b.excess_km || a.range_rate_km_s - b.range_rate_km_s ||
      a.source_key.localeCompare(b.source_key));

    const colocatedGridAlignedRequested = options.colocatedGridAligned === true ||
      (site.channels.length > 1 && site.channels.every(ch => ch.colocated_grid_aligned === true));
    const allCandidatesHaveJointCellId = normalizedCandidates.length > 0 &&
      normalizedCandidates.every(cand => cand.joint_cell_id !== null);
    // Reducing independent product search trials to max(U_i) is only mathematically valid
    // when an upstream joint-cell search is structurally enforced via shared joint_cell_id.
    const jointCellSearchEnforced = colocatedGridAlignedRequested && allCandidatesHaveJointCellId;

    const clusters = [];
    for (const cand of normalizedCandidates) {
      const existing = clusters.find(cluster => {
        const rep = cluster.representative;
        if (jointCellSearchEnforced && rep.joint_cell_id !== cand.joint_cell_id) {
          return false;
        }
        const maxDt = Math.max(Math.abs(rep.time_offset_s), Math.abs(cand.time_offset_s));
        const delayGate = Math.max(rep.delay_resolution_km, cand.delay_resolution_km) +
          0.5 * maxAccelKmS2 * maxDt * maxDt;
        const rateGate = Math.max(rep.range_rate_resolution_km_s, cand.range_rate_resolution_km_s) +
          maxAccelKmS2 * maxDt;
        return Math.abs(rep.excess_km - cand.excess_km) <= delayGate &&
          Math.abs(rep.range_rate_km_s - cand.range_rate_km_s) <= rateGate;
      });
      if (existing) {
        const sig = `${cand.source_key}|${cand.contributing_lanes}|${cand.contributor_lane_ids.join(',')}`;
        const prior = existing.bySignature.get(sig);
        if (!prior || cand.snr_linear > prior.snr_linear) {
          existing.bySignature.set(sig, cand);
        }
      } else {
        const sig = `${cand.source_key}|${cand.contributing_lanes}|${cand.contributor_lane_ids.join(',')}`;
        const bySignature = new Map([[sig, cand]]);
        clusters.push({representative: cand, bySignature});
      }
    }

    const allChannelsKnown = channelSearchMeta.length > 0 &&
      channelSearchMeta.every(meta => meta.upstream_selection_known);
    const channelTrials = channelSearchMeta.map(m => m.upstream_trials);
    const prodUpstreamTrials = allChannelsKnown ?
      Math.max(1, clusters.length, combineTrialCounts(channelTrials, false)) :
      Math.max(1, clusters.length);
    const maxUpstreamTrials = allChannelsKnown ?
      Math.max(1, clusters.length, combineTrialCounts(channelTrials, true)) :
      Math.max(1, clusters.length);
    const allClustersCompleteJoint = jointCellSearchEnforced && clusters.length > 0 &&
      clusters.every(cluster => {
        const distinctSources = new Set([...cluster.bySignature.values()].map(c => c.source_key));
        return distinctSources.size === site.channels.length;
      });
    const siteUpstreamTrials = allClustersCompleteJoint ? maxUpstreamTrials : prodUpstreamTrials;
    const siteInGateKnown = channelSearchMeta.length > 0 &&
      channelSearchMeta.every(meta => meta.in_gate_searched_cells !== null);
    const siteInGateUpstreamTrials = siteInGateKnown ?
      combineTrialCounts(channelSearchMeta.map(m => m.in_gate_searched_cells), allClustersCompleteJoint) :
      null;
    const maxCarriersPerSite = Number.isInteger(Number(options.maxCarriersPerSite)) &&
      Number(options.maxCarriersPerSite) >= 1 ?
      Math.min(64, Math.floor(Number(options.maxCarriersPerSite))) : 64;

    const siteCandidates = [];
    for (let cIndex = 0; cIndex < clusters.length; cIndex += 1) {
      // Deterministic static structural order (NEVER rank by measured SNR before admitting
      // or capping), preferring higher-arity native pre-combined statistics first and
      // enforcing strict constituent-lane disjointness so overlapping evidence is never
      // double-counted when combined and original single-lane candidates both arrive.
      const pool = [...clusters[cIndex].bySignature.values()].sort((a, b) =>
        (b.contributing_lanes - a.contributing_lanes) ||
        a.carrier_key.localeCompare(b.carrier_key) ||
        a.source_key.localeCompare(b.source_key) ||
        a.candidate_index - b.candidate_index
      );
      const members = [];
      const usedLaneIds = new Set();
      const usedSingleCarrierKeys = new Set();
      let effectiveK = 0;
      let overlappingPrevented = 0;
      let unverifiedOverlapBlocked = false;
      let hasUnidentifiedAggregate = false;

      for (const cand of pool) {
        if (effectiveK + cand.contributing_lanes > maxCarriersPerSite) continue;
        if (!cand.contributor_identities_known) {
          if (members.length === 0) {
            members.push(cand);
            effectiveK += cand.contributing_lanes;
            hasUnidentifiedAggregate = true;
          } else {
            overlappingPrevented += 1;
            unverifiedOverlapBlocked = true;
          }
          continue;
        }
        if (hasUnidentifiedAggregate) {
          // Cannot prove this candidate is disjoint from an earlier aggregate whose
          // constituent lane IDs were not published; refuse to sum and flag uncalibrated.
          overlappingPrevented += 1;
          unverifiedOverlapBlocked = true;
          continue;
        }
        const laneOverlap = cand.contributor_lane_ids.some(lid => usedLaneIds.has(lid));
        const carrierOverlap = cand.contributing_lanes === 1 && usedSingleCarrierKeys.has(cand.carrier_key);
        if (laneOverlap || carrierOverlap) {
          overlappingPrevented += 1;
          continue;
        }
        members.push(cand);
        for (const lid of cand.contributor_lane_ids) usedLaneIds.add(lid);
        if (cand.contributing_lanes === 1) usedSingleCarrierKeys.add(cand.carrier_key);
        effectiveK += cand.contributing_lanes;
      }
      if (!members.length) continue;

      const distinctSources = new Set(members.map(m => m.source_key));
      const isCompleteJointCell = jointCellSearchEnforced && distinctSources.size === site.channels.length;
      const candUpstreamTrials = isCompleteJointCell ? maxUpstreamTrials : prodUpstreamTrials;
      const candCalibratedPfa = sidakCalibratedPfa(options.sitePfa, candUpstreamTrials);
      const weights = members.map(item => item.snr_linear);
      const snrLinearSum = weights.reduce((sum, w) => sum + w, 0);
      const meanSnrLinear = snrLinearSum / effectiveK;
      const weightSum = snrLinearSum;
      const excessKm = members.reduce((sum, item) => sum + item.excess_km * item.snr_linear, 0) / weightSum;
      const rangeRateKmS = members.reduce((sum, item) => sum + item.range_rate_km_s * item.snr_linear, 0) / weightSum;
      const trainingCellsList = members.flatMap(item => item.contributor_training_cells);
      const trainingCells = Math.min(...trainingCellsList);
      const allDistributionsCompatible = members.every(item => item.distribution_compatible === true);
      const allAggregateTrainingKnown = members.every(item =>
        item.contributing_lanes <= 1 || item.training_counts_exact === true);
      const siteSumThreshold = allDistributionsCompatible ?
        independentCfarSumThreshold(candCalibratedPfa, trainingCellsList) :
        Infinity;
      const siteAlpha = allDistributionsCompatible ? (siteSumThreshold / effectiveK) : Infinity;
      const siteCfarPassed = allDistributionsCompatible && snrLinearSum > siteSumThreshold;
      const anySinglePassed = members.some(item => item.single_channel_cfar_passed);
      const candCalibrated = allChannelsKnown && allDistributionsCompatible &&
        allAggregateTrainingKnown && !unverifiedOverlapBlocked;
      const candCalibrationBasis = !allDistributionsCompatible ?
        'incompatible-aggregate-distribution' :
        (!allAggregateTrainingKnown ? 'missing-aggregate-training-counts' :
          (unverifiedOverlapBlocked ? 'unverified-contributor-overlap' :
            (allChannelsKnown ? 'upstream-search-space' : 'retained-candidates-only-uncalibrated')));
      const bearingLobes = members.flatMap(item => item.bearing_lobes);
      // Separate independent measurement errors from 100%-correlated shared motion-model error
      const rangeUncertainty = weightedCombinationWithSharedUncertainty(
        weights,
        members.map(item => item.independent_sigma_km),
        members.map(item => item.shared_motion_sigma_km)
      );
      const rateUncertainty = weightedCombinationWithSharedUncertainty(
        weights,
        members.map(item => item.independent_rate_sigma_km_s),
        members.map(item => item.shared_motion_rate_sigma_km_s)
      );
      const combinedDelayResKm = weightedCombinationUncertainty(weights, members.map(item => item.delay_resolution_km));
      const combinedRateResKmS = weightedCombinationUncertainty(weights, members.map(item => item.range_rate_resolution_km_s));
      const contributorIdentitiesKnown = !hasUnidentifiedAggregate &&
        members.every(item => item.contributor_identities_known === true);
      const candidateSelectionStage = combineSelectionStages(members.map(item => item.selection_stage));
      const candidatePreThresholdSupport = hasPreThresholdSupport(candidateSelectionStage);
      siteCandidates.push({
        id: `${site.site_id}#${cIndex}`,
        site_id: site.site_id,
        tx_enu: site.tx_enu,
        transmitter: site.transmitter,
        reference_timestamp: resolvedRefTimestamp,
        joint_cell_id: isCompleteJointCell ? members[0].joint_cell_id : null,
        joint_cell_search_enforced: isCompleteJointCell,
        excess_km: excessKm,
        range_rate_km_s: rangeRateKmS,
        carrier_count: effectiveK,
        snr_linear_sum: snrLinearSum,
        mean_snr_linear: meanSnrLinear,
        snr_db: 10 * Math.log10(snrLinearSum),
        training_cells: trainingCells,
        training_cells_list: trainingCellsList,
        contributor_lane_ids: [...usedLaneIds].sort(),
        contributor_identities_known: contributorIdentitiesKnown,
        overlapping_contributors_prevented: overlappingPrevented,
        unverified_overlap_blocked: unverifiedOverlapBlocked,
        statistic_kind: allDistributionsCompatible ?
          (effectiveK > 1 ? 'independent_lomax_sum' : 'single_lane_cfar') :
          (members.find(m => !m.distribution_compatible)?.statistic_kind || 'unknown'),
        selection_stage: candidateSelectionStage,
        pre_cfar_coherent_fusion: candidatePreThresholdSupport,
        distribution_compatible: allDistributionsCompatible,
        site_gamma_k: effectiveK,
        site_effective_trials: candUpstreamTrials,
        site_calibrated_pfa: candCalibratedPfa,
        upstream_trials: candUpstreamTrials,
        upstream_selection_calibrated: candCalibrated,
        calibration_basis: candCalibrationBasis,
        site_cfar_alpha: siteAlpha,
        site_cfar_sum_threshold: siteSumThreshold,
        site_cfar_passed: siteCfarPassed,
        any_single_channel_cfar_passed: anySinglePassed,
        seeded_by_track: members.some(item => item.seeded_by_track === true),
        pre_cfar_site_promoted: siteCfarPassed && !anySinglePassed && candidatePreThresholdSupport,
        delay_resolution_km: combinedDelayResKm,
        range_rate_resolution_km_s: combinedRateResKmS,
        independent_sigma_km: rangeUncertainty.independent_sigma,
        shared_motion_sigma_km: rangeUncertainty.shared_sigma,
        sigma_km: rangeUncertainty.combined_sigma,
        independent_rate_sigma_km_s: rateUncertainty.independent_sigma,
        shared_motion_rate_sigma_km_s: rateUncertainty.shared_sigma,
        range_rate_sigma_km_s: rateUncertainty.combined_sigma,
        bearing_lobes: bearingLobes,
        contributors: members.map(item => ({
          source_key: item.source_key,
          node_id: item.node_id,
          peer_id: item.peer_id,
          server_session_id: item.server_session_id,
          config_revision: item.config_revision,
          frequency_hz: item.frequency_hz,
          sample_rate_hz: item.sample_rate_hz,
          cpi_seconds: item.cpi_seconds,
          excess_km: item.excess_km,
          measured_excess_km: item.measured_excess_km,
          measured_timestamp: item.measured_timestamp,
          time_offset_s: item.time_offset_s,
          measured_sigma_km: item.measured_sigma_km,
          independent_sigma_km: item.independent_sigma_km,
          shared_motion_sigma_km: item.shared_motion_sigma_km,
          sigma_km: item.sigma_km,
          measured_rate_sigma_km_s: item.measured_rate_sigma_km_s,
          independent_rate_sigma_km_s: item.independent_rate_sigma_km_s,
          shared_motion_rate_sigma_km_s: item.shared_motion_rate_sigma_km_s,
          range_rate_sigma_km_s: item.range_rate_sigma_km_s,
          searched_cells: item.searched_cells,
          upstream_selection_calibrated: item.upstream_selection_known,
          range_rate_km_s: item.range_rate_km_s,
          doppler_hz: item.doppler_hz,
          snr_linear: item.snr_linear,
          snr_db: item.snr_db,
          coherent_depth: item.coherent_depth,
          coherence: item.coherence,
          contributing_lanes: item.contributing_lanes,
          statistic_kind: item.statistic_kind,
          selection_stage: item.selection_stage,
          lane_ids: item.contributor_lane_ids,
          lane_training_cells: item.contributor_training_cells,
          training_cells: item.training_cells,
          single_channel_cfar_passed: item.single_channel_cfar_passed,
          bearing_vetoed: item.bearing_vetoed === true
        }))
      });
    }
    siteCandidates.sort((a, b) => b.mean_snr_linear - a.mean_snr_linear ||
      b.snr_linear_sum - a.snr_linear_sum || a.excess_km - b.excess_km);
    const siteAllCompatible = siteCandidates.every(c => c.distribution_compatible !== false);
    const siteHasUnverifiedOverlap = siteCandidates.some(c => c.unverified_overlap_blocked === true);
    const siteCalibrationBasis = !siteAllCompatible ?
      'incompatible-aggregate-distribution' :
      (siteHasUnverifiedOverlap ? 'unverified-contributor-overlap' :
        (allChannelsKnown ? 'upstream-search-space' : 'retained-candidates-only-uncalibrated'));
    const siteSelectionStage = combineSelectionStages(siteCandidates.map(c => c.selection_stage));
    combinedSites.push({
      ...site,
      selection_stage: siteSelectionStage,
      pre_cfar_coherent_fusion: hasPreThresholdSupport(siteSelectionStage),
      joint_cell_search_enforced: allClustersCompleteJoint,
      upstream_selection_known: allChannelsKnown,
      upstream_selection_calibrated: allChannelsKnown && siteAllCompatible && !siteHasUnverifiedOverlap,
      upstream_trials: siteUpstreamTrials,
      in_gate_selection_known: siteInGateKnown,
      in_gate_upstream_trials: siteInGateUpstreamTrials,
      calibration_basis: siteCalibrationBasis,
      candidates_truncated: siteCandidatesTruncated || siteCandidates.length > options.maxCandidatesPerSite,
      candidates: siteCandidates.slice(0, options.maxCandidatesPerSite)
    });
  }
  return combinedSites;
}

function selectSiteCandidates(point, sites, gateSigma = 3) {
  const selected = [];
  for (const site of sites) {
    let best = null;
    for (const candidate of site.candidates) {
      const residualKm = excessPath3d(point, candidate.tx_enu) - candidate.excess_km;
      const normRes = Math.abs(residualKm) / candidate.sigma_km;
      if (normRes <= gateSigma && (!best || normRes < best.normRes)) {
        best = {candidate, residualKm, normRes};
      }
    }
    if (best) selected.push(best);
  }
  return selected;
}

function rangeInformation3d(point, selected) {
  const matrix = [[0, 0, 0], [0, 0, 0], [0, 0, 0]];
  const gradient = [0, 0, 0];
  let score = 0;
  for (const {candidate} of selected) {
    const g = rangeGradient(point, candidate.tx_enu);
    if (!g) return null;
    const residual = excessPath3d(point, candidate.tx_enu) - candidate.excess_km;
    const weight = 1 / (candidate.sigma_km * candidate.sigma_km);
    score += residual * residual * weight;
    for (let r = 0; r < 3; r += 1) {
      gradient[r] += g[r] * residual * weight;
      for (let c = 0; c < 3; c += 1) matrix[r][c] += g[r] * g[c] * weight;
    }
  }
  return {matrix, gradient, score};
}

function refinePoint3d(seed, sites, acquisitionGateSigma = 3) {
  let point = [...seed];
  for (let iter = 0; iter < 16; iter += 1) {
    const selected = selectSiteCandidates(point, sites, acquisitionGateSigma);
    if (selected.length < 3) return null;
    const info = rangeInformation3d(point, selected);
    const inv = info && inverse3(info.matrix);
    if (!inv) return null;
    const step = inv.matrix.map(row => -dot(row, info.gradient));
    if (!step.every(finite) || norm(step) > 50) return null;
    if (norm(step) < 1e-7) break;
    let next = null;
    for (let factor = 1; factor >= 1 / 128; factor /= 2) {
      const trialPoint = add(point, scale(step, factor));
      const trialInfo = rangeInformation3d(trialPoint, selected);
      if (trialInfo && trialInfo.score <= info.score + 1e-12) {
        next = trialPoint;
        break;
      }
    }
    if (!next) break;
    point = next;
  }
  const selected = selectSiteCandidates(point, sites, 3);
  if (selected.length < 3) return null;
  const info = rangeInformation3d(point, selected);
  const inv = info && inverse3(info.matrix);
  if (!inv) return null;
  const eigs = eigenvalues3(info.matrix);
  if (!(eigs[0] > 0)) return null;
  const inflation = Math.max(1, info.score / Math.max(1, selected.length - 3));
  const covariance = inv.matrix.map(row => row.map(v => v * inflation));
  return {
    point,
    selected,
    info,
    uncertainty: {
      covariance_enu_km2: covariance,
      horizontal_sigma_km: Math.sqrt(Math.max(0, covariance[0][0] + covariance[1][1])),
      vertical_sigma_km: Math.sqrt(Math.max(0, covariance[2][2])),
      jacobian_condition: Math.sqrt(eigs[2] / eigs[0])
    }
  };
}

function solveDopplerVelocity3d(point, selected, maximumSpeedMps = 450) {
  if (selected.length < 3) return {available: false, consistent: false};
  const matrix = [[0, 0, 0], [0, 0, 0], [0, 0, 0]];
  const rhs = [0, 0, 0];
  const rows = [];
  for (const {candidate} of selected) {
    const g = rangeGradient(point, candidate.tx_enu);
    if (!g || !finite(candidate.range_rate_km_s)) return {available: false, consistent: false};
    const rateSigmaKmS = finite(candidate.range_rate_sigma_km_s) && candidate.range_rate_sigma_km_s > 0 ?
      candidate.range_rate_sigma_km_s : Math.max(candidate.range_rate_resolution_km_s, 0.002);
    const weight = 1 / (rateSigmaKmS * rateSigmaKmS);
    rows.push({g, rangeRateKmS: candidate.range_rate_km_s, rateSigmaKmS});
    for (let r = 0; r < 3; r += 1) {
      rhs[r] += g[r] * candidate.range_rate_km_s * weight;
      for (let c = 0; c < 3; c += 1) matrix[r][c] += g[r] * g[c] * weight;
    }
  }
  const inv = inverse3(matrix);
  if (!inv) return {available: false, consistent: false};
  const velocity = inv.matrix.map(row => dot(row, rhs));
  if (!velocity.every(finite)) return {available: false, consistent: false};
  const speedKmS = norm(velocity);
  const speedVariance = speedKmS > 1e-9 ?
    dot(scale(velocity, 1 / speedKmS), inv.matrix.map(row => dot(row, scale(velocity, 1 / speedKmS)))) :
    inv.matrix[0][0] + inv.matrix[1][1] + inv.matrix[2][2];
  const speedSigmaKmS = Math.sqrt(Math.max(0, speedVariance));
  const minPlausibleSpeedMps = Math.max(0, (speedKmS - 3 * speedSigmaKmS) * 1000);
  let chi2 = 0;
  let maxNormResidual = 0;
  for (const row of rows) {
    const residual = Math.abs(dot(row.g, velocity) - row.rangeRateKmS);
    const normRes = residual / row.rateSigmaKmS;
    chi2 += normRes * normRes;
    if (normRes > maxNormResidual) maxNormResidual = normRes;
  }
  const dof = Math.max(0, rows.length - 3);
  const speedConsistent = minPlausibleSpeedMps <= maximumSpeedMps &&
    speedKmS * 1000 <= maximumSpeedMps * 1.5 + 3 * speedSigmaKmS * 1000 &&
    Math.abs(velocity[2]) <= 0.08 + 3 * Math.sqrt(Math.max(0, inv.matrix[2][2]));
  const residualConsistent = dof === 0 || (chi2 / dof <= 9.0 && maxNormResidual <= 3.5);
  return {
    available: true,
    velocity_enu_km_s: velocity,
    speed_m_s: speedKmS * 1000,
    speed_sigma_m_s: speedSigmaKmS * 1000,
    minimum_plausible_speed_m_s: minPlausibleSpeedMps,
    residual_chi2: chi2,
    residual_dof: dof,
    max_normalized_residual: maxNormResidual,
    consistent: speedConsistent && residualConsistent
  };
}

function solveTwoSiteMinimumVelocity(point, candA, candB, maximumSpeedMps = 450) {
  const gA = rangeGradient(point, candA.tx_enu);
  const gB = rangeGradient(point, candB.tx_enu);
  if (!gA || !gB) return {available: false, consistent: false};
  const a = dot(gA, gA), b = dot(gA, gB), d = dot(gB, gB);
  const det = a * d - b * b;
  if (!(det > 1e-12)) return {available: false, consistent: false};
  const rA = candA.range_rate_km_s;
  const rB = candB.range_rate_km_s;
  // Minimum-norm solution: v = G^T (G G^T)^-1 r
  const cA = (d * rA - b * rB) / det;
  const cB = (-b * rA + a * rB) / det;
  const velocity = add(scale(gA, cA), scale(gB, cB));
  const minSpeedMps = norm(velocity) * 1000;
  const ratePad = Math.hypot(
    finite(candA.range_rate_sigma_km_s) && candA.range_rate_sigma_km_s > 0 ?
      candA.range_rate_sigma_km_s : Math.max(candA.range_rate_resolution_km_s, 0.002),
    finite(candB.range_rate_sigma_km_s) && candB.range_rate_sigma_km_s > 0 ?
      candB.range_rate_sigma_km_s : Math.max(candB.range_rate_resolution_km_s, 0.002)
  ) * 1000;
  const consistent = (minSpeedMps - 3 * ratePad) <= maximumSpeedMps;
  return {
    available: true,
    velocity_enu_km_s: velocity,
    minimum_speed_m_s: minSpeedMps,
    consistent
  };
}

function solveTwoSiteWithBearing(candA, candB, lobe, receiverOrigin, options) {
  const curve = intersectionEllipse(
    {transmitter: candA.tx_enu, excessKm: candA.excess_km},
    {transmitter: candB.tx_enu, excessKm: candB.excess_km}
  );
  if (!curve) return [];
  const sampleCount = 360;
  const targetRad = radians(lobe.bearing_deg_true);
  const sigmaAzRad = radians(Math.max(0.5, lobe.half_width_deg / 2));
  const samples = Array.from({length: sampleCount}, (_, i) => {
    const theta = (i * 2 * Math.PI) / sampleCount;
    const p = curve.point(theta);
    const rho = Math.hypot(p[0], p[1]);
    const signedRad = rho >= 0.05 ? wrapRadians(Math.atan2(p[0], p[1]) - targetRad) : null;
    return {index: i, theta, p, rho, signedRad, absDeg: signedRad === null ? Infinity : Math.abs(degrees(signedRad))};
  });

  // Find every exact zero-crossing of the bearing half-plane with the 3D ellipse,
  // plus grazing local minima inside the bearing lobe (so an airborne crossing is
  // never masked by an underground vertical mirror at the same azimuth).
  const seeds = [];
  const addSeed = p => {
    if (norm(p) > options.maximumReceiverRangeKm * 1.5) return;
    if (!seeds.some(existing => norm(sub(existing.p, p)) < 0.25)) seeds.push({p});
  };
  for (let i = 0; i < sampleCount; i += 1) {
    const curr = samples[i];
    const next = samples[(i + 1) % sampleCount];
    const prev = samples[(i - 1 + sampleCount) % sampleCount];
    if (curr.signedRad !== null && next.signedRad !== null &&
        Math.abs(curr.signedRad - next.signedRad) < Math.PI / 2 &&
        ((curr.signedRad <= 0 && next.signedRad >= 0) || (curr.signedRad >= 0 && next.signedRad <= 0))) {
      const denom = Math.abs(curr.signedRad) + Math.abs(next.signedRad);
      const frac = denom > 1e-12 ? Math.abs(curr.signedRad) / denom : 0.5;
      const thetaCross = curr.theta + frac * (2 * Math.PI / sampleCount);
      addSeed(curve.point(thetaCross));
    }
    if (curr.absDeg <= lobe.half_width_deg + 2 &&
        curr.absDeg <= prev.absDeg && curr.absDeg <= next.absDeg) {
      addSeed(curr.p);
    }
  }
  if (!seeds.length) return [];

  const infoWithBearing = point => {
    const rho2 = point[0] * point[0] + point[1] * point[1];
    if (!(rho2 > 1e-6)) return null;
    const gA = rangeGradient(point, candA.tx_enu);
    const gB = rangeGradient(point, candB.tx_enu);
    if (!gA || !gB) return null;
    const gAz = [point[1] / rho2, -point[0] / rho2, 0];
    const rA = excessPath3d(point, candA.tx_enu) - candA.excess_km;
    const rB = excessPath3d(point, candB.tx_enu) - candB.excess_km;
    const rAz = wrapRadians(Math.atan2(point[0], point[1]) - targetRad);
    const rows = [
      {g: gA, r: rA, w: 1 / (candA.sigma_km * candA.sigma_km)},
      {g: gB, r: rB, w: 1 / (candB.sigma_km * candB.sigma_km)},
      {g: gAz, r: rAz, w: 1 / (sigmaAzRad * sigmaAzRad)}
    ];
    const matrix = [[0, 0, 0], [0, 0, 0], [0, 0, 0]];
    const gradient = [0, 0, 0];
    let score = 0;
    for (const row of rows) {
      score += row.r * row.r * row.w;
      for (let r = 0; r < 3; r += 1) {
        gradient[r] += row.g[r] * row.r * row.w;
        for (let c = 0; c < 3; c += 1) matrix[r][c] += row.g[r] * row.g[c] * row.w;
      }
    }
    return {matrix, gradient, score, rA, rB, rAz};
  };

  const results = [];
  for (const seed of seeds) {
    let point = [...seed.p];
    for (let iter = 0; iter < 16; iter += 1) {
      const info = infoWithBearing(point);
      const inv = info && inverse3(info.matrix);
      if (!inv) { point = null; break; }
      const step = inv.matrix.map(row => -dot(row, info.gradient));
      if (!step.every(finite) || norm(step) > 50) { point = null; break; }
      if (norm(step) < 1e-7) break;
      let next = null;
      for (let factor = 1; factor >= 1 / 128; factor /= 2) {
        const trial = add(point, scale(step, factor));
        const trialInfo = infoWithBearing(trial);
        if (trialInfo && trialInfo.score <= info.score + 1e-12) {
          next = trial;
          break;
        }
      }
      if (!next) break;
      point = next;
    }
    if (!point) continue;
    const finalInfo = infoWithBearing(point);
    const inv = finalInfo && inverse3(finalInfo.matrix);
    if (!inv) continue;
    if (Math.abs(finalInfo.rA) > 3 * candA.sigma_km ||
        Math.abs(finalInfo.rB) > 3 * candB.sigma_km ||
        Math.abs(degrees(finalInfo.rAz)) > lobe.half_width_deg) continue;
    const eigs = eigenvalues3(finalInfo.matrix);
    if (!(eigs[0] > 0)) continue;
    const cov = inv.matrix;
    const horizontalSigma = Math.sqrt(Math.max(0, cov[0][0] + cov[1][1]));
    const verticalSigma = Math.sqrt(Math.max(0, cov[2][2]));
    const condition = Math.sqrt(eigs[2] / eigs[0]);
    const geo = geographicPoint3d(receiverOrigin, point);
    if (geo.altitude < options.minimumAltitudeM || geo.altitude > options.maximumAltitudeM ||
        norm(point) > options.maximumReceiverRangeKm) continue;
    if (![horizontalSigma, verticalSigma, condition].every(finite) ||
        horizontalSigma > options.maximumHorizontalSigmaKm * 2 ||
        verticalSigma > options.maximumVerticalSigmaKm * 2 ||
        condition > options.maximumCondition * 2) continue;
    const doppler = solveTwoSiteMinimumVelocity(point, candA, candB, options.maximumSpeedMps);
    if (!doppler.consistent) continue;
    results.push({
      point,
      geographic: geo,
      info: finalInfo,
      uncertainty: {
        covariance_enu_km2: cov,
        horizontal_sigma_km: horizontalSigma,
        vertical_sigma_km: verticalSigma,
        jacobian_condition: condition
      },
      doppler,
      bearing_residual_deg: Math.abs(degrees(finalInfo.rAz)),
      lobe
    });
  }
  return results;
}

function jointGammaTest(siteCandidates, pfa, effectiveTrials = 1) {
  const siteCount = siteCandidates.length;
  // Cross-site contributor disjointness defense: refuse to double-count if two site
  // candidates share any underlying constituent lane ID or carry incompatible distributions.
  const seenLaneIds = new Set();
  let overlappingContributorsDetected = false;
  let allDistributionsCompatible = true;
  for (const item of siteCandidates) {
    if (item.distribution_compatible === false) allDistributionsCompatible = false;
    if (Array.isArray(item.contributor_lane_ids)) {
      for (const lid of item.contributor_lane_ids) {
        if (seenLaneIds.has(lid)) overlappingContributorsDetected = true;
        seenLaneIds.add(lid);
      }
    }
  }
  const totalCarriers = siteCandidates.reduce((sum, item) => sum + item.carrier_count, 0);
  const fullTrainingCellsList = siteCandidates.flatMap(item =>
    Array.isArray(item.training_cells_list) && item.training_cells_list.length === item.carrier_count ?
      item.training_cells_list :
      Array.from({length: Math.max(1, item.carrier_count || 1)}, () => item.training_cells)
  );
  const trials = Math.max(1, Math.floor(Number(effectiveTrials) || 1));
  const calibratedPfa = sidakCalibratedPfa(pfa, trials);

  let gammaK;
  let jointSnrLinear;
  let trainingCellsList;
  if (fullTrainingCellsList.length <= 64) {
    gammaK = fullTrainingCellsList.length;
    jointSnrLinear = siteCandidates.reduce((sum, item) => sum + item.snr_linear_sum, 0);
    trainingCellsList = fullTrainingCellsList;
  } else {
    // Defensive cap for >64 combined channels (preserve deterministic site order without selection bias)
    const perSiteChannels = [];
    for (const item of siteCandidates) {
      const list = Array.isArray(item.training_cells_list) && item.training_cells_list.length === item.carrier_count ?
        item.training_cells_list :
        Array.from({length: Math.max(1, item.carrier_count || 1)}, () => item.training_cells);
      const contribs = Array.isArray(item.contributors) && item.contributors.length === list.length ?
        item.contributors : null;
      for (let i = 0; i < list.length && perSiteChannels.length < 64; i += 1) {
        perSiteChannels.push({
          trainingCells: list[i],
          snrLinear: contribs ? contribs[i].snr_linear : item.mean_snr_linear
        });
      }
    }
    gammaK = perSiteChannels.length;
    jointSnrLinear = perSiteChannels.reduce((sum, ch) => sum + ch.snrLinear, 0);
    trainingCellsList = perSiteChannels.map(ch => ch.trainingCells);
  }
  const trainingCells = Math.min(...trainingCellsList);
  const gammaSumThreshold = allDistributionsCompatible ?
    independentCfarSumThreshold(calibratedPfa, trainingCellsList) :
    Infinity;
  const gammaAlpha = allDistributionsCompatible ? (gammaSumThreshold / gammaK) : Infinity;
  const passed = allDistributionsCompatible && !overlappingContributorsDetected &&
    jointSnrLinear > gammaSumThreshold;
  const anySingleChannelPassed = siteCandidates.some(item => item.any_single_channel_cfar_passed);
  return {
    site_count: siteCount,
    carrier_count: totalCarriers,
    gamma_k: gammaK,
    training_cells: trainingCells,
    training_cells_list: trainingCellsList,
    cfar_distribution: allDistributionsCompatible ? 'independent-lomax-sum' : 'incompatible-aggregate-distribution',
    overlapping_contributors_detected: overlappingContributorsDetected,
    effective_trials: trials,
    calibrated_pfa: calibratedPfa,
    joint_snr_linear: jointSnrLinear,
    joint_mean_snr_linear: jointSnrLinear / gammaK,
    joint_snr_db: 10 * Math.log10(Math.max(1e-12, jointSnrLinear)),
    gamma_alpha: gammaAlpha,
    gamma_sum_threshold: gammaSumThreshold,
    passed,
    any_single_channel_cfar_passed: anySingleChannelPassed,
    pre_cfar_promoted: passed && !anySingleChannelPassed
  };
}

function regularizedPositionUpdate(priorPoint, matchedSites, priorSigmaKm = 0.5, priorCovKm2 = null) {
  let point = [...priorPoint];
  let priorInfo = null;
  if (Array.isArray(priorCovKm2) && priorCovKm2.length === 3) {
    const invP = inverse3(priorCovKm2);
    if (invP) priorInfo = invP.matrix;
  }
  const priorWeight = 1 / (priorSigmaKm * priorSigmaKm);
  if (!priorInfo) {
    priorInfo = [
      [priorWeight, 0, 0],
      [0, priorWeight, 0],
      [0, 0, priorWeight]
    ];
  }
  const compute = p => {
    const matrix = priorInfo.map(row => [...row]);
    const diff = sub(p, priorPoint);
    const gradient = priorInfo.map(row => dot(row, diff));
    let score = dot(diff, gradient);
    for (const {candidate} of matchedSites) {
      const g = rangeGradient(p, candidate.tx_enu);
      if (!g) return null;
      const r = excessPath3d(p, candidate.tx_enu) - candidate.excess_km;
      const w = 1 / (candidate.sigma_km * candidate.sigma_km);
      score += r * r * w;
      for (let row = 0; row < 3; row += 1) {
        gradient[row] += g[row] * r * w;
        for (let col = 0; col < 3; col += 1) matrix[row][col] += g[row] * g[col] * w;
      }
    }
    return {matrix, gradient, score};
  };
  for (let iter = 0; iter < 10; iter += 1) {
    const info = compute(point);
    const inv = info && inverse3(info.matrix);
    if (!inv) break;
    const step = inv.matrix.map(row => -dot(row, info.gradient));
    if (!step.every(finite) || norm(step) > 20) break;
    if (norm(step) < 1e-6) break;
    let next = null;
    for (let factor = 1; factor >= 1 / 64; factor /= 2) {
      const trial = add(point, scale(step, factor));
      const trialInfo = compute(trial);
      if (trialInfo && trialInfo.score <= info.score + 1e-12) {
        next = trial;
        break;
      }
    }
    if (!next) break;
    point = next;
  }
  const finalInfo = compute(point);
  const inv = finalInfo && inverse3(finalInfo.matrix);
  const cov = inv ? inv.matrix : (priorCovKm2 || [[priorSigmaKm ** 2, 0, 0], [0, priorSigmaKm ** 2, 0], [0, 0, priorSigmaKm ** 2]]);
  return {
    point,
    uncertainty: {
      covariance_enu_km2: cov,
      horizontal_sigma_km: Math.sqrt(Math.max(0, cov[0][0] + cov[1][1])),
      vertical_sigma_km: Math.sqrt(Math.max(0, cov[2][2])),
      jacobian_condition: inv ? (() => {
        const eigs = eigenvalues3(finalInfo.matrix);
        return eigs[0] > 0 ? Math.sqrt(eigs[2] / eigs[0]) : 1;
      })() : 1
    }
  };
}

function regularizedVelocityUpdate(point, priorVelocity, matchedSites, priorSigmaKmS = 0.05) {
  const priorWeight = 1 / (priorSigmaKmS * priorSigmaKmS);
  const matrix = [
    [priorWeight, 0, 0],
    [0, priorWeight, 0],
    [0, 0, priorWeight]
  ];
  const rhs = scale(priorVelocity, priorWeight);
  for (const {candidate} of matchedSites) {
    const g = rangeGradient(point, candidate.tx_enu);
    if (!g || !finite(candidate.range_rate_km_s)) continue;
    const rateSigma = finite(candidate.range_rate_sigma_km_s) && candidate.range_rate_sigma_km_s > 0 ?
      candidate.range_rate_sigma_km_s : Math.max(candidate.range_rate_resolution_km_s, 0.002);
    const w = 1 / (rateSigma * rateSigma);
    for (let r = 0; r < 3; r += 1) {
      rhs[r] += g[r] * candidate.range_rate_km_s * w;
      for (let c = 0; c < 3; c += 1) matrix[r][c] += g[r] * g[c] * w;
    }
  }
  const inv = inverse3(matrix);
  if (!inv) return [...priorVelocity];
  const velocity = inv.matrix.map(row => dot(row, rhs));
  return velocity.every(finite) ? velocity : [...priorVelocity];
}

class CoherentMultisiteFuser {
  constructor(configOrOptions = {}, extraOptions = {}) {
    const {config, options} = resolveOptions(configOrOptions, extraOptions);
    this.config = config;
    this.options = options;
    this.maxSpeedKmS = this.options.maximumSpeedMps / 1000;
    this.maxAccelerationKmS2 = this.options.maxAccelerationMps2 / 1000;
    this.receiverOrigin = validLocation(this.options.receiver) ? clone(this.options.receiver) :
      validLocation(this.config?.location?.rx) ? clone(this.config.location.rx) : null;
    this.reset();
  }

  reset() {
    this.tracks = new Map();
    this.nextTrackId = 1;
    // source_key -> {peer_id, source_key, server_session_id, config_revision, session_key, epoch, domain_key, first_sample: BigInt, end_sample: BigInt, timestamp}
    this.sourceWatermarks = new Map();
    this.peerSessions = new Map(); // peer_id -> {server_session_id, config_revision, session_key, updated_at}
    this.retiredSessionsByPeer = new Map(); // peer_id -> Set<string>
    this.retiredSessionKeysByPeer = new Map(); // peer_id -> Set<string>
    this.retiredDomainsBySource = new Map(); // source_key -> Set<string>
    this.retiredEpochs = new Map(); // `${source_key}\0${session_key}` -> Set<string>
    this.lastChannels = [];
    this.lastResult = null;
    this.lastUpdateAt = null;
    this.lastTimestamp = null;
    this.lastAcceptedReferenceTimestamp = null;
  }

  validateChannel(channel, bundleMeta = {}) {
    if (!channel || typeof channel !== 'object') return {ok: false, reason: 'invalid-channel'};
    const sourceKey = String(channel.source_key || '').trim();
    const nodeId = String(channel.node_id || '').trim();
    if (!sourceKey || !nodeId) return {ok: false, reason: 'missing-channel-identity'};

    const fedPeerToken = parseSessionToken(bundleMeta?.federation_peer_id);
    if (!fedPeerToken.ok) return {ok: false, reason: 'invalid-federation-peer-identity'};
    if (fedPeerToken.value !== null) {
      if (bundleMeta?.node_id !== fedPeerToken.value || nodeId !== fedPeerToken.value ||
          !sourceKey.startsWith(`${fedPeerToken.value}:`)) {
        return {ok: false, reason: 'mismatched-federation-peer-identity'};
      }
    }
    const peerId = fedPeerToken.value || nodeId;

    const bundleSession = parseSessionToken(bundleMeta?.server_session_id);
    const channelSession = parseSessionToken(channel.server_session_id);
    if (!bundleSession.ok || !channelSession.ok) {
      return {ok: false, reason: 'invalid-server-session-id'};
    }
    if (bundleSession.value !== null && channelSession.value !== null &&
        bundleSession.value !== channelSession.value) {
      return {ok: false, reason: 'mismatched-server-session-id'};
    }
    const serverSessionId = channelSession.value ?? bundleSession.value ?? null;

    const bundleRevision = parseSessionToken(bundleMeta?.config_revision);
    const channelRevision = parseSessionToken(channel.config_revision);
    if (!bundleRevision.ok || !channelRevision.ok) {
      return {ok: false, reason: 'invalid-config-revision'};
    }
    if (bundleRevision.value !== null && channelRevision.value !== null &&
        bundleRevision.value !== channelRevision.value) {
      return {ok: false, reason: 'mismatched-config-revision'};
    }
    const configRevision = channelRevision.value ?? bundleRevision.value ?? null;

    if (!validLocation(channel.receiver) || !validLocation(channel.transmitter)) {
      return {ok: false, reason: 'invalid-channel-geometry'};
    }
    const freqHz = Number(channel.frequency_hz);
    const sampleRateHz = Number(channel.sample_rate_hz);
    const cpiSeconds = Number(channel.cpi_seconds);
    const timestamp = Number(channel.timestamp);
    if (!finite(freqHz) || !(freqHz > 0) || !finite(sampleRateHz) || !(sampleRateHz > 0) ||
        !finite(cpiSeconds) || !(cpiSeconds > 0) || cpiSeconds > 60 ||
        !finite(timestamp) || timestamp < 0) {
      return {ok: false, reason: 'invalid-channel-parameters'};
    }
    if (!Array.isArray(channel.candidates)) {
      return {ok: false, reason: 'invalid-candidates-array'};
    }
    const lineage = channel.lineage;
    const epoch = parseEpoch(lineage?.epoch);
    const firstSample = parseExactUint64(lineage?.first_sample);
    const endSample = parseExactUint64(lineage?.end_sample);
    if (epoch === null || firstSample === null || endSample === null || endSample <= firstSample) {
      return {ok: false, reason: 'invalid-sample-lineage'};
    }

    const sessionKey = `${serverSessionId ?? ''}\u0000${configRevision ?? ''}`;
    const epochScopeKey = `${sourceKey}\u0000${sessionKey}`;
    const domainKey = `${peerId}\u0000${sourceKey}\u0000${sessionKey}\u0000${epoch}`;

    if (serverSessionId !== null && this.retiredSessionsByPeer.get(peerId)?.has(serverSessionId)) {
      return {ok: false, reason: 'retired-server-session'};
    }
    if ((serverSessionId !== null || configRevision !== null) &&
        this.retiredSessionKeysByPeer.get(peerId)?.has(sessionKey)) {
      return {ok: false, reason: 'retired-session-or-config-revision'};
    }
    if (this.retiredDomainsBySource.get(sourceKey)?.has(domainKey)) {
      return {ok: false, reason: 'retired-source-lineage'};
    }

    const priorPeer = this.peerSessions.get(peerId);
    let sessionTransition = false;
    if (priorPeer) {
      if (priorPeer.server_session_id !== null && serverSessionId === null) {
        return {ok: false, reason: 'missing-server-session-id'};
      }
      if (priorPeer.config_revision !== null && configRevision === null) {
        return {ok: false, reason: 'missing-config-revision'};
      }
      if (priorPeer.session_key !== sessionKey) {
        if (priorPeer.server_session_id === serverSessionId && priorPeer.config_revision !== configRevision) {
          const curRevNum = parseExactUint64(configRevision);
          const priorRevNum = parseExactUint64(priorPeer.config_revision);
          if (curRevNum !== null && priorRevNum !== null && curRevNum < priorRevNum) {
            return {ok: false, reason: 'regressing-config-revision'};
          }
        }
        sessionTransition = true;
      }
    }

    const prior = this.sourceWatermarks.get(sourceKey);
    if (prior) {
      if (prior.peer_id !== peerId) {
        return {ok: false, reason: 'mismatched-source-peer'};
      }
      if (prior.session_key === sessionKey) {
        if (finite(prior.timestamp) && timestamp <= prior.timestamp) {
          return {ok: false, reason: 'regressing-event-timestamp'};
        }
        if (epoch === prior.epoch) {
          if (endSample <= prior.end_sample) {
            return {ok: false, reason: 'replayed-or-non-advancing-sample-interval'};
          }
          if (firstSample <= prior.first_sample) {
            return {ok: false, reason: 'non-advancing-first-sample'};
          }
          const prevLen = prior.end_sample - prior.first_sample;
          const minAdvance = (prevLen + 3n) / 4n;
          if ((firstSample - prior.first_sample) < minAdvance) {
            return {ok: false, reason: 'insufficient-sample-advance'};
          }
        } else {
          const retired = this.retiredEpochs.get(epochScopeKey);
          if (retired?.has(epoch)) {
            return {ok: false, reason: 'replayed-retired-epoch'};
          }
          const curNum = parseExactUint64(epoch);
          const priorNum = parseExactUint64(prior.epoch);
          if (curNum !== null && priorNum !== null && curNum < priorNum) {
            return {ok: false, reason: 'regressing-epoch'};
          }
        }
      } else {
        if (prior.server_session_id === serverSessionId && prior.config_revision !== configRevision) {
          const curRevNum = parseExactUint64(configRevision);
          const priorRevNum = parseExactUint64(prior.config_revision);
          if (curRevNum !== null && priorRevNum !== null && curRevNum < priorRevNum) {
            return {ok: false, reason: 'regressing-config-revision'};
          }
        }
        sessionTransition = true;
      }
    }
    return {
      ok: true,
      epoch,
      firstSample,
      endSample,
      timestamp,
      sourceKey,
      nodeId,
      peerId,
      serverSessionId,
      configRevision,
      sessionKey,
      epochScopeKey,
      domainKey,
      sessionTransition
    };
  }

  publicTrack(track, timestamp) {
    const elapsed = Math.max(0, (timestamp - track.timestamp) / 1000);
    const point = add(track.point, scale(track.velocity, elapsed));
    const position = geographicPoint3d(this.receiverOrigin, point);
    const state = track.confirmed ?
      (track.misses > 0 ? 'COHERENT_MULTISITE_COASTING' : 'COHERENT_MULTISITE_ACTIVE') :
      'COHERENT_MULTISITE_CANDIDATE';
    const selectionStage = track.selectionStage || 'none';
    const preThresholdSupport = hasPreThresholdSupport(selectionStage);
    return {
      id: track.id,
      state,
      ...position,
      local_east_km: point[0],
      local_north_km: point[1],
      local_up_km: point[2],
      velocity_east_km_s: track.velocity[0],
      velocity_north_km_s: track.velocity[1],
      velocity_up_km_s: track.velocity[2],
      speed_m_s: norm(track.velocity) * 1000,
      timestamp,
      measurement_timestamp: track.timestamp,
      supporting_cpis: track.hits.filter(Boolean).length,
      required_supporting_cpis: this.options.m,
      misses: track.misses,
      distinct_sites: track.distinctSites,
      carrier_count: track.carrierCount,
      joint_snr_linear: track.jointSnrLinear,
      joint_snr_db: track.jointSnrDb,
      gamma_k: track.gammaK,
      gamma_alpha: track.gammaAlpha,
      gamma_sum_threshold: track.gammaSumThreshold,
      effective_trials: track.effectiveTrials ?? 1,
      calibrated_pfa: track.calibratedPfa ?? null,
      upstream_selection_calibrated: Boolean(track.upstreamSelectionCalibrated),
      calibration_basis: track.calibrationBasis || 'retained-candidates-only-uncalibrated',
      selection_stage: selectionStage,
      pre_cfar_coherent_fusion: preThresholdSupport,
      pre_cfar_promoted: Boolean(track.preCfarPromoted) && preThresholdSupport,
      geometry_mode: track.geometryMode,
      continuation_mode: track.continuationMode,
      bearing_lobe: track.bearingLobe || null,
      uncertainty: track.uncertainty,
      contributors: track.misses > 0 ? [] : track.contributors
    };
  }

  update(input, now = Date.now()) {
    const bundles = Array.isArray(input) ? input : (input ? [input] : []);
    const rejectedChannels = [];
    const candidateChannels = [];
    const preservedResultStage = this.lastResult?.selection_stage || 'none';
    const preservedInputStage = this.lastResult?.input_selection_stage || preservedResultStage;
    const preservedPreCfar = hasPreThresholdSupport(preservedResultStage);

    const expectedReplay = this.config?.capture?.replay?.state === true;
    const isReplayMarked = obj => obj?.replay === true ||
      obj?.geographic_provenance?.replay === true ||
      obj?.geographic_provenance?.mode === 'replay';
    for (const bundle of bundles) {
      if (!bundle || typeof bundle !== 'object' ||
          bundle.schema !== 'vectorwarp-coherent-candidates-v1' ||
          !Array.isArray(bundle.channels)) {
        rejectedChannels.push({source_key: bundle?.node_id || null, reason: 'invalid-bundle-schema'});
        continue;
      }
      const bundleReplay = isReplayMarked(bundle);
      if (bundleReplay !== expectedReplay) {
        rejectedChannels.push({
          source_key: bundle.node_id || null,
          reason: expectedReplay ? 'live-bundle-rejected-in-replay-mode' : 'replay-bundle-rejected-in-live-mode'
        });
        continue;
      }
      const bundleMeta = {
        node_id: bundle.node_id ?? null,
        federation_peer_id: bundle.federation_peer_id ?? null,
        server_session_id: bundle.server_session_id ?? null,
        config_revision: bundle.config_revision ?? null
      };
      for (const channel of bundle.channels) {
        if (channel && typeof channel === 'object' &&
            (channel.replay !== undefined || channel.geographic_provenance !== undefined) &&
            isReplayMarked(channel) !== expectedReplay) {
          rejectedChannels.push({
            source_key: channel.source_key || null,
            reason: expectedReplay ? 'live-channel-rejected-in-replay-mode' : 'replay-channel-rejected-in-live-mode'
          });
          continue;
        }
        const check = this.validateChannel(channel, bundleMeta);
        if (!check.ok) {
          rejectedChannels.push({source_key: channel?.source_key || null, reason: check.reason});
          continue;
        }
        candidateChannels.push({channel, check});
      }
    }

    if (!candidateChannels.length) {
      const base = this.lastResult ? {
        ...this.lastResult,
        accepted_channels: [],
        rejected_channels: rejectedChannels,
        adsb_used_by_solver: false,
        selection_stage: preservedResultStage,
        input_selection_stage: preservedInputStage,
        pre_cfar_coherent_fusion: preservedPreCfar
      } : {
        schema: 'vectorwarp-coherent-multisite-fusion-v1',
        available: false,
        adsb_used_by_solver: false,
        selection_stage: 'none',
        input_selection_stage: 'none',
        pre_cfar_coherent_fusion: false,
        timestamp: this.lastTimestamp,
        upstream_selection_calibrated: false,
        calibration_basis: 'retained-candidates-only-uncalibrated',
        distinct_transmitter_sites: 0,
        accepted_channels: [],
        rejected_channels: rejectedChannels,
        site_candidates: [],
        hypotheses: [],
        tracks: [],
        reason: rejectedChannels.length ?
          'All coherent candidate channels were rejected by validation or anti-replay.' :
          'No coherent candidate channels supplied.'
      };
      return base;
    }

    // Candidate receiver reference origin (committed only after >= 2-site qualification, Astra R6 HIGH-6).
    const effectiveReceiverOrigin = this.receiverOrigin || clone(candidateChannels[0].channel.receiver);

    // Verify receiver co-location and deduplicate by source_key within this update
    const acceptedBySource = new Map();
    for (const item of candidateChannels) {
      const rxDistHorizontal = inverse(effectiveReceiverOrigin, item.channel.receiver).distanceM;
      const rxDistAlt = Math.abs(Number(effectiveReceiverOrigin.altitude) - Number(item.channel.receiver.altitude));
      const rxDistM = Math.hypot(rxDistHorizontal, rxDistAlt);
      if (rxDistM > this.options.receiverCoLocationRadiusM) {
        rejectedChannels.push({source_key: item.check.sourceKey, reason: 'non-colocated-receiver'});
        continue;
      }
      const existing = acceptedBySource.get(item.check.sourceKey);
      if (!existing) {
        acceptedBySource.set(item.check.sourceKey, item);
      } else if (item.check.sessionTransition && !existing.check.sessionTransition) {
        rejectedChannels.push({source_key: existing.check.sourceKey, reason: 'superseded-by-session-transition'});
        acceptedBySource.set(item.check.sourceKey, item);
      } else if (!item.check.sessionTransition && existing.check.sessionTransition) {
        rejectedChannels.push({source_key: item.check.sourceKey, reason: 'superseded-by-session-transition'});
      } else if (item.check.sessionKey !== existing.check.sessionKey) {
        if (item.check.timestamp > existing.check.timestamp) {
          rejectedChannels.push({source_key: existing.check.sourceKey, reason: 'conflicting-peer-session'});
          acceptedBySource.set(item.check.sourceKey, item);
        } else {
          rejectedChannels.push({source_key: item.check.sourceKey, reason: 'conflicting-peer-session'});
        }
      } else if (item.check.endSample > existing.check.endSample) {
        acceptedBySource.set(item.check.sourceKey, item);
      }
    }

    const acceptedEntries = [...acceptedBySource.values()];
    if (!acceptedEntries.length) {
      return {
        ...(this.lastResult || {}),
        schema: 'vectorwarp-coherent-multisite-fusion-v1',
        available: Boolean(this.lastResult?.available),
        adsb_used_by_solver: false,
        selection_stage: preservedResultStage,
        input_selection_stage: preservedInputStage,
        pre_cfar_coherent_fusion: preservedPreCfar,
        accepted_channels: [],
        rejected_channels: rejectedChannels,
        tracks: this.lastResult?.tracks || [],
        hypotheses: this.lastResult?.hypotheses || []
      };
    }

    // Select largest mutually aligned advancing cohort so one timing outlier cannot
    // displace healthy channels or advance lastAcceptedReferenceTimestamp (Astra H7).
    const minAdvancingTs = finite(this.lastAcceptedReferenceTimestamp) ?
      this.lastAcceptedReferenceTimestamp : -Infinity;
    let bestAligned = null;
    for (const anchor of acceptedEntries) {
      const anchorTs = anchor.check.timestamp;
      if (anchorTs <= minAdvancingTs) continue;
      const subset = acceptedEntries.filter(item =>
        item.check.timestamp <= anchorTs && (anchorTs - item.check.timestamp) <= this.options.maximumSkewMs);
      if (!bestAligned ||
          subset.length > bestAligned.subset.length ||
          (subset.length === bestAligned.subset.length && anchorTs > bestAligned.anchorTs)) {
        bestAligned = {anchorTs, subset};
      }
    }
    let alignedEntries;
    if (bestAligned) {
      const bestSet = new Set(bestAligned.subset);
      alignedEntries = bestAligned.subset;
      for (const item of acceptedEntries) if (!bestSet.has(item)) {
        rejectedChannels.push({source_key: item.check.sourceKey, reason: 'outside-alignment-window'});
      }
    } else {
      const latestTimestamp = Math.max(...acceptedEntries.map(item => item.check.timestamp));
      alignedEntries = acceptedEntries.filter(item => {
        if (latestTimestamp - item.check.timestamp > this.options.maximumSkewMs) {
          rejectedChannels.push({source_key: item.check.sourceKey, reason: 'outside-alignment-window'});
          return false;
        }
        return true;
      });
    }

    if (!alignedEntries.length) {
      return {
        ...(this.lastResult || {}),
        schema: 'vectorwarp-coherent-multisite-fusion-v1',
        available: Boolean(this.lastResult?.available),
        adsb_used_by_solver: false,
        selection_stage: preservedResultStage,
        input_selection_stage: preservedInputStage,
        pre_cfar_coherent_fusion: preservedPreCfar,
        accepted_channels: [],
        rejected_channels: rejectedChannels
      };
    }

    // Ensure a peer does not mix old and new session/revision entries in the same tick:
    // a verified transition for a peer supersedes any remaining old-session channels from that peer.
    const winningSessionByPeer = new Map();
    for (const item of alignedEntries) {
      const {peerId, sessionKey, sessionTransition, timestamp: itemTs} = item.check;
      const cur = winningSessionByPeer.get(peerId);
      if (!cur ||
          (sessionTransition && !cur.sessionTransition) ||
          (sessionTransition === cur.sessionTransition && itemTs > cur.timestamp)) {
        winningSessionByPeer.set(peerId, {sessionKey, sessionTransition, timestamp: itemTs});
      }
    }
    alignedEntries = alignedEntries.filter(item => {
      const winner = winningSessionByPeer.get(item.check.peerId);
      if (winner && winner.sessionKey !== item.check.sessionKey) {
        rejectedChannels.push({
          source_key: item.check.sourceKey,
          reason: winner.sessionTransition ? 'superseded-by-session-transition' : 'conflicting-peer-session'
        });
        return false;
      }
      return true;
    });

    if (!alignedEntries.length) {
      return {
        ...(this.lastResult || {}),
        schema: 'vectorwarp-coherent-multisite-fusion-v1',
        available: Boolean(this.lastResult?.available),
        adsb_used_by_solver: false,
        selection_stage: preservedResultStage,
        input_selection_stage: preservedInputStage,
        pre_cfar_coherent_fusion: preservedPreCfar,
        accepted_channels: [],
        rejected_channels: rejectedChannels
      };
    }

    // Chronological admission BEFORE any persistent watermark, session, or channel mutation (Astra #14/#15, Subagent #1).
    const referenceTimestamp = Math.max(...alignedEntries.map(item => item.check.timestamp));
    if (finite(this.lastAcceptedReferenceTimestamp) && referenceTimestamp <= this.lastAcceptedReferenceTimestamp) {
      const isRegression = referenceTimestamp < this.lastAcceptedReferenceTimestamp;
      const reasonCode = isRegression ? 'regressing-event-timestamp' : 'non-advancing-event-timestamp';
      const tsRejected = [
        ...rejectedChannels,
        ...alignedEntries.map(({check}) => ({source_key: check.sourceKey, reason: reasonCode}))
      ];
      return this.lastResult ? {
        ...this.lastResult,
        accepted_channels: [],
        rejected_channels: tsRejected,
        adsb_used_by_solver: false,
        selection_stage: preservedResultStage,
        input_selection_stage: preservedInputStage,
        pre_cfar_coherent_fusion: preservedPreCfar
      } : {
        schema: 'vectorwarp-coherent-multisite-fusion-v1',
        available: false,
        adsb_used_by_solver: false,
        selection_stage: 'none',
        input_selection_stage: 'none',
        pre_cfar_coherent_fusion: false,
        timestamp: this.lastTimestamp,
        upstream_selection_calibrated: false,
        calibration_basis: 'retained-candidates-only-uncalibrated',
        distinct_transmitter_sites: 0,
        accepted_channels: [],
        rejected_channels: tsRejected,
        site_candidates: [],
        hypotheses: [],
        tracks: [],
        reason: isRegression ?
          'Regressing cohort reference timestamp rejected.' :
          'Non-advancing cohort reference timestamp rejected.'
      };
    }

    const channels = alignedEntries.map(({channel, check}) => ({
      ...channel,
      peer_id: check.peerId,
      server_session_id: check.serverSessionId,
      config_revision: check.configRevision
    }));

    // Step 1: Co-located Tx combining BEFORE mutating persistent watermarks or clocks (Astra R5-H8).
    // A single-site / singleton delivery must never advance sourceWatermarks, poison a healthy
    // source's clock, jump published timestamps, or expire active multisite tracks.
    const sites = combineColocatedSites(channels, effectiveReceiverOrigin, this.options, referenceTimestamp);
    if (sites.length < 2) {
      const allSiteCandidates = sites.flatMap(site => site.candidates);
      const frameUpstreamCalibrated = channels.length > 0 && sites.length > 0 &&
        sites.every(site => site.upstream_selection_known === true);
      const inputSelectionStage = combineSelectionStages(allSiteCandidates.map(c => c.selection_stage));
      const preservedTracks = this.lastResult?.tracks || [];
      const outcomeStages = preservedTracks.map(t => t.selection_stage).filter(Boolean);
      const resultSelectionStage = outcomeStages.length > 0 ?
        combineSelectionStages(outcomeStages) :
        inputSelectionStage;
      const pubTs = finite(this.lastAcceptedReferenceTimestamp) ? this.lastAcceptedReferenceTimestamp :
        (finite(this.lastResult?.timestamp) ? this.lastResult.timestamp : referenceTimestamp);
      return {
        schema: 'vectorwarp-coherent-multisite-fusion-v1',
        available: true,
        adsb_used_by_solver: false,
        selection_stage: resultSelectionStage,
        input_selection_stage: inputSelectionStage,
        pre_cfar_coherent_fusion: hasPreThresholdSupport(resultSelectionStage),
        timestamp: pubTs,
        reference_timestamp: finite(this.lastAcceptedReferenceTimestamp) ? this.lastAcceptedReferenceTimestamp : referenceTimestamp,
        upstream_selection_calibrated: frameUpstreamCalibrated,
        calibration_basis: frameUpstreamCalibrated ? 'upstream-search-space' : 'retained-candidates-only-uncalibrated',
        distinct_transmitter_sites: sites.length,
        active_transmitter_sites: sites.length,
        accepted_channels: channels.map(ch => ch.source_key).sort(),
        rejected_channels: rejectedChannels,
        session_transitions: [],
        site_candidates: allSiteCandidates.map(({tx_enu, ...rest}) => rest),
        hypotheses: [],
        tracks: preservedTracks,
        computation: {
          triple_evaluations: 0,
          pair_evaluations: 0,
          search_truncated: sites.some(st => st.candidates_truncated === true)
        },
        reason: 'At least two distinct physical transmitter sites are required for multisite tracking.'
      };
    }

    if (!this.receiverOrigin) {
      this.receiverOrigin = effectiveReceiverOrigin;
    }

    // Identify verified session / config_revision transitions and retire former sessions/domains
    const transitionedPeers = new Set();
    const transitionedSources = new Set();
    const sessionTransitions = [];
    const peerTransitionRecorded = new Set();

    for (const {check} of alignedEntries) {
      const priorPeer = this.peerSessions.get(check.peerId);
      const priorSource = this.sourceWatermarks.get(check.sourceKey);
      const peerChanged = Boolean(priorPeer && priorPeer.session_key !== check.sessionKey);
      const sourceChanged = Boolean(priorSource && priorSource.session_key !== check.sessionKey);
      if (peerChanged || sourceChanged) {
        transitionedPeers.add(check.peerId);
        transitionedSources.add(check.sourceKey);
        if (!peerTransitionRecorded.has(check.peerId)) {
          peerTransitionRecorded.add(check.peerId);
          const prevSessionId = priorPeer ? priorPeer.server_session_id : priorSource.server_session_id;
          const prevConfigRevision = priorPeer ? priorPeer.config_revision : priorSource.config_revision;
          const prevSessionKey = priorPeer ? priorPeer.session_key : priorSource.session_key;
          if (prevSessionId !== null && prevSessionId !== check.serverSessionId) {
            addBoundedSetEntry(this.retiredSessionsByPeer, check.peerId, prevSessionId, 64);
          }
          if ((prevSessionId !== null || prevConfigRevision !== null) && prevSessionKey !== check.sessionKey) {
            addBoundedSetEntry(this.retiredSessionKeysByPeer, check.peerId, prevSessionKey, 64);
          }
          sessionTransitions.push({
            peer_id: check.peerId,
            previous_server_session_id: prevSessionId,
            server_session_id: check.serverSessionId,
            previous_config_revision: prevConfigRevision,
            config_revision: check.configRevision,
            cleared_track_ids: []
          });
        }
      }
    }

    if (transitionedPeers.size > 0 || transitionedSources.size > 0) {
      // Retire all prior watermarks/domains belonging to transitioned peers or sources
      for (const [wmSourceKey, wm] of [...this.sourceWatermarks.entries()]) {
        if (transitionedPeers.has(wm.peer_id) || transitionedSources.has(wmSourceKey)) {
          transitionedSources.add(wmSourceKey);
          addBoundedSetEntry(this.retiredDomainsBySource, wmSourceKey, wm.domain_key, 64);
          this.retiredEpochs.delete(`${wmSourceKey}\u0000${wm.session_key}`);
          this.sourceWatermarks.delete(wmSourceKey);
        }
      }
      // Clear temporal tracks that depended on any transitioned peer or source,
      // leaving tracks supported exclusively by unaffected peers intact.
      for (const [trackId, track] of [...this.tracks.entries()]) {
        const peerMatch = track.contributingPeers &&
          [...track.contributingPeers].some(p => transitionedPeers.has(p));
        const sourceMatch = track.contributingSources &&
          [...track.contributingSources].some(s => transitionedSources.has(s));
        if (peerMatch || sourceMatch) {
          this.tracks.delete(trackId);
          for (const tr of sessionTransitions) {
            if (track.contributingPeers?.has(tr.peer_id) ||
                [...(track.contributingSources || [])].some(s => s.startsWith(`${tr.peer_id}:`))) {
              tr.cleared_track_ids.push(trackId);
            }
          }
        }
      }
      this.lastChannels = this.lastChannels.filter(ch =>
        !transitionedPeers.has(ch?.peer_id || ch?.node_id) &&
        !transitionedSources.has(ch?.source_key));
    }

    // Commit watermarks and active session bindings only for qualified >= 2-site cohorts (Astra R5-H8).
    for (const {check} of alignedEntries) {
      const prior = this.sourceWatermarks.get(check.sourceKey);
      if (prior && prior.session_key === check.sessionKey && prior.epoch !== check.epoch) {
        addBoundedSetEntry(this.retiredEpochs, check.epochScopeKey, prior.epoch, 32);
        addBoundedSetEntry(this.retiredDomainsBySource, check.sourceKey, prior.domain_key, 64);
      }
      this.sourceWatermarks.set(check.sourceKey, {
        peer_id: check.peerId,
        source_key: check.sourceKey,
        server_session_id: check.serverSessionId,
        config_revision: check.configRevision,
        session_key: check.sessionKey,
        epoch: check.epoch,
        domain_key: check.domainKey,
        first_sample: check.firstSample,
        end_sample: check.endSample,
        timestamp: check.timestamp
      });
      this.peerSessions.set(check.peerId, {
        server_session_id: check.serverSessionId,
        config_revision: check.configRevision,
        session_key: check.sessionKey,
        updated_at: check.timestamp
      });
    }
    while (this.sourceWatermarks.size > 256)
      this.sourceWatermarks.delete(this.sourceWatermarks.keys().next().value);
    while (this.peerSessions.size > 256)
      this.peerSessions.delete(this.peerSessions.keys().next().value);

    this.lastChannels = channels;
    this.lastAcceptedReferenceTimestamp = referenceTimestamp;
    const timestamp = referenceTimestamp;
    const activeSites = sites.filter(site => site.candidates.length > 0);
    const allSiteCandidates = activeSites.flatMap(site => site.candidates);
    const frameUpstreamCalibrated = channels.length > 0 && sites.length > 0 &&
      sites.every(site => site.upstream_selection_known === true);
    const frameCalibrationBasis = frameUpstreamCalibrated ?
      'upstream-search-space' : 'retained-candidates-only-uncalibrated';

    // Collect channel-level bearing lobes that weren't restricted to a single candidate,
    // honoring channel-level bearing qualification vetoes (Astra R4-H10).
    const globalBearingLobes = [];
    for (const channel of channels) {
      const chVetoed = channel.resolved === false || channel.bearing_resolved === false ||
        channel.publishable === false || channel.bearing_publishable === false ||
        channel.stationary_clutter === true || channel.bearing_stationary_clutter === true;
      if (chVetoed || !Array.isArray(channel.bearing_lobes)) continue;
      for (const raw of channel.bearing_lobes) {
        const lobe = normalizeBearingLobe(raw, channel.source_key);
        if (lobe && lobe.excess_km === null && lobe.range_rate_km_s === null && lobe.candidate_index === null) {
          globalBearingLobes.push(lobe);
        }
      }
    }

    // Compute multi-site combinatorial trial counts for Sidak family-wise FA calibration,
    // accounting for upstream search-space selection whenever declared on incoming channels.
    const dedupeLobesForPair = (cA, cB) => {
      const vetoedSources = new Set([
        ...(cA.contributors || []).filter(m => m.bearing_vetoed).map(m => m.source_key),
        ...(cB.contributors || []).filter(m => m.bearing_vetoed).map(m => m.source_key)
      ]);
      const allowedGlobal = globalBearingLobes.filter(l => !vetoedSources.has(l.source_key));
      const lobes = [...cA.bearing_lobes, ...cB.bearing_lobes, ...allowedGlobal];
      if (!lobes.length) return [];
      const uniqueLobes = [];
      for (const lobe of lobes) {
        if (!uniqueLobes.some(u =>
          angularDifferenceDeg(u.bearing_deg_true, lobe.bearing_deg_true) < 0.05 &&
          Math.abs(u.half_width_deg - lobe.half_width_deg) < 0.05)) {
          uniqueLobes.push(lobe);
        }
      }
      return uniqueLobes;
    };

    const siteEffectiveTrials = site => Math.max(site.candidates.length, site.upstream_trials || 0);
    let tripleTrialCount = 0;
    for (let i = 0; i < activeSites.length; i += 1) {
      const uI = siteEffectiveTrials(activeSites[i]);
      for (let j = i + 1; j < activeSites.length; j += 1) {
        const uJ = siteEffectiveTrials(activeSites[j]);
        for (let k = j + 1; k < activeSites.length; k += 1) {
          const uK = siteEffectiveTrials(activeSites[k]);
          const next = tripleTrialCount + uI * uJ * uK;
          tripleTrialCount = Number.isFinite(next) ? next : Number.MAX_VALUE;
        }
      }
    }
    let pairTrialCount = 0;
    for (let i = 0; i < activeSites.length; i += 1) {
      const uI = siteEffectiveTrials(activeSites[i]);
      for (let j = i + 1; j < activeSites.length; j += 1) {
        const uJ = siteEffectiveTrials(activeSites[j]);
        let retainedPairLobes = 0;
        let maxPairLobes = 0;
        for (const cA of activeSites[i].candidates) {
          for (const cB of activeSites[j].candidates) {
            const count = dedupeLobesForPair(cA, cB).length;
            retainedPairLobes += count;
            if (count > maxPairLobes) maxPairLobes = count;
          }
        }
        if (retainedPairLobes > 0) {
          const pairContribution = (uI > activeSites[i].candidates.length || uJ > activeSites[j].candidates.length) ?
            Math.max(retainedPairLobes, uI * uJ * maxPairLobes) :
            retainedPairLobes;
          const next = pairTrialCount + pairContribution;
          pairTrialCount = Number.isFinite(next) ? next : Number.MAX_VALUE;
        }
      }
    }
    const frameEffectiveTrials = Math.max(1, tripleTrialCount + pairTrialCount);
    const frameCalibratedPfa = sidakCalibratedPfa(this.options.multisitePfa, frameEffectiveTrials);

    // Step 2: Multi-site 3D pre-threshold hypothesis generation
    const hypotheses = [];
    let tripleEvaluations = 0;
    let pairEvaluations = 0;
    let searchTruncated = sites.some(s => s.candidates_truncated === true);

    // Path A: >= 3 distinct physical Tx sites
    // Track range+Doppler-consistent non-promotable solutions (e.g. valid low-altitude / high-GDOP
    // aircraft) so mixed 3-site ghosts cannot steal their candidates unopposed (Astra R5-C2).
    const competingEvidence = [];
    // Register disjoint well-explained >= 4-site targets (both full-visibility and partial-visibility
    // 4-site targets on 12..16-site arrays) so mixed cross-target triples are pruned cleanly (Astra R5-H9).
    const strongCoverMap = new Map();
    const strongDomMeta = new Map();
    let strongDomId = 0;
    const registerStrongDominant = hyp => {
      if (activeSites.length < 6) return;
      if (hyp.distinct_sites < 4 || (finite(hyp.score) && hyp.score > 3.0 * Math.max(1, hyp.distinct_sites - 3))) return;
      const ids = (hyp._candIds || []);
      if (!ids.length || ids.some(id => strongCoverMap.has(id))) return;
      strongDomId += 1;
      strongDomMeta.set(strongDomId, {full: hyp.distinct_sites >= activeSites.length, pureChecked: 0});
      for (const id of ids) strongCoverMap.set(id, strongDomId);
    };
    tripleLoop: for (let i = 0; i < activeSites.length; i += 1) {
      for (let j = i + 1; j < activeSites.length; j += 1) {
        for (let k = j + 1; k < activeSites.length; k += 1) {
          for (const cA of activeSites[i].candidates) {
            const dA = strongCoverMap.get(cA.id);
            for (const cB of activeSites[j].candidates) {
              const dB = strongCoverMap.get(cB.id);
              for (const cC of activeSites[k].candidates) {
                if (dA && dB) {
                  const dC = strongCoverMap.get(cC.id);
                  if (dC) {
                    if (dA !== dB || dA !== dC) continue;
                    const meta = strongDomMeta.get(dA);
                    if (meta?.full) {
                      if (meta.pureChecked >= 4) continue;
                      meta.pureChecked += 1;
                    }
                  }
                }
                if (tripleEvaluations >= this.options.maxTripleEvaluations ||
                    hypotheses.length >= this.options.maxHypotheses) {
                  searchTruncated = true;
                  break tripleLoop;
                }
                tripleEvaluations += 1;
                const seeds = tripleRoots([
                  {transmitter: cA.tx_enu, excessKm: cA.excess_km},
                  {transmitter: cB.tx_enu, excessKm: cB.excess_km},
                  {transmitter: cC.tx_enu, excessKm: cC.excess_km}
                ]);
                let minRootSep = Infinity;
                for (let si = 0; si < seeds.length; si += 1) for (let sj = si + 1; sj < seeds.length; sj += 1)
                  minRootSep = Math.min(minRootSep, norm(sub(seeds[si], seeds[sj])));
                const preTripleCount = hypotheses.length;
                const explainTol = Math.min(0.25, 0.25 * minRootSep);
                for (const seed of seeds) {
                  if (norm(seed) > this.options.maximumReceiverRangeKm * 2) continue;
                  let alreadyExplained = false;
                  for (let hi = 0; hi < preTripleCount; hi += 1) {
                    const existing = hypotheses[hi];
                    if (existing._candIdSet && existing._candIdSet.has(cA.id) &&
                        existing._candIdSet.has(cB.id) && existing._candIdSet.has(cC.id) &&
                        norm(sub(seed, existing.point)) <= explainTol) {
                      alreadyExplained = true; break;
                    }
                  }
                  if (alreadyExplained) continue;
                  const refined = refinePoint3d(seed, activeSites, 3);
                  if (!refined) continue;
                  const {point, selected, info, uncertainty} = refined;
                  const geo = geographicPoint3d(this.receiverOrigin, point);
                  const siteCands = selected.map(item => item.candidate);
                  const doppler = solveDopplerVelocity3d(point, selected, this.options.maximumSpeedMps);
                  if (!doppler.available || !doppler.consistent) continue;
                  const gamma = jointGammaTest(siteCands, this.options.multisitePfa, frameEffectiveTrials);
                  if (!gamma.passed) continue;
                  const altOk = geo.altitude >= this.options.minimumAltitudeM &&
                    geo.altitude <= this.options.maximumAltitudeM &&
                    norm(point) <= this.options.maximumReceiverRangeKm;
                  const uncOk = uncertainty.horizontal_sigma_km <= this.options.maximumHorizontalSigmaKm &&
                    uncertainty.vertical_sigma_km <= this.options.maximumVerticalSigmaKm &&
                    uncertainty.jacobian_condition <= this.options.maximumCondition;
                  if (!altOk || !uncOk) {
                    // Preserve above-ground range+Doppler-consistent non-promotable targets as competing
                    // ownership evidence so 3-site mixed ghosts cannot claim their candidates (Astra R5-C2).
                    if (geo.altitude >= 0 && geo.altitude <= this.options.maximumAltitudeM * 1.5 &&
                        norm(point) <= this.options.maximumReceiverRangeKm && competingEvidence.length < 128) {
                      const evSig = siteCands.map(item => item.id).sort().join('|');
                      if (!competingEvidence.some(e => e.signature === evSig && norm(sub(e.point, point)) < 1e-3)) {
                        competingEvidence.push({
                          point,
                          score: info.score,
                          signature: evSig,
                          distinct_sites: gamma.site_count,
                          contributors: siteCands,
                          nonPromotable: true
                        });
                      }
                    }
                    continue;
                  }

                  const signature = siteCands.map(item => item.id).sort().join('|');
                  // Preserve distinct same-signature coplanar mirror roots (> 1 m apart) for ambiguity refusal (Subagent R5 #3).
                  const duplicate = hypotheses.find(existing =>
                    (existing.signature === signature && norm(sub(existing.point, point)) < 1e-3) ||
                    (existing.signature !== signature && norm(sub(existing.point, point)) < 0.05));
                  const hypSelectionStage = combineSelectionStages(siteCands.map(item => item.selection_stage));
                  const hypPreThresholdSupport = hasPreThresholdSupport(hypSelectionStage);
                  const hypothesis = {
                    point,
                    geographic: geo,
                    reference_timestamp: referenceTimestamp,
                    velocity: doppler.velocity_enu_km_s,
                    velocity_3d_known: true,
                    speed_m_s: doppler.speed_m_s,
                    doppler_kinematics: doppler,
                    uncertainty,
                    score: info.score,
                    signature,
                    geometry_mode: 'three-or-more-sites',
                    bearing_lobe: null,
                    distinct_sites: gamma.site_count,
                    seeded_site_count: siteCands.filter(item => item.seeded_by_track === true).length,
                    carrier_count: gamma.carrier_count,
                    joint_snr_linear: gamma.joint_snr_linear,
                    joint_snr_db: gamma.joint_snr_db,
                    gamma_k: gamma.gamma_k,
                    gamma_alpha: gamma.gamma_alpha,
                    gamma_sum_threshold: gamma.gamma_sum_threshold,
                    effective_trials: gamma.effective_trials,
                    calibrated_pfa: gamma.calibrated_pfa,
                    upstream_selection_calibrated: frameUpstreamCalibrated &&
                      siteCands.every(item => item.upstream_selection_calibrated === true),
                    calibration_basis: (frameUpstreamCalibrated &&
                      siteCands.every(item => item.upstream_selection_calibrated === true)) ?
                      'upstream-search-space' : 'retained-candidates-only-uncalibrated',
                    selection_stage: hypSelectionStage,
                    pre_cfar_coherent_fusion: hypPreThresholdSupport,
                    pre_cfar_promoted: gamma.pre_cfar_promoted && hypPreThresholdSupport,
                    contributors: selected.map(({candidate, residualKm}) => ({
                      site_id: candidate.site_id,
                      excess_km: candidate.excess_km,
                      range_rate_km_s: candidate.range_rate_km_s,
                      residual_km: Math.abs(residualKm),
                      carrier_count: candidate.carrier_count,
                      snr_linear_sum: candidate.snr_linear_sum,
                      snr_db: candidate.snr_db,
                      sigma_km: candidate.sigma_km,
                      selection_stage: candidate.selection_stage,
                      channels: candidate.contributors
                    }))
                  };
                  hypothesis._candIds = siteCands.map(item => item.id);
                  hypothesis._candIdSet = new Set(hypothesis._candIds);
                  if (!duplicate) {
                    hypotheses.push(hypothesis);
                    registerStrongDominant(hypothesis);
                  } else if (hypothesis.distinct_sites > duplicate.distinct_sites ||
                      (hypothesis.distinct_sites === duplicate.distinct_sites &&
                        hypothesis.joint_snr_linear > duplicate.joint_snr_linear)) {
                    Object.assign(duplicate, hypothesis);
                    registerStrongDominant(duplicate);
                  }
                }
              }
            }
          }
        }
      }
    }

    // Path B: 2 distinct physical Tx sites + bearing lobe constraint
    pairLoop: for (let i = 0; i < activeSites.length; i += 1) {
      for (let j = i + 1; j < activeSites.length; j += 1) {
        for (const cA of activeSites[i].candidates) {
          for (const cB of activeSites[j].candidates) {
            const uniqueLobes = dedupeLobesForPair(cA, cB);
            if (!uniqueLobes.length) continue;
            const gamma = jointGammaTest([cA, cB], this.options.multisitePfa, frameEffectiveTrials);
            if (!gamma.passed) continue;
            for (const lobe of uniqueLobes) {
              if (pairEvaluations >= this.options.maxPairEvaluations ||
                  hypotheses.length >= this.options.maxHypotheses) {
                searchTruncated = true;
                break pairLoop;
              }
              pairEvaluations += 1;
              const solutions = solveTwoSiteWithBearing(cA, cB, lobe, this.receiverOrigin, this.options);
              for (const sol of solutions) {
                const duplicate = hypotheses.find(existing => norm(sub(existing.point, sol.point)) < 0.25);
                if (duplicate) continue; // Prefer existing 3+ site or better solution
                const signature = [cA.id, cB.id].sort().join('|') + `@az:${lobe.bearing_deg_true.toFixed(1)}`;
                const pairSelectionStage = combineSelectionStages([cA.selection_stage, cB.selection_stage]);
                const pairPreThresholdSupport = hasPreThresholdSupport(pairSelectionStage);
                hypotheses.push({
                  point: sol.point,
                  geographic: sol.geographic,
                  reference_timestamp: referenceTimestamp,
                  velocity: sol.doppler.velocity_enu_km_s,
                  velocity_3d_known: false,
                  speed_m_s: sol.doppler.minimum_speed_m_s,
                  doppler_kinematics: sol.doppler,
                  uncertainty: sol.uncertainty,
                  score: sol.info.score,
                  signature,
                  geometry_mode: 'two-site-plus-bearing',
                  bearing_lobe: {
                    bearing_deg_true: lobe.bearing_deg_true,
                    half_width_deg: lobe.half_width_deg,
                    residual_deg: sol.bearing_residual_deg,
                    source_key: lobe.source_key
                  },
                  distinct_sites: gamma.site_count,
                  carrier_count: gamma.carrier_count,
                  joint_snr_linear: gamma.joint_snr_linear,
                  joint_snr_db: gamma.joint_snr_db,
                  gamma_k: gamma.gamma_k,
                  gamma_alpha: gamma.gamma_alpha,
                  gamma_sum_threshold: gamma.gamma_sum_threshold,
                  effective_trials: gamma.effective_trials,
                  calibrated_pfa: gamma.calibrated_pfa,
                  upstream_selection_calibrated: frameUpstreamCalibrated &&
                    cA.upstream_selection_calibrated === true &&
                    cB.upstream_selection_calibrated === true,
                  calibration_basis: (frameUpstreamCalibrated &&
                    cA.upstream_selection_calibrated === true &&
                    cB.upstream_selection_calibrated === true) ?
                    'upstream-search-space' : 'retained-candidates-only-uncalibrated',
                  selection_stage: pairSelectionStage,
                  pre_cfar_coherent_fusion: pairPreThresholdSupport,
                  pre_cfar_promoted: gamma.pre_cfar_promoted && pairPreThresholdSupport,
                  contributors: [cA, cB].map(candidate => ({
                    site_id: candidate.site_id,
                    excess_km: candidate.excess_km,
                    range_rate_km_s: candidate.range_rate_km_s,
                    residual_km: Math.abs(excessPath3d(sol.point, candidate.tx_enu) - candidate.excess_km),
                    carrier_count: candidate.carrier_count,
                    snr_linear_sum: candidate.snr_linear_sum,
                    snr_db: candidate.snr_db,
                    sigma_km: candidate.sigma_km,
                    selection_stage: candidate.selection_stage,
                    channels: candidate.contributors
                  }))
                });
              }
            }
          }
        }
      }
    }

    hypotheses.sort((a, b) => b.distinct_sites - a.distinct_sites ||
      b.joint_snr_linear - a.joint_snr_linear || a.score - b.score ||
      a.signature.localeCompare(b.signature));

    // Connected-component global maximum-explained-candidate disjoint assignment with symmetric
    // ambiguity intersection (Astra R4-C2 / R5-C2). Includes range+Doppler-consistent non-promotable
    // competing evidence in ownership conflict resolution and removes all proximity exemptions for
    // distinct contributor signatures so mixed ghosts cannot slip through on 3-site or 4-site arrays.
    const keyListOf = hyp => hyp.contributors.map(c =>
      `${c.site_id}:${Math.round(c.excess_km * 1000)}:${Math.round(c.range_rate_km_s * 10000)}`);
    const allNodes = [
      ...hypotheses.map(h => ({hyp: h, keys: keyListOf(h), keySet: new Set(keyListOf(h)), promotable: true})),
      ...competingEvidence.map(e => ({hyp: e, keys: keyListOf(e), keySet: new Set(keyListOf(e)), promotable: false}))
    ];
    const nNodes = allNodes.length;
    const adj = Array.from({length: nNodes}, () => []);
    for (let a = 0; a < nNodes; a += 1) {
      for (let b = a + 1; b < nNodes; b += 1) {
        const ha = allNodes[a], hb = allNodes[b];
        if (ha.hyp.signature === hb.hyp.signature && norm(sub(ha.hyp.point, hb.hyp.point)) <= 1e-3) continue;
        if (ha.keys.some(k => hb.keySet.has(k))) {
          adj[a].push(b);
          adj[b].push(a);
        }
      }
    }
    const exclusiveHypotheses = [];
    const visited = new Uint8Array(nNodes);
    for (let start = 0; start < nNodes; start += 1) {
      if (visited[start]) continue;
      let comp = [start];
      visited[start] = 1;
      for (let q = 0; q < comp.length; q += 1) {
        for (const nb of adj[comp[q]]) {
          if (!visited[nb]) { visited[nb] = 1; comp.push(nb); }
        }
      }
      if (comp.length === 1) {
        if (allNodes[comp[0]].promotable) exclusiveHypotheses.push(allNodes[comp[0]].hyp);
        continue;
      }
      comp.sort((x, y) => allNodes[y].hyp.distinct_sites - allNodes[x].hyp.distinct_sites ||
        (allNodes[x].hyp.score || 0) - (allNodes[y].hyp.score || 0));
      // Pre-prune strictly dominated lower-support ghosts when disjoint tight-fit >= 4-site targets cover them.
      if (comp.length > 16) {
        const domCov = new Set();
        let domMin = 0;
        for (const id of comp) {
          const nd = allNodes[id];
          if (!nd.promotable || nd.hyp.distinct_sites < 4 || (nd.hyp.score || 0) > 0.5) continue;
          if (!nd.keys.some(k => domCov.has(k))) {
            for (const k of nd.keys) domCov.add(k);
            domMin = domMin === 0 ? nd.hyp.distinct_sites : Math.min(domMin, nd.hyp.distinct_sites);
          }
        }
        if (domMin >= 4 && domCov.size) {
          comp = comp.filter(id => !(allNodes[id].hyp.distinct_sites < domMin && allNodes[id].keys.every(k => domCov.has(k))));
        }
      }
      if (comp.length > 50) continue; // fail closed on oversized ambiguous clique
      const K = comp.length;
      const compPos = new Map(comp.map((id, idx) => [id, idx]));
      const adjMask = Array.from({length: K}, () => 0n);
      for (let a = 0; a < K; a += 1) {
        for (const nb of adj[comp[a]]) {
          const b = compPos.get(nb);
          if (b !== undefined && b !== a) adjMask[a] |= (1n << BigInt(b));
        }
      }
      const suffixObs = new Array(K + 1).fill(0);
      for (let a = K - 1; a >= 0; a -= 1) suffixObs[a] = suffixObs[a + 1] + allNodes[comp[a]].hyp.distinct_sites;
      let bestObs = 0, states = 0, truncatedComp = false, bestOverflowed = false;
      const bestAssigns = [];
      const dfs = (idx, chosen, avail, curObs, curCnt, curScore) => {
        if (truncatedComp) return;
        if (++states > 16384) { truncatedComp = true; return; }
        if (curObs + suffixObs[idx] < bestObs) return;
        while (idx < K && ((avail & (1n << BigInt(idx))) === 0n)) idx += 1;
        if (idx >= K) {
          if (curObs > bestObs) {
            bestObs = curObs;
            bestOverflowed = false;
            bestAssigns.length = 0;
            bestAssigns.push({mask: chosen, obs: curObs, count: curCnt, score: curScore});
          } else if (curObs === bestObs && curObs > 0) {
            if (bestAssigns.length >= 256) bestOverflowed = true;
            else bestAssigns.push({mask: chosen, obs: curObs, count: curCnt, score: curScore});
          }
          return;
        }
        const bit = 1n << BigInt(idx);
        const nd = allNodes[comp[idx]];
        dfs(idx + 1, chosen | bit, avail & ~(bit | adjMask[idx]),
          curObs + nd.hyp.distinct_sites, curCnt + 1, curScore + (nd.hyp.score || 0));
        if ((avail & adjMask[idx]) !== 0n) {
          dfs(idx + 1, chosen, avail & ~bit, curObs, curCnt, curScore);
        }
      };
      dfs(0, 0n, (1n << BigInt(K)) - 1n, 0, 0, 0);
      if (truncatedComp || bestOverflowed || !bestAssigns.length) {
        if (truncatedComp || bestOverflowed) searchTruncated = true;
        continue;
      }
      const minScore = Math.min(...bestAssigns.map(a => a.score));
      let commonMask = (1n << BigInt(K)) - 1n;
      let nearCnt = 0;
      for (const a of bestAssigns) {
        if (a.score <= minScore + 0.5 * Math.max(1, a.count)) {
          commonMask &= a.mask;
          nearCnt += 1;
        }
      }
      if (!nearCnt || commonMask === 0n) continue;
      for (let a = 0; a < K; a += 1) {
        if ((commonMask & (1n << BigInt(a))) !== 0n && allNodes[comp[a]].promotable) {
          exclusiveHypotheses.push(allNodes[comp[a]].hyp);
        }
      }
    }
    exclusiveHypotheses.sort((a, b) => b.distinct_sites - a.distinct_sites ||
      b.joint_snr_linear - a.joint_snr_linear || a.score - b.score ||
      a.signature.localeCompare(b.signature));
    hypotheses.length = 0;
    hypotheses.push(...exclusiveHypotheses);

    // Step 3: M-of-N tracking across CPIs
    for (const [id, track] of this.tracks) {
      if ((timestamp - track.timestamp) / 1000 > this.options.maximumCoastSeconds) {
        this.tracks.delete(id);
      }
    }

    const assocPairs = [];
    for (const track of this.tracks.values()) {
      const dt = (timestamp - track.timestamp) / 1000;
      if (!(dt > 0) || dt > this.options.maximumCoastSeconds) continue;
      const predicted = add(track.point, scale(track.velocity, dt));
      const trackSigma = Math.hypot(
        track.uncertainty?.horizontal_sigma_km || 0.25,
        track.uncertainty?.vertical_sigma_km || 0.25
      );
      for (let hIndex = 0; hIndex < hypotheses.length; hIndex += 1) {
        const hyp = hypotheses[hIndex];
        const hypSigma = Math.hypot(
          hyp.uncertainty?.horizontal_sigma_km || 0.25,
          hyp.uncertainty?.vertical_sigma_km || 0.25
        );
        const secantVel = scale(sub(hyp.point, track.point), 1 / dt);
        const secantSpeed = norm(secantVel);
        if (secantSpeed > this.maxSpeedKmS + 3 * Math.hypot(trackSigma, hypSigma) / dt) continue;
        if (track.velocityKnown) {
          const accel = norm(sub(secantVel, track.velocity)) / dt;
          const accelSlack = 3 * Math.hypot(trackSigma, hypSigma) / (dt * dt);
          if (accel > this.maxAccelerationKmS2 + accelSlack) continue;
        }
        // Check Doppler range-rate consistency against secant velocity
        let dopplerOk = true;
        for (const contrib of hyp.contributors) {
          const site = activeSites.find(s => s.site_id === contrib.site_id);
          if (!site) continue;
          const g = rangeGradient(hyp.point, site.tx_enu);
          if (!g) continue;
          const expectedRate = dot(g, secantVel);
          const rateRes = Math.max(0.01, ...contrib.channels.map(ch =>
            C_KM_S / ch.frequency_hz / Math.max(0.05, ch.cpi_seconds)));
          const rateSlack = 3 * rateRes + this.maxAccelerationKmS2 * dt + 0.04;
          if (Math.abs(expectedRate - contrib.range_rate_km_s) > rateSlack) {
            dopplerOk = false;
            break;
          }
        }
        if (!dopplerOk) continue;

        const distKm = norm(sub(hyp.point, predicted));
        const gateKm = Math.min(4.0, Math.max(0.75,
          2 * Math.hypot(trackSigma, hypSigma) +
          0.5 * this.maxAccelerationKmS2 * dt * dt +
          (track.velocityKnown ? 0 : this.maxSpeedKmS * dt)));
        if (distKm <= gateKm) {
          assocPairs.push({track, hIndex, hyp, secantVel, dt, score: distKm / gateKm});
        }
      }
    }

    assocPairs.sort((a, b) => a.score - b.score || a.track.id.localeCompare(b.track.id));
    const usedTracks = new Set();
    const usedHypotheses = new Set();

    for (const pair of assocPairs) {
      if (usedTracks.has(pair.track.id) || usedHypotheses.has(pair.hIndex)) continue;
      const {track, hyp, secantVel} = pair;
      // Apply eligibility BEFORE committing measured state, timestamps and misses (Astra #17).
      const calOk = !this.options.requireUpstreamCalibration || hyp.upstream_selection_calibrated === true;
      const voteEligible = !searchTruncated && calOk;
      if (!voteEligible) {
        usedHypotheses.add(pair.hIndex);
        continue;
      }
      usedTracks.add(pair.track.id);
      usedHypotheses.add(pair.hIndex);
      track.point = [...hyp.point];
      // Blend 3D Doppler velocity with secant velocity when 3D Doppler is available
      track.velocity = hyp.velocity_3d_known ?
        add(scale(hyp.velocity, 0.5), scale(secantVel, 0.5)) :
        [...secantVel];
      track.velocityKnown = true;
      track.timestamp = timestamp;
      track.misses = 0;
      const epochBySource = new Map(channels.map(ch => [ch.source_key, String(ch.lineage?.epoch ?? '')]));
      const contribSources = [...collectTrackProvenance(hyp.contributors).sources];
      if (!track.epochBySource) track.epochBySource = new Map();
      const sharedEpochChanged = contribSources.some(sk =>
        track.epochBySource.has(sk) && track.epochBySource.get(sk) !== epochBySource.get(sk));
      if (sharedEpochChanged) {
        track.hits = [];
        track.confirmed = false;
        track.birthPoint = [...track.point];
        track.epochBySource.clear();
      }
      for (const sk of contribSources) track.epochBySource.set(sk, epochBySource.get(sk) ?? '');
      track.hits.push(true);
      track.hits = track.hits.slice(-this.options.n);
      const horizSpeedMps = Math.hypot(track.velocity[0], track.velocity[1]) * 1000;
      const netDispKm = track.birthPoint ? norm(sub(track.point, track.birthPoint)) : Infinity;
      if (voteEligible &&
          track.hits.filter(Boolean).length >= this.options.m &&
          horizSpeedMps >= this.options.minimumHorizontalSpeedMps &&
          netDispKm >= this.options.minimumPromotionDisplacementKm) {
        track.confirmed = true;
      }
      track.distinctSites = hyp.distinct_sites;
      track.carrierCount = hyp.carrier_count;
      track.jointSnrLinear = hyp.joint_snr_linear;
      track.jointSnrDb = hyp.joint_snr_db;
      track.gammaK = hyp.gamma_k;
      track.gammaAlpha = hyp.gamma_alpha;
      track.gammaSumThreshold = hyp.gamma_sum_threshold;
      track.effectiveTrials = hyp.effective_trials;
      track.calibratedPfa = hyp.calibrated_pfa;
      track.upstreamSelectionCalibrated = hyp.upstream_selection_calibrated;
      track.calibrationBasis = hyp.calibration_basis;
      track.selectionStage = combineSelectionStages([track.selectionStage, hyp.selection_stage]);
      track.preCfarPromoted = (track.preCfarPromoted || hyp.pre_cfar_promoted) &&
        hasPreThresholdSupport(track.selectionStage);
      track.geometryMode = hyp.geometry_mode;
      track.continuationMode = 'multisite-3d';
      track.bearingLobe = hyp.bearing_lobe;
      track.uncertainty = hyp.uncertainty;
      track.contributors = hyp.contributors;
      collectTrackProvenance(hyp.contributors, track.contributingPeers, track.contributingSources);
    }

    // Step 4: Trajectory-cued fade continuation for unmatched existing tracks (with candidate exclusivity F40)
    const consumedCueKeys = new Set();
    const cueCandKey = (siteId, cand) => `${siteId}:${Math.round(cand.excess_km * 1e4)}:${Math.round(cand.range_rate_km_s * 1e5)}`;
    for (const hIdx of usedHypotheses) {
      const h = hypotheses[hIdx];
      for (const c of h?.contributors || []) consumedCueKeys.add(cueCandKey(c.site_id, c));
    }
    for (const track of this.tracks.values()) {
      if (usedTracks.has(track.id)) continue;
      if (!track.confirmed && !track.velocityKnown) continue;
      const dt = (timestamp - track.timestamp) / 1000;
      if (!(dt > 0) || dt > this.options.maximumCoastSeconds) continue;
      const predicted = add(track.point, scale(track.velocity, dt));
      const matchedSites = [];
      for (const site of activeSites) {
        const predExcess = excessPath3d(predicted, site.tx_enu);
        const g = rangeGradient(predicted, site.tx_enu);
        if (!g) continue;
        const predRate = dot(g, track.velocity);
        let best = null;
        let inGateCount = 0;
        for (const candidate of site.candidates) {
          if (consumedCueKeys.has(cueCandKey(site.site_id, candidate))) continue;
          const delayGate = Math.max(candidate.delay_resolution_km * 1.5, 3 * candidate.sigma_km) +
            0.5 * this.maxAccelerationKmS2 * dt * dt;
          const rateGate = Math.max(candidate.range_rate_resolution_km_s * 1.5, 0.005) +
            this.maxAccelerationKmS2 * dt;
          const delayErr = Math.abs(candidate.excess_km - predExcess);
          const rateErr = Math.abs(candidate.range_rate_km_s - predRate);
          if (delayErr <= delayGate && rateErr <= rateGate) {
            inGateCount += 1;
            const score = delayErr / delayGate + rateErr / rateGate;
            if (!best || score < best.score) best = {candidate, delayErr, rateErr, score, inGateCount: 0};
          }
        }
        if (best) {
          best.inGateCount = inGateCount;
          if (site.in_gate_selection_known) {
            best.cueTrials = Math.max(inGateCount, site.in_gate_upstream_trials);
            best.cueCalibrated = true;
          } else if (site.upstream_selection_known) {
            best.cueTrials = Math.max(inGateCount, site.upstream_trials);
            best.cueCalibrated = true;
          } else {
            best.cueTrials = Math.max(1, inGateCount);
            best.cueCalibrated = false;
          }
          matchedSites.push(best);
        }
      }
      if (matchedSites.length >= 2) {
        const siteCands = matchedSites.map(item => item.candidate);
        const cueEffectiveTrials = Math.max(1, matchedSites.reduce((prod, item) => {
          const next = prod * item.cueTrials;
          return Number.isFinite(next) ? next : Number.MAX_VALUE;
        }, 1));
        const cueUpstreamCalibrated = matchedSites.every(item => item.cueCalibrated === true);
        const cueCalibrationBasis = cueUpstreamCalibrated ?
          'upstream-search-space' : 'retained-candidates-only-uncalibrated';
        const gamma = jointGammaTest(siteCands, this.options.continuationPfa, cueEffectiveTrials);
        if (gamma.passed) {
          const processNoiseKm = 0.5 * this.maxAccelerationKmS2 * dt * dt + 0.05;
          const qVar = processNoiseKm * processNoiseKm;
          const baseCov = track.uncertainty?.covariance_enu_km2;
          const priorCov = Array.isArray(baseCov) && baseCov.length === 3 ?
            baseCov.map((row, r) => row.map((val, c) => val + (r === c ? qVar : 0))) : null;
          const priorSigmaKm = Math.max(
            track.uncertainty?.horizontal_sigma_km || 0.25,
            track.uncertainty?.vertical_sigma_km || 0.25,
            processNoiseKm);
          const updatedPos = regularizedPositionUpdate(predicted, matchedSites, priorSigmaKm, priorCov);
          const geo = geographicPoint3d(this.receiverOrigin, updatedPos.point);
          if (geo.altitude >= this.options.minimumAltitudeM &&
              geo.altitude <= this.options.maximumAltitudeM &&
              norm(updatedPos.point) <= this.options.maximumReceiverRangeKm) {
            const priorVelSigma = Math.max(0.01, this.maxAccelerationKmS2 * dt);
            const updatedVel = regularizedVelocityUpdate(updatedPos.point, track.velocity, matchedSites, priorVelSigma);
            const updatedHorizMps = Math.hypot(updatedVel[0], updatedVel[1]) * 1000;
            const updatedVertMps = Math.abs(updatedVel[2]) * 1000;
            const calOk4 = !this.options.requireUpstreamCalibration || cueUpstreamCalibrated === true;
            const voteEligible4 = !searchTruncated && calOk4;
            if (voteEligible4 && norm(updatedVel) <= this.maxSpeedKmS && updatedVertMps <= 80) {
              usedTracks.add(track.id);
              for (const {candidate} of matchedSites)
                consumedCueKeys.add(cueCandKey(candidate.site_id, candidate));
              track.geometryMode = matchedSites.length >= 3 ? 'three-plus-sites' : 'two-site-continuation';
              track.point = updatedPos.point;
              track.velocity = updatedVel;
              track.velocityKnown = true;
              track.timestamp = timestamp;
              track.misses = 0;
              const epochBySource4 = new Map(channels.map(ch => [ch.source_key, String(ch.lineage?.epoch ?? '')]));
              const s4Sources = [...new Set(matchedSites.flatMap(({candidate}) =>
                (candidate.contributors || []).map(ch => ch.source_key).filter(Boolean)))];
              if (!track.epochBySource) track.epochBySource = new Map();
              const s4EpochChanged = s4Sources.some(sk =>
                track.epochBySource.has(sk) && track.epochBySource.get(sk) !== epochBySource4.get(sk));
              if (s4EpochChanged) {
                track.hits = [];
                track.confirmed = false;
                track.birthPoint = [...track.point];
                track.epochBySource.clear();
              }
              for (const sk of s4Sources) track.epochBySource.set(sk, epochBySource4.get(sk) ?? '');
              track.hits.push(true);
              track.hits = track.hits.slice(-this.options.n);
              const netDispKm = track.birthPoint ? norm(sub(track.point, track.birthPoint)) : Infinity;
              if (!track.confirmed && voteEligible4 &&
                  matchedSites.length >= 3 &&
                  track.hits.filter(Boolean).length >= this.options.m &&
                  updatedHorizMps >= this.options.minimumHorizontalSpeedMps &&
                  netDispKm >= this.options.minimumPromotionDisplacementKm) {
                track.confirmed = true;
              }
              track.distinctSites = gamma.site_count;
              track.carrierCount = gamma.carrier_count;
              track.jointSnrLinear = gamma.joint_snr_linear;
              track.jointSnrDb = gamma.joint_snr_db;
              track.gammaK = gamma.gamma_k;
              track.gammaAlpha = gamma.gamma_alpha;
              track.gammaSumThreshold = gamma.gamma_sum_threshold;
              track.effectiveTrials = gamma.effective_trials;
              track.calibratedPfa = gamma.calibrated_pfa;
              track.upstreamSelectionCalibrated = cueUpstreamCalibrated;
              track.calibrationBasis = cueCalibrationBasis;
              const cueSelectionStage = combineSelectionStages(siteCands.map(item => item.selection_stage));
              track.selectionStage = combineSelectionStages([track.selectionStage, cueSelectionStage]);
              track.preCfarPromoted = (track.preCfarPromoted ||
                (gamma.pre_cfar_promoted && hasPreThresholdSupport(cueSelectionStage))) &&
                hasPreThresholdSupport(track.selectionStage);
              track.continuationMode = 'trajectory-cued';
              track.uncertainty = updatedPos.uncertainty;
              track.contributors = matchedSites.map(({candidate}) => ({
                site_id: candidate.site_id,
                excess_km: candidate.excess_km,
                range_rate_km_s: candidate.range_rate_km_s,
                residual_km: Math.abs(excessPath3d(updatedPos.point, candidate.tx_enu) - candidate.excess_km),
                carrier_count: candidate.carrier_count,
                snr_linear_sum: candidate.snr_linear_sum,
                snr_db: candidate.snr_db,
                selection_stage: candidate.selection_stage,
                channels: candidate.contributors
              }));
              collectTrackProvenance(track.contributors, track.contributingPeers, track.contributingSources);
            }
          }
        }
      }
    }

    // Step 5: Coast unmatched tracks
    for (const track of this.tracks.values()) {
      if (!usedTracks.has(track.id)) {
        track.hits.push(false);
        track.hits = track.hits.slice(-this.options.n);
        track.misses += 1;
        track.contributors = [];
      }
    }

    // Step 6: Birth new candidate tracks from unmatched 3D hypotheses
    const birthEpochBySource = new Map(channels.map(ch => [ch.source_key, String(ch.lineage?.epoch ?? '')]));
    for (let hIndex = 0; hIndex < hypotheses.length; hIndex += 1) {
      if (searchTruncated) break;
      if (usedHypotheses.has(hIndex)) continue;
      if (this.tracks.size >= this.options.maxTracks) break;
      const hyp = hypotheses[hIndex];
      if (this.options.requireUpstreamCalibration && hyp.upstream_selection_calibrated !== true) continue;
      // Unified exclusivity ledger: measurements claimed in Step 3 or Step 4 cannot birth another track (Astra #23).
      if ((hyp.contributors || []).some(c => consumedCueKeys.has(cueCandKey(c.site_id, c)))) continue;
      const horizSpeedMps = hyp.velocity ? Math.hypot(hyp.velocity[0], hyp.velocity[1]) * 1000 : 0;
      if (hyp.velocity_3d_known && horizSpeedMps < this.options.minimumHorizontalSpeedMps) continue;
      if (this.options.birthPolicy === '4site-only' && hyp.distinct_sites < 4) continue;
      if (this.options.birthPolicy === 'seeded-or-4site') {
        const overdetermined = hyp.distinct_sites >= 4;
        const seeded = (hyp.seeded_site_count || 0) >= 1;
        const bearingAnchored = hyp.geometry_mode === 'two-site-plus-bearing';
        if (!overdetermined && !seeded && !bearingAnchored) continue;
      }
      // Prevent spawning duplicate tracks on top of an existing track
      let nearDuplicate = false;
      for (const existing of this.tracks.values()) {
        if (norm(sub(hyp.point, existing.point)) < 1.5) {
          nearDuplicate = true;
          break;
        }
      }
      if (nearDuplicate) continue;
      const id = `CM${String(this.nextTrackId++).padStart(4, '0')}`;
      const prov = collectTrackProvenance(hyp.contributors);
      this.tracks.set(id, {
        id,
        point: [...hyp.point],
        birthPoint: [...hyp.point],
        velocity: hyp.velocity ? [...hyp.velocity] : [0, 0, 0],
        velocityKnown: hyp.velocity_3d_known === true,
        timestamp,
        hits: [true],
        misses: 0,
        confirmed: false,
        distinctSites: hyp.distinct_sites,
        carrierCount: hyp.carrier_count,
        jointSnrLinear: hyp.joint_snr_linear,
        jointSnrDb: hyp.joint_snr_db,
        gammaK: hyp.gamma_k,
        gammaAlpha: hyp.gamma_alpha,
        gammaSumThreshold: hyp.gamma_sum_threshold,
        effectiveTrials: hyp.effective_trials,
        calibratedPfa: hyp.calibrated_pfa,
        upstreamSelectionCalibrated: hyp.upstream_selection_calibrated,
        calibrationBasis: hyp.calibration_basis,
        selectionStage: hyp.selection_stage,
        preCfarPromoted: hyp.pre_cfar_promoted,
        geometryMode: hyp.geometry_mode,
        continuationMode: 'birth',
        bearingLobe: hyp.bearing_lobe,
        uncertainty: hyp.uncertainty,
        contributors: hyp.contributors,
        epochBySource: new Map([...prov.sources].map(sk => [sk, birthEpochBySource.get(sk) ?? ''])),
        contributingPeers: prov.peers,
        contributingSources: prov.sources
      });
      for (const c of hyp.contributors || []) consumedCueKeys.add(cueCandKey(c.site_id, c));
    }

    // Step 7: Delete expired tracks
    for (const [id, track] of this.tracks) {
      if (track.misses > this.options.deleteAfter ||
          (timestamp - track.timestamp) / 1000 > this.options.maximumCoastSeconds) {
        this.tracks.delete(id);
      }
    }

    const rankState = state => state === 'COHERENT_MULTISITE_ACTIVE' ? 3 :
      state === 'COHERENT_MULTISITE_COASTING' ? 2 : 1;
    const publicTracks = [...this.tracks.values()]
      .map(track => this.publicTrack(track, timestamp))
      .sort((a, b) => rankState(b.state) - rankState(a.state) ||
        b.supporting_cpis - a.supporting_cpis || b.joint_snr_linear - a.joint_snr_linear ||
        a.id.localeCompare(b.id));

    const publicHypotheses = hypotheses.map(hyp => ({
      ...hyp.geographic,
      reference_timestamp: hyp.reference_timestamp ?? referenceTimestamp,
      local_east_km: hyp.point[0],
      local_north_km: hyp.point[1],
      local_up_km: hyp.point[2],
      velocity_east_km_s: hyp.velocity[0],
      velocity_north_km_s: hyp.velocity[1],
      velocity_up_km_s: hyp.velocity[2],
      speed_m_s: hyp.speed_m_s,
      geometry_mode: hyp.geometry_mode,
      bearing_lobe: hyp.bearing_lobe,
      distinct_sites: hyp.distinct_sites,
      carrier_count: hyp.carrier_count,
      joint_snr_linear: hyp.joint_snr_linear,
      joint_snr_db: hyp.joint_snr_db,
      gamma_k: hyp.gamma_k,
      gamma_alpha: hyp.gamma_alpha,
      gamma_sum_threshold: hyp.gamma_sum_threshold,
      effective_trials: hyp.effective_trials,
      calibrated_pfa: hyp.calibrated_pfa,
      upstream_selection_calibrated: hyp.upstream_selection_calibrated,
      calibration_basis: hyp.calibration_basis,
      selection_stage: hyp.selection_stage || 'none',
      pre_cfar_coherent_fusion: hasPreThresholdSupport(hyp.selection_stage),
      pre_cfar_promoted: Boolean(hyp.pre_cfar_promoted) && hasPreThresholdSupport(hyp.selection_stage),
      uncertainty: hyp.uncertainty,
      contributors: hyp.contributors
    }));

    const inputSelectionStage = combineSelectionStages(allSiteCandidates.map(c => c.selection_stage));
    const outcomeSelectionStages = [
      ...publicHypotheses.map(h => h.selection_stage),
      ...publicTracks.map(t => t.selection_stage)
    ];
    const resultSelectionStage = outcomeSelectionStages.length > 0 ?
      combineSelectionStages(outcomeSelectionStages) :
      inputSelectionStage;

    this.lastTimestamp = timestamp;
    this.lastUpdateAt = now;
    this.lastResult = {
      schema: 'vectorwarp-coherent-multisite-fusion-v1',
      available: true,
      adsb_used_by_solver: false,
      selection_stage: resultSelectionStage,
      input_selection_stage: inputSelectionStage,
      pre_cfar_coherent_fusion: hasPreThresholdSupport(resultSelectionStage),
      timestamp,
      reference_timestamp: referenceTimestamp,
      effective_trials: frameEffectiveTrials,
      calibrated_pfa: frameCalibratedPfa,
      upstream_selection_calibrated: frameUpstreamCalibrated,
      calibration_basis: frameCalibrationBasis,
      distinct_transmitter_sites: sites.length,
      active_transmitter_sites: activeSites.length,
      accepted_channels: channels.map(ch => ch.source_key).sort(),
      rejected_channels: rejectedChannels,
      session_transitions: sessionTransitions,
      site_candidates: allSiteCandidates.map(({tx_enu, ...rest}) => rest),
      hypotheses: publicHypotheses,
      tracks: publicTracks,
      computation: {
        triple_evaluations: tripleEvaluations,
        pair_evaluations: pairEvaluations,
        search_truncated: searchTruncated,
        triple_trials: tripleTrialCount,
        pair_trials: pairTrialCount,
        effective_trials: frameEffectiveTrials,
        calibrated_pfa: frameCalibratedPfa,
        upstream_selection_calibrated: frameUpstreamCalibrated,
        calibration_basis: frameCalibrationBasis
      }
    };
    return this.lastResult;
  }

  // Project exact predicted (excess_km, range_rate_km_s, doppler_hz) for every active/candidate
  // 3D track (p, v) onto every supplied channel so weak/faded lanes can harvest continuation returns.
  projectTrackCues(channels = this.lastChannels, leadSeconds = 0) {
    const lead = numeric(leadSeconds) ? Number(leadSeconds) : 0;
    const channelList = Array.isArray(channels) ? channels : [];
    const cues = [];
    if (!this.receiverOrigin) {
      return {
        schema: 'vectorwarp-coherent-track-cues-v1',
        lead_seconds: lead,
        adsb_used_by_solver: false,
        selection_stage: 'none',
        pre_cfar_coherent_fusion: false,
        cues
      };
    }
    for (const track of this.tracks.values()) {
      const pLead = add(track.point, scale(track.velocity, lead));
      const state = track.confirmed ?
        (track.misses > 0 ? 'COHERENT_MULTISITE_COASTING' : 'COHERENT_MULTISITE_ACTIVE') :
        'COHERENT_MULTISITE_CANDIDATE';
      const trackStage = track.selectionStage || 'none';
      for (const channel of channelList) {
        if (!channel || !validLocation(channel.transmitter)) continue;
        const freqHz = Number(channel.frequency_hz);
        if (!finite(freqHz) || !(freqHz > 0)) continue;
        const rxLoc = validLocation(channel.receiver) ? channel.receiver : this.receiverOrigin;
        const rxEnu = localPoint3d(this.receiverOrigin, rxLoc);
        const txEnu = localPoint3d(this.receiverOrigin, channel.transmitter);
        const excessKm = bistaticExcessKm(pLead, txEnu, rxEnu);
        const g = rangeGradient(pLead, txEnu, rxEnu);
        if (!g) continue;
        const rangeRateKmS = dot(g, track.velocity);
        const dopplerHz = -rangeRateKmS * freqHz / C_KM_S;
        const sampleRateHz = numeric(channel.sample_rate_hz) && Number(channel.sample_rate_hz) > 0 ?
          Number(channel.sample_rate_hz) : null;
        const cpiSeconds = numeric(channel.cpi_seconds) && Number(channel.cpi_seconds) > 0 ?
          Number(channel.cpi_seconds) : 0.5;
        const delayResKm = sampleRateHz ? Math.max(C_KM_S / sampleRateHz, 0.01) : 0.05;
        const rateResKmS = C_KM_S / freqHz / Math.max(0.05, cpiSeconds);
        const fromRx = sub(pLead, rxEnu);
        cues.push({
          track_id: track.id,
          track_state: state,
          selection_stage: trackStage,
          pre_cfar_coherent_fusion: hasPreThresholdSupport(trackStage),
          source_key: channel.source_key || null,
          node_id: channel.node_id || null,
          frequency_hz: freqHz,
          lead_seconds: lead,
          excess_km: excessKm,
          range_rate_km_s: rangeRateKmS,
          doppler_hz: dopplerHz,
          delay_bins: sampleRateHz ? excessKm / (C_KM_S / sampleRateHz) : null,
          bearing_deg_true: bearingDegOf(fromRx),
          delay_gate_km: Math.max(delayResKm * 1.5, 0.15) + 0.5 * this.maxAccelerationKmS2 * lead * lead,
          range_rate_gate_km_s: Math.max(rateResKmS * 1.5, 0.005) + this.maxAccelerationKmS2 * Math.abs(lead)
        });
      }
    }
    const cueSelectionStage = combineSelectionStages([...this.tracks.values()].map(t => t.selectionStage));
    return {
      schema: 'vectorwarp-coherent-track-cues-v1',
      lead_seconds: lead,
      adsb_used_by_solver: false,
      selection_stage: cueSelectionStage,
      pre_cfar_coherent_fusion: hasPreThresholdSupport(cueSelectionStage),
      cues
    };
  }

  snapshot(now = Date.now()) {
    if (!this.lastResult) {
      return {
        schema: 'vectorwarp-coherent-multisite-fusion-v1',
        available: false,
        adsb_used_by_solver: false,
        selection_stage: 'none',
        input_selection_stage: 'none',
        pre_cfar_coherent_fusion: false,
        upstream_selection_calibrated: false,
        calibration_basis: 'retained-candidates-only-uncalibrated',
        reason: 'Waiting for coherent candidate bundles.',
        distinct_transmitter_sites: 0,
        tracks: [],
        hypotheses: []
      };
    }
    const ageSeconds = this.lastUpdateAt === null ? Infinity : Math.max(0, (now - this.lastUpdateAt) / 1000);
    if (ageSeconds > this.options.maximumCoastSeconds) {
      return {
        ...this.lastResult,
        available: false,
        selection_stage: 'none',
        pre_cfar_coherent_fusion: false,
        reason: 'Coherent candidate input is stale.',
        tracks: [],
        hypotheses: [],
        age_seconds: ageSeconds
      };
    }
    return {...this.lastResult, age_seconds: ageSeconds};
  }
}

function extractExactLineage(frame, fallbackTimestamp) {
  const native = frame?.input_lineage || frame?.detections?.input_lineage || frame?.tracks?.input_lineage;
  const event = frame?.eventTime || frame?.detections?.eventTime || frame?.tracks?.eventTime;
  const fp = frame?.detections?.fixed_publication || frame?.fixed_publication;
  const positioned = frame?.capture_sample_position_available === true;
  const epoch = native?.available === true ? native.captureEpochExact :
    (fp?.source_frontend?.epoch ?? event?.epoch ?? (positioned ? frame.capture_epoch : null));
  const first = native?.available === true ? native.firstInputSampleExact :
    (fp?.first_sample ?? event?.firstSample ?? (positioned ? frame.capture_first_input_sample : frame?.first_input_sample ?? null));
  const end = native?.available === true ? native.endInputSampleExact :
    (fp?.end_sample ?? event?.endSample ?? (positioned ? frame.capture_end_input_sample : frame?.end_input_sample ?? null));
  const exactStr = v => {
    const parsed = parseExactUint64(v);
    return parsed === null ? null : parsed.toString();
  };
  return {
    epoch: parseEpoch(epoch),
    first_sample: exactStr(first),
    end_sample: exactStr(end),
    frame_timestamp: fallbackTimestamp
  };
}

function extractChannelCandidates(frame, frequencyHz, sampleRateHz, defaultTrainingCells = 32, maxCandidates = 32, context = {}) {
  const detections = frame?.detections || frame;
  const nodeId = context?.nodeId || null;
  const channelId = context?.channelId || frame?.id || null;
  const sourceKey = context?.sourceKey || (nodeId && channelId ? `${nodeId}:${channelId}` : (channelId || null));
  const candidates = [];
  const seenKeys = new Set();
  const pushUnique = cand => {
    const key = [
      Math.round(cand.excess_km * 1e6),
      Math.round(cand.doppler_hz * 1e4),
      cand.contributing_lanes,
      cand.statistic_kind,
      Array.isArray(cand.lane_ids) ? [...cand.lane_ids].sort().join(',') : ''
    ].join('|');
    if (seenKeys.has(key)) return;
    seenKeys.add(key);
    candidates.push(cand);
  };
  const rawSources = [
    {items: frame?.coherent_detections, defaultStage: 'post_cfar'},
    {items: detections?.coherent_detections, defaultStage: 'post_cfar'},
    {items: frame?.coherent_candidates, defaultStage: 'pre_threshold'},
    {items: detections?.coherent_candidates, defaultStage: 'pre_threshold'},
    {items: detections?.candidates, defaultStage: 'pre_threshold'},
    {items: detections?.fixed_publication?.births, defaultStage: 'post_cfar'}
  ];
  for (const {items: rawCoherent, defaultStage} of rawSources) {
    if (!Array.isArray(rawCoherent)) continue;
    for (const item of rawCoherent) {
      if (!item || typeof item !== 'object') continue;
      const excessKm = numeric(item.excess_km) ? Number(item.excess_km) :
        (numeric(item.delay_km) ? Number(item.delay_km) :
          (numeric(item.delay) && sampleRateHz > 0 ? Number(item.delay) * (C_KM_S / sampleRateHz) : null));
      if (!finite(excessKm) || !(excessKm > 0)) continue;
      const dopplerHz = numeric(item.doppler_hz ?? item.doppler) ? Number(item.doppler_hz ?? item.doppler) : null;
      const rangeRateKmS = numeric(item.range_rate_km_s) ? Number(item.range_rate_km_s) :
        (dopplerHz !== null && frequencyHz > 0 ? -dopplerHz * C_KM_S / frequencyHz : null);
      if (!finite(rangeRateKmS)) continue;
      const snrLinear = numeric(item.snr_linear) && Number(item.snr_linear) > 0 ? Number(item.snr_linear) :
        (numeric(item.snr_db ?? item.snr) ? Math.pow(10, Number(item.snr_db ?? item.snr) / 10) : null);
      if (!finite(snrLinear) || !(snrLinear > 0)) continue;
      const meta = normalizeCandidateContributorMeta(item, {nodeId, sourceKey, defaultTrainingCells});
      const selectionStage = normalizeSelectionStage(item.selection_stage,
        (item.post_cfar === true || item.already_finalized === true ||
         item.passed_joint_cfar === true || item.passedJointCfar === true) ? 'post_cfar' : defaultStage);
      const cand = {
        excess_km: excessKm,
        range_rate_km_s: rangeRateKmS,
        doppler_hz: dopplerHz ?? (-rangeRateKmS * frequencyHz / C_KM_S),
        snr_linear: snrLinear,
        snr_db: 10 * Math.log10(snrLinear),
        coherent_depth: Number.isInteger(Number(item.coherent_depth ?? item.depth)) ?
          Math.max(1, Math.min(8, Math.floor(Number(item.coherent_depth ?? item.depth)))) : 1,
        coherence: numeric(item.coherence) ? Math.max(0, Math.min(1, Number(item.coherence))) : null,
        training_cells: meta.training_cells,
        contributing_lanes: meta.contributing_lanes,
        statistic_kind: meta.statistic_kind,
        selection_stage: selectionStage,
        motion_search_trials: meta.motion_search_trials,
        lane_training_cells: meta.contributor_training_cells
      };
      if (meta.contributor_identities_known && meta.contributor_lane_ids.length) {
        cand.lane_ids = meta.contributor_lane_ids;
      }
      if (numeric(item.range_accel_km_s2)) {
        cand.range_accel_km_s2 = Number(item.range_accel_km_s2);
      }
      const rawCellId = item.joint_cell_id ?? item.grid_cell_id ?? item.cell_id ?? null;
      if (rawCellId !== null && rawCellId !== undefined && String(rawCellId).trim() !== '') {
        cand.joint_cell_id = String(rawCellId).trim();
      }
      pushUnique(cand);
    }
  }
  const delay = detections?.delay;
  const doppler = detections?.doppler;
  const snr = detections?.snr;
  if (Array.isArray(delay) && Array.isArray(doppler) && Array.isArray(snr) &&
      delay.length === doppler.length && delay.length === snr.length) {
    for (let i = 0; i < delay.length; i += 1) {
      if (![delay[i], doppler[i], snr[i]].every(numeric) || Number(delay[i]) <= 0) continue;
      const excessKm = Number(delay[i]);
      const dopplerHz = Number(doppler[i]);
      const snrDb = Number(snr[i]);
      const snrLinear = Math.pow(10, snrDb / 10);
      if (!finite(snrLinear) || !(snrLinear > 0)) continue;
      const cand = {
        excess_km: excessKm,
        range_rate_km_s: -dopplerHz * C_KM_S / frequencyHz,
        doppler_hz: dopplerHz,
        snr_linear: snrLinear,
        snr_db: snrDb,
        coherent_depth: 1,
        coherence: null,
        training_cells: defaultTrainingCells,
        contributing_lanes: 1,
        statistic_kind: 'single_lane_cfar',
        selection_stage: 'post_cfar',
        display_snr_fallback: true,
        motion_search_trials: 1,
        lane_training_cells: [defaultTrainingCells]
      };
      if (sourceKey) cand.lane_ids = [sourceKey];
      pushUnique(cand);
    }
  }
  candidates.sort((a, b) => b.snr_linear - a.snr_linear || a.excess_km - b.excess_km);
  const retained = candidates.slice(0, maxCandidates);
  retained.rawCount = candidates.length;
  retained.truncated = candidates.length > maxCandidates;
  return retained;
}

function extractUpstreamSearchedCells(frame, candidateCount = 0) {
  const minCount = Math.max(1, candidateCount);
  const explicit = [
    frame?.searched_cells,
    frame?.upstream_trials,
    frame?.search_space_cells,
    frame?.detections?.searched_cells,
    frame?.detections?.upstream_trials,
    frame?.detections?.search_space_cells
  ];
  for (const val of explicit) {
    const parsed = parsePositiveSafeInt(val, minCount);
    if (parsed !== null) return parsed;
  }
  const map = frame?.map || frame?.detections?.map;
  if (map && typeof map === 'object') {
    const dimPairs = [
      [map.sourceRows, map.sourceCols],
      [map.nRows, map.nCols],
      [map.rows, map.cols]
    ];
    for (const [r, c] of dimPairs) {
      const rows = parsePositiveSafeInt(r, 1);
      const cols = parsePositiveSafeInt(c, 1);
      if (rows !== null && cols !== null) {
        const prod = rows * cols;
        if (Number.isSafeInteger(prod) && prod >= minCount) return prod;
      }
    }
    if (Array.isArray(map.data) && map.data.length > 0 && Array.isArray(map.data[0]) && map.data[0].length > 0) {
      const prod = map.data.length * map.data[0].length;
      if (Number.isSafeInteger(prod) && prod >= minCount) return prod;
    }
  }
  return null;
}

function buildCoherentCandidatesBundle({
  nodeId,
  serverSessionId,
  configRevision,
  config,
  illuminatorFrames,
  primaryDetections,
  primaryBearing = null,
  maxCandidatesPerChannel = 32
} = {}) {
  const geographic = geographicContext(config);
  const resolved = geographicConfig(config);
  const multi = resolved?.process?.multi_illuminator;
  const cpiSeconds = Number(resolved?.process?.data?.cpi) || 0.5;
  const defaultTrainingCells = Math.max(1, Math.floor(
    (Number(resolved?.process?.detection?.ntrain) || 16) * 2));
  const parseFrame = raw => {
    if (!raw) return null;
    if (typeof raw === 'string') {
      try { return JSON.parse(raw); } catch (_) { return null; }
    }
    return raw;
  };
  const bearingParsed = parseFrame(primaryBearing);
  const primaryBearingLobes = Array.isArray(bearingParsed?.data) ?
    bearingParsed.data.filter(item => item && item.resolved === true && item.publishable === true &&
      item.stationary_clutter !== true)
      .map(item => normalizeBearingLobe(item, `${nodeId}:primary`)).filter(Boolean) : [];

  const makeChannel = ({id, receiver, transmitter, frequencyHz, sampleRateHz, frame, bearingLobes = []}) => {
    const parsed = parseFrame(frame);
    if (!parsed || !validLocation(receiver) || !validLocation(transmitter)) return null;
    const freq = Number(parsed.frequency_hz ?? parsed.detections?.frequency_hz ?? frequencyHz);
    const fs = Number(parsed.sample_rate_hz ?? parsed.detections?.sample_rate_hz ?? sampleRateHz);
    const ts = Number(parsed.timestamp ?? parsed.detections?.timestamp);
    if (!finite(freq) || !(freq > 0) || !finite(fs) || !(fs > 0) || !finite(ts) || ts <= 0) return null;
    const sourceKey = `${nodeId}:${id}`;
    const extracted = extractChannelCandidates(parsed, freq, fs, defaultTrainingCells, maxCandidatesPerChannel, {
      nodeId,
      channelId: id,
      sourceKey
    });
    const rawCandidateCount = Number.isInteger(extracted.rawCount) ? extracted.rawCount : extracted.length;
    const candidatesTruncated = extracted.truncated === true || rawCandidateCount > extracted.length;
    const candidates = [...extracted];
    const searchedCells = extractUpstreamSearchedCells(parsed, rawCandidateCount);
    const channelSelectionStage = combineSelectionStages(candidates.map(c => c.selection_stage));
    return {
      source_key: sourceKey,
      node_id: nodeId,
      receiver: clone(receiver),
      transmitter: clone(transmitter),
      frequency_hz: freq,
      sample_rate_hz: fs,
      cpi_seconds: cpiSeconds,
      timestamp: ts,
      searched_cells: searchedCells,
      raw_candidate_count: rawCandidateCount,
      candidates_truncated: candidatesTruncated,
      selection_stage: channelSelectionStage,
      lineage: extractExactLineage(parsed, ts),
      ...(bearingLobes.length ? {bearing_lobes: bearingLobes} : {}),
      candidates
    };
  };

  let channels = [];
  if (multi?.enabled === true) {
    channels = (multi.illuminators || [])
      .filter(item => item?.enabled === true)
      .map(item => makeChannel({
        id: item.id,
        receiver: resolved?.location?.rx,
        transmitter: item.transmitter,
        frequencyHz: item.frequency_hz,
        sampleRateHz: item.output_sample_rate_hz,
        frame: illuminatorFrames?.latest?.(item.id)
      }));
  } else {
    channels = [makeChannel({
      id: 'primary',
      receiver: resolved?.location?.rx,
      transmitter: resolved?.location?.tx,
      frequencyHz: resolved?.capture?.replay?.state === true ?
        resolved.capture.replay.frequency_hz : resolved?.capture?.fc,
      sampleRateHz: resolved?.capture?.replay?.state === true ?
        resolved.capture.replay.sample_rate_hz : resolved?.capture?.fs,
      frame: primaryDetections,
      bearingLobes: primaryBearingLobes
    })];
  }

  const validChannels = channels.filter(Boolean);
  return {
    schema: 'vectorwarp-coherent-candidates-v1',
    node_id: nodeId || null,
    server_session_id: serverSessionId || null,
    config_revision: configRevision || null,
    generated_at: Date.now(),
    adsb_used_by_solver: false,
    selection_stage: combineSelectionStages(validChannels.map(ch => ch.selection_stage)),
    replay: geographic?.replay === true,
    geographic_provenance: geographic,
    channels: validChannels
  };
}

module.exports = {
  C_KM_S,
  gammaCfarSurvival,
  gammaCfarAlpha,
  gammaCfarSumThreshold,
  independentCfarSumSurvival,
  independentCfarSumThreshold,
  sidakCalibratedPfa,
  weightedCombinationUncertainty,
  weightedCombinationWithSharedUncertainty,
  weightedCovarianceCombination,
  jointGammaTest,
  groupTransmitterSites,
  combineColocatedSites,
  CoherentMultisiteFuser,
  buildCoherentCandidatesBundle
};
