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
  const configuredSite = site => finite(site?.latitude) && finite(site?.longitude) &&
    (Math.abs(site.latitude) > 1e-8 || Math.abs(site.longitude) > 1e-8) &&
    !/^Set (receiver|transmitter) site$/.test(site.name || '');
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
  function searchWindow(config, rangeKm, speedMps) {
    const sampleRate = Number(config.process?.delay_reference_sample_rate_hz ?? config.capture?.fs),
      frequency = Number(config.capture?.fc);
    if (!(sampleRate > 0) || !(frequency > 0) || !(rangeKm > 0) || !(speedMps > 0)) return null;
    const kmPerBin = c / sampleRate / 1000;
    return {delayMax: Math.ceil(2 * rangeKm / kmPerBin),
      dopplerMax: Math.ceil((2 * speedMps * frequency / c) / 10) * 10,
      kmPerBin};
  }
  function searchWindowLimits(config, speedMps, cpi = config.process?.data?.cpi) {
    const captureRate = Number(config.capture?.fs),
      refRate = Number(config.process?.delay_reference_sample_rate_hz ?? captureRate),
      frequency = Number(config.capture?.fc),
      cpiSeconds = Number(cpi);
    if (!(captureRate > 0) || !(refRate > 0) || !(frequency > 0) || !(speedMps > 0) || !(cpiSeconds > 0)) return null;
    const kmPerBin = c / refRate / 1000;
    const dopplerMax = Math.ceil((2 * speedMps * frequency / c) / 10) * 10;
    const cpiSamples = Math.round(cpiSeconds * captureRate);
    const positiveSteps = Math.max(0, Math.floor(dopplerMax * (cpiSamples / captureRate)));
    const dopplerBins = 1 + 2 * positiveSteps;
    if (cpiSamples < 2000 || dopplerBins > cpiSamples || dopplerBins > 65535)
      return {valid: false, captureRate, sampleRate: refRate, frequency, cpiSeconds, kmPerBin, dopplerMax,
        dopplerBins, correlationSamples: 0, maxEffectiveDelayBins: 0, maxDelayBins: 0, maxRangeKm: 0, minDelaySpan: 2};
    const correlationSamples = Math.floor(cpiSamples / dopplerBins);
    const maxEffectiveDelayBins = Math.max(0, Math.min(correlationSamples - 1, 64800 - correlationSamples, 65533));
    const scaleBin = (bin, up) => refRate === captureRate ? bin :
      configProfiles.scaleDelayBin(bin, captureRate, refRate, up);
    let maxDelayBins = refRate === captureRate ? maxEffectiveDelayBins :
      Math.max(0, Math.floor(maxEffectiveDelayBins * refRate / captureRate));
    while (maxDelayBins > 0 && scaleBin(maxDelayBins, true) > maxEffectiveDelayBins) maxDelayBins -= 1;
    while (scaleBin(maxDelayBins + 1, true) <= maxEffectiveDelayBins) maxDelayBins += 1;
    const rawGuard = config.process?.detection?.nGuard;
    const scaleNeighborhoods = config.process?.multi_illuminator?.enabled !== true;
    const effGuard = Number.isInteger(rawGuard) ?
      (scaleNeighborhoods && refRate !== captureRate ? Math.ceil(rawGuard * captureRate / refRate) : rawGuard) : 0;
    const minDelaySpan = Number.isInteger(rawGuard) ? 2 * effGuard + 3 : 2;
    let maxRangeKm = 0;
    if (maxDelayBins >= 2 && maxEffectiveDelayBins + 1 >= minDelaySpan) {
      const exactKm = maxDelayBins * kmPerBin / 2;
      if (exactKm >= 1) {
        maxRangeKm = Math.floor(exactKm);
        while (maxRangeKm > 1 && Math.ceil(2 * maxRangeKm / kmPerBin) > maxDelayBins) maxRangeKm -= 1;
      } else {
        maxRangeKm = Math.floor(exactKm * 10) / 10;
        while (maxRangeKm > 0.1 && Math.ceil(2 * maxRangeKm / kmPerBin) > maxDelayBins)
          maxRangeKm = Math.round((maxRangeKm - 0.1) * 10) / 10;
      }
      if (Math.ceil(2 * maxRangeKm / kmPerBin) > maxDelayBins) maxRangeKm = 0;
    }
    return {valid: maxDelayBins >= 2 && maxRangeKm > 0, captureRate, sampleRate: refRate, frequency, cpiSeconds,
      kmPerBin, dopplerMax, dopplerBins, correlationSamples, maxEffectiveDelayBins, maxDelayBins,
      maxRangeKm, minDelaySpan};
  }
  function searchWindowHint(config, cpiValue, rangeValue, speedValue) {
    const cpiSeconds = Number(cpiValue), rangeKm = Number(rangeValue), speedMps = Number(speedValue);
    const limits = searchWindowLimits(config, speedMps, cpiSeconds);
    if (!limits) return {warning: false, limits: null,
      text: 'Enter CPI, maximum range (km), and maximum speed (m/s) to set delay and Doppler limits.'};
    const fcMhz = (limits.frequency / 1e6).toFixed(1);
    const fsMsps = (limits.captureRate / 1e6).toFixed(2);
    if (!limits.valid) return {warning: true, limits,
      text: `At ${fcMhz} MHz and ${fsMsps} MS/s, ±${limits.dopplerMax} Hz leaves too few delay samples. Lower max speed, raise sample rate, or adjust CPI.`};
    const result = searchWindow(config, rangeKm, speedMps);
    if (result && result.delayMax > limits.maxDelayBins) return {warning: true, limits,
      text: `${rangeKm} km needs ${result.delayMax} samples, exceeding the ${limits.maxRangeKm} km (${limits.maxDelayBins}-sample) limit at ${fcMhz} MHz, ${fsMsps} MS/s, ±${limits.dopplerMax} Hz. Enter ${limits.maxRangeKm} km or less, lower max speed, or raise sample rate.`};
    const current = result ? `${rangeKm} km (${result.delayMax} samples), ±${result.dopplerMax} Hz · ` : '';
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
  let wizardSearchDraft = null;
  let setupQueryHandled = false;

  function receiverTransitionConflicts(config) {
    const conflicts = [];
    const multi = config.process?.multi_illuminator;
    if (multi?.enabled === true) {
      const badLane = (multi.illuminators || []).some(lane => lane?.enabled === true &&
        configProfiles.channelizerPreview(config, lane).errors.length > 0);
      if (badLane) conflicts.push('multi-illuminator channels exceed this receiver sample rate or passband');
    }
    const count = channels(config);
    if (count > 0 && count < 3) {
      const p = config.process || {};
      if (p.bearing?.enable === true ||
          ['coherent_beam_bank', 'noise_whitened_beam_bank'].includes(p.surveillance_fusion?.mode) ||
          p.reference_synthesis?.mode === 'array_eigenbeam' ||
          p.tracker?.beam_tolerance !== undefined)
        conflicts.push('multi-antenna array processing requires at least 3 channels');
    }
    return conflicts;
  }

  const recommendedAutomatic = () => ({
    detection: true,
    tracker: true,
    adsb: true,
    clips: true
  });

  function receiverHardwareReady(device = {}) {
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
      config.capture.device.type !== 'Unconfigured' && receiverHardwareReady(config.capture.device));
    return [
      {title: recorded ? 'Recorded input' : 'Receiver',
        complete: recorded ? topology.processingCapabilities(config).validTopology :
          receiverConfigured && selected?.liveAvailable !== false,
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

  function wizardPanel(config, index, profiles) {
    const estimate = recordingEstimate(config);
    if (index === 0) {
      const selected = profiles.find(profile => profile.type === config.capture?.device?.type);
      const hardwareReady = receiverHardwareReady(config.capture?.device);
      const readiness = !selected ?
        '<p class="setup-wizard-readiness"><strong>Select a receiver above to begin.</strong></p>' :
        selected.liveAvailable === false ?
        '<p class="setup-wizard-readiness warning"><strong>Receiver software required.</strong> Install or build the selected receiver adapter before VectorWarp can start live capture.</p><button type="button" class="button-secondary" data-wizard-receiver-software>Open receiver software setup</button>' :
        hardwareReady ?
          '<p class="setup-wizard-readiness good"><strong>Receiver configured.</strong></p>' :
          '<p class="setup-wizard-readiness warning"><strong>Hardware identity required.</strong> Complete the receiver fields below before continuing.</p>';
      const device = config.capture?.device || {};
      const cleanSerial = value => /^(?:REFERENCE|SURVEILLANCE)_DEVICE_SERIAL_NUMBER$/i.test(String(value || '').trim()) ? '' : value;
      const hardwareFields = device.type === 'HackRF' ?
        `<div class="setup-wizard-fields"><label class="setup-wizard-field">Reference HackRF serial<input data-receiver-field="serial.0" placeholder="Hex serial or unique suffix" value="${valueAttr(Array.isArray(device.serial) ? cleanSerial(device.serial[0]) : '')}"></label><label class="setup-wizard-field">Surveillance HackRF serial<input data-receiver-field="serial.1" placeholder="Hex serial or unique suffix" value="${valueAttr(Array.isArray(device.serial) ? cleanSerial(device.serial[1]) : '')}"></label></div>` :
        !hardwareReady && device.type === 'Usrp' ?
          `<div class="setup-wizard-fields"><label class="setup-wizard-field">USRP device arguments<input data-receiver-field="address" placeholder="type=b200" value="${valueAttr(device.address || 'type=b200')}"></label></div>` :
        !hardwareReady && device.type === 'Kraken' ?
          `<div class="setup-wizard-fields"><label class="setup-wizard-field">Heimdall host<input data-receiver-field="heimdall.host" placeholder="127.0.0.1" value="${valueAttr(device.heimdall?.host || '127.0.0.1')}"></label><label class="setup-wizard-field">IQ stream port<input data-receiver-field="heimdall.port" type="number" min="1" max="65535" value="${valueAttr(device.heimdall?.port || 5000)}"></label></div>` : '';
      const conflicts = receiverTransitionConflicts(config);
      const conflictPrompt = conflicts.length ?
        `<div class="setup-wizard-readiness warning"><strong>Previous receiver settings need adjustment.</strong> ${escape(conflicts.join('; '))}.<div style="margin-top:8px"><button type="button" class="button-secondary" data-wizard-adapt-receiver>Adapt incompatible settings for ${escape(selected?.label || device.type || 'this receiver')}</button></div></div>` : '';
      const placeholderOption = !selected ? '<option value="" selected disabled>Choose a receiver…</option>' : '';
      return `<h2>Choose the receiver</h2><label class="setup-wizard-field">Receiver<select data-wizard-receiver title="Detected receivers are selected automatically.">${placeholderOption}${profiles.map(profile => `<option value="${escape(profile.type)}"${profile.type === config.capture?.device?.type ? ' selected' : ''}>${escape(profile.label || profile.type)}</option>`).join('')}</select></label>${readiness}${conflictPrompt}${hardwareFields}`;
    }
    if (index === 1) {
      const rates = profiles.find(profile => profile.type === config.capture?.device?.type)?.sampleRates || {};
      const values = rates.values || rates.suggestions || [];
      const rateControl = rates.values ? `<select data-wizard-fs>${values.includes(config.capture?.fs) ? '' : `<option selected value="${valueAttr(config.capture?.fs / 1e6)}">${valueAttr(config.capture?.fs / 1e6)} MS/s (saved; unsupported)</option>`}${values.map(rate =>
        `<option value="${rate / 1e6}"${rate === config.capture?.fs ? ' selected' : ''}>${rate / 1e6} MS/s</option>`).join('')}</select>` :
        `<input data-wizard-fs type="number" min="${(rates.min || 1) / 1e6}"${rates.max ? ` max="${rates.max / 1e6}"` : ''} step="0.000001" list="wizard-rates" value="${valueAttr(Number(config.capture?.fs || 0) / 1e6)}"><datalist id="wizard-rates">${values.map(rate => `<option value="${rate / 1e6}"></option>`).join('')}</datalist>`;
      return `<h2>Set frequency and sample rate</h2><div class="setup-wizard-fields"><label class="setup-wizard-field">Center frequency (MHz)<input data-wizard-fc type="number" min="0.000001" step="0.000001" value="${valueAttr(Number(config.capture?.fc || 0) / 1e6)}"></label><label class="setup-wizard-field">Sample rate per input (MS/s)${rateControl}</label></div><p>Rates must match hardware readback; suggestions do not guarantee host throughput. Direct input uses the full band. Configure optional RF channel extraction in Settings before starting.</p>`;
    }
    if (index === 2) {
      const site = (role, title) => { const item = config.location?.[role] || {}; return `<fieldset class="setup-wizard-site"><legend>${title}</legend><label>Name<input data-site="${role}.name" value="${valueAttr(item.name)}"></label><label>Latitude<input data-site="${role}.latitude" type="number" min="-90" max="90" step="any" value="${valueAttr(item.latitude)}"></label><label>Longitude<input data-site="${role}.longitude" type="number" min="-180" max="180" step="any" value="${valueAttr(item.longitude)}"></label><label>Altitude (m)<input data-site="${role}.altitude" type="number" step="any" value="${valueAttr(item.altitude)}"></label></fieldset>`; };
      const perLaneTx = config.process?.multi_illuminator?.enabled === true &&
        !configuredSite(config.location?.tx) && configuredTransmitters(config);
      const txPanel = perLaneTx ?
        `<fieldset class="setup-wizard-site"><legend>Illuminator sites</legend><p class="setup-wizard-hint">Configured per RF channel (${(config.process.multi_illuminator.illuminators || []).filter(lane => lane?.enabled === true).length} active channels). Edit individual transmitters in Settings → Receiver → Multi-illuminator.</p></fieldset>` :
        site('tx', 'Illuminator site');
      return `<h2>Locate the receiver and illuminator</h2><div class="setup-wizard-sites">${site('rx', 'Receiver site')}${txPanel}</div>`;
    }
    if (index === 3) {
      const cpiValue = wizardSearchDraft ? wizardSearchDraft.cpi : config.process?.data?.cpi;
      const speedValue = wizardSearchDraft ? wizardSearchDraft.speedMps : 300;
      const limits = searchWindowLimits(config, Number(speedValue), Number(cpiValue));
      const rangeValue = wizardSearchDraft ? wizardSearchDraft.rangeKm :
        (limits?.valid ? Math.min(50, limits.maxRangeKm) : 50);
      const maxRangeAttr = limits?.valid ? limits.maxRangeKm : 1000;
      const minRangeAttr = limits?.valid && limits.maxRangeKm < 1 ? 0.1 : 1;
      const hint = searchWindowHint(config, cpiValue, rangeValue, speedValue);
      return `<h2 title="Range and speed set the delay and Doppler limits.">Choose the radar search</h2><div class="setup-wizard-fields"><label class="setup-wizard-field">CPI (seconds)<input data-wizard-cpi type="number" min="0.01" step="0.01" value="${valueAttr(cpiValue)}"></label><label class="setup-wizard-field">Maximum range (km)<input data-wizard-range type="number" min="${minRangeAttr}" max="${maxRangeAttr}" step="any" value="${valueAttr(rangeValue)}"></label><label class="setup-wizard-field">Maximum speed (m/s)<input data-wizard-speed type="number" min="10" max="3000" value="${valueAttr(speedValue)}"></label></div><p class="setup-wizard-hint${hint.warning ? ' warning' : ''}" data-wizard-search-hint>${escape(hint.text)}</p>`;
    }
    if (index === 4) return `<h2>Review storage</h2><div class="setup-wizard-summary"><strong>Storage estimate</strong><span>${estimate.clipLabel}</span><span>Manual IQ: ${formatBytes(estimate.manualHour)} per hour</span><span>Aircraft clip: about ${formatBytes(estimate.clip)} each</span></div>`;
    const checks = wizardChecks(config, profiles).slice(0, 5);
    const automatic = wizardAutomatic || recommendedAutomatic();
    const receiverLabel = profiles.find(profile => profile.type === config.capture?.device?.type)?.label || config.capture?.device?.type || 'Unconfigured';
    const option = (key, label) => `<label><input data-wizard-automatic="${key}" type="checkbox"${checked(automatic[key])}><span>${label}</span><strong class="setup-recommended">RECOMMENDED</strong></label>`;
    return `<h2>Review setup</h2><p>Finish applies these settings and starts the radar.</p><div class="setup-wizard-review">${checks.map(item => `<div class="${item.complete ? 'complete' : 'incomplete'}"><span>${item.complete ? '✓' : '!'}</span><strong>${escape(item.title)}</strong><small>${item.complete ? 'Ready' : 'Needs attention'}</small></div>`).join('')}</div><details class="setup-wizard-automatic"><summary>Automatic features <span class="setup-recommended">RECOMMENDED</span></summary><div class="setup-wizard-options">${option('detection', 'Detect radar returns')}${option('tracker', 'Build persistent tracks')}${option('adsb', 'Compare ADS-B aircraft')}${config.capture?.aircraft_clips ? option('clips', 'Record eligible aircraft clips') : ''}</div></details><p class="setup-wizard-hint">Receiver: <strong>${escape(receiverLabel)}</strong> · ${(Number(config.capture?.fc || 0) / 1e6).toFixed(3)} MHz · ${(Number(config.capture?.fs || 0) / 1e6).toFixed(3)} MS/s</p>`;
  }

  function mountWizard(target, api) {
    if (!wizardOpen) return;
    const config = api.getConfig();
    const profiles = api.receiverProfiles();
    const checks = wizardChecks(config, profiles);
    wizardStep = Math.max(0, Math.min(checks.length - 1, wizardStep));
    const locked = index => index > 0 && checks.slice(0, index).some(item => !item.complete);
    const dialog = target.ownerDocument.createElement('dialog');
    dialog.className = 'setup-wizard';
    dialog.setAttribute('aria-labelledby', 'setup-wizard-title');
    dialog.innerHTML = `<div class="setup-wizard-shell"><aside><div><strong id="setup-wizard-title">VectorWarp setup</strong><small>Step ${wizardStep + 1} of ${checks.length}</small></div><nav aria-label="Setup steps">${checks.map((item, index) => `<button type="button" data-wizard-step="${index}" class="${index === wizardStep ? 'active' : ''} ${item.complete ? 'complete' : ''}"${index === wizardStep ? ' aria-current="step"' : ''}${locked(index) ? ' disabled' : ''}><span>${item.complete ? '✓' : index + 1}</span>${escape(item.title)}</button>`).join('')}</nav></aside><section class="setup-wizard-content">${wizardPanel(config, wizardStep, profiles)}<p class="setup-wizard-notice" role="status"${wizardNotice ? '' : ' hidden'}>${escape(wizardNotice)}</p><p class="setup-wizard-error" role="alert"${wizardError ? '' : ' hidden'}>${escape(wizardError)}</p><footer><button type="button" class="button-secondary" data-wizard-close>Cancel</button><span></span>${wizardStep ? '<button type="button" class="button-secondary" data-wizard-back>Back</button>' : ''}<button type="button" class="button-primary" data-wizard-next>${wizardStep === checks.length - 1 ? 'Finish & Start radar' : 'Save step & Continue'}</button></footer></section></div>`;
    target.appendChild(dialog);
    const close = (revert = false) => {
      const snapshot = wizardSnapshot;
      wizardOpen = false; wizardAutomatic = null; wizardSnapshot = null; wizardSearchDraft = null; wizardError = '';
      if (typeof dialog.close === 'function') dialog.close(); dialog.remove();
      if (revert && snapshot && typeof api.restoreDraft === 'function') api.restoreDraft(snapshot);
      target.querySelector('[data-start-setup]')?.focus();
    };
    dialog.querySelector('[data-wizard-close]').addEventListener('click', () => close(true));
    dialog.querySelector('[data-wizard-receiver]')?.addEventListener('change', event => {
      wizardError = '';
      wizardSearchDraft = null;
      api.switchReceiver(event.currentTarget.value);
    });
    dialog.querySelector('[data-wizard-adapt-receiver]')?.addEventListener('click', () => {
      wizardError = '';
      if (config.process?.multi_illuminator?.enabled === true) {
        const badLane = (config.process.multi_illuminator.illuminators || []).some(lane => lane?.enabled === true &&
          configProfiles.channelizerPreview(config, lane).errors.length > 0);
        if (badLane) api.set(['process', 'multi_illuminator', 'enabled'], false);
      }
      if (channels(config) < 3) {
        if (config.process?.bearing?.enable === true) api.set(['process', 'bearing', 'enable'], false);
        if (['coherent_beam_bank', 'noise_whitened_beam_bank'].includes(config.process?.surveillance_fusion?.mode))
          api.set(['process', 'surveillance_fusion', 'mode'], 'noncoherent');
        if (config.process?.reference_synthesis?.mode === 'array_eigenbeam')
          api.set(['process', 'reference_synthesis', 'mode'], 'dedicated');
        if (config.process?.tracker?.beam_tolerance !== undefined)
          delete config.process.tracker.beam_tolerance;
      }
      wizardNotice = 'Incompatible settings from the previous receiver were adjusted for this draft.';
      api.refresh();
    });
    dialog.querySelector('[data-wizard-receiver-software]')?.addEventListener('click', () => {
      close(false); api.openTab('capture');
    });
    dialog.addEventListener('cancel', event => { event.preventDefault(); close(true); });
    dialog.querySelectorAll('[data-wizard-step]').forEach(button => button.addEventListener('click', () => {
      wizardStep = Number(button.dataset.wizardStep); render(target, api);
    }));
    dialog.querySelectorAll('[data-wizard-automatic]').forEach(input =>
      input.addEventListener('change', () => { wizardAutomatic[input.dataset.wizardAutomatic] = input.checked; }));
    dialog.querySelector('[data-wizard-back]')?.addEventListener('click', () => {
      wizardStep -= 1; render(target, api);
    });
    if (wizardStep === 3) {
      const cpiInput = dialog.querySelector('[data-wizard-cpi]');
      const rangeInput = dialog.querySelector('[data-wizard-range]');
      const speedInput = dialog.querySelector('[data-wizard-speed]');
      const hintNode = dialog.querySelector('[data-wizard-search-hint]');
      const syncSearchHint = () => {
        wizardSearchDraft = {cpi: cpiInput.value, rangeKm: rangeInput.value, speedMps: speedInput.value};
        const hint = searchWindowHint(config, cpiInput.value, rangeInput.value, speedInput.value);
        if (hint.limits?.valid) {
          rangeInput.max = String(hint.limits.maxRangeKm);
          rangeInput.min = String(hint.limits.maxRangeKm < 1 ? 0.1 : 1);
        }
        if (hintNode) {
          hintNode.textContent = hint.text;
          hintNode.classList.toggle('warning', hint.warning);
        }
      };
      cpiInput?.addEventListener('input', syncSearchHint);
      rangeInput?.addEventListener('input', syncSearchHint);
      speedInput?.addEventListener('input', syncSearchHint);
    }
    dialog.querySelector('[data-wizard-next]').addEventListener('click', async event => {
      if (wizardBusy) return;
      wizardBusy = true; wizardError = '';
      const next = event.currentTarget;
      next.disabled = true; next.textContent = wizardStep === checks.length - 1 ? 'Starting…' : 'Saving…';
      let advance = true;
      try {
      if (wizardStep === 0) {
        const type = dialog.querySelector('[data-wizard-receiver]').value;
        if (type !== config.capture?.device?.type) await api.switchReceiver(type);
        dialog.querySelectorAll('[data-receiver-field]').forEach(input => {
          const path = input.dataset.receiverField.split('.').map(part =>
            /^\d+$/.test(part) ? Number(part) : part);
          const numeric = input.type === 'number';
          api.set(['capture', 'device', ...path], numeric ? Number(input.value) : input.value.trim());
        });
        if (!receiverHardwareReady(config.capture?.device))
          throw new Error('Complete the required receiver hardware fields before continuing.');
        wizardVisited.add(0);
      } else if (wizardStep === 1) {
        api.set(['capture','fc'], configProfiles.scaledInputNumber(dialog.querySelector('[data-wizard-fc]').value, 1e6));
        api.set(['capture','fs'], configProfiles.scaledInputNumber(dialog.querySelector('[data-wizard-fs]').value, 1e6));
        wizardSearchDraft = null;
        wizardVisited.add(1);
      } else if (wizardStep === 2) {
        dialog.querySelectorAll('[data-site]').forEach(input => {
          const [role, key] = input.dataset.site.split('.');
          api.set(['location', role, key], key === 'name' ? input.value.trim() : Number(input.value));
        });
        wizardVisited.add(2);
      } else if (wizardStep === 3) {
        const cpiRaw = dialog.querySelector('[data-wizard-cpi]').value;
        const rangeRaw = dialog.querySelector('[data-wizard-range]').value;
        const speedRaw = dialog.querySelector('[data-wizard-speed]').value;
        wizardSearchDraft = {cpi: cpiRaw, rangeKm: rangeRaw, speedMps: speedRaw};
        const cpiValue = Number(cpiRaw), rangeKm = Number(rangeRaw), speedMps = Number(speedRaw);
        if (!finite(cpiValue) || cpiValue <= 0)
          throw new Error('Enter a positive CPI in seconds.');
        if (!finite(rangeKm) || rangeKm <= 0)
          throw new Error('Enter a positive maximum range in km.');
        if (!finite(speedMps) || speedMps <= 0)
          throw new Error('Enter a positive maximum speed in m/s.');
        const limits = searchWindowLimits(config, speedMps, cpiValue);
        const result = searchWindow(config, rangeKm, speedMps);
        if (limits && !limits.valid)
          throw new Error(`Maximum speed ${speedMps} m/s (±${limits.dopplerMax} Hz) leaves too few delay samples for this frequency, sample rate, and CPI. Lower max speed or raise sample rate.`);
        if (limits && result && result.delayMax > limits.maxDelayBins)
          throw new Error(`Maximum range ${rangeKm} km (${result.delayMax} samples) exceeds the ${limits.maxRangeKm} km (${limits.maxDelayBins}-sample) limit for this frequency, sample rate, and speed. Enter ${limits.maxRangeKm} km or less, lower max speed, or raise sample rate.`);
        const scaleBin = (bin, up) => !limits || limits.sampleRate === limits.captureRate ? bin :
          configProfiles.scaleDelayBin(bin, limits.captureRate, limits.sampleRate, up);
        const rawDelayMin = Number(config.process?.ambiguity?.delayMin ?? 0);
        const maxNegBin = limits ? -limits.maxDelayBins : rawDelayMin;
        const nextDelayMin = limits && result &&
          (Math.abs(scaleBin(rawDelayMin, false)) > limits.maxEffectiveDelayBins || rawDelayMin >= result.delayMax) ?
          Math.min(0, Math.max(maxNegBin, rawDelayMin)) : rawDelayMin;
        if (limits && result) {
          const effSpan = scaleBin(result.delayMax, true) - scaleBin(nextDelayMin, false) + 1;
          if (effSpan < limits.minDelaySpan)
            throw new Error(`Maximum range ${rangeKm} km creates only ${effSpan} delay bins, which is too narrow for the detector guard window (need at least ${limits.minDelaySpan} bins). Increase maximum range.`);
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
        }
        wizardVisited.add(3);
      } else if (wizardStep === 4) {
        wizardVisited.add(4);
      } else {
        const ready = wizardChecks(config, api.receiverProfiles()).slice(0, 5)
          .every(item => item.complete);
        if (!ready) throw new Error('Complete every required setup step before starting the radar.');
        const automatic = wizardAutomatic || recommendedAutomatic();
        api.set(['process','detection','enable'], automatic.detection);
        api.set(['process','tracker','enable'], automatic.tracker);
        api.set(['truth','adsb','enabled'], automatic.adsb);
        if (config.capture?.aircraft_clips)
          api.set(['capture','aircraft_clips','enabled'], automatic.clips);
        const saved = await api.save();
        if (saved === false) throw new Error(api.saveError?.() ||
          'VectorWarp could not apply the completed setup. Cancel to review Settings, then try again.');
        close(false); advance = false;
      }
      if (advance) {
        const saved = await api.saveStep();
        if (saved === false) throw new Error(api.saveError?.() ||
          'This step could not be saved. Correct the highlighted setting and try again.');
        wizardSnapshot = JSON.parse(JSON.stringify(api.getConfig()));
        if (wizardStep === 3) wizardSearchDraft = null;
        wizardStep += 1;
        api.refresh();
      }
      } catch (error) {
        wizardError = error?.message || 'This setup step could not be saved.';
        api.refresh();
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
      if (complete) {
        wizardOpen = true;
        wizardAutomatic = recommendedAutomatic();
        wizardStep = checks.length;
        api.refresh();
        return;
      }
      button.disabled = true; button.textContent = 'Looking for SDR…';
      wizardError = ''; wizardNotice = '';
      try {
        const detected = typeof api.discoverReceivers === 'function' ?
          await api.discoverReceivers() : [];
        if (detected.length === 1) {
          const receiver = detected[0];
          if (receiver.type !== api.getConfig().capture?.device?.type)
            await api.switchReceiver(receiver.type);
          wizardNotice = `${receiver.label || receiver.type} was detected and selected automatically.`;
        } else if (detected.length > 1) {
          wizardNotice = `${detected.length} supported receivers were detected. Choose the one to use.`;
        } else wizardNotice = 'No supported receiver was detected automatically. Choose one to configure manually.';
      } catch (error) {
        wizardNotice = 'Automatic receiver detection was unavailable. You can still choose a receiver manually.';
      }
      wizardOpen = true;
      wizardAutomatic = recommendedAutomatic();
      const refreshedChecks = wizardChecks(api.getConfig(), api.receiverProfiles()).slice(0, 5);
      wizardStep = refreshedChecks.findIndex(item => !item.complete);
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
      receiverHardwareReady, wizardChecks};
})(typeof window !== 'undefined' ? window : globalThis);
