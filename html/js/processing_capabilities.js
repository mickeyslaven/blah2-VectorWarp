(function(root, factory) {
  if (typeof module !== 'undefined' && module.exports) module.exports = factory();
  else root.VectorWarpProcessingCapabilities = factory();
})(typeof globalThis !== 'undefined' ? globalThis : this, function() {
'use strict';

// Adapter facts belong at the input boundary. Algorithm gates consume the
// resulting topology, never a receiver name. Synchronized HackRF inputs do
// not establish the stable inter-channel phase required by coherent fusion.
const ADAPTERS = Object.freeze({
  Kraken: {coherent: true, variableChannels: true, appliedGains: true, mchq: true, maxChannels: 5},
  Cr8: {coherent: true, variableChannels: true, appliedGains: false, mchq: false, maxChannels: 8, experimental: true},
  Usrp: {coherent: true, maxChannels: 2},
  RspDuo: {coherent: true, maxChannels: 2},
  NetworkIQ: {coherent: false, maxChannels: 2},
  HackRF: {coherent: false, maxChannels: 2}
});

// Shared API admission and UI availability predicates. Native qualification
// remains authoritative; these checks keep both clients on the same contract.
function residentReferenceCompatible(topology) {
  const {referenceMode, coherent, referenceChannels, surveillanceChannels, channelCount} = topology;
  const allInputs = channels => channels.length === channelCount &&
    channels.every((channel, index) => channel === index);
  return referenceMode === 'array_eigenbeam' ?
    coherent && allInputs(referenceChannels) && allInputs(surveillanceChannels) :
    referenceMode === 'dedicated' && referenceChannels.length === 1 &&
      surveillanceChannels.length >= 1 && !surveillanceChannels.includes(referenceChannels[0]);
}

function regularSurveillancePolygon(geometry, channels) {
  if (geometry?.shape !== 'regular_polygon') return false;
  const byChannel = new Map((Array.isArray(geometry.elements) ? geometry.elements : [])
    .map(element => [element?.daq_channel, element?.position]));
  const positions = (Array.isArray(channels) ? channels : []).map(channel => byChannel.get(channel));
  if (positions.length < 3 || !positions.every(position => Array.isArray(position) &&
      position.length === 3 && position.every(Number.isFinite))) return false;
  const centre = [0, 1, 2].map(axis =>
    positions.reduce((sum, position) => sum + position[axis], 0) / positions.length);
  const radii = positions.map(position => Math.hypot(position[0] - centre[0], position[1] - centre[1]));
  const angles = positions.map(position => Math.atan2(position[1] - centre[1], position[0] - centre[0]));
  const radius = radii.reduce((sum, value) => sum + value, 0) / radii.length;
  const wrap = angle => Math.atan2(Math.sin(angle), Math.cos(angle));
  const step = wrap(angles[1] - angles[0]), tolerance = Math.max(1e-6, radius * 1e-5);
  return Number.isFinite(radius) && radius > 0 && Math.abs(step) > 1e-5 &&
    Math.abs(wrap(positions.length * step)) <= 1e-5 &&
    positions.every((position, index) => Math.abs(radii[index] - radius) <= tolerance &&
      Math.abs(position[2] - centre[2]) <= tolerance &&
      Math.abs(wrap(angles[index] - angles[0] - index * step)) <= 1e-5 &&
      angles.slice(0, index).every(prior => Math.abs(wrap(angles[index] - prior)) > 1e-5));
}

function processingCapabilities(config) {
  const device = config.capture?.device || {};
  const replay = config.capture?.replay || {};
  const adapter = ADAPTERS[device.type] || {};
  const recorded = replay.state === true && Number.isInteger(replay.channel_count);
  const channelCount = recorded ? replay.channel_count :
    adapter.variableChannels ? device.channel_count : 2;
  const referenceMode = (recorded ? replay.reference_mode : undefined) ??
    config.process?.reference_synthesis?.mode ?? 'dedicated';
  const configuredReferences = recorded ? replay.reference_channels :
    config.process?.reference_synthesis?.channels;
  const referenceChannel = (recorded ? replay.reference_channel :
    adapter.variableChannels ? device.reference_channel : undefined) ??
    (referenceMode === 'dedicated' && Array.isArray(configuredReferences) &&
      configuredReferences.length === 1 ? configuredReferences[0] : 0);
  const maxAllowedChannels = replay.state === true && (recorded || adapter.variableChannels) ?
    8 : (adapter.maxChannels ?? 8);
  const allChannels = Number.isInteger(channelCount) && channelCount >= 2 && channelCount <= maxAllowedChannels ?
    Array.from({length: channelCount}, (_, index) => index) : [];
  const configuredSurveillance = (recorded ? replay.surveillance_channels :
    adapter.variableChannels ? device.surveillance_channels : undefined) ??
    allChannels.filter(channel => referenceMode === 'array_eigenbeam' || channel !== referenceChannel);
  const references = configuredReferences ??
    (referenceMode === 'array_eigenbeam' ? allChannels : [referenceChannel]);
  // Canonical physical-channel order matches the native topology resolver;
  // sorting a copy must not silently mutate the saved configuration.
  const referenceChannels = Array.isArray(references) ? [...references].sort((a, b) => a - b) : references;
  const surveillanceChannels = Array.isArray(configuredSurveillance) ?
    [...configuredSurveillance].sort((a, b) => a - b) : configuredSurveillance;
  const validChannels = values => Array.isArray(values) && values.length > 0 &&
    new Set(values).size === values.length && values.every(channel =>
      Number.isInteger(channel) && channel >= 0 && channel < channelCount);
  const validTopology = allChannels.length > 0 && validChannels(referenceChannels) &&
    validChannels(surveillanceChannels) &&
    Number.isInteger(referenceChannel) && referenceChannel >= 0 && referenceChannel < channelCount &&
    (referenceMode === 'array_eigenbeam' ? referenceChannels.length >= 2 &&
      (recorded || adapter.coherent === true) :
      referenceMode === 'dedicated' && referenceChannels.length === 1 &&
      referenceChannels[0] === referenceChannel &&
      !surveillanceChannels.includes(referenceChannel));
  const coherent = validTopology && (recorded ?
    referenceMode === 'array_eigenbeam' : adapter.coherent === true);
  const geometry = device.array_geometry || {};
  const elements = Array.isArray(geometry.elements) ? geometry.elements : [];
  const positions = new Map(elements.filter(element => element &&
    Number.isInteger(element.daq_channel) && Array.isArray(element.position) &&
    element.position.length === 3 && element.position.every(Number.isFinite))
    .map(element => [element.daq_channel, element.position]));
  const completeGeometry = values => validChannels(values) &&
    new Set(elements.map(element => element?.daq_channel)).size === elements.length &&
    values.every(channel => positions.has(channel)) &&
    values.some(channel => positions.get(channel).some((coordinate, axis) =>
      coordinate !== positions.get(values[0])[axis])) &&
    Number.isFinite(geometry.x_axis_bearing_deg_true);
  const confirmedGeometry = geometry.mapping_confirmed === true &&
    geometry.geometry_confirmed === true && geometry.orientation_confirmed === true;
  const coherentSurveillance = coherent && surveillanceChannels.length >= 2 &&
    referenceMode === 'array_eigenbeam' && referenceChannels.length === surveillanceChannels.length &&
    referenceChannels.every(channel => surveillanceChannels.includes(channel));
  const heimdall = device.heimdall || {};
  const appliedGainMetadata = recorded || adapter.appliedGains === true;
  const appliedGainReason = appliedGainMetadata ? '' :
    'Selected receiver does not report per-channel applied gain metadata.';
  const recordedCoherenceAuthenticated = !recorded || replay.provenance === 'decision-grade';
  const recordedCoherenceReason = recorded && !recordedCoherenceAuthenticated ?
    'Authenticated recorded coherence is required for coherent array processing.' : '';
  const referenceConstruction = {
    available: coherent,
    reason: coherent ? '' : !validTopology ?
      'invalid capture channel topology' : recorded ?
      'recorded input requires declared array_eigenbeam coherence' :
      'the selected receiver does not provide phase-coherent multi-channel input'
  };
  const surveillanceGeometry = completeGeometry(surveillanceChannels);
  const referenceGeometry = completeGeometry(referenceChannels);
  const spatialProcessing = {
    available: coherentSurveillance && recordedCoherenceAuthenticated &&
      surveillanceGeometry && confirmedGeometry,
    reason: !coherentSurveillance ?
      (referenceConstruction.reason ||
        'requires at least two coherent surveillance channels with a matching array reference') :
      recordedCoherenceReason ? recordedCoherenceReason :
      !surveillanceGeometry ? 'requires complete nonzero array geometry and orientation' :
      !confirmedGeometry ? 'requires confirmed channel mapping, geometry, and orientation' : ''
  };
  const temporalCoherence = {
    available: coherent && recordedCoherenceAuthenticated,
    reason: !coherent ? (recorded ?
      'Recorded input does not declare coherent array channels.' :
      referenceConstruction.reason) : recordedCoherenceReason
  };
  const physicalChannelGains = (() => {
    if (device.type === 'Kraken' || (recorded && device.heimdall)) {
      if (heimdall.gain_control !== undefined && heimdall.gain_control !== 'fixed')
        return {available: false, reason: 'requires capture.device.heimdall.gain_control: fixed'};
      const commonFixed = typeof heimdall.gain === 'number' && Number.isFinite(heimdall.gain) &&
        heimdall.gain >= 0 && heimdall.gain <= 50;
      const vectorFixed = Array.isArray(heimdall.channel_gains) &&
        heimdall.channel_gains.length === channelCount &&
        heimdall.channel_gains.every(value => typeof value === 'number' &&
          Number.isFinite(value) && value >= 0 && value <= 50);
      return commonFixed || vectorFixed ? {available: true, reason: ''} :
        {available: false, reason: 'set fixed numeric gain or per-channel gains for every input'};
    }
    if (device.type === 'Cr8') {
      return {available: false,
        reason: 'Dragon Labs CR-8 (libdlcr) does not provide per-channel applied gain readback'};
    }
    if (device.type === 'Usrp') {
      const ok = Array.isArray(device.gain) && device.gain.length === 2 &&
        device.gain.every(value => typeof value === 'number' && Number.isFinite(value) &&
          value >= 0 && value <= 76);
      return ok ? {available: true, reason: ''} :
        {available: false, reason: 'set explicit USRP channel gains (0–76 dB)'};
    }
    if (device.type === 'RspDuo') {
      const manual = Number(device.bandwidthNumber) === 0 &&
        Array.isArray(device.gainReduction) && device.gainReduction.length === 2 &&
        device.gainReduction.every(value => typeof value === 'number' && Number.isFinite(value) &&
          value >= 20 && value <= 59);
      return manual ? {available: true, reason: ''} :
        {available: false, reason: 'disable RSPduo AGC (bandwidthNumber: 0) and set manual gainReduction'};
    }
    return {available: false, reason: 'receiver does not provide fixed coherent channel gains'};
  })();
  return {channelCount, referenceChannel, referenceMode, referenceChannels,
    validTopology,
    surveillanceChannels, coherent, coherentSurveillance, confirmedGeometry,
    surveillanceGeometry, referenceGeometry,
    referenceConstruction, spatialProcessing, physicalChannelGains, temporalCoherence,
    appliedGainMetadata, appliedGainReason,
    liveArray: replay.state !== true && adapter.coherent === true && adapter.variableChannels === true,
    liveMchq: replay.state !== true && adapter.mchq === true &&
      typeof heimdall.host === 'string' && heimdall.host.length > 0 &&
      Number.isInteger(heimdall.port) && heimdall.port > 0 && heimdall.port <= 65535};
}

// Admission facts shared by API refusal and UI availability. Callers retain
// distinct enabled-state checks, diagnostics and dormant-value behavior.
function residentRouteRequired(config) {
  const process = config.process || {};
  return process.surveillance_fusion?.mode === 'noise_whitened_beam_bank' ||
    process.bearing?.enable === true ||
    (process.tracker?.beam_tolerance !== undefined && process.tracker.beam_tolerance !== 4294967295) ||
    process.evidence?.causal_funnel?.enabled === true ||
    config.capture?.replay?.resident_snapshot?.enabled === true;
}
function residentRouteRequested(config) {
  const mode = config.process?.performance?.acceleration ?? 'auto';
  return mode === 'gpu-resident' || (mode === 'auto' && residentRouteRequired(config));
}
function residentCausalHybridEligible(config) {
  const process = config.process || {};
  const mode = process.performance?.acceleration ?? 'auto';
  const tbd = process.detection?.track_before_detect || {};
  return mode === 'auto' &&
    process.surveillance_fusion?.mode === 'noise_whitened_beam_bank' &&
    tbd.phase_coherent === true &&
    tbd.phase_coherent_policy === 'coherent_causal_measured_prior_hybrid_research_v2' &&
    process.bearing?.enable !== true &&
    (process.tracker?.beam_tolerance === undefined || process.tracker.beam_tolerance === 4294967295) &&
    process.evidence?.causal_funnel?.enabled !== true &&
    config.capture?.replay?.resident_snapshot?.enabled !== true;
}
function manifoldRecorderIsActive(config, topology = processingCapabilities(config)) {
  const process = config.process || {};
  const replay = config.capture?.replay || {};
  const recorder = process.bearing?.manifold_recorder;
  const manifoldPort = config.network?.ports?.manifold;
  const autoManifoldActive = (recorder?.enabled === 'auto' || recorder?.enabled === undefined) &&
    replay.state !== true && process.multi_illuminator?.enabled !== true &&
    topology.spatialProcessing.available &&
    ['coherent_beam_bank', 'noise_whitened_beam_bank'].includes(process.surveillance_fusion?.mode) &&
    topology.appliedGainMetadata && topology.physicalChannelGains.available &&
    process.detection?.enable === true && config.truth?.adsb?.enabled === true &&
    Number.isInteger(manifoldPort) && manifoldPort >= 1 && manifoldPort <= 65535;
  return ['on', true].includes(recorder?.enabled) || autoManifoldActive;
}
function residentCanonicalFixedShape(config, topology = processingCapabilities(config)) {
  const process = config.process || {};
  const replay = config.capture?.replay || {};
  const tbd = process.detection?.track_before_detect || {};
  const depth = tbd.enable === true ? (tbd.max_cpis ?? 8) : (process.detection?.integration_cpis ?? 1);
  const mccEnabled = process.multi_illuminator?.enabled === true &&
    process.multi_illuminator?.multi_channel_coherent?.enable === true;
  return residentRouteRequested(config) &&
    !mccEnabled &&
    process.surveillance_fusion?.mode !== 'lcmv_beam_bank' &&
    process.clutter?.enable === true &&
    process.detection?.enable === true &&
    process.tracker?.enable === true &&
    tbd.enable === true && depth === 8 &&
    Number.isInteger(process.tracker?.gpu_capacity) && process.tracker.gpu_capacity > 0 &&
    process.evidence?.causal_funnel?.enabled !== true &&
    replay.resident_snapshot?.enabled !== true &&
    replay.primary_parity !== true &&
    !manifoldRecorderIsActive(config, topology) &&
    process.bearing?.enable !== true &&
    config.save?.map !== true &&
    config.save?.complex_cutout?.state !== true;
}
function liveCanonicalResident(config, topology = processingCapabilities(config)) {
  const process = config.process || {};
  const replay = config.capture?.replay || {};
  const tbd = process.detection?.track_before_detect || {};
  const depth = tbd.enable === true ? (tbd.max_cpis ?? 8) : (process.detection?.integration_cpis ?? 1);
  const mccEnabled = process.multi_illuminator?.enabled === true &&
    process.multi_illuminator?.multi_channel_coherent?.enable === true;
  return replay.state !== true &&
    residentRouteRequested(config) &&
    !mccEnabled &&
    process.surveillance_fusion?.mode !== 'lcmv_beam_bank' &&
    process.clutter?.enable === true &&
    process.detection?.enable === true &&
    process.tracker?.enable === true &&
    Number.isInteger(process.tracker?.gpu_capacity) && process.tracker.gpu_capacity > 0 &&
    depth === 8 &&
    tbd.enable === true &&
    (tbd.phase_coherent !== true ||
      tbd.phase_coherent_policy === 'coherent_fixed_hypothesis_publication_research_v1') &&
    process.evidence?.causal_funnel?.enabled !== true &&
    replay.resident_snapshot?.enabled !== true &&
    !manifoldRecorderIsActive(config, topology) &&
    process.bearing?.enable !== true &&
    config.save?.map !== true &&
    config.save?.complex_cutout?.state !== true;
}
function experimentalSettingSupport(config, topology = processingCapabilities(config)) {
  const process = config.process || {}, multi = process.multi_illuminator?.enabled === true;
  const replay = config.capture?.replay?.state === true;
  const hostFrontend = ['cpu', 'gpu'].includes(process.performance?.acceleration);
  const residentProducts = residentRouteRequested(config) &&
    (process.surveillance_fusion?.mode ?? 'noncoherent') !== 'noncoherent';
  const canonicalResident = liveCanonicalResident(config, topology);
  return {residentProducts, canonicalResident,
    targetProtection: !multi && hostFrontend && topology.spatialProcessing.available &&
      topology.referenceGeometry &&
      process.surveillance_fusion?.mode === 'coherent_beam_bank',
    complexCutout: replay && hostFrontend,
    ridgeBirth: (!residentProducts || canonicalResident) &&
      process.detection?.enable === true && process.tracker?.enable === true};
}

// Waveform knowledge gates only conditioning/reconstruction. Raw measured IQ
// remains usable by the common channelizer for any explicitly described band.
function waveformReferenceCapability({standard, referenceMethod = 'dedicated',
  atscReferenceMode = 'raw', sampleRateHz = null} = {}) {
  const errors = [];
  const atsc1 = ['ATSC', 'ATSC-1.0'].includes(standard);
  const atsc = atsc1 || standard === 'ATSC-3.0';
  const normalizedMode = atscReferenceMode === 'atsc_remod' ? 'atsc_remodulation' : atscReferenceMode;
  if (!['dedicated', 'array_eigenbeam'].includes(referenceMethod))
    errors.push('Synthesized waveform reference is unavailable; select a dedicated physical reference or a qualified array reference with raw IQ.');
  if (!['automatic', 'raw', 'pilot_aided', 'atsc_remodulation'].includes(normalizedMode))
    errors.push('Reference conditioning must be automatic, raw, pilot_aided, or atsc_remodulation.');
  else if (!atsc && normalizedMode !== 'raw')
    errors.push('Reference conditioning requires an ATSC standard unless it is raw.');
  else if (normalizedMode === 'pilot_aided' || normalizedMode === 'atsc_remodulation') {
    if (!atsc1)
      errors.push(`${normalizedMode} requires standard ATSC 1.0; use raw physical reference for ATSC 3.0 (payload demodulation/synthesis is unavailable).`);
    if (referenceMethod === 'array_eigenbeam')
      errors.push(`${normalizedMode} does not support array reference; select raw or a dedicated physical reference.`);
    if (normalizedMode === 'atsc_remodulation' && Number.isFinite(sampleRateHz) && sampleRateHz < 6000000)
      errors.push('atsc_remodulation requires full 6.0 MHz ATSC 1.0 lane bandwidth (output_sample_rate_hz >= 6000000).');
  }
  return {supported: errors.length === 0, errors,
    raw_channelization: ['dedicated', 'array_eigenbeam'].includes(referenceMethod),
    effective_conditioning: normalizedMode === 'automatic' ?
      (atsc1 && referenceMethod === 'dedicated' ? 'pilot_aided' : 'raw') : normalizedMode};
}

return {processingCapabilities, residentReferenceCompatible, regularSurveillancePolygon,
  residentRouteRequired, residentRouteRequested, residentCausalHybridEligible,
  residentCanonicalFixedShape, experimentalSettingSupport, waveformReferenceCapability};
});
