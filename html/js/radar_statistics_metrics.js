// Shared evaluation-only radar performance mathematics for API and statistics UI.
// ADS-B identifies ground truth; none of these metrics feed radar inference.
(function (root, factory) {
  if (typeof module !== 'undefined' && module.exports) module.exports = factory();
  else root.VectorWarpRadarMetrics = factory();
})(typeof globalThis !== 'undefined' ? globalThis : this, function () {
  'use strict';

  const finite = value => typeof value === 'number' && Number.isFinite(value);
  const ratio = (numerator, denominator) => denominator ? numerator / denominator : null;
  const DEG_TO_RAD = Math.PI / 180;
  const RAD_TO_DEG = 180 / Math.PI;

  const AIRCRAFT_CLASSES = Object.freeze([
    {id: 'heavy', label: 'Heavy / Widebody', short: 'Heavy', order: 0},
    {id: 'narrowbody', label: 'Narrowbody / Airliner', short: 'Narrowbody', order: 1},
    {id: 'regional', label: 'Regional / Bizjet', short: 'Regional', order: 2},
    {id: 'light_ga', label: 'Light / GA', short: 'Light GA', order: 3},
    {id: 'helicopter', label: 'Helicopter', short: 'Rotorcraft', order: 4},
    {id: 'high_perf', label: 'High-Perf / Military', short: 'High-Perf', order: 5},
    {id: 'unclassified', label: 'Unclassified', short: 'Other', order: 6}
  ]);
  const CLASS_BY_ID = Object.fromEntries(AIRCRAFT_CLASSES.map(item => [item.id, item]));

  const WIDEBODY_RE = /^(?:B74\w|B76\w|B77\w|B78\w|A33\w|A34\w|A35\w|A38\w|A306|A30B|A310|A3ST|MD11|DC10|L101|C17|C5M?|IL76|IL96|AN12|A124|A225|K35R|KC10|KC46|B52|C135|E3CF|E6B)$/i;
  const NARROWBODY_RE = /^(?:B73\w|B38M|B39M|B37M|B75\w|B712|B72\w|A318|A319|A320|A321|A19N|A20N|A21N|BCS[13]|MD8\w|MD90|E190|E195|E290|E295|C130|C30J|P8|B703|T154|T204|SU95|C919)$/i;
  const REGIONAL_RE = /^(?:CRJ\w|E135|E145|E170|E75[LS]|E120|DH8\w|AT4\w|AT7\w|SF34|SB20|JS31|JS32|JS41|B190|SW4|PC12|PC24|BE20|BE30|B350|C500|C501|C510|C525|C25\w|C55\w|C56\w|C650|C68\w|C700|C750|CL3\w|CL6\w|GLF\w|GLEX|GL5T|GL7T|G150|G280|FA10|FA20|FA50|FA7X|FA8X|F900|F2TH|LJ\d\w|H25\w|HA4T|HDJT|E50P|E55P|E545|E550|PRM1|BE40|EA50|SF50|GALX|ASTR|SBR1|WW24)$/i;
  const HELICOPTER_RE = /^(?:R22|R44|R66|B06|B206|B407|B412|B429|B430|B505|B212|B222|EC\d\w|AS3\w|AS5\w|AS6\w|A109|A119|A139|A169|A189|AW1\w|S76|S92|S70|S61|S58|H60|UH60|SH60|MH60|CH47|CH53|H47|H53|MD52|MD60|MD900|BK17|BO10|H125|H130|H135|H145|H160|H175|H225|EN28|EN48|G2CA|S300|H269|B47G|UH1|AH64|V22)$/i;
  const LIGHT_GA_RE = /^(?:C15\w|C162|C170|C172|C177|C180|C182|C185|C206|C207|C208|C210|C310|C337|C340|C402|C414|C421|PA18|PA22|PA23|PA24|PA28|PA30|PA31|PA32|PA34|PA38|PA44|PA46|P28\w|P32\w|P46T|SR20|SR22|S22T|DA20|DA40|DA42|DA62|BE23|BE24|BE33|BE35|BE36|BE55|BE58|BE76|BE95|M20\w|RV\d\w?|AA1|AA5|TBM\w|SLG2|SIRA|FDCT|EVSS|LNC\w|GLST|COZY|LONG|DR40|TB10|TB20|TB21|AC11|AC50|AC90|P200|P06T|M7|MAUL|CHAMP|J3|L19|O1|T6|TEX2|P51|Y18T|DHC2|DHC3|DHC6)$/i;

  function classifyAircraftClass(category, icaoType) {
    const cat = typeof category === 'string' ? category.trim().toUpperCase() : '';
    const type = typeof icaoType === 'string' ? icaoType.trim().toUpperCase() : '';
    if (cat === 'A5') return CLASS_BY_ID.heavy;
    if (cat === 'A3' || cat === 'A4') return CLASS_BY_ID.narrowbody;
    if (cat === 'A2') return CLASS_BY_ID.regional;
    if (cat === 'A7') return CLASS_BY_ID.helicopter;
    if (cat === 'A6') return CLASS_BY_ID.high_perf;
    if (cat === 'A1' || /^B[1-7]$/.test(cat)) return CLASS_BY_ID.light_ga;
    if (type) {
      if (WIDEBODY_RE.test(type)) return CLASS_BY_ID.heavy;
      if (NARROWBODY_RE.test(type)) return CLASS_BY_ID.narrowbody;
      if (HELICOPTER_RE.test(type)) return CLASS_BY_ID.helicopter;
      if (REGIONAL_RE.test(type)) return CLASS_BY_ID.regional;
      if (LIGHT_GA_RE.test(type)) return CLASS_BY_ID.light_ga;
    }
    return CLASS_BY_ID.unclassified;
  }

  function wrappedAngleErrorDeg(measuredDeg, truthDeg) {
    if (!finite(measuredDeg) || !finite(truthDeg)) return null;
    const raw = (((measuredDeg - truthDeg) % 360) + 540) % 360 - 180;
    return raw === -180 ? 180 : raw;
  }

  function createLinearAccumulator() {
    return {n: 0, sum: 0, sumSq: 0};
  }

  function observeLinear(acc, value) {
    if (!acc || !finite(value)) return;
    acc.n = (acc.n || 0) + 1;
    acc.sum = (acc.sum || 0) + value;
    acc.sumSq = (acc.sumSq || 0) + value * value;
  }

  function mergeLinear(list = []) {
    const out = createLinearAccumulator();
    for (const item of list) {
      if (!item || !(Number(item.n) > 0)) continue;
      const n = Number(item.n);
      const sum = finite(item.sum) ? item.sum : (finite(item.bias) ? item.bias * n : null);
      const sumSq = finite(item.sumSq) ? item.sumSq : (finite(item.rmse) ? item.rmse * item.rmse * n : null);
      if (sum === null || sumSq === null) continue;
      out.n += n; out.sum += sum; out.sumSq += sumSq;
    }
    return out;
  }

  function summarizeLinear(acc) {
    const n = Number(acc?.n) || 0;
    if (!n || !finite(acc.sum) || !finite(acc.sumSq)) {
      return {n: 0, bias: null, rmse: null, std: null, sum: 0, sumSq: 0};
    }
    const bias = acc.sum / n;
    const mse = Math.max(0, acc.sumSq / n);
    const rmse = Math.sqrt(mse);
    const std = Math.sqrt(Math.max(0, mse - bias * bias));
    return {n, bias, rmse, std, sum: acc.sum, sumSq: acc.sumSq};
  }

  function createCircularAccumulator() {
    return {n: 0, sumErr: 0, sumErrSq: 0, sumSin: 0, sumCos: 0};
  }

  function observeCircular(acc, errDeg) {
    if (!acc || !finite(errDeg)) return;
    const wrapped = wrappedAngleErrorDeg(errDeg, 0);
    if (wrapped === null) return;
    const rad = wrapped * DEG_TO_RAD;
    acc.n = (acc.n || 0) + 1;
    acc.sumErr = (acc.sumErr || 0) + wrapped;
    acc.sumErrSq = (acc.sumErrSq || 0) + wrapped * wrapped;
    acc.sumSin = (acc.sumSin || 0) + Math.sin(rad);
    acc.sumCos = (acc.sumCos || 0) + Math.cos(rad);
  }

  function mergeCircular(list = []) {
    const out = createCircularAccumulator();
    for (const item of list) {
      if (!item || !(Number(item.n) > 0)) continue;
      const n = Number(item.n);
      const sumErrSq = finite(item.sumErrSq) ? item.sumErrSq :
        (finite(item.rmse_deg) ? item.rmse_deg * item.rmse_deg * n : null);
      if (sumErrSq === null) continue;
      out.n += n;
      out.sumErrSq += sumErrSq;
      if (finite(item.sumSin) && finite(item.sumCos)) {
        out.sumSin += item.sumSin; out.sumCos += item.sumCos;
      } else if (finite(item.bias_deg)) {
        const rad = item.bias_deg * DEG_TO_RAD;
        out.sumSin += Math.sin(rad) * n; out.sumCos += Math.cos(rad) * n;
      }
      if (finite(item.sumErr)) out.sumErr += item.sumErr;
    }
    return out;
  }

  function summarizeCircular(acc) {
    const n = Number(acc?.n) || 0;
    if (!n || !finite(acc.sumErrSq)) {
      return {n: 0, bias_deg: null, rmse_deg: null, std_deg: null, sumSin: 0, sumCos: 0, sumErrSq: 0};
    }
    const rmse = Math.sqrt(Math.max(0, acc.sumErrSq / n));
    const hasTrig = finite(acc.sumSin) && finite(acc.sumCos) &&
      (Math.abs(acc.sumSin) > 1e-12 || Math.abs(acc.sumCos) > 1e-12);
    const bias = hasTrig ? Math.atan2(acc.sumSin, acc.sumCos) * RAD_TO_DEG :
      (finite(acc.sumErr) ? acc.sumErr / n : 0);
    const R = hasTrig ? Math.min(1, Math.hypot(acc.sumSin, acc.sumCos) / n) : 0;
    const std = hasTrig ?
      (R >= 1 - 1e-14 ? 0 : R > 1e-12 ? Math.sqrt(Math.max(0, -2 * Math.log(R))) * RAD_TO_DEG : 180 / Math.sqrt(3)) :
      Math.sqrt(Math.max(0, rmse * rmse - bias * bias));
    return {n, bias_deg: bias, rmse_deg: rmse, std_deg: std,
      sumSin: acc.sumSin || 0, sumCos: acc.sumCos || 0, sumErrSq: acc.sumErrSq};
  }

  function quantile(values, fraction) {
    const sorted = (Array.isArray(values) ? values : []).filter(finite).sort((a, b) => a - b);
    if (!sorted.length) return null;
    const position = Math.max(0, Math.min(1, fraction)) * (sorted.length - 1);
    const lower = Math.floor(position), upper = Math.ceil(position);
    if (lower === upper) return sorted[lower];
    return sorted[lower] + (sorted[upper] - sorted[lower]) * (position - lower);
  }

  function summarizeCep(samples = []) {
    const clean = (Array.isArray(samples) ? samples : []).filter(v => finite(v) && v >= 0);
    if (!clean.length) return {n: 0, cep50_m: null, cep90_m: null, mean_m: null};
    const sum = clean.reduce((a, b) => a + b, 0);
    return {n: clean.length, cep50_m: quantile(clean, .5), cep90_m: quantile(clean, .9),
      mean_m: sum / clean.length};
  }

  function accuracyDiagnostics(trackRange, bearing) {
    const notes = [];
    if (trackRange && trackRange.n >= 20 && finite(trackRange.bias) && finite(trackRange.rmse)) {
      const absBias = Math.abs(trackRange.bias);
      if (absBias >= 50 && absBias >= 0.4 * trackRange.rmse) {
        const sign = trackRange.bias >= 0 ? '+' : '−';
        const val = absBias >= 1000 ? `${(absBias / 1000).toFixed(2)} km` : `${Math.round(absBias)} m`;
        notes.push({kind: 'range_bias', severity: absBias >= 250 ? 'warning' : 'info',
          message: `Systematic ${sign}${val} range bias — check transmitter coordinates or SDR/clutter sample offset.`});
      }
    }
    if (bearing && bearing.n >= 15 && finite(bearing.bias_deg) && finite(bearing.rmse_deg)) {
      const absBias = Math.abs(bearing.bias_deg);
      if (absBias >= 1.5 && absBias >= 0.35 * bearing.rmse_deg) {
        const sign = bearing.bias_deg >= 0 ? '+' : '−';
        notes.push({kind: 'bearing_bias', severity: absBias >= 3 ? 'warning' : 'info',
          message: `Systematic ${sign}${absBias.toFixed(1)}° bearing bias — check physical array north alignment.`});
      }
    }
    return notes;
  }

  function summarizeAccuracy(state = {}, {bearingEnabled = false, geoSource = 'none'} = {}) {
    const detRange = summarizeLinear(state.detectionRangeM);
    const detDoppler = summarizeLinear(state.detectionDopplerHz);
    const trackRange = summarizeLinear(state.trackRangeM);
    const trackDoppler = summarizeLinear(state.trackDopplerHz);
    const bearing = summarizeCircular(state.bearingDeg);
    const geo2d = summarizeCep(state.geo2dSamplesM);
    const geo3d = summarizeCep(state.geo3dSamplesM);
    return {
      schema: 'vectorwarp-radar-accuracy-v1',
      bearing_enabled: bearingEnabled === true || bearing.n > 0,
      geo_source: state.geoSource || geoSource || (geo3d.n > 0 ? 'fused_3d' : geo2d.n > 0 ? 'bearing_surface' : 'none'),
      detection: {range_m: detRange, doppler_hz: detDoppler},
      track: {range_m: trackRange, doppler_hz: trackDoppler},
      bearing_deg: bearing,
      geolocation_2d_m: geo2d,
      geolocation_3d_m: geo3d,
      geo2d_samples_m: Array.isArray(state.geo2dSamplesM) ? state.geo2dSamplesM.slice(-256) : [],
      geo3d_samples_m: Array.isArray(state.geo3dSamplesM) ? state.geo3dSamplesM.slice(-256) : [],
      diagnostics: accuracyDiagnostics(trackRange.n >= 20 ? trackRange : detRange, bearing)
    };
  }

  function aggregateAccuracy(channels = []) {
    const valid = (Array.isArray(channels) ? channels : []).filter(Boolean);
    const detRange = summarizeLinear(mergeLinear(valid.map(c => c.detection?.range_m)));
    const detDoppler = summarizeLinear(mergeLinear(valid.map(c => c.detection?.doppler_hz)));
    const trackRange = summarizeLinear(mergeLinear(valid.map(c => c.track?.range_m)));
    const trackDoppler = summarizeLinear(mergeLinear(valid.map(c => c.track?.doppler_hz)));
    const bearing = summarizeCircular(mergeCircular(valid.map(c => c.bearing_deg)));
    const geo2dSamples = valid.flatMap(c => Array.isArray(c.geo2d_samples_m) ? c.geo2d_samples_m : []);
    const geo3dSamples = valid.flatMap(c => Array.isArray(c.geo3d_samples_m) ? c.geo3d_samples_m : []);
    const geo2d = summarizeCep(geo2dSamples);
    const geo3d = summarizeCep(geo3dSamples);
    const bearingEnabled = valid.some(c => c.bearing_enabled === true) || bearing.n > 0;
    const geoSource = geo3d.n > 0 ? 'fused_3d' : geo2d.n > 0 ?
      (valid.find(c => c.geo_source && c.geo_source !== 'none')?.geo_source || 'bearing_surface') : 'none';
    return {
      schema: 'vectorwarp-radar-accuracy-v1',
      bearing_enabled: bearingEnabled,
      geo_source: geoSource,
      detection: {range_m: detRange, doppler_hz: detDoppler},
      track: {range_m: trackRange, doppler_hz: trackDoppler},
      bearing_deg: bearing,
      geolocation_2d_m: geo2d,
      geolocation_3d_m: geo3d,
      diagnostics: accuracyDiagnostics(trackRange.n >= 20 ? trackRange : detRange, bearing)
    };
  }

  function searchableCellsPerCpi(span, mapFrame = null) {
    const rawRows = Number.isInteger(mapFrame?.nRows) && mapFrame.nRows > 0 ? mapFrame.nRows : null;
    const rawCols = Number.isInteger(mapFrame?.nCols) && mapFrame.nCols > 0 ? mapFrame.nCols : null;
    const srcRows = Number.isInteger(mapFrame?.sourceRows) && mapFrame.sourceRows > 0 ? mapFrame.sourceRows :
      (Number.isInteger(mapFrame?.presentation?.source_rows) && mapFrame.presentation.source_rows > 0 ? mapFrame.presentation.source_rows : null);
    const srcCols = Number.isInteger(mapFrame?.sourceCols) && mapFrame.sourceCols > 0 ? mapFrame.sourceCols :
      (Number.isInteger(mapFrame?.presentation?.source_cols) && mapFrame.presentation.source_cols > 0 ? mapFrame.presentation.source_cols : null);
    const stride = Number.isInteger(mapFrame?.presentationStride) && mapFrame.presentationStride > 1 ? mapFrame.presentationStride : 1;
    let rows = srcRows || (rawRows ? rawRows * stride : null);
    let cols = srcCols || (rawCols ? rawCols * stride : null);
    if (rows && cols) {
      if (span && Array.isArray(mapFrame.delay) && mapFrame.delay.length > 0 &&
          finite(span.detectionMinDelayKm)) {
        const eligibleCols = mapFrame.delay.filter(d => finite(d) && d >= span.detectionMinDelayKm).length;
        if (eligibleCols > 0) {
          cols = mapFrame.delay.length === cols ? eligibleCols :
            Math.max(1, Math.round(cols * (eligibleCols / mapFrame.delay.length)));
        }
      }
      if (span && Array.isArray(mapFrame.doppler) && mapFrame.doppler.length > 0 &&
          finite(span.detectionMinAbsDopplerHz) && span.detectionMinAbsDopplerHz > 0) {
        const eligibleRows = mapFrame.doppler.filter(f => finite(f) && Math.abs(f) >= span.detectionMinAbsDopplerHz).length;
        if (eligibleRows > 0) {
          rows = mapFrame.doppler.length === rows ? eligibleRows :
            Math.max(1, Math.round(rows * (eligibleRows / mapFrame.doppler.length)));
        }
      }
      return Math.max(1, rows * cols);
    }
    if (!span) return null;
    const minDelay = Math.max(finite(span.delayMinBin) ? span.delayMinBin : 0,
      finite(span.detectionMinDelayBin) ? span.detectionMinDelayBin : 0);
    const maxDelay = finite(span.delayMaxBin) ? span.delayMaxBin : null;
    const dopMin = finite(span.dopplerMinHz) ? span.dopplerMinHz : null;
    const dopMax = finite(span.dopplerMaxHz) ? span.dopplerMaxHz : null;
    const dopRes = finite(span.dopplerResolutionHz) && span.dopplerResolutionHz > 0 ?
      span.dopplerResolutionHz : (finite(span.cpiSeconds) && span.cpiSeconds > 0 ? 1 / span.cpiSeconds : 2);
    if (maxDelay === null || dopMin === null || dopMax === null || maxDelay < minDelay || dopMax <= dopMin)
      return null;
    const delayCells = Math.max(1, Math.floor(maxDelay - minDelay) + 1);
    const notchHz = finite(span.detectionMinAbsDopplerHz) ? Math.max(0, span.detectionMinAbsDopplerHz) : 0;
    const activeDopplerSpan = Math.max(dopRes, (dopMax - dopMin) - 2 * notchHz);
    const dopplerCells = Math.max(1, Math.round(activeDopplerSpan / dopRes));
    return delayCells * dopplerCells;
  }

  function summarizeFalseRates(input = {}) {
    const adsbEnabled = input.adsbEnabled !== false;
    const trackerEnabled = input.trackerEnabled !== false;
    if (!adsbEnabled) {
      return {schema: 'vectorwarp-false-rates-v1', available: false,
        reason: 'Requires ADS-B truth to separate false tracks from aircraft.',
        adsb_enabled: false, tracker_enabled: trackerEnabled};
    }
    const trackerCpis = Math.max(0, Number(input.trackerCpis) || 0);
    const observedTrackerSeconds = Math.max(0, Number(input.observedTrackerSeconds) || 0);
    const observedHours = observedTrackerSeconds / 3600;
    const unassociatedTracks = Math.max(0, Number(input.unassociatedTracks) || 0);
    const totalTracks = Math.max(0, Number(input.totalTracks) || 0);
    const associatedTracks = Math.max(0, Number(input.associatedTracks) || 0);
    const aircraftLike = Math.max(0, Number(input.aircraftLikeUnassociatedTracks) || 0);
    const hasSimilarity = input.hasSimilarityModel === true;
    const nonAircraftFalseTracks = hasSimilarity ? Math.max(0, unassociatedTracks - aircraftLike) : null;
    const detectionCpis = Math.max(0, Number(input.detectionCpis) || 0);
    const totalDetections = Math.max(0, Number(input.totalDetections) || 0);
    const unassociatedDetections = Math.max(0, Number(input.unassociatedDetections) || 0);
    const evaluatedCells = Math.max(0, Number(input.evaluatedCells) || 0);
    const ftrPerHour = trackerEnabled && observedHours > 0 ? unassociatedTracks / observedHours : null;
    const ftrPer100Cpis = trackerEnabled && trackerCpis > 0 ? (unassociatedTracks / trackerCpis) * 100 : null;
    const nonAircraftFtrPerHour = trackerEnabled && observedHours > 0 && nonAircraftFalseTracks !== null ?
      nonAircraftFalseTracks / observedHours : null;
    const mtbftSeconds = trackerEnabled && observedTrackerSeconds > 0 && unassociatedTracks > 0 ?
      observedTrackerSeconds / unassociatedTracks : null;
    const mtbftLowerBoundSeconds = trackerEnabled && observedTrackerSeconds > 0 && unassociatedTracks === 0 ?
      observedTrackerSeconds : null;
    const nonAircraftMtbftSeconds = trackerEnabled && observedTrackerSeconds > 0 &&
      nonAircraftFalseTracks !== null && nonAircraftFalseTracks > 0 ?
      observedTrackerSeconds / nonAircraftFalseTracks : null;
    return {
      schema: 'vectorwarp-false-rates-v1',
      available: true,
      adsb_enabled: true,
      tracker_enabled: trackerEnabled,
      observed_tracker_cpis: trackerCpis,
      observed_tracker_seconds: observedTrackerSeconds,
      observed_tracker_hours: observedHours,
      total_operational_tracks: totalTracks,
      associated_tracks: associatedTracks,
      unassociated_tracks: unassociatedTracks,
      aircraft_like_unassociated_tracks: hasSimilarity ? aircraftLike : null,
      non_aircraft_false_tracks: nonAircraftFalseTracks,
      false_tracks_per_hour: ftrPerHour,
      false_tracks_per_100_cpis: ftrPer100Cpis,
      non_aircraft_false_tracks_per_hour: nonAircraftFtrPerHour,
      mtbft_seconds: mtbftSeconds,
      mtbft_lower_bound_seconds: mtbftLowerBoundSeconds,
      non_aircraft_mtbft_seconds: nonAircraftMtbftSeconds,
      observed_detection_cpis: detectionCpis,
      total_detections: totalDetections,
      unassociated_detections: unassociatedDetections,
      evaluated_cells: evaluatedCells,
      pfa_per_cell: evaluatedCells > 0 ? unassociatedDetections / evaluatedCells : null,
      false_detections_per_cpi: detectionCpis > 0 ? unassociatedDetections / detectionCpis : null,
      false_detections_per_100_cpis: detectionCpis > 0 ? (unassociatedDetections / detectionCpis) * 100 : null
    };
  }

  function aggregateFalseRates(channels = []) {
    const valid = (Array.isArray(channels) ? channels : []).filter(item => item && item.available !== false);
    if (!valid.length) {
      return {schema: 'vectorwarp-false-rates-v1', available: false,
        reason: channels.find(item => item?.reason)?.reason || 'Waiting for radar observation exposure.'};
    }
    const sum = field => valid.reduce((acc, item) => acc + (Number(item[field]) || 0), 0);
    const channelTrackerSeconds = sum('observed_tracker_seconds');
    const fleetWallSeconds = Math.max(0, ...valid.map(item => Number(item.observed_tracker_seconds) || 0));
    const unassociatedTracks = sum('unassociated_tracks');
    const hasChannelSimilarity = item => item.non_aircraft_false_tracks !== null &&
      item.non_aircraft_false_tracks !== undefined;
    const hasSimilarity = valid.some(hasChannelSimilarity) &&
      valid.every(item => (Number(item.unassociated_tracks) || 0) === 0 || hasChannelSimilarity(item));
    const aircraftLike = hasSimilarity ? valid.reduce((acc, item) =>
      acc + (Number(item.aircraft_like_unassociated_tracks) || 0), 0) : 0;
    const base = summarizeFalseRates({
      adsbEnabled: true,
      trackerEnabled: valid.some(item => item.tracker_enabled !== false),
      trackerCpis: sum('observed_tracker_cpis'),
      observedTrackerSeconds: channelTrackerSeconds,
      unassociatedTracks,
      totalTracks: sum('total_operational_tracks'),
      associatedTracks: sum('associated_tracks'),
      aircraftLikeUnassociatedTracks: aircraftLike,
      hasSimilarityModel: hasSimilarity,
      detectionCpis: sum('observed_detection_cpis'),
      totalDetections: sum('total_detections'),
      unassociatedDetections: sum('unassociated_detections'),
      evaluatedCells: sum('evaluated_cells')
    });
    const fleetHours = fleetWallSeconds / 3600;
    return {...base,
      scope: 'multi-channel-aggregate',
      channel_count: valid.length,
      fleet_wall_seconds: fleetWallSeconds,
      fleet_false_tracks_per_hour: fleetHours > 0 ? unassociatedTracks / fleetHours : null,
      fleet_non_aircraft_false_tracks_per_hour: fleetHours > 0 && base.non_aircraft_false_tracks !== null ?
        base.non_aircraft_false_tracks / fleetHours : null,
      fleet_mtbft_seconds: fleetWallSeconds > 0 && unassociatedTracks > 0 ?
        fleetWallSeconds / unassociatedTracks : null,
      fleet_mtbft_lower_bound_seconds: fleetWallSeconds > 0 && unassociatedTracks === 0 ?
        fleetWallSeconds : null};
  }

  function summarizeDistribution(values = []) {
    const clean = (Array.isArray(values) ? values : []).filter(v => finite(v) && v >= 0);
    if (!clean.length) return {n: 0, p50: null, mean: null, p90: null, min: null, max: null};
    const sum = clean.reduce((a, b) => a + b, 0);
    const sorted = [...clean].sort((a, b) => a - b);
    return {n: clean.length, p50: quantile(sorted, .5), mean: sum / clean.length,
      p90: quantile(sorted, .9), min: sorted[0], max: sorted[sorted.length - 1]};
  }

  function summarizeFragmentationAndLatency(passes = [], rollup = null, cpiSeconds = .5) {
    const list = Array.isArray(passes) ? passes : [];
    const trackedPasses = list.filter(pass => (Number(pass?.trackedFrames ?? pass?.tracked_cpis) || 0) >= 3);
    let trackCountSum = Number(rollup?.trackedPassTrackCountSum) || 0;
    let trackedPassCount = Number(rollup?.trackedPassTrackCountPasses) || 0;
    let singleTrackPasses = Number(rollup?.singleTrackPasses) || 0;
    let maxTracksPerPass = Number(rollup?.maxTracksPerPass) || 0;
    let reacquisitionSum = 0, reacquisitionPasses = 0;
    const ttiSamples = [];
    const firstDetSamples = [];
    const detToTrackSamples = [];
    for (const pass of trackedPasses) {
      const distinct = Number(pass.associatedTrackCount ??
        (Array.isArray(pass.associatedTrackKeys) ? pass.associatedTrackKeys.length : 0)) || 0;
      if (distinct > 0) {
        trackCountSum += distinct;
        trackedPassCount += 1;
        if (distinct === 1) singleTrackPasses += 1;
        if (distinct > maxTracksPerPass) maxTracksPerPass = distinct;
      }
      const reacq = pass.qualityCpi?.trackReacquisitions ?? pass.track_quality?.operational_track_reacquisitions;
      if (finite(reacq) && reacq >= 0) {
        reacquisitionSum += reacq; reacquisitionPasses += 1;
      }
      const eligibleAt = finite(pass.firstEligibleAt) ? pass.firstEligibleAt : null;
      const trackAt = finite(pass.firstTrackAt) ? pass.firstTrackAt : null;
      const detAt = finite(pass.firstDetectionAt) ? pass.firstDetectionAt : null;
      if (eligibleAt !== null && trackAt !== null) {
        ttiSamples.push(Math.max(0, (trackAt - eligibleAt) / 1000));
      } else if (finite(pass.track_quality?.first_operational_track_latency_seconds) &&
          pass.track_quality?.latency_origin === 'first_eligible_cpi') {
        ttiSamples.push(Math.max(0, pass.track_quality.first_operational_track_latency_seconds));
      }
      if (eligibleAt !== null && detAt !== null) {
        firstDetSamples.push(Math.max(0, (detAt - eligibleAt) / 1000));
      } else if (finite(pass.track_quality?.first_detection_latency_seconds) &&
          pass.track_quality?.latency_origin === 'first_eligible_cpi') {
        firstDetSamples.push(Math.max(0, pass.track_quality.first_detection_latency_seconds));
      }
      if (detAt !== null && trackAt !== null) {
        detToTrackSamples.push(Math.max(0, (trackAt - detAt) / 1000));
      } else if (finite(pass.track_quality?.detection_to_operational_track_latency_seconds)) {
        detToTrackSamples.push(Math.max(0, pass.track_quality.detection_to_operational_track_latency_seconds));
      }
    }
    const tti = summarizeDistribution(ttiSamples);
    const cpi = finite(cpiSeconds) && cpiSeconds > 0 ? cpiSeconds : .5;
    return {
      schema: 'vectorwarp-track-fragmentation-latency-v1',
      cpi_seconds: cpi,
      tracked_passes_measured: trackedPassCount,
      track_count_sum: trackCountSum,
      single_track_passes: singleTrackPasses,
      avg_tracks_per_pass: trackedPassCount > 0 ? trackCountSum / trackedPassCount : null,
      single_track_pass_fraction: trackedPassCount > 0 ? singleTrackPasses / trackedPassCount : null,
      max_tracks_per_pass: trackedPassCount > 0 ? maxTracksPerPass : null,
      mean_track_reacquisitions: reacquisitionPasses > 0 ? reacquisitionSum / reacquisitionPasses : null,
      time_to_initiate_s: tti,
      time_to_initiate_cpis: {
        p50: tti.p50 !== null ? tti.p50 / cpi : null,
        mean: tti.mean !== null ? tti.mean / cpi : null,
        p90: tti.p90 !== null ? tti.p90 / cpi : null
      },
      first_detection_latency_s: summarizeDistribution(firstDetSamples),
      detection_to_track_latency_s: summarizeDistribution(detToTrackSamples),
      tti_samples_s: ttiSamples.slice(-256),
      first_detection_samples_s: firstDetSamples.slice(-256),
      detection_to_track_samples_s: detToTrackSamples.slice(-256)
    };
  }

  function aggregateFragmentationAndLatency(channels = []) {
    const valid = (Array.isArray(channels) ? channels : []).filter(Boolean);
    const trackedPassCount = valid.reduce((s, c) => s + (Number(c.tracked_passes_measured) || 0), 0);
    const trackCountSum = valid.reduce((s, c) => s + (Number(c.track_count_sum) || 0), 0);
    const singleTrackPasses = valid.reduce((s, c) => s + (Number(c.single_track_passes) || 0), 0);
    const maxTracksPerPass = valid.reduce((m, c) => Math.max(m, Number(c.max_tracks_per_pass) || 0), 0);
    const ttiSamples = valid.flatMap(c => Array.isArray(c.tti_samples_s) ? c.tti_samples_s : []);
    const detSamples = valid.flatMap(c => Array.isArray(c.first_detection_samples_s) ? c.first_detection_samples_s : []);
    const d2tSamples = valid.flatMap(c => Array.isArray(c.detection_to_track_samples_s) ? c.detection_to_track_samples_s : []);
    const tti = summarizeDistribution(ttiSamples);
    const cpiCandidates = valid.map(c => Number(c.cpi_seconds)).filter(v => finite(v) && v > 0);
    const cpi = cpiCandidates.length ? cpiCandidates[0] : .5;
    return {
      schema: 'vectorwarp-track-fragmentation-latency-v1',
      scope: 'per-channel-pass-weighted',
      cpi_seconds: cpi,
      tracked_passes_measured: trackedPassCount,
      track_count_sum: trackCountSum,
      single_track_passes: singleTrackPasses,
      avg_tracks_per_pass: trackedPassCount > 0 ? trackCountSum / trackedPassCount : null,
      single_track_pass_fraction: trackedPassCount > 0 ? singleTrackPasses / trackedPassCount : null,
      max_tracks_per_pass: trackedPassCount > 0 ? maxTracksPerPass : null,
      time_to_initiate_s: tti,
      time_to_initiate_cpis: {
        p50: tti.p50 !== null ? tti.p50 / cpi : null,
        mean: tti.mean !== null ? tti.mean / cpi : null,
        p90: tti.p90 !== null ? tti.p90 / cpi : null
      },
      first_detection_latency_s: summarizeDistribution(detSamples),
      detection_to_track_latency_s: summarizeDistribution(d2tSamples)
    };
  }

  function extractMapRfSample(mapFrame, span = null) {
    if (!mapFrame || typeof mapFrame !== 'object') return null;
    const noiseFloorDb = finite(mapFrame.noisePower) ? mapFrame.noisePower : null;
    const maxPowerDb = finite(mapFrame.maxPower) ? mapFrame.maxPower : null;
    let zeroDopplerResidualDb = null;
    let directPathPeakDb = null;
    if (Array.isArray(mapFrame.data) && mapFrame.data.length &&
        Array.isArray(mapFrame.doppler) && Array.isArray(mapFrame.delay) &&
        mapFrame.data.length === mapFrame.doppler.length) {
      const notchHz = Math.max(2, finite(span?.dopplerResolutionHz) ? span.dopplerResolutionHz * 1.5 : 3);
      const clutterMaxKm = finite(span?.clutterMaxKm) && span.clutterMaxKm > 0 ? span.clutterMaxKm : 15;
      const directMaxKm = Math.max(1, finite(span?.kmPerBin) ? span.kmPerBin * 4 : 1);
      let zeroSum = 0, zeroCount = 0;
      let bgSum = 0, bgCount = 0;
      let dpPeak = -Infinity;
      for (let r = 0; r < mapFrame.doppler.length; ++r) {
        const doppler = mapFrame.doppler[r];
        const row = mapFrame.data[r];
        if (!finite(doppler) || !Array.isArray(row)) continue;
        const isZeroDoppler = Math.abs(doppler) <= notchHz;
        const isBgDoppler = Math.abs(doppler) > notchHz * 2;
        for (let c = 0; c < row.length && c < mapFrame.delay.length; ++c) {
          const val = row[c], delay = mapFrame.delay[c];
          if (!finite(val) || !finite(delay)) continue;
          if (isZeroDoppler && delay >= -directMaxKm && delay <= clutterMaxKm) {
            zeroSum += val; zeroCount += 1;
            if (Math.abs(delay) <= directMaxKm && val > dpPeak) dpPeak = val;
          } else if (isBgDoppler) {
            bgSum += val; bgCount += 1;
          }
        }
      }
      if (zeroCount > 0) {
        const bgMean = bgCount > 0 ? bgSum / bgCount : 0;
        zeroDopplerResidualDb = (zeroSum / zeroCount) - bgMean;
      }
      if (Number.isFinite(dpPeak)) directPathPeakDb = dpPeak;
    }
    if (noiseFloorDb === null && maxPowerDb === null && zeroDopplerResidualDb === null) return null;
    return {noise_floor_db: noiseFloorDb, max_power_db: maxPowerDb,
      zero_doppler_residual_db: zeroDopplerResidualDb, direct_path_peak_db: directPathPeakDb};
  }

  function summarizeSeries(acc, recent = []) {
    const cleanRecent = (Array.isArray(recent) ? recent : []).filter(finite);
    const n = Number(acc?.n) || cleanRecent.length;
    if (!n) return {n: 0, latest: null, mean: null, median: null, std: null, min: null, max: null, span: null};
    const mean = finite(acc?.sum) && acc.n > 0 ? acc.sum / acc.n :
      cleanRecent.reduce((a, b) => a + b, 0) / cleanRecent.length;
    const variance = finite(acc?.sumSq) && acc.n > 0 ?
      Math.max(0, acc.sumSq / acc.n - mean * mean) :
      cleanRecent.reduce((a, v) => a + (v - mean) ** 2, 0) / Math.max(1, cleanRecent.length);
    const recentStd = cleanRecent.length >= 2 ? (() => {
      const rMean = cleanRecent.reduce((a, b) => a + b, 0) / cleanRecent.length;
      return Math.sqrt(Math.max(0, cleanRecent.reduce((a, v) => a + (v - rMean) ** 2, 0) / cleanRecent.length));
    })() : Math.sqrt(variance);
    const min = finite(acc?.min) ? acc.min : (cleanRecent.length ? Math.min(...cleanRecent) : null);
    const max = finite(acc?.max) ? acc.max : (cleanRecent.length ? Math.max(...cleanRecent) : null);
    const recentMin = cleanRecent.length ? Math.min(...cleanRecent) : min;
    const recentMax = cleanRecent.length ? Math.max(...cleanRecent) : max;
    return {
      n,
      latest: finite(acc?.latest) ? acc.latest : (cleanRecent.length ? cleanRecent.at(-1) : null),
      mean,
      median: cleanRecent.length ? quantile(cleanRecent, .5) : mean,
      std: recentStd,
      min, max,
      span: recentMin !== null && recentMax !== null ? recentMax - recentMin : null
    };
  }

  function summarizeRfHealth(state = {}, {clutterEnabled = true, clutterBackend = null, directPathNullDb = null} = {}) {
    const ccr = summarizeSeries(state.ccrDb, state.recentCcrDb);
    const isolation = summarizeSeries(state.directPathIsolationDb, state.recentIsolationDb);
    const atscPilot = summarizeSeries(state.atscPilotSuppressionDb, state.recentAtscPilotDb);
    const noiseFloor = summarizeSeries(state.noiseFloorDb, state.recentNoiseFloorDb);
    const dynamicRange = summarizeSeries(state.maxPowerDb, state.recentMaxPowerDb);
    const zeroResidual = summarizeSeries(state.zeroDopplerResidualDb, state.recentZeroResidualDb);
    const dpPeak = summarizeSeries(state.directPathPeakDb, state.recentDpPeakDb);
    let stabilityState = 'collecting';
    if (noiseFloor.n >= 5 && finite(noiseFloor.std)) {
      stabilityState = noiseFloor.std < 0.5 ? 'stable' : noiseFloor.std < 1.5 ? 'drifting' : 'unstable';
    }
    return {
      schema: 'vectorwarp-rf-health-v1',
      clutter_enabled: clutterEnabled !== false,
      clutter_backend: state.clutterBackend || clutterBackend || (clutterEnabled === false ? 'disabled' : 'unknown'),
      configured_direct_path_null_db: finite(directPathNullDb) ? directPathNullDb : null,
      ccr_db: ccr,
      direct_path_isolation_db: isolation,
      atsc_pilot_suppression_db: atscPilot,
      noise_floor_db: noiseFloor,
      noise_floor_stability: stabilityState,
      dynamic_range_db: dynamicRange,
      zero_doppler_residual_db: zeroResidual,
      direct_path_peak_db: dpPeak,
      history: Array.isArray(state.history) ? state.history.slice(-120) : []
    };
  }

  function aggregateRfHealth(channels = []) {
    const valid = (Array.isArray(channels) ? channels : []).filter(Boolean);
    if (!valid.length) return summarizeRfHealth({});
    const meanOf = getter => {
      const vals = valid.map(getter).filter(finite);
      return vals.length ? vals.reduce((a, b) => a + b, 0) / vals.length : null;
    };
    const weightedMeanOf = (getVal, getWeight) => {
      let sumW = 0, sumWV = 0, fallbackSum = 0, fallbackN = 0;
      for (const item of valid) {
        const v = getVal(item);
        if (!finite(v)) continue;
        fallbackSum += v;
        fallbackN += 1;
        const w = Number(getWeight(item));
        if (finite(w) && w > 0) { sumW += w; sumWV += w * v; }
      }
      if (sumW > 0) return sumWV / sumW;
      return fallbackN > 0 ? fallbackSum / fallbackN : null;
    };
    const worstStability = () => {
      const order = {unstable: 3, drifting: 2, stable: 1, collecting: 0};
      return valid.reduce((worst, item) =>
        (order[item.noise_floor_stability] || 0) > (order[worst] || 0) ? item.noise_floor_stability : worst,
      'collecting');
    };
    const ccrVals = valid.map(c => c.ccr_db?.median ?? c.ccr_db?.latest).filter(finite);
    const ccrMins = valid.map(c => c.ccr_db?.min ?? c.ccr_db?.median ?? c.ccr_db?.latest).filter(finite);
    const ccrMaxs = valid.map(c => c.ccr_db?.max ?? c.ccr_db?.median ?? c.ccr_db?.latest).filter(finite);
    const stdVals = valid.map(c => c.noise_floor_db?.std).filter(finite);
    return {
      schema: 'vectorwarp-rf-health-v1',
      scope: 'multi-channel-summary',
      clutter_enabled: valid.some(c => c.clutter_enabled !== false),
      clutter_backend: [...new Set(valid.map(c => c.clutter_backend).filter(Boolean))].join(', ') || 'unknown',
      ccr_db: {n: valid.reduce((s, c) => s + (c.ccr_db?.n || 0), 0),
        latest: meanOf(c => c.ccr_db?.latest), median: ccrVals.length ? quantile(ccrVals, .5) : null,
        mean: weightedMeanOf(c => c.ccr_db?.mean ?? c.ccr_db?.median ?? c.ccr_db?.latest, c => c.ccr_db?.n),
        min: ccrMins.length ? Math.min(...ccrMins) : null,
        max: ccrMaxs.length ? Math.max(...ccrMaxs) : null},
      direct_path_isolation_db: {n: valid.reduce((s, c) => s + (c.direct_path_isolation_db?.n || 0), 0),
        mean: weightedMeanOf(c => c.direct_path_isolation_db?.mean ?? c.direct_path_isolation_db?.latest,
          c => c.direct_path_isolation_db?.n),
        latest: meanOf(c => c.direct_path_isolation_db?.latest)},
      atsc_pilot_suppression_db: {n: valid.reduce((s, c) => s + (c.atsc_pilot_suppression_db?.n || 0), 0),
        mean: weightedMeanOf(c => c.atsc_pilot_suppression_db?.mean, c => c.atsc_pilot_suppression_db?.n)},
      noise_floor_db: {n: valid.reduce((s, c) => s + (c.noise_floor_db?.n || 0), 0),
        latest: meanOf(c => c.noise_floor_db?.latest ?? c.noise_floor_db?.mean),
        mean: weightedMeanOf(c => c.noise_floor_db?.mean ?? c.noise_floor_db?.latest, c => c.noise_floor_db?.n),
        std: stdVals.length ? Math.max(...stdVals) : null,
        span: meanOf(c => c.noise_floor_db?.span)},
      noise_floor_stability: worstStability(),
      dynamic_range_db: {
        mean: weightedMeanOf(c => c.dynamic_range_db?.mean ?? c.dynamic_range_db?.latest, c => c.noise_floor_db?.n),
        latest: meanOf(c => c.dynamic_range_db?.latest)},
      zero_doppler_residual_db: {n: valid.reduce((s, c) => s + (c.zero_doppler_residual_db?.n || 0), 0),
        mean: weightedMeanOf(c => c.zero_doppler_residual_db?.mean ?? c.zero_doppler_residual_db?.latest,
          c => c.zero_doppler_residual_db?.n)}
    };
  }

  function wilsonInterval(successes, total, z = 1.96) {
    if (!(total > 0)) return [null, null];
    const p = Math.max(0, Math.min(1, successes / total));
    const z2 = z * z;
    const denom = 1 + z2 / total;
    const center = (p + z2 / (2 * total)) / denom;
    const half = (z * Math.sqrt((p * (1 - p) + z2 / (4 * total)) / total)) / denom;
    return [Math.max(0, center - half), Math.min(1, center + half)];
  }

  // Weighted Pool Adjacent Violators Algorithm (non-increasing sequence).
  function isotonicNonIncreasing(points) {
    const blocks = points.map(item => ({
      weight: Math.max(1, item.weight),
      sum: item.value * Math.max(1, item.weight),
      count: 1
    }));
    let i = 0;
    while (i + 1 < blocks.length) {
      if (blocks[i].sum / blocks[i].weight < blocks[i + 1].sum / blocks[i + 1].weight) {
        blocks[i].weight += blocks[i + 1].weight;
        blocks[i].sum += blocks[i + 1].sum;
        blocks[i].count += blocks[i + 1].count;
        blocks.splice(i + 1, 1);
        if (i > 0) i -= 1;
      } else {
        i += 1;
      }
    }
    const result = [];
    for (const block of blocks) {
      const value = block.sum / block.weight;
      for (let k = 0; k < block.count; ++k) result.push(value);
    }
    return result;
  }

  function findThresholdRange(points, field, target) {
    if (points.length < 2) return {km: null, censored: false, max_observed_km: points.at(-1)?.mid_km ?? null};
    let peakIndex = 0;
    for (let i = 1; i < points.length; ++i) {
      if ((points[i][field] ?? -1) > (points[peakIndex][field] ?? -1)) peakIndex = i;
    }
    const tail = points.slice(peakIndex);
    if (!tail.length) return {km: null, censored: false, max_observed_km: null};
    const smoothed = isotonicNonIncreasing(tail.map(p => ({value: p[field] ?? 0, weight: p.eligible})));
    if (smoothed[0] < target) {
      return {km: null, censored: false, below_threshold: true, max_observed_km: tail.at(-1).mid_km};
    }
    for (let i = 0; i + 1 < tail.length; ++i) {
      const y0 = smoothed[i], y1 = smoothed[i + 1];
      if (y0 >= target && y1 <= target) {
        const x0 = tail[i].mid_km, x1 = tail[i + 1].mid_km;
        const km = y0 === y1 ? x0 : x0 + (target - y0) / (y1 - y0) * (x1 - x0);
        return {km, censored: false, max_observed_km: tail.at(-1).mid_km};
      }
    }
    return {km: null, censored: true, lower_bound_km: tail.at(-1).mid_km, max_observed_km: tail.at(-1).mid_km};
  }

  function parseBandRange(label, item = {}) {
    const nums = String(label || '').match(/\d+(?:\.\d+)?/g)?.map(Number) || [];
    const min = finite(item.minimum) ? item.minimum : (finite(nums[0]) ? nums[0] : null);
    const max = finite(item.maximum) ? item.maximum : (finite(nums[1]) ? nums[1] : null);
    if (min === null) return null;
    const mid = max !== null ? (min + max) / 2 : min * 1.2;
    return {min, max, mid};
  }

  function computeRangeCurve(bands = {}) {
    const raw = Object.entries(bands || {}).map(([label, item]) => {
      const parsed = parseBandRange(label, item);
      if (!parsed) return null;
      const eligible = Number(item?.association_eligible_passes ?? item?.eligible_passes) || 0;
      const detected = Number(item?.detected_passes) || 0;
      const tracked = Number(item?.tracked_passes) || 0;
      if (eligible <= 0) return null;
      const pd = finite(item?.detection_yield) ? item.detection_yield : ratio(detected, eligible);
      const pt = finite(item?.tracking_yield) ? item.tracking_yield : ratio(tracked, eligible);
      const [pdLo, pdHi] = wilsonInterval(detected, eligible);
      const [ptLo, ptHi] = wilsonInterval(tracked, eligible);
      return {band: label, min_km: parsed.min, max_km: parsed.max, mid_km: parsed.mid,
        eligible, detected, tracked, pd, pd_lo: pdLo, pd_hi: pdHi, pt, pt_lo: ptLo, pt_hi: ptHi};
    }).filter(Boolean).sort((a, b) => a.min_km - b.min_km);
    const supported = raw.filter(p => p.eligible >= 3);
    const fitPoints = supported.length >= 2 ? supported : raw;
    const lowSupport = supported.length < 2 && raw.length >= 2;
    const detR50 = findThresholdRange(fitPoints, 'pd', .5);
    const detR90 = findThresholdRange(fitPoints, 'pd', .9);
    const trkR50 = findThresholdRange(fitPoints, 'pt', .5);
    const trkR90 = findThresholdRange(fitPoints, 'pt', .9);
    // Attach monotone smoothed tail values for S-curve plotting.
    if (fitPoints.length >= 2) {
      let peakIdxPd = 0, peakIdxPt = 0;
      for (let i = 1; i < fitPoints.length; ++i) {
        if ((fitPoints[i].pd ?? -1) > (fitPoints[peakIdxPd].pd ?? -1)) peakIdxPd = i;
        if ((fitPoints[i].pt ?? -1) > (fitPoints[peakIdxPt].pt ?? -1)) peakIdxPt = i;
      }
      const smoothPd = isotonicNonIncreasing(fitPoints.slice(peakIdxPd).map(p => ({value: p.pd ?? 0, weight: p.eligible})));
      const smoothPt = isotonicNonIncreasing(fitPoints.slice(peakIdxPt).map(p => ({value: p.pt ?? 0, weight: p.eligible})));
      fitPoints.forEach((p, idx) => {
        p.pd_smooth = idx < peakIdxPd ? p.pd : smoothPd[idx - peakIdxPd];
        p.pt_smooth = idx < peakIdxPt ? p.pt : smoothPt[idx - peakIdxPt];
      });
    }
    return {
      schema: 'vectorwarp-range-pd-curve-v1',
      low_support: lowSupport,
      supported_bins: supported.length,
      points: raw,
      r50_detection: detR50,
      r90_detection: detR90,
      r50_tracking: trkR50,
      r90_tracking: trkR90
    };
  }

  function updateRangeLeaderboard(state, record) {
    if (!state || !record || !finite(record.slant_range_km) || record.slant_range_km <= 0) return;
    state.byClass ||= {};
    state.topOverall = Array.isArray(state.topOverall) ? state.topOverall : [];
    const cls = record.aircraft_class || classifyAircraftClass(record.category, record.icao_type).id;
    const entry = {
      aircraft_class: cls,
      slant_range_km: record.slant_range_km,
      ground_range_km: finite(record.ground_range_km) ? record.ground_range_km : null,
      delay_km: finite(record.delay_km) ? record.delay_km : null,
      bistatic_range_product_km2: finite(record.bistatic_range_product_km2) ? record.bistatic_range_product_km2 : null,
      altitude_ft: finite(record.altitude_ft) ? record.altitude_ft : null,
      flight: record.flight || '',
      hex: record.hex || '',
      icao_type: record.icao_type || '',
      category: record.category || null,
      timestamp_ms: finite(record.timestamp_ms) ? record.timestamp_ms : Date.now(),
      channel: record.channel || null
    };
    const prior = state.byClass[cls];
    if (!prior || entry.slant_range_km > prior.slant_range_km) state.byClass[cls] = entry;
    const existingIdx = state.topOverall.findIndex(item => item.hex && entry.hex && item.hex === entry.hex);
    if (existingIdx >= 0) {
      if (entry.slant_range_km > state.topOverall[existingIdx].slant_range_km)
        state.topOverall[existingIdx] = entry;
    } else {
      state.topOverall.push(entry);
    }
    state.topOverall.sort((a, b) => b.slant_range_km - a.slant_range_km);
    if (state.topOverall.length > 10) state.topOverall.length = 10;
  }

  function summarizeRangeLeaderboard(leaderboardState = {}, passes = []) {
    const classStats = Object.fromEntries(AIRCRAFT_CLASSES.map(c => [c.id, {
      id: c.id, label: c.label, short: c.short, order: c.order,
      eligible_passes: 0, detected_passes: 0, tracked_passes: 0,
      detection_yield: null, tracking_yield: null,
      max_confirmed_track: leaderboardState?.byClass?.[c.id] || null
    }]));
    for (const pass of Array.isArray(passes) ? passes : []) {
      const assoc = Number(pass?.associationEligibleFrames ?? pass?.association_eligible_cpis ?? pass?.eligibleFrames ?? pass?.eligible_cpis) || 0;
      if (assoc < 3) continue;
      const cls = pass.aircraftClass || classifyAircraftClass(
        pass.lastTruth?.category ?? pass.firstTruth?.category,
        pass.icaoType ?? pass.lastTruth?.icao_type).id;
      const row = classStats[cls] || classStats.unclassified;
      row.eligible_passes += 1;
      if ((Number(pass.detectedFrames ?? pass.detected_cpis) || 0) >= 3 || pass.detected === true)
        row.detected_passes += 1;
      if ((Number(pass.trackedFrames ?? pass.tracked_cpis) || 0) >= 3 || pass.tracked === true)
        row.tracked_passes += 1;
    }
    const classes = Object.values(classStats).map(row => ({
      ...row,
      detection_yield: ratio(row.detected_passes, row.eligible_passes),
      tracking_yield: ratio(row.tracked_passes, row.eligible_passes)
    })).filter(row => row.eligible_passes > 0 || row.max_confirmed_track !== null)
      .sort((a, b) => a.order - b.order);
    const topOverall = (Array.isArray(leaderboardState?.topOverall) ? leaderboardState.topOverall : [])
      .slice(0, 5);
    const farthest = topOverall[0] || classes.map(c => c.max_confirmed_track).filter(Boolean)
      .sort((a, b) => b.slant_range_km - a.slant_range_km)[0] || null;
    return {
      schema: 'vectorwarp-range-leaderboard-v1',
      farthest_confirmed_track: farthest,
      classes,
      top_overall: topOverall
    };
  }

  function aggregateRangeLeaderboard(channels = []) {
    const mergedState = {byClass: {}, topOverall: []};
    const classTotals = new Map();
    for (const item of Array.isArray(channels) ? channels : []) {
      const lb = item?.range_leaderboard || item;
      if (!lb) continue;
      const channelName = item?.channel || item?.display_channel || null;
      for (const cls of Array.isArray(lb.classes) ? lb.classes : []) {
        const current = classTotals.get(cls.id) || {
          id: cls.id, label: cls.label || CLASS_BY_ID[cls.id]?.label || cls.id,
          short: cls.short || CLASS_BY_ID[cls.id]?.short || cls.id,
          order: CLASS_BY_ID[cls.id]?.order ?? 9,
          eligible_passes: 0, detected_passes: 0, tracked_passes: 0, max_confirmed_track: null
        };
        current.eligible_passes += Number(cls.eligible_passes) || 0;
        current.detected_passes += Number(cls.detected_passes) || 0;
        current.tracked_passes += Number(cls.tracked_passes) || 0;
        if (cls.max_confirmed_track && finite(cls.max_confirmed_track.slant_range_km)) {
          const rec = {...cls.max_confirmed_track, channel: cls.max_confirmed_track.channel || channelName};
          updateRangeLeaderboard(mergedState, rec);
          if (!current.max_confirmed_track || rec.slant_range_km > current.max_confirmed_track.slant_range_km)
            current.max_confirmed_track = rec;
        }
        classTotals.set(cls.id, current);
      }
      for (const rec of Array.isArray(lb.top_overall) ? lb.top_overall : []) {
        updateRangeLeaderboard(mergedState, {...rec, channel: rec.channel || channelName});
      }
    }
    const classes = [...classTotals.values()].map(row => ({
      ...row,
      detection_yield: ratio(row.detected_passes, row.eligible_passes),
      tracking_yield: ratio(row.tracked_passes, row.eligible_passes)
    })).sort((a, b) => a.order - b.order);
    return {
      schema: 'vectorwarp-range-leaderboard-v1',
      farthest_confirmed_track: mergedState.topOverall[0] || null,
      classes,
      top_overall: mergedState.topOverall.slice(0, 5)
    };
  }

  return {
    AIRCRAFT_CLASSES,
    classifyAircraftClass,
    wrappedAngleErrorDeg,
    createLinearAccumulator,
    observeLinear,
    mergeLinear,
    summarizeLinear,
    createCircularAccumulator,
    observeCircular,
    mergeCircular,
    summarizeCircular,
    quantile,
    summarizeCep,
    summarizeAccuracy,
    aggregateAccuracy,
    searchableCellsPerCpi,
    summarizeFalseRates,
    aggregateFalseRates,
    summarizeFragmentationAndLatency,
    aggregateFragmentationAndLatency,
    extractMapRfSample,
    summarizeRfHealth,
    aggregateRfHealth,
    wilsonInterval,
    isotonicNonIncreasing,
    computeRangeCurve,
    updateRangeLeaderboard,
    summarizeRangeLeaderboard,
    aggregateRangeLeaderboard
  };
});
