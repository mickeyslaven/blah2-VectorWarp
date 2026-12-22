(function (root) {
  'use strict';
  const topology = typeof module !== 'undefined' && module.exports ?
    require('./processing_capabilities') : root.VectorWarpProcessingCapabilities;
  const configProfiles = typeof module !== 'undefined' && module.exports ?
    require('./config_profiles') : root.VectorWarpConfigProfiles;
  const c = 299792458;
  const finite = value => typeof value === 'number' && Number.isFinite(value);
  const escape = value => String(value ?? '').replace(/[&<>"']/g, character =>
    ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;', "'":'&#39;'}[character]));
  const channels = config => topology.processingCapabilities(config).channelCount;
  const formatBytes = value => {
    const units = ['B', 'KiB', 'MiB', 'GiB', 'TiB']; let amount = value, unit = 0;
    while (amount >= 1024 && unit < units.length - 1) { amount /= 1024; unit++; }
    return `${amount.toFixed(unit < 2 ? 0 : 1)} ${units[unit]}`;
  };
  const configuredSite = site => typeof site?.name === 'string' && site.name.trim().length > 0 &&
    finite(site?.latitude) && finite(site?.longitude) &&
    (Math.abs(site.latitude) > 1e-8 || Math.abs(site.longitude) > 1e-8) &&
    !/^Set (receiver|transmitter) site$/.test(site.name.trim());
  const rspDuoMaxLna = fc => fc < 60_000_000 ? 6 : fc < 1_000_000_000 ? 9 : 8;
  const configuredTransmitters = config => {
    if (configuredSite(config.location?.tx)) return true;
    if (config.process?.multi_illuminator?.enabled !== true) return false;
    const lanes = (config.process.multi_illuminator.illuminators || [])
      .filter(lane => lane?.enabled === true);
    return lanes.length > 0 && lanes.every(lane => configuredSite(lane.transmitter));
  };
  const gpuActive = value => typeof value?.active === 'string' &&
    value.active.startsWith('vulkan') && value.state === 'ready';
  function recordingEstimate(config) {
    const fs = Number(config.capture?.fs) || 0, count = channels(config);
    const compact = topology.processingCapabilities(config).liveMchq;
    const manualPerSecond = fs * count * 8;
    const clipPerSecond = fs * count * (compact ? 2 : 8);
    const clipSeconds = Number(config.capture?.aircraft_clips?.pre_seconds || 0) +
      Number(config.capture?.aircraft_clips?.post_seconds || 0);
    return {manualPerSecond, clipPerSecond, clipSeconds,
      manualHour: manualPerSecond * 3600, clip: clipPerSecond * clipSeconds,
      clipLabel: compact ? 'Compact native 8-bit Kraken IQ' : 'Portable float32 IQ'};
  }
  function effectiveCaptureRate(config) {
    return config.capture?.replay?.state === true && Number(config.capture?.replay?.sample_rate_hz) > 0 ?
      Number(config.capture.replay.sample_rate_hz) : Number(config.capture?.fs);
  }
  function searchWindow(config, rangeKm, speedMps) {
    const sampleRate = Number(config.process?.delay_reference_sample_rate_hz ?? effectiveCaptureRate(config)),
      frequency = Number(config.capture?.fc);
    if (!(sampleRate > 0) || !(frequency > 0) || !(rangeKm > 0) || !(speedMps > 0)) return null;
    const kmPerBin = c / sampleRate / 1000;
    return {delayMax: Math.ceil(2 * rangeKm / kmPerBin),
      dopplerMax: Math.ceil((2 * speedMps * frequency / c) / 10) * 10,
      kmPerBin};
  }
  function enabledLaneRates(config) {
    if (config.process?.multi_illuminator?.enabled !== true) return [];
    return (config.process.multi_illuminator.illuminators || [])
      .filter(lane => lane?.enabled === true && Number(lane.output_sample_rate_hz) > 0)
      .map(lane => Number(lane.output_sample_rate_hz));
  }
  function rateWindowLimit(config, rate, scaleNeighborhoods, dopplerMax, cpiSeconds) {
    const hasRef = config.process?.delay_reference_sample_rate_hz !== undefined;
    const refRate = hasRef ? Number(config.process.delay_reference_sample_rate_hz) : rate;
    if (!(refRate > 0)) return {valid: false, rate, localRef: refRate, dopplerBins: 0,
      correlationSamples: 0, maxEffectiveDelayBins: 0, maxDelayBins: 0, minDelaySpan: 2};
    const cpiSamples = Math.round(cpiSeconds * rate);
    const positiveSteps = Number.isSafeInteger(dopplerMax) && Number.isSafeInteger(cpiSamples) && Number.isSafeInteger(rate) ?
      Number((BigInt(dopplerMax) * BigInt(cpiSamples)) / BigInt(rate)) :
      Math.max(0, Math.floor((dopplerMax * cpiSamples) / rate));
    const dopplerBins = 1 + 2 * positiveSteps;
    if (cpiSamples < 2000 || cpiSamples > 2147483647 || dopplerBins > cpiSamples || dopplerBins > 65535)
      return {valid: false, rate, localRef: refRate, dopplerBins, correlationSamples: 0,
        maxEffectiveDelayBins: 0, maxDelayBins: 0, minDelaySpan: 2};
    const correlationSamples = Math.floor(cpiSamples / dopplerBins);
    const totalSamples = correlationSamples * dopplerBins;
    const scaleBin = (bin, up) => refRate === rate ? bin :
      configProfiles.scaleDelayBin(bin, rate, refRate, up);
    const rawDelayMin = Number(config.process?.ambiguity?.delayMin ?? 0);
    const effNegLag = Number.isFinite(rawDelayMin) && rawDelayMin < 0 ?
      Math.max(0, -scaleBin(rawDelayMin, false)) : 0;
    const nonOverlapMax = effNegLag < correlationSamples && effNegLag <= 64799 - correlationSamples ?
      Math.min(correlationSamples - 1, 64799 - correlationSamples, 65533 - effNegLag) : -1;
    const overlapMax = Math.min(totalSamples - 1, 64799 - correlationSamples - effNegLag, 65533 - effNegLag);
    const maxEffectiveDelayBins = Math.max(0, Math.max(nonOverlapMax, overlapMax));
    let maxDelayBins = refRate === rate ? maxEffectiveDelayBins :
      Math.max(0, Math.floor(maxEffectiveDelayBins * refRate / rate));
    while (maxDelayBins > 0 && scaleBin(maxDelayBins, true) > maxEffectiveDelayBins) maxDelayBins -= 1;
    while (scaleBin(maxDelayBins + 1, true) <= maxEffectiveDelayBins) maxDelayBins += 1;
    const maxEffectiveSpan = maxEffectiveDelayBins + effNegLag + 1;
    const rawGuard = config.process?.detection?.nGuard;
    const effGuard = Number.isInteger(rawGuard) ?
      (scaleNeighborhoods && refRate !== rate ? Math.ceil(rawGuard * rate / refRate) : rawGuard) : 0;
    const minDelaySpan = Number.isInteger(rawGuard) ? 2 * effGuard + 3 : 2;
    const maxNegForPos = effPos => {
      const pLag = Math.max(0, effPos);
      const nonOv = pLag < correlationSamples && pLag <= 64799 - correlationSamples ?
        Math.min(correlationSamples - 1, 64799 - correlationSamples, 65533 - pLag) : -1;
      const ov = Math.min(totalSamples - 1, 64799 - correlationSamples - pLag, 65533 - pLag);
      return Math.max(0, Math.max(nonOv, ov));
    };
    return {valid: maxDelayBins >= 1 && maxEffectiveSpan >= Math.max(2, minDelaySpan),
      tooLargeCorrelation: correlationSamples >= 64800,
      rate, localRef: refRate, dopplerBins, correlationSamples, maxEffectiveDelayBins,
      maxDelayBins, minDelaySpan, scaleBin, maxNegForPos};
  }
  function searchWindowLimits(config, speedMps, cpi = config.process?.data?.cpi) {
    const captureRate = effectiveCaptureRate(config),
      refRate = Number(config.process?.delay_reference_sample_rate_hz ?? captureRate),
      frequency = Number(config.capture?.fc),
      cpiSeconds = Number(cpi);
    if (!(captureRate > 0) || !(refRate > 0) || !(frequency > 0) || !(speedMps > 0) || !(cpiSeconds > 0)) return null;
    const kmPerBin = c / refRate / 1000;
    const dopplerMax = Math.ceil((2 * speedMps * frequency / c) / 10) * 10;
    const multiEnabled = config.process?.multi_illuminator?.enabled === true;
    const rateLimits = [
      rateWindowLimit(config, captureRate, !multiEnabled, dopplerMax, cpiSeconds),
      ...enabledLaneRates(config).map(rate => rateWindowLimit(config, rate, true, dopplerMax, cpiSeconds))
    ];
    const invalid = rateLimits.find(entry => !entry.valid);
    if (invalid) {
      return {valid: false, tooLargeCorrelation: rateLimits.some(entry => entry.tooLargeCorrelation),
        captureRate, sampleRate: refRate, frequency, cpiSeconds, kmPerBin, dopplerMax,
        dopplerBins: invalid.dopplerBins, correlationSamples: invalid.correlationSamples,
        maxEffectiveDelayBins: invalid.maxEffectiveDelayBins, maxDelayBins: 0, maxRangeKm: 0,
        minDelaySpan: invalid.minDelaySpan};
    }
    const bottleneck = rateLimits.reduce((best, entry) =>
      entry.maxDelayBins < best.maxDelayBins ? entry : best, rateLimits[0]);
    const maxDelayBins = bottleneck.maxDelayBins;
    const minDelaySpan = Math.max(...rateLimits.map(entry => entry.minDelaySpan));
    let maxRangeKm = 0;
    if (maxDelayBins >= 1) {
      const exactKm = maxDelayBins * kmPerBin / 2;
      if (exactKm >= 1) {
        maxRangeKm = Math.floor(exactKm);
        while (maxRangeKm > 1 && Math.ceil(2 * maxRangeKm / kmPerBin) > maxDelayBins) maxRangeKm -= 1;
      } else if (exactKm >= 0.1) {
        maxRangeKm = Math.floor(exactKm * 10) / 10;
        while (maxRangeKm > 0.1 && Math.ceil(2 * maxRangeKm / kmPerBin) > maxDelayBins)
          maxRangeKm = Math.round((maxRangeKm - 0.1) * 10) / 10;
      } else {
        maxRangeKm = Math.floor(exactKm * 1000) / 1000;
        while (maxRangeKm > 0.001 && Math.ceil(2 * maxRangeKm / kmPerBin) > maxDelayBins)
          maxRangeKm = Math.round((maxRangeKm - 0.001) * 1000) / 1000;
      }
      if (Math.ceil(2 * maxRangeKm / kmPerBin) > maxDelayBins) maxRangeKm = 0;
    }
    return {valid: maxDelayBins >= 1 && maxRangeKm > 0,
      tooLargeCorrelation: rateLimits.some(entry => entry.tooLargeCorrelation),
      captureRate, sampleRate: refRate, frequency, cpiSeconds, kmPerBin, dopplerMax,
      dopplerBins: bottleneck.dopplerBins, correlationSamples: bottleneck.correlationSamples,
      maxEffectiveDelayBins: bottleneck.maxEffectiveDelayBins, maxDelayBins,
      maxRangeKm, minDelaySpan, rateLimits};
  }
  function searchWindowHint(config, cpiValue, rangeValue, speedValue) {
    const cpiSeconds = Number(cpiValue), rangeKm = Number(rangeValue), speedMps = Number(speedValue);
    const limits = searchWindowLimits(config, speedMps, cpiSeconds);
    if (!limits) return {warning: false, limits: null,
      text: 'Enter CPI, maximum one-way range (km), and maximum speed (m/s) to set a ~2× bistatic excess-path window and Doppler limits.'};
    const fcMhz = (limits.frequency / 1e6).toFixed(1);
    const fsMsps = (limits.captureRate / 1e6).toFixed(2);
    if (!limits.valid) return {warning: true, limits,
      text: limits.tooLargeCorrelation ?
        `At ${fcMhz} MHz and ${fsMsps} MS/s, ±${limits.dopplerMax} Hz exceeds the correlation FFT size limit. Raise max speed, lower sample rate, or shorten CPI.` :
        `At ${fcMhz} MHz and ${fsMsps} MS/s, ±${limits.dopplerMax} Hz leaves too few delay samples. Lower max speed, raise sample rate, or adjust CPI.`};
    const result = searchWindow(config, rangeKm, speedMps);
    if (result && result.delayMax > limits.maxDelayBins) return {warning: true, limits,
      text: `${rangeKm} km one-way (~${(result.delayMax * result.kmPerBin).toFixed(1)} km excess path, ${result.delayMax} samples) exceeds the ${limits.maxRangeKm} km (${limits.maxDelayBins}-sample) limit at ${fcMhz} MHz, ${fsMsps} MS/s, ±${limits.dopplerMax} Hz. Enter ${limits.maxRangeKm} km or less, lower max speed, or raise sample rate.`};
    const current = result ? `${rangeKm} km one-way (~${(result.delayMax * result.kmPerBin).toFixed(1)} km excess path, ${result.delayMax} samples), ±${result.dopplerMax} Hz · ` : '';
    return {warning: false, limits,
      text: `${current}Max ${limits.maxRangeKm} km (${limits.maxDelayBins} samples) at ${fcMhz} MHz, ${fsMsps} MS/s, ${cpiSeconds} s CPI.`};
  }
  let wizardOpen = false;
  let wizardStep = 0;
  const wizardVisited = new Set();
  let wizardBusy = false;
  let wizardError = '';
  let wizardNotice = '';
  let wizardAutomatic = null;
  let wizardSnapshot = null;
  let wizardStartedUnconfigured = false;
  let wizardReceiverDraft = null;
  let wizardTuningDraft = null;
  let wizardSiteDraft = null;
  let wizardSearchDraft = null;
  let setupQueryHandled = false;

  function cleanValueInInterval(low, high, matches) {
    if (!(high > low) || !(high > 0)) return null;
    const mid = (low + high) / 2;
    for (const step of [100, 50, 10, 5, 1, 0.5, 0.1, 0.01, 0.001]) {
      const start = Math.ceil((low - 1e-12) / step);
      const end = Math.floor((high + 1e-12) / step);
      if (end - start > 500) continue;
      let best = null;
      for (let k = start; k <= end; k++) {
        const candidate = Number((k * step).toFixed(6));
        if (candidate > 0 && matches(candidate) &&
            (best === null || Math.abs(candidate - mid) < Math.abs(best - mid)))
          best = candidate;
      }
      if (best !== null) return best;
    }
    return Number(mid.toFixed(3));
  }

  function hydratedSearchValues(config) {
    const amb = config.process?.ambiguity;
    const sampleRate = Number(config.process?.delay_reference_sample_rate_hz ?? effectiveCaptureRate(config));
    const frequency = Number(config.capture?.fc);
    const cpi = config.process?.data?.cpi;
    if (!amb || !(sampleRate > 0) || !(frequency > 0) || ambiguityNeedsAdaptation(config)) return null;
    const delayMax = Number(amb.delayMax);
    const dopplerMag = Math.max(Math.abs(Number(amb.dopplerMin) || 0), Math.abs(Number(amb.dopplerMax) || 0));
    if (!(delayMax > 0) || !(dopplerMag > 0)) return null;
    const kmPerBin = c / sampleRate / 1000;
    const rangeKm = cleanValueInInterval(Math.max(0, (delayMax - 1) * kmPerBin / 2), delayMax * kmPerBin / 2,
      candidate => Math.ceil(2 * candidate / kmPerBin) === delayMax);
    let speedMps = dopplerMag % 10 === 0 ?
      cleanValueInInterval(Math.max(0, dopplerMag - 10) * c / (2 * frequency), dopplerMag * c / (2 * frequency),
        candidate => Math.ceil((2 * candidate * frequency / c) / 10) * 10 === dopplerMag) : null;
    if (speedMps === null)
      speedMps = Math.max(10, Math.min(3000, Math.round(dopplerMag * c / (2 * frequency))));
    if (!(rangeKm > 0) || !(speedMps > 0)) return null;
    const limits = searchWindowLimits(config, speedMps, Number(cpi));
    if (limits?.valid && delayMax > limits.maxDelayBins) return null;
    return {cpi, rangeKm, speedMps};
  }

  function rateAmbiguityNeedsAdaptation(config, rate, scaleNeighborhoods, includeDetection = true) {
    const cpi = Number(config.process?.data?.cpi);
    if (!(rate > 0) || !(cpi > 0)) return false;
    let effective = config.process;
    if (config.process?.delay_reference_sample_rate_hz !== undefined) {
      try {
        effective = configProfiles.effectiveDelayConfig(config, rate, {scaleNeighborhoods}).process;
      } catch (_) { return true; }
      if ((effective.detection?.nGuard ?? 0) > 32 || (effective.detection?.nTrain ?? 0) > 127) return true;
    }
    const cpiSamples = Math.round(cpi * rate);
    if (cpiSamples < 2000 || cpiSamples > 2147483647) return true;
    const dMin = Number(effective.ambiguity?.delayMin), dMax = Number(effective.ambiguity?.delayMax);
    const fMin = Number(effective.ambiguity?.dopplerMin), fMax = Number(effective.ambiguity?.dopplerMax);
    if (!finite(dMin) || !finite(dMax) || !finite(fMin) || !finite(fMax) || dMin >= dMax || fMin >= fMax) return true;
    const span = fMax - fMin;
    const positiveSteps = Number.isSafeInteger(span) && Number.isSafeInteger(cpiSamples) && Number.isSafeInteger(rate) ?
      Number((BigInt(span) * BigInt(cpiSamples)) / (2n * BigInt(rate))) :
      Math.max(0, Math.floor((span * cpiSamples) / (2 * rate)));
    const dopplerBins = 1 + 2 * positiveSteps;
    if (dopplerBins > cpiSamples || dopplerBins > 65535) return true;
    const correlationSamples = Math.floor(cpiSamples / dopplerBins);
    const totalSamples = correlationSamples * dopplerBins;
    const negLag = dMin < 0 ? -dMin : 0, posLag = dMax > 0 ? dMax : 0;
    if (negLag >= totalSamples || posLag >= totalSamples) return true;
    const delayBins = dMax - dMin + 1;
    if (delayBins < 2 || delayBins > 65534) return true;
    const ov = dMin <= -correlationSamples || dMax >= correlationSamples;
    const required = correlationSamples + (ov ? negLag + posLag : Math.max(negLag, posLag));
    let fft = Infinity;
    for (let a = 1; a <= 65535; a *= 2)
      for (let b = a; b <= 65535; b *= 3)
        for (let n = b; n <= 65535; n *= 5)
          if (n > required) fft = Math.min(fft, n);
    if (!Number.isFinite(fft) || delayBins >= fft) return true;
    const nGuard = Number(effective.detection?.nGuard ?? 0);
    if (Number.isInteger(nGuard) && 2 * nGuard + 2 >= delayBins) return true;
    if (includeDetection) {
      const minDelay = Number(effective.detection?.minDelay);
      if (finite(minDelay) && (minDelay < dMin || minDelay > dMax)) return true;
      const minDoppler = Number(effective.detection?.minDoppler);
      if (finite(minDoppler) && minDoppler > Math.max(Math.abs(fMin), Math.abs(fMax))) return true;
    }
    return false;
  }

  function ambiguityNeedsAdaptation(config, includeDetection = true) {
    const fs = effectiveCaptureRate(config), cpi = Number(config.process?.data?.cpi);
    const amb = config.process?.ambiguity;
    if (!(fs > 0) || !(cpi > 0) || !amb) return false;
    const multi = config.process?.multi_illuminator?.enabled === true;
    if (rateAmbiguityNeedsAdaptation(config, fs, !multi, includeDetection)) return true;
    return enabledLaneRates(config).some(rate => rateAmbiguityNeedsAdaptation(config, rate, true, includeDetection));
  }

  function adaptProvisionalAmbiguity(config, api) {
    const fs = effectiveCaptureRate(config);
    if (!(fs > 0) || !config.process?.ambiguity) return;
    const repairAuxBounds = (dMin, dMax, maxDoppler) => {
      if (config.process.detection) {
        const md = Number(config.process.detection.minDelay ?? 0);
        if (md < dMin || md > dMax)
          api.set(['process', 'detection', 'minDelay'], Math.max(dMin, Math.min(dMax, md)));
        const mf = Number(config.process.detection.minDoppler ?? 0);
        if (mf > maxDoppler) api.set(['process', 'detection', 'minDoppler'], maxDoppler);
      }
      if (config.process.clutter && config.process.clutter.followAmbiguity === false) {
        const cMin = Number(config.process.clutter.delayMin ?? 0);
        const cMax = Number(config.process.clutter.delayMax ?? 0);
        if (cMin < dMin || cMax > dMax + 1 || cMin >= cMax) {
          api.set(['process', 'clutter', 'delayMin'], dMin);
          api.set(['process', 'clutter', 'delayMax'], dMax + 1);
        }
      }
    };
    if (!ambiguityNeedsAdaptation(config, false)) {
      const curMin = Number(config.process.ambiguity.delayMin), curMax = Number(config.process.ambiguity.delayMax);
      const maxDop = Math.max(Math.abs(Number(config.process.ambiguity.dopplerMin) || 0),
        Math.abs(Number(config.process.ambiguity.dopplerMax) || 0));
      repairAuxBounds(curMin, curMax, maxDop);
      return;
    }
    const multi = config.process?.multi_illuminator?.enabled === true;
    const rateEntries = [{rate: fs, scaleNeighborhoods: !multi},
      ...enabledLaneRates(config).map(rate => ({rate, scaleNeighborhoods: true}))];
    if (config.process.delay_reference_sample_rate_hz !== undefined) {
      const refBroken = rateEntries.some(entry => {
        try {
          const eff = configProfiles.effectiveDelayConfig(config, entry.rate,
            {scaleNeighborhoods: entry.scaleNeighborhoods}).process;
          return (eff.detection?.nGuard ?? 0) > 32 || (eff.detection?.nTrain ?? 0) > 127;
        } catch (_) { return true; }
      });
      if (refBroken) api.set(['process', 'delay_reference_sample_rate_hz'], fs);
    }
    const minRate = Math.min(...rateEntries.map(entry => entry.rate));
    let cpi = Number(config.process.data?.cpi) || 0.5;
    if (Math.round(cpi * minRate) < 2000) {
      cpi = Math.ceil((2000 / minRate) * 100) / 100;
      api.set(['process', 'data', 'cpi'], cpi);
    }
    const nGuard = Number.isInteger(config.process.detection?.nGuard) ? config.process.detection.nGuard : 4;
    const minCorr = Math.max(16, 2 * nGuard + 8);
    let minDopplerHz = 10, maxDopplerHz = Infinity;
    for (const entry of rateEntries) {
      const cpiSamples = Math.round(cpi * entry.rate);
      const minDopplerBins = Math.max(1, Math.ceil(cpiSamples / 60000));
      const maxDopplerBins = Math.max(3, Math.min(65535, Math.floor(cpiSamples / minCorr)));
      minDopplerHz = Math.max(minDopplerHz,
        Math.ceil(((Math.max(1, Math.ceil((minDopplerBins - 1) / 2))) / cpi) / 10) * 10);
      maxDopplerHz = Math.min(maxDopplerHz,
        Math.floor((((maxDopplerBins - 1) / 2) / cpi) / 10) * 10);
    }
    maxDopplerHz = Math.max(minDopplerHz, maxDopplerHz);
    const currentDoppler = Math.max(Math.abs(Number(config.process.ambiguity.dopplerMin) || 0),
      Math.abs(Number(config.process.ambiguity.dopplerMax) || 0)) || 300;
    const nextDoppler = Math.min(maxDopplerHz, Math.max(minDopplerHz, currentDoppler));
    let refRate = config.process.delay_reference_sample_rate_hz !== undefined ?
      Number(config.process.delay_reference_sample_rate_hz) : null;
    const minMaxRaw = () => rateEntries.reduce((limit, entry) => {
      const cpiSamples = Math.round(cpi * entry.rate);
      const positiveSteps = Number.isSafeInteger(nextDoppler) && Number.isSafeInteger(cpiSamples) && Number.isSafeInteger(entry.rate) ?
        Number((BigInt(nextDoppler) * BigInt(cpiSamples)) / BigInt(entry.rate)) :
        Math.max(0, Math.floor((nextDoppler * cpiSamples) / entry.rate));
      const dopplerBins = 1 + 2 * positiveSteps;
      const correlationSamples = Math.floor(cpiSamples / dopplerBins);
      const totalSamples = correlationSamples * dopplerBins;
      const localRef = refRate ?? entry.rate;
      const curMinRaw = Number(config.process.ambiguity.delayMin ?? 0);
      const effNeg = Number.isFinite(curMinRaw) && curMinRaw < 0 ?
        Math.max(0, -(localRef === entry.rate ? curMinRaw : configProfiles.scaleDelayBin(curMinRaw, entry.rate, localRef, false))) : 0;
      const nonOverlapMax = effNeg < correlationSamples && effNeg <= 64799 - correlationSamples ?
        Math.min(correlationSamples - 1, 64799 - correlationSamples, 65533 - effNeg) : -1;
      const overlapMax = Math.min(totalSamples - 1, 64799 - correlationSamples - effNeg, 65533 - effNeg);
      const maxDelay = Math.max(1, Math.max(nonOverlapMax, overlapMax));
      const effGuard = entry.scaleNeighborhoods && localRef !== entry.rate ?
        Math.ceil(nGuard * entry.rate / localRef) : nGuard;
      const minSpanRaw = localRef === entry.rate ? (2 * effGuard + 4) :
        Math.max(2 * nGuard + 4, Math.ceil((2 * effGuard + 4) * localRef / entry.rate));
      const rawBound = localRef === entry.rate ? maxDelay : Math.max(1, Math.floor(maxDelay * localRef / entry.rate));
      return {maxRaw: Math.min(limit.maxRaw, rawBound), minSpan: Math.max(limit.minSpan, minSpanRaw),
        brokenRef: limit.brokenRef || (localRef !== entry.rate && localRef < entry.rate &&
          configProfiles.scaleDelayBin(Math.max(2 * nGuard + 4, rawBound), entry.rate, localRef, true) > maxDelay)};
    }, {maxRaw: Infinity, minSpan: 2 * nGuard + 4, brokenRef: false});
    let bounds = minMaxRaw();
    if (refRate !== null && bounds.brokenRef) {
      api.set(['process', 'delay_reference_sample_rate_hz'], fs);
      refRate = fs;
      bounds = minMaxRaw();
    }
    const maxRawDelay = Math.max(1, bounds.maxRaw);
    const curMin = Number(config.process.ambiguity.delayMin ?? 0);
    const curMax = Number(config.process.ambiguity.delayMax ?? 100);
    const nextDelayMax = Math.max(1, Math.min(maxRawDelay, finite(curMax) && curMax > 0 ? curMax : Math.min(maxRawDelay, 100)));
    const maxNegRaw = rateEntries.reduce((best, entry) => {
      const cpiSamples = Math.round(cpi * entry.rate);
      const positiveSteps = Number.isSafeInteger(nextDoppler) && Number.isSafeInteger(cpiSamples) && Number.isSafeInteger(entry.rate) ?
        Number((BigInt(nextDoppler) * BigInt(cpiSamples)) / BigInt(entry.rate)) :
        Math.max(0, Math.floor((nextDoppler * cpiSamples) / entry.rate));
      const dopplerBins = 1 + 2 * positiveSteps;
      const correlationSamples = Math.floor(cpiSamples / dopplerBins);
      const totalSamples = correlationSamples * dopplerBins;
      const localRef = refRate ?? entry.rate;
      const effPos = localRef === entry.rate ? nextDelayMax : configProfiles.scaleDelayBin(nextDelayMax, entry.rate, localRef, true);
      const nonOvNeg = effPos < correlationSamples && effPos <= 64799 - correlationSamples ?
        Math.min(correlationSamples - 1, 64799 - correlationSamples, 65533 - effPos) : -1;
      const ovNeg = Math.min(totalSamples - 1, 64799 - correlationSamples - effPos, 65533 - effPos);
      const effMaxNeg = Math.max(0, Math.max(nonOvNeg, ovNeg));
      let rawNeg = localRef === entry.rate ? effMaxNeg : Math.max(0, Math.floor(effMaxNeg * localRef / entry.rate));
      while (rawNeg > 0 && -configProfiles.scaleDelayBin(-rawNeg, entry.rate, localRef, false) > effMaxNeg) rawNeg -= 1;
      while (-configProfiles.scaleDelayBin(-(rawNeg + 1), entry.rate, localRef, false) <= effMaxNeg) rawNeg += 1;
      return Math.min(best, rawNeg);
    }, 65533);
    const nextDelayMin = Math.max(-maxNegRaw, Math.min(0, finite(curMin) ? curMin : 0));
    api.set(['process', 'ambiguity', 'delayMin'], nextDelayMin);
    api.set(['process', 'ambiguity', 'delayMax'], nextDelayMax);
    api.set(['process', 'ambiguity', 'dopplerMin'], -nextDoppler);
    api.set(['process', 'ambiguity', 'dopplerMax'], nextDoppler);
    repairAuxBounds(nextDelayMin, nextDelayMax, nextDoppler);
  }

  function receiverTransitionConflicts(config) {
    const conflicts = [];
    const device = config.capture?.device || {};
    const multi = config.process?.multi_illuminator;
    if (multi?.enabled === true) {
      const badLane = (multi.illuminators || []).some(lane => lane?.enabled === true &&
        configProfiles.channelizerPreview(config, lane).errors.length > 0);
      if (badLane) conflicts.push('multi-illuminator channels exceed this receiver sample rate or passband');
    }
    const count = channels(config);
    if (device.type === 'Kraken') {
      const p = config.process || {};
      const syn = p.reference_synthesis;
      const dedicatedOverlap = syn?.mode === 'dedicated' &&
        Array.isArray(device.surveillance_channels) &&
        device.surveillance_channels.includes(device.reference_channel ?? 0);
      if (!syn || !syn.mode || !p.surveillance_fusion || dedicatedOverlap)
        conflicts.push('KrakenSDR array reference and fusion settings need initialization');
    }
    if (count > 0 && count < 3) {
      const p = config.process || {};
      const refChannels = p.reference_synthesis?.channels;
      const badRefChannels = Array.isArray(refChannels) &&
        (refChannels.length > 1 || refChannels.some(ch => ch >= count));
      if (p.bearing?.enable === true ||
          ['coherent_beam_bank', 'noise_whitened_beam_bank'].includes(p.surveillance_fusion?.mode) ||
          p.reference_synthesis?.mode === 'array_eigenbeam' ||
          badRefChannels ||
          p.surveillance_fusion?.manifold_file !== undefined ||
          p.bearing?.manifold_file !== undefined ||
          p.bearing?.reference_anchor === 'fixed_site_projected' ||
          p.bearing?.manifold_recorder?.enabled === true ||
          p.bearing?.manifold_recorder?.enabled === 'on' ||
          p.reference_synthesis?.target_protection_enabled === true ||
          p.tracker?.beam_tolerance !== undefined)
        conflicts.push('multi-antenna array processing requires at least 3 channels');
    }
    const fc = Number(config.capture?.fc);
    if (device.type === 'RspDuo' && finite(fc) && fc > 2_000_000_000)
      conflicts.push('center frequency exceeds the RSPduo 2,000 MHz upper limit');
    if (device.type === 'HackRF' && finite(fc) && fc > 0 && fc < 1_000_000)
      conflicts.push('center frequency is below the HackRF 1 MHz lower limit');
    if (device.type === 'RspDuo' && finite(fc) && fc > 0 && fc <= 2_000_000_000 &&
        Number(device.lnaState) > rspDuoMaxLna(fc))
      conflicts.push('LNA state exceeds the allowed maximum for this frequency band');
    if (device.type && device.type !== 'Unconfigured' && ambiguityNeedsAdaptation(config))
      conflicts.push('delay and Doppler limits exceed this receiver sample rate or frequency');
    return conflicts;
  }

  const recommendedAutomatic = () => ({
    detection: true,
    tracker: true,
    adsb: true,
    clips: true
  });
  const automaticFromConfig = (cfg = {}) => ({
    detection: cfg.process?.detection?.enable === undefined ? true : Boolean(cfg.process.detection.enable),
    tracker: cfg.process?.tracker?.enable === undefined ? true : Boolean(cfg.process.tracker.enable),
    adsb: cfg.truth?.adsb?.enabled === undefined ? true : Boolean(cfg.truth.adsb.enabled),
    clips: cfg.capture?.aircraft_clips?.enabled === undefined ? true : Boolean(cfg.capture.aircraft_clips.enabled)
  });

  function receiverHardwareReady(device = {}, ports) {
    if (device.type === 'NetworkIQ') return !configProfiles.networkIqEndpoint(device.endpoint, ports).error;
    if (device.type === 'HackRF')
      return Array.isArray(device.serial) && device.serial.length >= 2 &&
        device.serial.slice(0, 2).every(value => /^[0-9a-f]{1,32}$/i.test(String(value || '')));
    if (device.type === 'Kraken')
      return Boolean(device.heimdall?.host) && Number(device.heimdall?.port) > 0 &&
        Number(device.heimdall?.control_port) > 0;
    if (device.type === 'Usrp') return Boolean(device.address && device.subdev);
    return device.type === 'RspDuo' || Boolean(device.type && device.type !== 'Unconfigured');
  }

  function wizardChecks(config, profiles = []) {
    const recorded = config.capture?.replay?.state === true;
    const clips = config.capture?.aircraft_clips;
    const selected = profiles.find(profile => profile.type === config.capture?.device?.type);
    const receiverConfigured = Boolean(config.capture?.device?.type &&
      config.capture.device.type !== 'Unconfigured' && receiverHardwareReady(config.capture.device, config.network?.ports));
    return [
      {title: recorded ? 'Recorded input' : 'Receiver',
        complete: recorded ? topology.processingCapabilities(config).validTopology :
          receiverConfigured && Boolean(selected) && selected.liveAvailable !== false,
        detail: !recorded && selected?.liveAvailable === false ? 'Receiver software is not ready' : null},
      {title: 'Tuning', complete: Number(config.capture?.fc) > 0 && Number(config.capture?.fs) > 0},
      {title: 'Sites', complete: configuredSite(config.location?.rx) && configuredTransmitters(config)},
      {title: 'Radar', complete: Number(config.process?.data?.cpi) > 0 &&
        typeof config.process?.detection?.enable === 'boolean' &&
        typeof config.process?.tracker?.enable === 'boolean'},
      {title: 'Data', complete: wizardVisited.has(4) ||
        (typeof config.truth?.adsb?.enabled === 'boolean' && (!clips || typeof clips.enabled === 'boolean'))},
      {title: 'Review', complete: false}
    ];
  }

  const valueAttr = value => escape(value === null || value === undefined ? '' : value);
  const checked = value => value === true ? ' checked' : '';

  function wizardPanel(config, index, profiles, restartAvailable = true) {
    const estimate = recordingEstimate(config);
    if (index === 0) {
      const selected = profiles.find(profile => profile.type === config.capture?.device?.type);
      const hardwareReady = receiverHardwareReady(config.capture?.device, config.network?.ports);
      const readiness = !selected ?
        '<p class="setup-wizard-readiness"><strong>Select a receiver above to begin.</strong></p>' :
        selected.liveAvailable === false ?
        '<p class="setup-wizard-readiness warning"><strong>Receiver software required.</strong> Install or build the selected receiver adapter before VectorWarp can start live capture.</p><button type="button" class="button-secondary" data-wizard-receiver-software>Open receiver software setup</button>' :
        selected.type === 'NetworkIQ' ? '' :
        hardwareReady ?
          '<p class="setup-wizard-readiness good"><strong>Receiver configured.</strong></p>' :
          '<p class="setup-wizard-readiness warning"><strong>Hardware identity required.</strong> Complete the receiver fields below before continuing.</p>';
      const device = config.capture?.device || {};
      const cleanSerial = value => /^(?:REFERENCE|SURVEILLANCE)_DEVICE_SERIAL_NUMBER$/i.test(String(value || '').trim()) ? '' : value;
      const receiverValue = (key, fallback) => wizardReceiverDraft?.[key] !== undefined ?
        wizardReceiverDraft[key] : fallback;
      const hardwareFields = device.type === 'NetworkIQ' ?
        `<label class="setup-wizard-field">Network IQ endpoint
          <input data-receiver-field="endpoint" aria-describedby="wizard-iq-help" spellcheck="false"
            autocapitalize="none" autocomplete="off" value="${valueAttr(receiverValue('endpoint',device.endpoint))}">
        </label>` :
        device.type === 'HackRF' ?
        `<div class="setup-wizard-fields"><label class="setup-wizard-field">Reference HackRF serial<input data-receiver-field="serial.0" placeholder="Hex serial or unique suffix" value="${valueAttr(receiverValue('serial.0', Array.isArray(device.serial) ? cleanSerial(device.serial[0]) : ''))}"></label><label class="setup-wizard-field">Surveillance HackRF serial<input data-receiver-field="serial.1" placeholder="Hex serial or unique suffix" value="${valueAttr(receiverValue('serial.1', Array.isArray(device.serial) ? cleanSerial(device.serial[1]) : ''))}"></label></div>` :
        !hardwareReady && device.type === 'Usrp' ?
          `<div class="setup-wizard-fields"><label class="setup-wizard-field">USRP device arguments<input data-receiver-field="address" placeholder="type=b200" value="${valueAttr(receiverValue('address', device.address || 'type=b200'))}"></label><label class="setup-wizard-field">USRP subdevice<input data-receiver-field="subdev" placeholder="A:A A:B" value="${valueAttr(receiverValue('subdev', device.subdev || 'A:A A:B'))}"></label></div>` :
        !hardwareReady && device.type === 'Kraken' ?
          `<div class="setup-wizard-fields"><label class="setup-wizard-field">Heimdall host<input data-receiver-field="heimdall.host" placeholder="127.0.0.1" value="${valueAttr(receiverValue('heimdall.host', device.heimdall?.host || '127.0.0.1'))}"></label><label class="setup-wizard-field">IQ stream port<input data-receiver-field="heimdall.port" type="number" min="1" max="65535" value="${valueAttr(receiverValue('heimdall.port', device.heimdall?.port || 8091))}"></label><label class="setup-wizard-field">Control port<input data-receiver-field="heimdall.control_port" type="number" min="2" max="65535" value="${valueAttr(receiverValue('heimdall.control_port', device.heimdall?.control_port || 8092))}"></label></div>` : '';
      const conflicts = receiverTransitionConflicts(config);
      const conflictSummary = conflicts.length ?
        conflicts.join('; ').replace(/^[a-z]/, ch => ch.toUpperCase()) : '';
      const conflictPrompt = conflicts.length ?
        `<div class="setup-wizard-readiness warning"><strong>Previous receiver settings need adjustment.</strong> ${escape(conflictSummary)}.<div style="margin-top:8px"><button type="button" class="button-secondary" data-wizard-adapt-receiver>Adapt incompatible settings for ${escape(selected?.label || device.type || 'this receiver')}</button></div></div>` : '';
      const placeholderOption = !selected ? '<option value="" selected disabled>Choose a receiver…</option>' : '';
      const receiverField = `<label class="setup-wizard-field">Receiver<select data-wizard-receiver title="Detected receivers are selected automatically only when one is found and no receiver is configured.">${placeholderOption}${profiles.map(profile => `<option value="${escape(profile.type)}"${profile.type === config.capture?.device?.type ? ' selected' : ''}>${escape(profile.label || profile.type)}</option>`).join('')}</select></label>`;
      const fields = device.type === 'NetworkIQ' ?
        `<div class="setup-wizard-fields">${receiverField}${hardwareFields}</div>${readiness}${conflictPrompt}
        <p id="wizard-iq-help" class="setup-wizard-hint" role="status"></p>
        <p>Match the sender’s output rate and center frequency. For remote input, tunnel the loopback port.</p>
        <p>Network IQ carries no gain settings. Unequal gains can change automatic antenna selection. Use manual channel roles for comparisons.</p>` :
        receiverField + readiness + conflictPrompt + hardwareFields;
      return `<h2>Choose the receiver</h2>${fields}`;
    }
    if (index === 1) {
      const rates = profiles.find(profile => profile.type === config.capture?.device?.type)?.sampleRates || {};
      const values = rates.values || rates.suggestions || [];
      const fcDisplay = wizardTuningDraft ? wizardTuningDraft.fc : Number(config.capture?.fc || 0) / 1e6;
      const fsDisplay = wizardTuningDraft ? wizardTuningDraft.fs : Number(config.capture?.fs || 0) / 1e6;
      const fsMatched = wizardTuningDraft ?
        values.some(rate => String(rate / 1e6) === String(fsDisplay)) :
        values.includes(config.capture?.fs);
      const rateControl = rates.values ? `<select data-wizard-fs>${fsMatched ? '' : `<option selected value="${valueAttr(fsDisplay)}">${valueAttr(fsDisplay)} MS/s (saved; unsupported)</option>`}${values.map(rate =>
        `<option value="${rate / 1e6}"${(wizardTuningDraft ? String(rate / 1e6) === String(fsDisplay) : rate === config.capture?.fs) ? ' selected' : ''}>${rate / 1e6} MS/s</option>`).join('')}</select>` :
        `<input data-wizard-fs type="number" min="${(rates.min || 1) / 1e6}"${rates.max ? ` max="${rates.max / 1e6}"` : ''} step="0.000001" list="wizard-rates" value="${valueAttr(fsDisplay)}"><datalist id="wizard-rates">${values.map(rate => `<option value="${rate / 1e6}"></option>`).join('')}</datalist>`;
      return `<h2>Set frequency and sample rate</h2><div class="setup-wizard-fields"><label class="setup-wizard-field">Center frequency (MHz)<input data-wizard-fc type="number" min="0.000001" step="0.000001" value="${valueAttr(fcDisplay)}"></label><label class="setup-wizard-field">Sample rate per input (MS/s)${rateControl}</label></div><p>Rates must match hardware readback; suggestions do not guarantee host throughput. Direct input uses the full band. Configure optional RF channel extraction in Settings before starting.</p>`;
    }
    if (index === 2) {
      const site = (role, title) => {
        const item = config.location?.[role] || {};
        const val = key => wizardSiteDraft?.[`${role}.${key}`] !== undefined ?
          wizardSiteDraft[`${role}.${key}`] : item[key];
        return `<fieldset class="setup-wizard-site"><legend>${title}</legend><label>Name<input data-site="${role}.name" value="${valueAttr(val('name'))}"></label><label>Latitude<input data-site="${role}.latitude" type="number" min="-90" max="90" step="any" value="${valueAttr(val('latitude'))}"></label><label>Longitude<input data-site="${role}.longitude" type="number" min="-180" max="180" step="any" value="${valueAttr(val('longitude'))}"></label><label>Altitude (m)<input data-site="${role}.altitude" type="number" step="any" value="${valueAttr(val('altitude'))}"></label></fieldset>`;
      };
      const perLaneTx = config.process?.multi_illuminator?.enabled === true &&
        !configuredSite(config.location?.tx) && configuredTransmitters(config);
      const txPanel = perLaneTx ?
        `<fieldset class="setup-wizard-site"><legend>Illuminator sites</legend><p class="setup-wizard-hint">Configured per RF channel (${(config.process.multi_illuminator.illuminators || []).filter(lane => lane?.enabled === true).length} active channels). Edit individual transmitters in Settings → Receiver → Multi-illuminator.</p></fieldset>` :
        site('tx', 'Illuminator site');
      return `<h2>Locate the receiver and illuminator</h2><div class="setup-wizard-sites">${site('rx', 'Receiver site')}${txPanel}</div>`;
    }
    if (index === 3) {
      const hydrated = !wizardStartedUnconfigured && wizardSearchDraft === null ?
        hydratedSearchValues(config) : null;
      const cpiValue = wizardSearchDraft ? wizardSearchDraft.cpi :
        (hydrated ? hydrated.cpi : config.process?.data?.cpi);
      const speedValue = wizardSearchDraft ? wizardSearchDraft.speedMps :
        (hydrated ? hydrated.speedMps : 300);
      const limits = searchWindowLimits(config, Number(speedValue), Number(cpiValue));
      const rangeValue = wizardSearchDraft ? wizardSearchDraft.rangeKm :
        (hydrated ? hydrated.rangeKm : (limits?.valid ? Math.min(50, limits.maxRangeKm) : 50));
      const maxRangeAttr = limits?.valid ? limits.maxRangeKm : 1000;
      const minRangeAttr = !limits || !limits.valid || limits.maxRangeKm >= 0.1 ? 0.1 : 1;
      const hint = searchWindowHint(config, cpiValue, rangeValue, speedValue);
      return `<h2 title="One-way range sets a ~2× bistatic excess-path delay window.">Choose the radar search</h2><p class="setup-wizard-hint">Maximum one-way range sets a ~2× bistatic excess-path delay window.</p><div class="setup-wizard-fields"><label class="setup-wizard-field">CPI (seconds)<input data-wizard-cpi type="number" min="0.01" step="0.01" value="${valueAttr(cpiValue)}"></label><label class="setup-wizard-field">Maximum one-way range (km)<input data-wizard-range type="number" min="${minRangeAttr}" max="${maxRangeAttr}" step="any" value="${valueAttr(rangeValue)}"></label><label class="setup-wizard-field">Maximum speed (m/s)<input data-wizard-speed type="number" min="10" max="3000" step="any" value="${valueAttr(speedValue)}"></label></div><p class="setup-wizard-hint${hint.warning ? ' warning' : ''}" data-wizard-search-hint>${escape(hint.text)}</p>`;
    }
    if (index === 4) return `<h2>Review storage</h2><div class="setup-wizard-summary"><strong>Storage estimate</strong><span>${estimate.clipLabel}</span><span>Manual IQ: ${formatBytes(estimate.manualHour)} per hour</span><span>Aircraft clip: about ${formatBytes(estimate.clip)} each</span></div>`;
    const checks = wizardChecks(config, profiles).slice(0, 5);
    const automatic = wizardAutomatic || automaticFromConfig(config);
    const receiverLabel = profiles.find(profile => profile.type === config.capture?.device?.type)?.label || config.capture?.device?.type || 'Unconfigured';
    const option = (key, label) => `<label><input data-wizard-automatic="${key}" type="checkbox"${checked(automatic[key])}><span>${label}</span><strong class="setup-recommended">RECOMMENDED</strong></label>`;
    const reviewLead = restartAvailable
      ? 'Finish applies these settings and starts the radar.'
      : 'Finish saves these settings. Restart VectorWarp manually to apply them.';
    return `<h2>Review setup</h2><p>${reviewLead}</p><div class="setup-wizard-review">${checks.map(item => `<div class="${item.complete ? 'complete' : 'incomplete'}"><span>${item.complete ? '✓' : '!'}</span><strong>${escape(item.title)}</strong><small>${item.complete ? 'Ready' : escape(item.detail || 'Needs attention')}</small></div>`).join('')}</div><details class="setup-wizard-automatic"><summary>Automatic features <span class="setup-recommended">RECOMMENDED</span></summary><div class="setup-wizard-options">${option('detection', 'Detect radar returns')}${option('tracker', 'Build persistent tracks')}${option('adsb', 'Compare ADS-B aircraft')}${config.capture?.aircraft_clips ? option('clips', 'Record eligible aircraft clips') : ''}</div></details><p class="setup-wizard-hint">Receiver: <strong>${escape(receiverLabel)}</strong>${config.capture?.device?.type === 'NetworkIQ' ? ` · ${escape(config.capture.device.endpoint)}` : ''} · ${(Number(config.capture?.fc || 0) / 1e6).toFixed(3)} MHz · ${(Number(config.capture?.fs || 0) / 1e6).toFixed(3)} MS/s</p>`;
  }

  function mountWizard(target, api) {
    if (!wizardOpen) return;
    const config = api.getConfig();
    const profiles = api.receiverProfiles();
    const checks = wizardChecks(config, profiles);
    wizardStep = Math.max(0, Math.min(checks.length - 1, wizardStep));
    const locked = index => index > 0 && checks.slice(0, index).some(item => !item.complete);
    const restartAvailable = api.restartAvailable !== false;
    const finishLabel = restartAvailable ? 'Finish & Start radar' : 'Save & Finish';
    const receiverMissing = wizardStep === 0 && !profiles.some(profile => profile.type === config.capture?.device?.type);
    const dialog = target.ownerDocument.createElement('dialog');
    dialog.className = 'setup-wizard';
    dialog.setAttribute('aria-labelledby', 'setup-wizard-title');
    dialog.innerHTML = `<div class="setup-wizard-shell"><aside><div><strong id="setup-wizard-title">VectorWarp setup</strong><small>Step ${wizardStep + 1} of ${checks.length}</small></div><nav aria-label="Setup steps">${checks.map((item, index) => `<button type="button" data-wizard-step="${index}" class="${index === wizardStep ? 'active' : ''} ${item.complete ? 'complete' : ''}"${index === wizardStep ? ' aria-current="step"' : ''}${locked(index) ? ' disabled' : ''}><span>${item.complete ? '✓' : index + 1}</span>${escape(item.title)}</button>`).join('')}</nav></aside><section class="setup-wizard-content">${wizardPanel(config, wizardStep, profiles, restartAvailable)}<p class="setup-wizard-notice" role="status"${wizardNotice ? '' : ' hidden'}>${escape(wizardNotice)}</p><p class="setup-wizard-error" role="alert"${wizardError ? '' : ' hidden'}>${escape(wizardError)}</p><footer><button type="button" class="button-secondary" data-wizard-close>Cancel</button><span></span>${wizardStep ? '<button type="button" class="button-secondary" data-wizard-back>Back</button>' : ''}<button type="button" class="button-primary" data-wizard-next${receiverMissing ? ' disabled' : ''}>${wizardStep === checks.length - 1 ? finishLabel : 'Save step & Continue'}</button></footer></section></div>`;
    target.appendChild(dialog);
    const close = (revert = false) => {
      const snapshot = wizardSnapshot;
      wizardOpen = false; wizardAutomatic = null; wizardSnapshot = null; wizardStartedUnconfigured = false;
      wizardReceiverDraft = null; wizardTuningDraft = null; wizardSiteDraft = null; wizardSearchDraft = null;
      wizardError = ''; wizardNotice = '';
      if (revert) wizardVisited.clear();
      if (typeof dialog.close === 'function') dialog.close(); dialog.remove();
      if (revert && snapshot && typeof api.restoreDraft === 'function') api.restoreDraft(snapshot);
      target.querySelector('[data-start-setup]')?.focus();
    };
    dialog.querySelector('[data-wizard-close]').addEventListener('click', () => close(true));
    dialog.querySelector('[data-wizard-receiver]')?.addEventListener('change', event => {
      wizardError = '';
      wizardNotice = '';
      wizardReceiverDraft = null; wizardTuningDraft = null; wizardSiteDraft = null; wizardSearchDraft = null;
      api.switchReceiver(event.currentTarget.value);
    });
    dialog.querySelectorAll('[data-receiver-field]').forEach(input => input.addEventListener('input', () => {
      wizardReceiverDraft = {...(wizardReceiverDraft || {}), [input.dataset.receiverField]: input.value};
    }));
    const endpoint = dialog.querySelector('[data-receiver-field="endpoint"]');
    if (endpoint) {
      const help = dialog.querySelector('#wizard-iq-help');
      const updateEndpoint = () => {
        const value = endpoint.value.trim();
        const {format, port, error} = configProfiles.networkIqEndpoint(value, config.network?.ports);
        const savedDevice = wizardSnapshot?.capture?.device;
        const changed = savedDevice?.type !== 'NetworkIQ' || value !== savedDevice.endpoint ||
          receiverTransitionConflicts(config).length > 0;
        endpoint.setAttribute('aria-invalid', String(Boolean(error)));
        help.classList.toggle('warning', Boolean(error));
        help.textContent = error || (format === 'vwiq' ?
          'Use this same endpoint with the VectorWarp acquisition sender.' :
          `Connect a GNU Radio ZMQ PUSH Sink to tcp://127.0.0.1:${port}. Use complex vectors of length ${format === 'pairs' ? '2 (one sample per channel)' : '8192 (4096 reference samples followed by 4096 surveillance samples)'}. Turn off binding and tags.`);
        dialog.querySelector('[data-wizard-next]').disabled = receiverMissing || Boolean(error);
        // Sidebar shortcuts must not silently skip an unsaved endpoint edit.
        dialog.querySelectorAll('[data-wizard-step]').forEach(button => {
          button.disabled = changed || locked(Number(button.dataset.wizardStep));
        });
      };
      endpoint.addEventListener('input', updateEndpoint);
      updateEndpoint();
    }
    if (wizardStep === 1) {
      const fcInput = dialog.querySelector('[data-wizard-fc]');
      const fsInput = dialog.querySelector('[data-wizard-fs]');
      const syncTuning = () => { wizardTuningDraft = {fc: fcInput?.value || '', fs: fsInput?.value || ''}; };
      fcInput?.addEventListener('input', syncTuning);
      fsInput?.addEventListener('input', syncTuning);
      fsInput?.addEventListener('change', syncTuning);
    }
    if (wizardStep === 2) {
      dialog.querySelectorAll('[data-site]').forEach(input => input.addEventListener('input', () => {
        wizardSiteDraft = {...(wizardSiteDraft || {}), [input.dataset.site]: input.value};
      }));
    }
    dialog.querySelector('[data-wizard-adapt-receiver]')?.addEventListener('click', () => {
      wizardError = '';
      const device = config.capture?.device || {};
      if (config.process?.multi_illuminator?.enabled === true) {
        const badLane = (config.process.multi_illuminator.illuminators || []).some(lane => lane?.enabled === true &&
          configProfiles.channelizerPreview(config, lane).errors.length > 0);
        if (badLane) {
          api.set(['process', 'multi_illuminator', 'enabled'], false);
          if (config.process.multi_illuminator.experimental_fm_reference_quality_filter === true)
            api.set(['process', 'multi_illuminator', 'experimental_fm_reference_quality_filter'], false);
        }
      }
      if (device.type === 'Kraken') {
        const krakenProfile = profiles.find(item => item.type === 'Kraken');
        if (krakenProfile?.process) {
          for (const key of ['reference_synthesis', 'surveillance_fusion']) {
            if (!config.process?.[key] && krakenProfile.process[key])
              api.set(['process', key], JSON.parse(JSON.stringify(krakenProfile.process[key])));
          }
        }
        if (config.process?.reference_synthesis?.mode === 'dedicated') {
          const refCh = Number.isInteger(device.reference_channel) ? device.reference_channel : 0;
          api.set(['process', 'reference_synthesis', 'channels'], [refCh]);
          if (Array.isArray(device.surveillance_channels))
            api.set(['capture', 'device', 'surveillance_channels'],
              device.surveillance_channels.filter(ch => ch !== refCh));
        }
      }
      if (channels(config) < 3) {
        if (config.process?.bearing) {
          if (config.process.bearing.enable === true) api.set(['process', 'bearing', 'enable'], false);
          if (config.process.bearing.manifold_file !== undefined) delete config.process.bearing.manifold_file;
          if (config.process.bearing.reference_anchor === 'fixed_site_projected')
            api.set(['process', 'bearing', 'reference_anchor'], 'live_eigenbeam');
          if (config.process.bearing.manifold_recorder &&
              (config.process.bearing.manifold_recorder.enabled === true ||
               config.process.bearing.manifold_recorder.enabled === 'on'))
            api.set(['process', 'bearing', 'manifold_recorder', 'enabled'], 'auto');
        }
        if (config.process?.surveillance_fusion) {
          if (['coherent_beam_bank', 'noise_whitened_beam_bank'].includes(config.process.surveillance_fusion.mode))
            api.set(['process', 'surveillance_fusion', 'mode'], 'noncoherent');
          if (config.process.surveillance_fusion.manifold_file !== undefined)
            delete config.process.surveillance_fusion.manifold_file;
          if (config.process.surveillance_fusion.mode === 'noncoherent') {
            if (config.process.surveillance_fusion.effective_beam_trials !== undefined)
              delete config.process.surveillance_fusion.effective_beam_trials;
          } else if (config.process.surveillance_fusion.beams !== undefined &&
              config.process.surveillance_fusion.effective_beam_trials > config.process.surveillance_fusion.beams) {
            api.set(['process', 'surveillance_fusion', 'effective_beam_trials'], config.process.surveillance_fusion.beams);
          }
        }
        if (config.process?.reference_synthesis) {
          if (config.process.reference_synthesis.mode !== 'dedicated')
            api.set(['process', 'reference_synthesis', 'mode'], 'dedicated');
          if (Array.isArray(config.process.reference_synthesis.channels))
            api.set(['process', 'reference_synthesis', 'channels'], [0]);
          if (config.process.reference_synthesis.target_protection_enabled === true)
            api.set(['process', 'reference_synthesis', 'target_protection_enabled'], false);
        }
        if (config.process?.tracker?.beam_tolerance !== undefined)
          delete config.process.tracker.beam_tolerance;
        if (config.process?.performance?.acceleration === 'gpu-resident')
          configProfiles.applyProcessingMode(config, 'automatic');
      }
      const fc = Number(config.capture?.fc);
      if (device.type === 'RspDuo' && finite(fc) && fc > 2_000_000_000)
        api.set(['capture', 'fc'], 509_000_000);
      if (device.type === 'HackRF' && finite(fc) && fc > 0 && fc < 1_000_000)
        api.set(['capture', 'fc'], 509_000_000);
      if (device.type === 'RspDuo') {
        const nextFc = Number(config.capture?.fc);
        const maxLna = rspDuoMaxLna(nextFc);
        if (Number(device.lnaState) > maxLna) api.set(['capture', 'device', 'lnaState'], maxLna);
      }
      if (ambiguityNeedsAdaptation(config)) adaptProvisionalAmbiguity(config, api);
      wizardReceiverDraft = null; wizardTuningDraft = null; wizardSiteDraft = null; wizardSearchDraft = null;
      wizardNotice = 'Incompatible settings from the previous receiver were adjusted for this draft.';
      api.refresh();
    });
    dialog.querySelector('[data-wizard-receiver-software]')?.addEventListener('click', () => {
      close(false); api.openTab('capture');
    });
    dialog.addEventListener('cancel', event => { event.preventDefault(); close(true); });
    dialog.querySelectorAll('[data-wizard-step]').forEach(button => button.addEventListener('click', () => {
      wizardError = ''; wizardNotice = '';
      wizardStep = Number(button.dataset.wizardStep); render(target, api);
    }));
    dialog.querySelectorAll('[data-wizard-automatic]').forEach(input =>
      input.addEventListener('change', () => {
        if (!wizardAutomatic) wizardAutomatic = automaticFromConfig(config);
        const key = input.dataset.wizardAutomatic;
        wizardAutomatic[key] = input.checked;
        if (key === 'detection' && !input.checked) {
          wizardAutomatic.tracker = false;
          const trackerBox = dialog.querySelector('[data-wizard-automatic="tracker"]');
          if (trackerBox) trackerBox.checked = false;
        } else if (key === 'tracker' && input.checked) {
          wizardAutomatic.detection = true;
          const detectionBox = dialog.querySelector('[data-wizard-automatic="detection"]');
          if (detectionBox) detectionBox.checked = true;
        }
      }));
    dialog.querySelector('[data-wizard-back]')?.addEventListener('click', () => {
      wizardError = ''; wizardNotice = '';
      wizardStep -= 1; render(target, api);
    });
    if (wizardStep === 3) {
      const cpiInput = dialog.querySelector('[data-wizard-cpi]');
      const rangeInput = dialog.querySelector('[data-wizard-range]');
      const speedInput = dialog.querySelector('[data-wizard-speed]');
      const hintNode = dialog.querySelector('[data-wizard-search-hint]');
      const syncSearchHint = () => {
        wizardSearchDraft = {cpi: cpiInput.value, rangeKm: rangeInput.value, speedMps: speedInput.value, dirty: true};
        const hint = searchWindowHint(config, cpiInput.value, rangeInput.value, speedInput.value);
        if (hint.limits?.valid) {
          rangeInput.max = String(hint.limits.maxRangeKm);
          rangeInput.min = String(hint.limits.maxRangeKm >= 0.1 ? 0.1 : 1);
        }
        if (hintNode) {
          hintNode.textContent = hint.text;
          hintNode.classList.toggle('warning', hint.warning);
        }
      };
      ['input', 'change'].forEach(eventName => {
        cpiInput?.addEventListener(eventName, syncSearchHint);
        rangeInput?.addEventListener(eventName, syncSearchHint);
        speedInput?.addEventListener(eventName, syncSearchHint);
      });
    }
    dialog.querySelector('[data-wizard-next]').addEventListener('click', async event => {
      if (wizardBusy) return;
      wizardBusy = true; wizardError = '';
      const errorNode = dialog.querySelector('.setup-wizard-error');
      if (errorNode) { errorNode.hidden = true; errorNode.textContent = ''; }
      const next = event.currentTarget;
      next.disabled = true; next.textContent = wizardStep === checks.length - 1 ? 'Starting…' : 'Saving…';
      let advance = true;
      try {
      if (wizardStep === 0) {
        const type = dialog.querySelector('[data-wizard-receiver]').value;
        if (!type) throw new Error('Choose a receiver before continuing.');
        if (type !== config.capture?.device?.type) {
          wizardSearchDraft = null;
          await api.switchReceiver(type);
        }
        dialog.querySelectorAll('[data-receiver-field]').forEach(input => {
          const path = input.dataset.receiverField.split('.').map(part =>
            /^\d+$/.test(part) ? Number(part) : part);
          const numeric = input.type === 'number';
          api.set(['capture', 'device', ...path], numeric ? Number(input.value) : input.value.trim());
        });
        if (!receiverHardwareReady(config.capture?.device, config.network?.ports))
          throw new Error('Complete the required receiver hardware fields before continuing.');
        wizardVisited.add(0);
      } else if (wizardStep === 1) {
        const fcRaw = dialog.querySelector('[data-wizard-fc]').value;
        const fsRaw = dialog.querySelector('[data-wizard-fs]').value;
        const fcHz = fcRaw === '' ? NaN : configProfiles.scaledInputNumber(fcRaw, 1e6);
        const fsHz = fsRaw === '' ? NaN : configProfiles.scaledInputNumber(fsRaw, 1e6);
        if (!finite(fcHz) || fcHz <= 0) throw new Error('Enter a valid center frequency in MHz.');
        if (!finite(fsHz) || fsHz <= 0) throw new Error('Enter a valid sample rate in MS/s.');
        const prevFc = Number(config.capture?.fc);
        const prevFs = Number(config.capture?.fs);
        api.set(['capture','fc'], fcHz);
        api.set(['capture','fs'], fsHz);
        if (config.capture?.device?.type === 'RspDuo') {
          const maxLna = rspDuoMaxLna(fcHz);
          if (Number(config.capture.device.lnaState) > maxLna)
            api.set(['capture', 'device', 'lnaState'], maxLna);
        }
        if (ambiguityNeedsAdaptation(config)) adaptProvisionalAmbiguity(config, api);
        if (fcHz !== prevFc || fsHz !== prevFs) wizardSearchDraft = null;
        wizardVisited.add(1);
      } else if (wizardStep === 2) {
        const siteInputs = [...dialog.querySelectorAll('[data-site]')];
        for (const input of siteInputs) {
          const [role, key] = input.dataset.site.split('.');
          if (key === 'name') {
            if (!input.value.trim()) throw new Error(`Enter a ${role === 'rx' ? 'receiver' : 'transmitter'} site name.`);
          } else if (input.value.trim() === '' || !finite(Number(input.value))) {
            throw new Error(`Enter a valid numeric ${key} for the ${role === 'rx' ? 'receiver' : 'transmitter'} site.`);
          }
        }
        siteInputs.forEach(input => {
          const [role, key] = input.dataset.site.split('.');
          api.set(['location', role, key], key === 'name' ? input.value.trim() : Number(input.value));
        });
        if (!configuredSite(config.location?.rx) || !configuredTransmitters(config))
          throw new Error('Enter valid non-zero receiver and illuminator coordinates before continuing.');
        wizardVisited.add(2);
      } else if (wizardStep === 3) {
        const cpiRaw = dialog.querySelector('[data-wizard-cpi]').value;
        const rangeRaw = dialog.querySelector('[data-wizard-range]').value;
        const speedRaw = dialog.querySelector('[data-wizard-speed]').value;
        const prevDirty = wizardSearchDraft?.dirty === true;
        const hasDisplayedModel = wizardSearchDraft ? true : Boolean(hydratedSearchValues(config));
        const untouchedValid = !wizardStartedUnconfigured && !prevDirty && hasDisplayedModel &&
          config.process?.ambiguity && !ambiguityNeedsAdaptation(config);
        wizardSearchDraft = {cpi: cpiRaw, rangeKm: rangeRaw, speedMps: speedRaw, dirty: prevDirty};
        const cpiValue = Number(cpiRaw), rangeKm = Number(rangeRaw), speedMps = Number(speedRaw);
        if (!finite(cpiValue) || cpiValue <= 0)
          throw new Error('Enter a positive CPI in seconds.');
        if (!finite(rangeKm) || rangeKm <= 0)
          throw new Error('Enter a positive maximum range in km.');
        if (!finite(speedMps) || speedMps <= 0)
          throw new Error('Enter a positive maximum speed in m/s.');
        if (!untouchedValid) {
          const limits = searchWindowLimits(config, speedMps, cpiValue);
          const result = searchWindow(config, rangeKm, speedMps);
          if (limits && !limits.valid)
            throw new Error(limits.tooLargeCorrelation ?
              `Maximum speed ${speedMps} m/s (±${limits.dopplerMax} Hz) exceeds the correlation FFT size limit for this sample rate and CPI. Raise max speed, lower sample rate, or shorten CPI.` :
              `Maximum speed ${speedMps} m/s (±${limits.dopplerMax} Hz) leaves too few delay samples for this frequency, sample rate, and CPI. Lower max speed or raise sample rate.`);
          if (limits && result && result.delayMax > limits.maxDelayBins)
            throw new Error(`Maximum range ${rangeKm} km (${result.delayMax} samples) exceeds the ${limits.maxRangeKm} km (${limits.maxDelayBins}-sample) limit for this frequency, sample rate, and speed. Enter ${limits.maxRangeKm} km or less, lower max speed, or raise sample rate.`);
          const rawDelayMin = Number(config.process?.ambiguity?.delayMin ?? 0);
          const scaleBin = (bin, up) => !limits || limits.sampleRate === limits.captureRate ? bin :
            configProfiles.scaleDelayBin(bin, limits.captureRate, limits.sampleRate, up);
          const negLimitEntries = limits?.rateLimits || (limits ? [{localRef: limits.sampleRate, rate: limits.captureRate,
            scaleBin, maxEffectiveDelayBins: limits.maxEffectiveDelayBins, maxNegForPos: limits.maxNegForPos}] : []);
          let maxAllowedNegRef = limits ? limits.maxDelayBins : Math.abs(rawDelayMin);
          if (limits && result) {
            maxAllowedNegRef = negLimitEntries.reduce((best, entry) => {
              const effPos = entry.scaleBin(result.delayMax, true);
              const effMaxNeg = entry.maxNegForPos ? entry.maxNegForPos(effPos) : entry.maxEffectiveDelayBins;
              let refMaxNeg = entry.localRef === entry.rate ? effMaxNeg : Math.max(0, Math.floor(effMaxNeg * entry.localRef / entry.rate));
              while (refMaxNeg > 0 && -entry.scaleBin(-refMaxNeg, false) > effMaxNeg) refMaxNeg -= 1;
              while (-entry.scaleBin(-(refMaxNeg + 1), false) <= effMaxNeg) refMaxNeg += 1;
              return Math.min(best, refMaxNeg);
            }, 65533);
          }
          const maxNegBin = -maxAllowedNegRef;
          const exceedsNegLimit = limits && result ? negLimitEntries.some(entry => {
            const effPos = entry.scaleBin(result.delayMax, true);
            const effMaxNeg = entry.maxNegForPos ? entry.maxNegForPos(effPos) : entry.maxEffectiveDelayBins;
            return Math.abs(entry.scaleBin(rawDelayMin, false)) > effMaxNeg;
          }) : false;
          const nextDelayMin = limits && result && (exceedsNegLimit || rawDelayMin >= result.delayMax) ?
            Math.min(0, Math.max(maxNegBin, rawDelayMin)) : rawDelayMin;
          if (limits && result) {
            const spanChecks = limits.rateLimits || [{localRef: limits.sampleRate, rate: limits.captureRate,
              minDelaySpan: limits.minDelaySpan, scaleBin}];
            for (const entry of spanChecks) {
              const effSpan = entry.scaleBin(result.delayMax, true) - entry.scaleBin(nextDelayMin, false) + 1;
              if (effSpan < entry.minDelaySpan)
                throw new Error(`Maximum range ${rangeKm} km creates only ${effSpan} delay bins, which is too narrow for the detector guard window (need at least ${entry.minDelaySpan} bins). Increase maximum range.`);
            }
          }
          api.set(['process','data','cpi'], cpiValue);
          if (result) {
            if (config.process?.ambiguity && nextDelayMin !== rawDelayMin)
              api.set(['process','ambiguity','delayMin'], nextDelayMin);
            api.set(['process','ambiguity','delayMax'], result.delayMax);
            api.set(['process','ambiguity','dopplerMin'], -result.dopplerMax);
            api.set(['process','ambiguity','dopplerMax'], result.dopplerMax);
            if (config.process?.detection && Number(config.process.detection.minDelay) > result.delayMax)
              api.set(['process','detection','minDelay'], result.delayMax);
            if (config.process?.detection && Number(config.process.detection.minDelay) < nextDelayMin)
              api.set(['process','detection','minDelay'], nextDelayMin);
            if (config.process?.detection && Number(config.process.detection.minDoppler) > result.dopplerMax)
              api.set(['process','detection','minDoppler'], result.dopplerMax);
            if (config.process?.clutter && config.process.clutter.followAmbiguity === false) {
              const rawCMin = config.process.clutter.delayMin;
              const rawCMax = config.process.clutter.delayMax;
              const cMin = finite(Number(rawCMin)) ? Number(rawCMin) : nextDelayMin;
              const clampedMin = Math.max(nextDelayMin, Math.min(result.delayMax, cMin));
              const cMax = finite(Number(rawCMax)) ? Number(rawCMax) : result.delayMax + 1;
              const clampedMax = Math.max(clampedMin + 1, Math.min(result.delayMax + 1, cMax));
              if (clampedMin !== rawCMin) api.set(['process','clutter','delayMin'], clampedMin);
              if (clampedMax !== rawCMax) api.set(['process','clutter','delayMax'], clampedMax);
            }
          }
        }
        wizardVisited.add(3);
      } else if (wizardStep === 4) {
        wizardVisited.add(4);
      } else {
        const ready = wizardChecks(config, api.receiverProfiles()).slice(0, 5)
          .every(item => item.complete);
        if (!ready) throw new Error('Complete every required setup step before starting the radar.');
        const automatic = wizardAutomatic || automaticFromConfig(config);
        const enableDetection = automatic.detection;
        const enableTracker = automatic.detection && automatic.tracker;
        api.set(['process','detection','enable'], enableDetection);
        api.set(['process','tracker','enable'], enableTracker);
        const nextProcess = JSON.parse(JSON.stringify(config.process || {}));
        nextProcess.detection = {...(nextProcess.detection || {}), enable: enableDetection};
        nextProcess.tracker = {...(nextProcess.tracker || {}), enable: enableTracker};
        configProfiles.cleanupDisabledFeatureDependents(nextProcess, {
          replay: config.capture?.replay?.state === true
        });
        const syncDiffs = (cur, nextObj, prefix) => {
          if (!nextObj || typeof nextObj !== 'object' || Array.isArray(nextObj)) return;
          for (const [k, v] of Object.entries(nextObj)) {
            if (v !== null && typeof v === 'object' && !Array.isArray(v))
              syncDiffs(cur?.[k], v, [...prefix, k]);
            else if (cur?.[k] !== v) api.set([...prefix, k], v);
          }
          if (cur && typeof cur === 'object' && !Array.isArray(cur)) {
            for (const k of Object.keys(cur)) {
              if (!Object.prototype.hasOwnProperty.call(nextObj, k)) {
                api.set([...prefix, k], undefined);
                delete cur[k];
              }
            }
          }
        };
        syncDiffs(config.process, nextProcess, ['process']);
        api.set(['truth','adsb','enabled'], automatic.adsb);
        if (config.capture?.aircraft_clips)
          api.set(['capture','aircraft_clips','enabled'], automatic.clips);
        const saved = await api.save();
        if (saved === false) throw new Error(api.saveError?.() ||
          'VectorWarp could not apply the completed setup. Cancel to review Settings, then try again.');
        close(false); advance = false;
        api.refresh?.();
      }
      if (advance) {
        const saved = await api.saveStep();
        if (saved === false) throw new Error(api.saveError?.() ||
          'This step could not be saved. Correct the highlighted setting and try again.');
        wizardSnapshot = JSON.parse(JSON.stringify(api.getConfig()));
        if (wizardStep === 0) wizardReceiverDraft = null;
        if (wizardStep === 1) wizardTuningDraft = null;
        if (wizardStep === 2) wizardSiteDraft = null;
        if (wizardStep === 3) {
          wizardStartedUnconfigured = false;
          if (wizardSearchDraft) wizardSearchDraft.dirty = false;
        }
        wizardNotice = '';
        wizardStep += 1;
        api.refresh();
      }
      } catch (error) {
        wizardError = error?.message || 'This setup step could not be saved.';
        if (errorNode) {
          errorNode.textContent = wizardError;
          errorNode.hidden = false;
          errorNode.tabIndex = -1;
          errorNode.focus({preventScroll: true});
          errorNode.scrollIntoView?.({block: 'center'});
        }
        next.disabled = false;
        next.textContent = wizardStep === checks.length - 1 ? finishLabel : 'Save step & Continue';
      } finally { wizardBusy = false; }
    });
    if (typeof dialog.showModal === 'function') dialog.showModal(); else dialog.setAttribute('open', '');
    if (wizardError) {
      const error = dialog.querySelector('.setup-wizard-error');
      error.tabIndex = -1; error.focus({preventScroll: true});
      error.scrollIntoView?.({block: 'center'});
    }
  }
  function render(target, api) {
    if (!target) return;
    const config = api.getConfig();
    if (config.capture?.replay?.state === true) {
      wizardOpen = false;
      const count = channels(config);
      target.innerHTML = `<section class="setup-assistant setup-assistant-launcher setup-assistant-summary"><div><strong>Recorded input · ${count} channels</strong><span>Live receiver setup is unavailable during replay.</span></div></section>`;
      return;
    }
    const checks = wizardChecks(config, api.receiverProfiles()).slice(0, 5);
    const ready = checks.filter(item => item.complete).length;
    const receiver = api.receiverProfiles().find(profile =>
      profile.type === config.capture?.device?.type);
    const frequency = Number(config.capture?.fc || 0) / 1e6;
    const count = channels(config);
    const complete = ready === checks.length;
    const status = complete ? 'Setup complete' : `${ready} of ${checks.length} setup steps ready`;
    const summary = `${escape(receiver?.label || config.capture?.device?.type || 'No receiver')} · ${frequency.toFixed(3)} MHz · ${count} channel${count === 1 ? '' : 's'}`;
    target.innerHTML = `<section class="setup-assistant setup-assistant-launcher setup-assistant-summary"><div><strong>${status}</strong><span>${summary}</span></div><button type="button" class="button-secondary" data-start-setup>${complete ? 'Review setup' : 'Finish setup'}</button></section>`;
    const startButton = target.querySelector('[data-start-setup]');
    startButton.addEventListener('click', async event => {
      const button = event.currentTarget;
      wizardSnapshot = JSON.parse(JSON.stringify(api.getConfig()));
      wizardReceiverDraft = null; wizardTuningDraft = null; wizardSiteDraft = null; wizardSearchDraft = null;
      if (complete) {
        wizardOpen = true;
        wizardStartedUnconfigured = false;
        wizardAutomatic = automaticFromConfig(api.getConfig());
        wizardStep = checks.length;
        api.refresh();
        return;
      }
      const initialDevice = api.getConfig().capture?.device?.type;
      const wasUnconfigured = initialDevice === 'Unconfigured';
      wizardStartedUnconfigured = wasUnconfigured;
      button.disabled = true;
      if (initialDevice !== 'NetworkIQ') button.textContent = 'Looking for SDR…';
      wizardError = ''; wizardNotice = '';
      let detected = [];
      if (initialDevice !== 'NetworkIQ' && typeof api.discoverReceivers === 'function') {
        try { detected = await api.discoverReceivers(); }
        catch { detected = null; }
      }
      // Ignore delayed results for a replaced form or a newer receiver choice.
      if (target.querySelector('[data-start-setup]') !== button) return;
      const capture = api.getConfig().capture;
      if (capture?.device?.type !== initialDevice || capture?.replay?.state) {
        api.refresh();
        return;
      }
      try {
        if (detected?.length === 1) {
          const receiver = detected[0];
          if (wasUnconfigured) {
            await api.switchReceiver(receiver.type);
            wizardNotice = `${receiver.label || receiver.type} was detected and selected automatically.`;
          } else if (receiver.type === api.getConfig().capture?.device?.type) {
            wizardNotice = `${receiver.label || receiver.type} is connected.`;
          }
        } else if (detected?.length > 1) {
          wizardNotice = `${detected.length} supported receivers were detected. Choose the one to use.`;
        } else if (wasUnconfigured) {
          wizardNotice = detected ? 'No supported receiver was detected automatically. Choose one to configure manually.' :
            'Automatic receiver detection was unavailable. You can still choose a receiver manually.';
        }
      } catch (error) {
        if (wasUnconfigured)
          wizardNotice = 'Automatic receiver detection was unavailable. You can still choose a receiver manually.';
      }
      wizardOpen = true;
      wizardAutomatic = wasUnconfigured ? recommendedAutomatic() : automaticFromConfig(api.getConfig());
      const refreshedChecks = wizardChecks(api.getConfig(), api.receiverProfiles()).slice(0, 5);
      wizardStep = wasUnconfigured ? 0 : refreshedChecks.findIndex(item => !item.complete);
      if (wizardStep < 0) wizardStep = refreshedChecks.length;
      api.refresh();
    });
    if (!setupQueryHandled && typeof window !== 'undefined' &&
        new URLSearchParams(window.location.search).get('setup') === '1') {
      setupQueryHandled = true;
      queueMicrotask(() => startButton.click());
    }
    mountWizard(target, api);
  }
  root.VectorWarpSetupAssistant = {render, recordingEstimate, searchWindow, searchWindowLimits,
    gpuActive, receiverHardwareReady, wizardChecks};
  if (typeof module !== 'undefined' && module.exports)
    module.exports = {render, recordingEstimate, searchWindow, searchWindowLimits, gpuActive,
      receiverHardwareReady, wizardChecks, ambiguityNeedsAdaptation};
})(typeof window !== 'undefined' ? window : globalThis);
