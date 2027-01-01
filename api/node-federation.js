'use strict';

const fs = require('fs');
const path = require('path');
const net = require('net');
const os = require('os');
const http = require('http');
const https = require('https');
const zlib = require('zlib');
const {setMaxListeners} = require('events');
const {geometryCatalog, CooperativeDetectionTracker} = require('./cooperative-detection-tracker');
const {FederatedGeographicFusion} = require('./federated-geographic-fusion');
const {CoherentMultisiteFuser} = require('./coherent-multisite-fuser');
const {compactAssociationPass, expandFederationAssociationPassTransport} =
  require('./evidence-statistics');
const measuredCoverage = require('../html/js/measured_track_coverage');
const {processingCapabilities} = require('../html/js/processing_capabilities');
const {latestCaptureEvidence} = require('./processing-cycle-ledger');
const {GeolocationStatistics} = require('./geolocation-statistics');
const {validateFusionAgainstAdsb} = require('./multi-illuminator-track-fusion');

const HTTP_AGENT = new http.Agent({keepAlive: true, maxSockets: 16, maxFreeSockets: 8,
  timeout: 5000});
const HTTPS_AGENT = new https.Agent({keepAlive: true, maxSockets: 16, maxFreeSockets: 8,
  timeout: 5000});

// This is deliberately an exact path list: adding a GET endpoint requires review.
const READS = new Set(['/api/federation/capabilities', '/api/system/status', '/api/upstream/status', '/api/illuminators/live',
  '/api/map', '/api/map/imagery', '/api/radar/frame', '/api/detection', '/api/tracker', '/api/tracker/fused', '/api/tracker/native',
  '/api/statistics', '/api/live-scorecard', '/api/live-scorecard/provisional',
  '/api/evidence/coherent-fates',
  '/api/live-scorecard/association-basis', '/api/association/passes',
  '/api/recordings', '/api/bearing', '/api/bearing/diagnostic', '/api/array-calibration/status',
  '/api/locations', '/api/timestamp', '/api/timing',
  '/api/presentation/status', '/api/runtime/config', '/api/config/migrations', '/api/adsb', '/api/adsb/status',
  '/api/adsb/delay-doppler', '/api/remote-id', '/api/remote-id/status',
  '/api/remote-id/delay-doppler', '/api/radar/coverage', '/api/federation/cooperative',
  '/api/federation/statistics-summary', '/api/federation/geographic-fusion',
  '/api/federation/coherent-multisite',
  '/api/radar/observations', '/api/radar/coherent-candidates', '/api/live-aircraft-associations',
  '/stash/map', '/stash/detection',
  '/stash/iqdata', '/stash/timing']);
const MAX_BYTES = 16 * 1024 * 1024;
const FEDERATION_ASSOCIATION_MAX_BYTES = 8 * 1024 * 1024;
const FEDERATION_PASSES_MAX_BYTES = 4 * 1024 * 1024;
const MAX_ACTIVE = 8;
const MAX_LIVE_ASSOCIATIONS = 1024;
const COHERENT_SELECTION_STAGES = new Set(['pre_threshold', 'mixed', 'post_cfar', 'none']);

function normalizeProxiedCoherentSnapshot(peerSnapshot) {
  const validStage = value =>
    typeof value === 'string' && COHERENT_SELECTION_STAGES.has(value.trim().toLowerCase()) ?
      value.trim().toLowerCase() : null;
  const combineStages = stages => {
    let hasPre = false;
    let hasPost = false;
    for (const stage of stages) {
      if (stage === 'pre_threshold') hasPre = true;
      else if (stage === 'post_cfar') hasPost = true;
      else if (stage === 'mixed') { hasPre = true; hasPost = true; }
    }
    if (hasPre && hasPost) return 'mixed';
    if (hasPre) return 'pre_threshold';
    if (hasPost) return 'post_cfar';
    return null;
  };
  const explicitStage = validStage(peerSnapshot?.selection_stage);
  const childStages = [
    ...(Array.isArray(peerSnapshot?.tracks) ? peerSnapshot.tracks.map(t => validStage(t?.selection_stage)) : []),
    ...(Array.isArray(peerSnapshot?.hypotheses) ? peerSnapshot.hypotheses.map(h => validStage(h?.selection_stage)) : [])
  ].filter(Boolean);
  const derivedStage = childStages.length ? combineStages(childStages) : null;
  const rawPreCfar = peerSnapshot?.pre_cfar_coherent_fusion === true;

  if (explicitStage !== null) {
    return {
      selection_stage: explicitStage,
      pre_cfar_coherent_fusion: rawPreCfar && (explicitStage === 'pre_threshold' || explicitStage === 'mixed')
    };
  }
  if (derivedStage !== null) {
    return {
      selection_stage: derivedStage,
      pre_cfar_coherent_fusion: rawPreCfar && (derivedStage === 'pre_threshold' || derivedStage === 'mixed')
    };
  }
  if (rawPreCfar) {
    return {selection_stage: 'pre_threshold', pre_cfar_coherent_fusion: true};
  }
  return {selection_stage: 'none', pre_cfar_coherent_fusion: false};
}

const ACTIVE_TRACK_STATES = new Set(['FUSED_ACTIVE', 'FUSED_HORIZONTAL_ACTIVE']);
const COAST_TRACK_STATES = new Set(['FUSED_COASTING', 'FUSED_HORIZONTAL_COASTING']);

function isDisplayableLocalizedTrack(item) {
  if (!item || typeof item !== 'object') return false;
  if (item.qualification?.qualified === false || item.operational_position === false ||
      item.diagnostic_only === true) return false;
  if (ACTIVE_TRACK_STATES.has(item.state)) return true;
  if (COAST_TRACK_STATES.has(item.state) && item.bounded_coast === true) {
    return typeof item.coast_age_seconds === 'number' && Number.isFinite(item.coast_age_seconds) &&
      item.coast_age_seconds >= 0 && item.coast_age_seconds <= 5;
  }
  return false;
}

function isDisplayableActiveTrack(item) {
  return isDisplayableLocalizedTrack(item) && ACTIVE_TRACK_STATES.has(item.state);
}

function hasActiveTracks(value) {
  if (value?.available !== true) return false;
  if (Array.isArray(value.tracks))
    return value.tracks.some(isDisplayableActiveTrack);
  return value?.operational_localization === true || value?.horizontal_localization === true;
}

function hasOperationalTracks(value) {
  if (value?.available !== true) return false;
  if (Array.isArray(value.tracks))
    return value.tracks.some(isDisplayableLocalizedTrack);
  return value?.operational_localization === true || value?.horizontal_localization === true;
}

function hasVerifiedSingleNodeTracks(value) {
  return value?.available === true &&
    (value?.capture_epoch_verified === true || value?.alignment_qualified === true) &&
    (hasOperationalTracks(value) ||
      Array.isArray(value?.tracks) && value.tracks.some(item =>
        item?.state === 'FUSED_CANDIDATE' && item?.clutter_quarantined !== true));
}

function selectFusedTrackerSnapshot({federated = null, localFused = null, peerFused = null} = {}) {
  const federatedContributing = federated?.available === true &&
    federated?.federation?.external_source_contributing === true;
  const fedQualified = federatedContributing && federated?.alignment_qualified === true;
  if (fedQualified && hasActiveTracks(federated)) return federated;
  if (hasVerifiedSingleNodeTracks(localFused) && hasActiveTracks(localFused)) return localFused;
  if (hasVerifiedSingleNodeTracks(peerFused) && hasActiveTracks(peerFused)) return peerFused;
  if (fedQualified && hasOperationalTracks(federated)) return federated;
  if (hasVerifiedSingleNodeTracks(localFused) && hasOperationalTracks(localFused)) return localFused;
  if (hasVerifiedSingleNodeTracks(peerFused) && hasOperationalTracks(peerFused)) return peerFused;
  if (hasVerifiedSingleNodeTracks(localFused)) return localFused;
  if (fedQualified) return federated;
  if (hasVerifiedSingleNodeTracks(peerFused)) return peerFused;
  if (federatedContributing) return federated;
  return localFused || peerFused || (federated?.available === true ? federated : null);
}

function nodeRole(environment = process.env) {
  const role = environment.VECTORWARP_NODE_ROLE || 'radar';
  if (!['radar', 'coordinator'].includes(role)) throw new Error('Invalid VectorWarp node role');
  return role;
}

function nodeCapabilities(config = {}) {
  const multi = config.process?.multi_illuminator;
  const standards = [...new Set((multi?.illuminators || [])
    .filter(item => item?.enabled === true && typeof item.standard === 'string')
    .map(item => item.standard))].sort();
  const resources = ['status', 'runtime-config-summary', 'map', 'detections',
    'tracks', 'cooperative-tracks', 'statistics', 'timing', 'recordings'];
  if (multi?.enabled === true) resources.push('illuminators', 'fused-tracks');
  if (config.process?.bearing?.enable === true) resources.push('bearing');
  if (config.truth?.adsb?.enabled === true) resources.push('adsb');
  if (config.truth?.remote_id?.enabled === true) resources.push('remote-id');
  return {schema: 'vectorwarp-node-capabilities-v1', protocol_version: 1,
    node_role: nodeRole(),
    federation: {read_only: true, aggregate_identity_merge: false,
      mutations_local_only: true},
    resources, receiver: {type: config.capture?.device?.type || null,
      channel_count: config.capture?.device?.channel_count ??
        (config.capture?.device?.type ? processingCapabilities(config).channelCount : null)},
    processing: {multi_illuminator: multi?.enabled === true,
      illuminator_standards: standards,
      atsc_reference_modes: ['automatic', 'raw', 'pilot_aided', 'atsc_remodulation'],
      atsc_replay_reference_modes: ['automatic', 'raw', 'pilot_aided', 'atsc_remodulation'],
      atsc3_reference_modes: ['automatic', 'raw'],
      atsc_decision_directed_available: false,
      fm_hd_reference_available: true,
      ofdm_reference_available: true,
      reference_reconstruction: {
        raw: {status: 'stable', standards: ['*']},
        fm_modulation_aided: {status: 'experimental', live_selectable: true},
        fm_hd_radio: {status: 'live-supported', live_selectable: true,
          backends: ['cpu', 'gpu-resident']},
        atsc_8vsb: {status: 'live-supported', live_selectable: true,
          modes: ['pilot_aided', 'atsc_remodulation'],
          backends: ['cpu', 'gpu-resident'],
          completed_stages: ['heldout-pilot-projection', 'raw-clutter-separation',
            'field-sync', 'viterbi-rs-fec', 'full-8vsb-remodulation',
            'causal-clutter-reference-guard'],
          full_reconstruction_live_selectable: true},
        ofdm_generic: {status: 'opt-in', live_selectable: true,
          backends: ['cpu', 'gpu-resident']},
        atsc3_ofdm: {status: 'experimental-rejected', live_selectable: false,
          required_next_stage: 'qualified-l1-pilot-decision-directed-remodulation'},
        dab_ofdm: {status: 'experimental-planned', live_selectable: false},
        generic_digital: {status: 'experimental-planned', live_selectable: false}
      }},
    sample_rate_hz: config.capture?.fs ?? null,
    center_frequency_hz: config.capture?.fc ?? null};
}

function nodeStatisticsTimeout() {
  return 6000;
}

function registry(filename) {
  if (!filename || !fs.existsSync(filename)) return [];
  const resolved = fs.realpathSync(filename);
  const repo = path.resolve(__dirname, '..');
  if (resolved === repo || resolved.startsWith(repo + path.sep)) throw new Error('Registry must be outside the application tree');
  const stat = fs.statSync(resolved);
  if (!stat.isFile() || (stat.mode & 0o077)) throw new Error('Registry must be a private file');
  const data = JSON.parse(fs.readFileSync(resolved, 'utf8'));
  if (!Array.isArray(data.nodes) || data.nodes.length > 16) throw new Error('Invalid node registry');
  const ids = new Set(['local', 'aggregate']);
  const identities = new Set(ids), origins = new Set();
  return data.nodes.map(node => {
    if (!node || typeof node.id !== 'string' || !/^[a-z0-9][a-z0-9_-]{0,63}$/.test(node.id) || ids.has(node.id) ||
        typeof node.label !== 'string' || !node.label.trim() || node.label.length > 80)
      throw new Error('Invalid node identity');
    ids.add(node.id);
    if (typeof node.expectedIdentity !== 'string' || !/^[a-z0-9][a-z0-9_-]{0,63}$/.test(node.expectedIdentity) ||
        identities.has(node.expectedIdentity)) throw new Error('Expected node identity must be unique and non-reserved');
    identities.add(node.expectedIdentity);
    const url = new URL(node.url);
    if (!['http:', 'https:'].includes(url.protocol) || url.username || url.password ||
        url.pathname !== '/' || url.search || url.hash) throw new Error('Invalid node URL');
    if (origins.has(url.origin)) throw new Error('Node URL must be unique');
    origins.add(url.origin);
    let token = null;
    if (node.tokenFile) {
      if (!path.isAbsolute(node.tokenFile)) throw new Error('Token path must be absolute');
      const tokenPath = fs.realpathSync(node.tokenFile);
      if (tokenPath === repo || tokenPath.startsWith(repo + path.sep)) throw new Error('Token must be outside the application tree');
      const tokenStat = fs.statSync(tokenPath);
      if (!tokenStat.isFile() || (tokenStat.mode & 0o077) || tokenStat.size > 4096) throw new Error('Token file must be private');
      token = fs.readFileSync(tokenPath, 'utf8').trim();
      if (!/^[\x21-\x7e]+$/.test(token)) throw new Error('Invalid token');
    }
    if (node.role !== undefined && !['radar', 'coordinator'].includes(node.role))
      throw new Error('Invalid node role');
    return {id: node.id, label: node.label, origin: url.origin, token, role: node.role || 'radar',
      expectedIdentity: node.expectedIdentity, stored: {...node}};
  });
}

function localNodeOrigin(host, port) {
  const address = String(host || '').trim();
  const family = net.isIP(address);
  const numericPort = Number(port);
  if (!family || !Number.isInteger(numericPort) || numericPort < 1 || numericPort > 65535)
    throw new Error('Enter a local IP address and port');
  if (address.includes('%')) throw new Error('Scoped IPv6 is not supported; use private IPv4 or ULA IPv6');
  const local = family === 4 ? (() => {
    const octets = address.split('.').map(Number);
    return octets[0] === 10 || octets[0] === 127 || octets[0] === 192 && octets[1] === 168 ||
      octets[0] === 172 && octets[1] >= 16 && octets[1] <= 31 ||
      octets[0] === 169 && octets[1] === 254 ||
      octets[0] === 100 && octets[1] >= 64 && octets[1] <= 127;
  })() : /^(?:::1|f[cd][0-9a-f]{2}:|fe[89ab][0-9a-f]:)/i.test(address);
  if (!local) throw new Error('Only private, loopback, link-local, or tailnet IP addresses are allowed');
  return `http://${family === 6 ? `[${address}]` : address}:${numericPort}`;
}

function probeJson(origin, pathname, timeoutMs = 2500, maxBytes = 2 * 1024 * 1024,
    headers = {}, signal = null) {
  if (!Number.isSafeInteger(maxBytes) || maxBytes < 1 || maxBytes > MAX_BYTES)
    return Promise.reject(new Error('Node probe byte limit is invalid'));
  if (signal?.aborted) return Promise.reject(new Error('Node probe aborted'));
  return new Promise((resolve, reject) => {
    let settled = false, size = 0, deadline, request = null, activeResponse = null; const chunks = [];
    const destroyTransport = () => {
      if (activeResponse && !activeResponse.destroyed) activeResponse.destroy();
      if (request && !request.destroyed) request.destroy();
    };
    const onAbort = () => {
      const error = new Error('Node probe aborted');
      destroyTransport();
      finish(error);
    };
    const finish = (error, value) => { if (settled) return; settled = true;
      clearTimeout(deadline);
      if (signal) signal.removeEventListener('abort', onAbort);
      if (error) destroyTransport();
      error ? reject(error) : resolve(value); };
    const target = new URL(pathname, origin);
    request = (target.protocol === 'https:' ? https : http).get(target, {timeout: timeoutMs,
      agent: target.protocol === 'https:' ? HTTPS_AGENT : HTTP_AGENT,
      headers: {Accept: 'application/json', 'Accept-Encoding': 'gzip, identity', ...headers}}, response => {
      activeResponse = response;
      response.on('error', finish);
      if (settled) { destroyTransport(); return; }
      if (response.statusCode !== 200) {
        return finish(new Error(`Node probe returned HTTP ${response.statusCode}`));
      }
      const encoding = String(response.headers['content-encoding'] || '').trim().toLowerCase();
      if (encoding && !['identity', 'gzip', 'x-gzip'].includes(encoding)) {
        return finish(new Error(`Node probe returned unsupported Content-Encoding: ${encoding}`));
      }
      response.on('data', chunk => { size += chunk.length;
        if (size > maxBytes) finish(new Error('Node probe response is too large'));
        else chunks.push(chunk); });
      response.on('end', () => {
        if (settled) return;
        const raw = Buffer.concat(chunks);
        const identity = response.headers['x-vectorwarp-node-id'] || null;
        const parseBody = buffer => {
          try { finish(null, {value: JSON.parse(buffer), identity}); }
          catch (_) { finish(new Error('Node probe returned invalid JSON')); }
        };
        if (encoding === 'gzip' || encoding === 'x-gzip') {
          zlib.gunzip(raw, {maxOutputLength: maxBytes}, (error, decoded) => {
            if (error) return finish(new Error(error.code === 'ERR_BUFFER_TOO_LARGE' ?
              'Node probe response is too large' : 'Node probe returned invalid gzip payload'));
            parseBody(decoded);
          });
          return;
        }
        parseBody(raw);
      });
    });
    request.on('timeout', () => finish(new Error('Node probe timed out')));
    request.on('error', finish);
    if (signal) signal.addEventListener('abort', onAbort, {once: true});
    deadline = setTimeout(() => finish(new Error('Node probe deadline exceeded')),
      timeoutMs);
  });
}

function mergeLiveAircraftAssociations(rows, maximum = MAX_LIVE_ASSOCIATIONS) {
  const byAircraft = new Map();
  const labels = value => [...new Set((Array.isArray(value) ? value : [value])
    .filter(item => typeof item === 'string' && item.trim() && item.trim().length <= 80)
    .map(item => item.trim()))];
  for (const {entry = {}, value} of rows || []) {
    if (!Array.isArray(value?.associations)) continue;
    for (const association of value.associations.slice(0, maximum)) {
      const hex = String(association?.hex || '').trim().toLowerCase();
      const tracked = association?.tracked === true;
      const detected = tracked || association?.detected === true;
      if (!hex || !detected || (!byAircraft.has(hex) && byAircraft.size >= maximum)) continue;
      const current = byAircraft.get(hex) || {hex, flight: '', detected: false, tracked: false,
        channels: new Set(), sources: new Set(), detected_cpis: 0, tracked_cpis: 0, last_at: 0};
      current.detected ||= detected;
      current.tracked ||= tracked;
      current.flight ||= typeof association.flight === 'string' ? association.flight : '';
      current.detected_cpis += Number(association.detected_cpis) || 0;
      current.tracked_cpis += Number(association.tracked_cpis) || 0;
      current.last_at = Math.max(current.last_at, Number(association.last_at) || 0);
      for (const channel of labels(association.channels)) current.channels.add(channel);
      const associationSources = Array.isArray(association.sources) ? association.sources : [];
      for (const source of labels([entry.label, association.source, ...associationSources]))
        current.sources.add(source);
      byAircraft.set(hex, current);
    }
  }
  return [...byAircraft.values()].map(item => ({...item,
    channels: [...item.channels].sort(), sources: [...item.sources].sort()})).sort((left, right) =>
    left.hex.localeCompare(right.hex));
}

async function discoverLocalNode(host, port, label) {
  const origin = localNodeOrigin(host, port);
  const [identityResult, capabilitiesResult, statusResult] = await Promise.all([
    probeJson(origin, '/api/federation/identity'),
    probeJson(origin, '/api/federation/capabilities'),
    probeJson(origin, '/api/system/status?summary=1')]);
  const identity = identityResult.value?.identity;
  if (!/^[a-z0-9][a-z0-9_-]{0,63}$/.test(identity || '') ||
      identity === 'local' || identity === 'aggregate' ||
      identityResult.identity !== identity || capabilitiesResult.identity !== identity ||
      statusResult.identity !== identity)
    throw new Error('The node did not provide one consistent VectorWarp identity');
  if (capabilitiesResult.value?.schema !== 'vectorwarp-node-capabilities-v1' ||
      capabilitiesResult.value.protocol_version !== 1 ||
      !['radar', 'coordinator'].includes(capabilitiesResult.value.node_role) ||
      !Array.isArray(capabilitiesResult.value.resources) ||
      !capabilitiesResult.value.resources.every(resource => typeof resource === 'string') ||
      typeof statusResult.value?.radar !== 'string')
    throw new Error('The address is not a compatible VectorWarp node');
  const cleanLabel = typeof label === 'string' && label.trim() ? label.trim() : identity;
  if (cleanLabel.length > 80) throw new Error('Node label is too long');
  return {id: identity, label: cleanLabel, expectedIdentity: identity, url: origin,
    role: capabilitiesResult.value.node_role === 'coordinator' ? 'coordinator' : 'radar'};
}

function saveRegistry(filename, nodes) {
  const directory = path.dirname(filename);
  fs.mkdirSync(directory, {recursive: true, mode: 0o750});
  const temporary = `${filename}.new`;
  fs.writeFileSync(temporary, JSON.stringify({nodes: nodes.map(node => node.stored || {
    id: node.id, label: node.label, expectedIdentity: node.expectedIdentity, url: node.origin
  })}, null, 2) + '\n', {mode: 0o600});
  fs.chmodSync(temporary, 0o600);
  fs.renameSync(temporary, filename);
}

function defaultRegistryPath(environment = process.env, platform = process.platform,
    home = os.homedir(), uid = typeof process.getuid === 'function' ? process.getuid() : null) {
  if (environment.VECTORWARP_NODE_REGISTRY) return environment.VECTORWARP_NODE_REGISTRY;
  if (platform === 'darwin')
    return path.join(home, 'Library', 'Application Support', 'VectorWarp', 'nodes.json');
  if (platform === 'win32')
    return path.join(environment.APPDATA || path.join(home, 'AppData', 'Roaming'),
      'VectorWarp', 'nodes.json');
  if (uid === 0) return '/etc/vectorwarp/nodes.json';
  return path.join(environment.XDG_CONFIG_HOME || path.join(home, '.config'),
    'vectorwarp', 'nodes.json');
}

function configuredApiPort(config = {}, environment = process.env) {
  const setupPort = Number(environment.BLAH2_SETUP_PORT || 3000);
  const configured = Number(config?.network?.ports?.api);
  return environment.BLAH2_SETUP_PORT ? setupPort :
    Number.isInteger(configured) && configured > 0 && configured <= 65535 ? configured : setupPort;
}

function safeConfig(config) {
  const p = config.process || {}, c = config.capture || {}, t = config.truth || {};
  return {capture: {fs: c.fs, fc: c.fc, replay: {state: c.replay?.state === true}, device: {type: c.device?.type,
    channel_count: c.device?.channel_count, reference_channel: c.device?.reference_channel,
    surveillance_channels: c.device?.surveillance_channels}},
    ...(config.display ? {display: config.display} : {}),
    location: config.location, process: {data: p.data,
      delay_reference_sample_rate_hz: p.delay_reference_sample_rate_hz,
      ambiguity: p.ambiguity, clutter: p.clutter, detection: p.detection,
      tracker: p.tracker, bearing: p.bearing, surveillance_fusion: p.surveillance_fusion,
      multi_illuminator: p.multi_illuminator},
    truth: {adsb: {enabled: t.adsb?.enabled,
      max_position_age: t.adsb?.max_position_age,
      association_lag_cpis: t.adsb?.association_lag_cpis,
      delay_tolerance: t.adsb?.delay_tolerance,
      doppler_tolerance: t.adsb?.doppler_tolerance,
      provisional_event_time_uncertainty_s: t.adsb?.provisional_event_time_uncertainty_s},
      remote_id: {enabled: t.remote_id?.enabled}}};
}

function cooperativeSources(node, config) {
  // Config-only discovery cannot authenticate a remote recording's sites.
  // Replay contributions must use the producer's verified observation bundle.
  if (config?.capture?.replay?.state === true) return [];
  const capture = config?.capture || {}, process = config?.process || {};
  const multi = process.multi_illuminator;
  if (multi?.enabled === true) return (multi.illuminators || [])
    .filter(item => item?.enabled === true).map(item => ({
      key: `${node.id}:${item.id}`, node: node.id, channel: item.id,
      receiver: config?.location?.rx, transmitter: item.transmitter,
      receiver_site_id: config?.location?.rx?.site_id,
      transmitter_site_id: item.transmitter?.site_id ?? item.transmitter_site_id,
      frequency_hz: Number(item.frequency_hz),
      sample_rate_hz: Number(item.output_sample_rate_hz),
      detection_path: `/api/detection?illuminator=${encodeURIComponent(item.id)}`}));
  return [{key: `${node.id}:primary`, node: node.id, channel: 'primary',
    receiver: config?.location?.rx, transmitter: config?.location?.tx,
    receiver_site_id: config?.location?.rx?.site_id,
    transmitter_site_id: config?.location?.tx?.site_id,
    frequency_hz: Number(capture.fc),
    sample_rate_hz: Number(capture.fs),
    detection_path: '/api/detection'}];
}

function compactPass(value) {
  if (!value || typeof value !== 'object') return null;
  const detected = value.detected === true ||
    ['detected_not_tracked', 'tracked'].includes(value.outcome);
  const tracked = value.tracked === true || value.outcome === 'tracked';
  return {...compactAssociationPass(value),
    eligible_cpis: Number(value.eligible_cpis) || (value.eligible === false ? 0 : 3),
    detected_cpis: Number(value.detected_cpis) || (detected ? 3 : 0),
    tracked_cpis: Number(value.tracked_cpis) || (tracked ? 3 : 0),
    eligible: value.eligible !== false, detected, tracked};
}

function compactNodeStatistics(entry, status, timing, scorecard, associationPasses = null) {
  const aggregate = scorecard?.overall_association_statistics;
  const unique = aggregate?.unique_aircraft_passes;
  const lifetime = scorecard?.current_setup_lifetime || {};
  const association = unique ? {eligible: Number(unique.eligible_adsb_passes) || 0,
    detected: Number(unique.detection?.associated_passes) || 0,
    tracked: Number(unique.tracking?.associated_passes) || 0} : aggregate ?
    {eligible: Number(aggregate.eligible_adsb_passes) || 0,
      detected: Number(aggregate.detection?.associated_passes) || 0,
      tracked: Number(aggregate.tracking?.associated_passes) || 0} :
    {eligible: Number(lifetime.eligible_passes) || 0,
      detected: Number(lifetime.detected_passes) || 0,
      tracked: Number(lifetime.tracked_passes) || 0};
  const channelRows = Array.isArray(scorecard?.channels) ? scorecard.channels :
    (Array.isArray(scorecard?.illuminators) ? scorecard.illuminators : []);
  const channels = channelRows.length ? channelRows.map((row, index) => {
    const value = row?.association_statistics || {};
    return {id: row?.identity?.illuminator || row?.selected_channel || `channel-${index + 1}`,
      evaluation_contract_hash: value.evaluation_contract_hash || null,
      evaluation_policy_hash: value.evaluation_policy_hash || null,
      timing_policy: value.timing_policy || scorecard?.timing_policy || null,
      decision_grade: value.decision_grade === true,
      warning: value.warning || null, sensitivity_epoch: value.sensitivity_epoch || null,
      measured_track_basis: row.measured_track_basis,
      operational_track_window: row.operational_track_window,
      measured_track_coverage: row.measured_track_coverage, cpi_exposure: row.cpi_exposure,
      eligible: Number(value.eligible_adsb_passes) || 0,
      detected: Number(value.detection?.associated_passes) || 0,
      tracked: Number(value.tracking?.associated_passes) || 0};
  }) : [{id: 'primary', ...association}];
  const scorecardPasses = channelRows.length ? channelRows.flatMap(row =>
    (row?.passes || row?.recent_scored_passes || row?.recent_finalized_passes || [])
      .map(pass => ({...pass, channel: pass.channel || row?.identity?.illuminator ||
        row?.selected_channel || 'primary'}))) :
    (scorecard?.recent_scored_passes || scorecard?.recent_finalized_passes || []);
  const transportedPasses = associationPasses?.transport ?
    expandFederationAssociationPassTransport(associationPasses.transport) : null;
  const passSources = transportedPasses || (Array.isArray(associationPasses?.passes) ?
    associationPasses.passes : scorecardPasses);
  const passes = passSources.map(compactPass).filter(Boolean);
  const tracking = status?.featureDiagnostics?.trackingPerformance || status?.trackingPerformance || {};
  const evidence = status?.featureDiagnostics?.evidenceStatistics || status?.evidenceHealth || {};
  const cadenceMs = Number(status?.featureDiagnostics?.processing?.configuredCpiMs) || null;
  const rawBacklogMs = Number(timing?.capture_backlog_ms);
  const readyCpis = Number(timing?.capture_queue_ready_cpis);
  // captureBacklogSamples includes the CPI currently being filled on receivers
  // that cannot expose queue occupancy separately (notably Heimdall). That is
  // required acquisition staging, not work waiting for the processor. Prefer
  // the explicit ready-CPI count; otherwise remove one in-flight CPI so all
  // receiver types report the same queued-work definition.
  const queuedBacklogMs = Number.isFinite(readyCpis) && readyCpis >= 0 && cadenceMs > 0 ?
    readyCpis * cadenceMs : Number.isFinite(rawBacklogMs) && cadenceMs > 0 ?
      Math.max(0, rawBacklogMs - cadenceMs) : Number.isFinite(rawBacklogMs) ? rawBacklogMs : null;
  const radarAvailable = status?.processorFresh === true && status?.processor?.state === 'live';
  const capture = latestCaptureEvidence(timing);
  const retired = key => capture &&
    Number.isSafeInteger(Number(capture[key])) ? Number(capture[key]) : null;
  return {id: entry.id, label: entry.label || entry.id, local: entry.local === true,
    role: entry.role === 'coordinator' || status?.node_role === 'coordinator' ? 'coordinator' : 'radar',
    available: radarAvailable, radar: status?.radar || 'unknown', processor_fresh: status?.processorFresh === true,
    config_match: typeof status?.restartRequired === 'boolean' ? !status.restartRequired :
      (status?.configRevision && status?.loadedRevision ?
        status.configRevision === status.loadedRevision : true),
    config_revision: status?.configRevision || null,
    loaded_revision: status?.loadedRevision || null,
    statistics_window: associationPasses?.statistics_window || null,
    timing_policy: associationPasses?.timing_policy || scorecard?.timing_policy || null,
    tracking_status: tracking.status || 'unknown',
    // Preserve the failed lane on the same status read as the aggregate verdict.
    // Input faults and candidate pressure are independent reasons for rejection.
    tracking_failures: (Array.isArray(tracking.channels) ? tracking.channels : [])
      .filter(lane => lane?.excessive === true).map(lane => ({
        channel: lane.channel, timestamp: lane.latest?.timestamp ?? null, samples: lane.samples,
        input: lane.input?.status, rejected: lane.input?.rejected,
        burden: lane.candidateBurden?.status, candidates: lane.rollingMedian?.candidates,
        operational: lane.rollingMedian?.operational
      })),
    evidence_status: evidence.status || 'unknown',
    evidence_errors: (evidence.channels || []).flatMap(channel => channel.errors || []),
    ...(scorecard?.measured_track_basis === undefined ? {} :
      {measured_track_basis: scorecard.measured_track_basis}),
    channels: channels.map(row => ({...row,
      node: entry.id, key: `${entry.id}:${row.id}`})), association, passes,
    timing: {cpi_ms: Number(timing?.cpi) || null,
      cycle_anchor_ns: capture ? timing.cycleEvidence.anchorMonoNs : null,
      completed_cycles: timing?.processingCycle?.processing?.samples ?? null,
      completed_timestamp_ms: timing?.processingCycle?.lastCompletedTimestamp ?? null,
      cycles_over_500_ms: timing?.processingCycle?.processingOver500Ms ?? null,
      maximum_completed_cycle_ms: timing?.processingCycle?.processing?.maximumMs ?? null,
      maximum_completion_interval_ms: timing?.processingCycle?.completion_interval?.maximumMs ?? null,
      cadence_ms: cadenceMs,
      backlog_ms: queuedBacklogMs,
      raw_capture_backlog_ms: Number.isFinite(rawBacklogMs) ? rawBacklogMs : null,
      drops: Array.isArray(timing?.captureDroppedSamples) ? timing.captureDroppedSamples : [],
      retired_cpis: retired('retiredCpis'),
      retired_samples: retired('retiredSamples'),
      acceleration: timing?.acceleration?.active || null}};
}

function deduplicatePasses(nodes) {
  const groups = [];
  const rows = nodes.flatMap(node => (node.passes || []).map(pass => ({node, pass})))
    .filter(({pass}) => String(pass.hex || pass.flight || '').trim() &&
      Number.isFinite(Number(pass.started_at)))
    .sort((left, right) => {
      const identity = String(left.pass.hex || left.pass.flight).trim().toLowerCase()
        .localeCompare(String(right.pass.hex || right.pass.flight).trim().toLowerCase());
      return identity || Number(left.pass.started_at) - Number(right.pass.started_at);
    });
  for (const {node, pass} of rows) {
    const identity = String(pass.hex || pass.flight).trim().toLowerCase();
    const startedAt = Number(pass.started_at);
    const finalizedAt = Number(pass.finalized_at) || startedAt;
    let group = groups.at(-1);
    if (!group || group.identity !== identity || startedAt > group.finalized_at + 30000)
      group = null;
    if (!group) { group = {identity, started_at: startedAt, finalized_at: finalizedAt,
      nodes: [], passes: []}; groups.push(group); }
    group.started_at = Math.min(group.started_at, startedAt);
    group.finalized_at = Math.max(group.finalized_at, finalizedAt);
    group.nodes.push(node.id); group.passes.push(pass);
  }
  return groups.map(group => ({identity: group.identity,
    started_at: Math.min(...group.passes.map(pass => Number(pass.started_at))),
    finalized_at: Math.max(...group.passes.map(pass => Number(pass.finalized_at) || 0)),
    nodes: [...new Set(group.nodes)].sort(),
    channels: [...new Set(group.passes.map(pass => pass.channel).filter(Boolean))].sort(),
    eligible: group.passes.some(pass => pass.eligible === true || pass.eligible_cpis >= 3),
    detected: group.passes.some(pass => pass.detected === true ||
      ['detected_not_tracked', 'tracked'].includes(pass.outcome)),
    tracked: group.passes.some(pass => pass.tracked === true || pass.outcome === 'tracked'),
    provenance: group.passes.map((pass, index) => ({node: group.nodes[index], pass_id: pass.pass_id || null,
      channel: pass.channel || 'primary', site_epoch: pass.site_epoch || null,
      evaluation_contract_hash: pass.evaluation_contract_hash || null,
      evaluation_policy_hash: pass.evaluation_policy_hash || null,
      timing_policy: pass.timing_policy || null, decision_grade: pass.decision_grade === true,
      sensitivity_epoch_id: pass.sensitivity_epoch_id || null,
      sensitivity_epoch_mixed: pass.sensitivity_epoch_mixed === true}))}));
}

function alignNodeStatistics(nodes) {
  const starts = nodes.map(node => Math.min(...(node.passes || [])
    .map(pass => Number(pass.started_at)).filter(Number.isFinite)))
    .filter(Number.isFinite);
  const alignmentPending = nodes.length > 1 && starts.length !== nodes.length;
  const commonStart = !alignmentPending && starts.length === nodes.length ?
    Math.max(...starts) : null;
  return {commonStart, nodes: nodes.map(node => {
    // Never mix one node's retained history with a restarted node that has not
    // finalized its first pass. Publish an explicitly pending, empty common
    // window until every available node supplies an alignment anchor.
    const passes = alignmentPending ? [] : (node.passes || []).filter(pass => commonStart === null ||
      (Number(pass.finalized_at) || Number(pass.started_at) || 0) >= commonStart);
    const channelIds = new Set((node.channels || []).map(channel => channel.id));
    for (const pass of passes) channelIds.add(pass.channel || 'primary');
    const channels = [...channelIds].map(id => {
      const values = passes.filter(pass => (pass.channel || 'primary') === id);
      const eligible = values.filter(pass => pass.eligible === true || pass.eligible_cpis >= 3).length;
      const detected = values.filter(pass => pass.detected === true ||
        ['detected_not_tracked', 'tracked'].includes(pass.outcome)).length;
      const tracked = values.filter(pass => pass.tracked === true || pass.outcome === 'tracked').length;
      return {...(node.channels || []).find(channel => channel.id === id),
        id, eligible, detected, tracked, node: node.id, key: `${node.id}:${id}`};
    });
    const unique = deduplicatePasses([{...node, passes}]).filter(pass => pass.eligible);
    const detected = unique.filter(pass => pass.detected);
    const tracked = detected.filter(pass => pass.tracked);
    return {...node, passes, channels, association: {eligible: unique.length,
      detected: detected.length, tracked: tracked.length}};
  }), alignmentPending};
}

function combineNodeStatistics(nodes, cooperative = null, geolocationStats = null) {
  const radarNodes = nodes.filter(node => node?.role !== 'coordinator');
  const rawAvailable = radarNodes.filter(node => node?.available);
  const alignment = alignNodeStatistics(rawAvailable);
  const available = alignment.nodes;
  const sourceChannels = available.flatMap(node => node.channels || []);
  const channels = sourceChannels.map(({measured_track_basis, ...channel}) => channel);
  const policyCompatible = channels.length > 0 && channels.every(row => /^[0-9a-f]{64}$/.test(row.evaluation_policy_hash || '')) &&
    new Set(channels.map(row => row.evaluation_policy_hash)).size === 1;
  // New compact peers send one exact node-wide union; full/older peers retain
  // per-channel bases. Never add scalar percentages or round sparse intervals.
  let coverage = measuredCoverage.aggregate(available.flatMap(node =>
    node.measured_track_basis === undefined ? (node.channels || []).map(row => row.measured_track_basis) :
      [node.measured_track_basis]));
  if (!coverage.available || !policyCompatible || radarNodes.some(node =>
    !node.available || node.stale || !node.channels?.length)) coverage = {
    ...measuredCoverage.aggregate([]),
    reason: 'Exact coverage unavailable: missing, stale, invalid or incompatible node evidence.'};
  const association = channels.reduce((sum, row) => ({eligible: sum.eligible + row.eligible,
    detected: sum.detected + row.detected, tracked: sum.tracked + row.tracked}),
  {eligible: 0, detected: 0, tracked: 0});
  const uniquePasses = deduplicatePasses(available);
  const eligibleUnique = uniquePasses.filter(pass => pass.eligible);
  const detectedUnique = eligibleUnique.filter(pass => pass.detected);
  const trackedUnique = detectedUnique.filter(pass => pass.tracked);
  const systemWide = {scope: 'all-nodes-all-channels-deduplicated',
    window: 'common-retained-finalized-passes',
    window_started_at: alignment.commonStart,
    alignment_pending: alignment.alignmentPending,
    eligible_adsb_passes: eligibleUnique.length,
    detection: {associated_passes: detectedUnique.length,
      eligible_adsb_passes: eligibleUnique.length,
      yield: eligibleUnique.length ? detectedUnique.length / eligibleUnique.length : null},
    tracking: {associated_passes: trackedUnique.length,
      detected_passes: detectedUnique.length,
      yield: detectedUnique.length ? trackedUnique.length / detectedUnique.length : null,
      tracked_of_eligible_yield: eligibleUnique.length ?
        trackedUnique.length / eligibleUnique.length : null},
    missed_detections: eligibleUnique.length - detectedUnique.length,
    detected_not_tracked: detectedUnique.length - trackedUnique.length,
    passes_complete: uniquePasses.length <= 100,
    passes: uniquePasses.sort((a, b) => b.started_at - a.started_at).slice(0, 100)};
  const cooperativeTracks = cooperative?.available ? cooperative.tracks || [] : [];
  const unhealthy = radarNodes.filter(node => !node?.available || node.stale === true || node.radar !== 'receiving' ||
    node.processor_fresh !== true || node.config_match !== true || node.tracking_status === 'degraded' ||
    node.evidence_status === 'degraded' ||
    (node.timing?.cadence_ms > 0 && node.timing?.cpi_ms > node.timing.cadence_ms * 1.1) ||
    (node.timing?.cadence_ms > 0 && node.timing?.backlog_ms > node.timing.cadence_ms * 1.25));
  return {schema: 'vectorwarp-network-statistics-v1', scope: 'all-nodes',
    updated_at: Date.now(), statistics_window: {basis: 'common-retained-finalized-passes',
      started_at: alignment.commonStart, alignment_pending: alignment.alignmentPending},
    evaluation: {decision_grade: false,
      warning: 'Operational retained-pass observations are not a soak regression acceptance decision.',
      policy_hashes: [...new Set(channels.map(row => row.evaluation_policy_hash).filter(Boolean))],
      policy_compatible: policyCompatible,
      complete_24h_window: available.length > 0 && available.every(node => node.statistics_window?.complete === true),
      mixed_epoch_pass_rows: available.reduce((sum, node) => sum +
        node.passes.filter(pass => pass.sensitivity_epoch_mixed).length, 0)},
    health: {status: unhealthy.length ? 'degraded' : radarNodes.length ? 'healthy' : 'no-radar-nodes',
      nodes_total: radarNodes.length, nodes_available: available.length,
      coordinator_nodes: nodes.filter(node => node?.role === 'coordinator').map(node => node.id),
      unhealthy_nodes: unhealthy.map(node => node?.id).filter(Boolean),
      maximum_cpi_ms: Math.max(0, ...available.map(node => node.timing?.cpi_ms || 0)),
      maximum_backlog_ms: Math.max(0, ...available.map(node => node.timing?.backlog_ms || 0)),
      capture_drops: available.reduce((sum, node) => sum + (node.timing?.drops || []).reduce((a, b) => a + Number(b || 0), 0), 0),
      retired_cpis: available.reduce((sum, node) => sum + Number(node.timing?.retired_cpis || 0), 0),
      retired_samples: available.reduce((sum, node) => sum + Number(node.timing?.retired_samples || 0), 0)},
    channel_opportunities: {...association,
      detection_yield: association.eligible ? association.detected / association.eligible : null,
      tracking_yield: association.detected ? association.tracked / association.detected : null,
      tracked_of_eligible_yield: association.eligible ? association.tracked / association.eligible : null},
    system_wide_unique_passes: systemWide, measured_track_coverage: coverage,
    unique_recent_passes: {eligible: systemWide.eligible_adsb_passes,
      detected: systemWide.detection.associated_passes,
      tracked: systemWide.tracking.associated_passes,
      detection_yield: systemWide.detection.yield,
      tracking_yield: systemWide.tracking.yield,
      passes: systemWide.passes},
    cooperative_tracks: {active: cooperativeTracks.filter(track => track.state === 'COOPERATIVE_ACTIVE').length,
      coasting: cooperativeTracks.filter(track => track.state === 'COOPERATIVE_COASTING').length,
      candidates: cooperativeTracks.filter(track => track.state === 'COOPERATIVE_CANDIDATE').length},
    ...(geolocationStats ? {multichannel_geolocation: geolocationStats} : {}),
    nodes: available.map(({passes, measured_track_basis, ...node}) => ({...node,
      channels: channels.filter(channel => channel.node === node.id), pass_count: passes.length})), channels};
}

function installNodeFederation(app, filename = defaultRegistryPath(),
    {config = {}, onGeolocation = null, getAdsbSnapshot = null, geolocationStateFile = null} = {}) {
  const geolocationStatistics = new GeolocationStatistics({stateFile: geolocationStateFile});
  let adsbValidationInFlight = false;
  let nodes = registry(filename);
  const hostnameIdentity = os.hostname().toLowerCase().replace(/[^a-z0-9_-]+/g, '-')
    .replace(/^-+|-+$/g, '').slice(0, 32);
  const identity = process.env.VECTORWARP_NODE_ID || hostnameIdentity || 'vectorwarp-node';
  const localLabel = process.env.VECTORWARP_NODE_LABEL || 'Local';
  const localRole = nodeRole();
  if (!/^[a-z0-9][a-z0-9_-]{0,63}$/.test(identity) || ['local', 'aggregate'].includes(identity))
    throw new Error('Invalid node identity');
  if (nodes.some(node => node.id === identity || node.expectedIdentity === identity))
    throw new Error('Node registry conflicts with the local identity');
  const trackerConfig = config?.process?.tracker || {};
  let cooperativeTracker = new CooperativeDetectionTracker({
    cpiSeconds: Number(config?.process?.data?.cpi) || .5,
    m: Number(trackerConfig?.initiate?.M) || 4,
    n: Number(trackerConfig?.initiate?.N) || 6,
    deleteAfter: Number(trackerConfig?.delete) || 3,
    maximumAccelerationHzS: Number(trackerConfig?.initiate?.maxAcc) || 10,
    coLocationRadiusM: Number(process.env.VECTORWARP_COOPERATIVE_COLOCATION_M) || 100
  });
  const geographicFusion = new FederatedGeographicFusion(config, {
    coLocationRadiusM: Number(process.env.VECTORWARP_GEOGRAPHIC_COLOCATION_M) || 5});
  // Kiosk-safe coordinator rule: coordinators never run CoherentMultisiteFuser locally;
  // they proxy/select the freshest result from peer radar nodes instead.
  const coherentMultisiteFuser = localRole === 'radar' ? new CoherentMultisiteFuser(config, {
    coLocationRadiusM: Number(process.env.VECTORWARP_COOPERATIVE_COLOCATION_M) || 100}) : null;
  let registryGeneration = 0;
  let stopped = false;
  const shutdownController = new AbortController();
  if (typeof setMaxListeners === 'function') setMaxListeners(0, shutdownController.signal);
  let verifiedPeerFused = null;
  let peerCoherentMultisite = null;
  let peerCoherentMultisitePromise = null;
  let coherentBusy = false;
  const externalBearingStats = {
    enabled: false,
    file: '',
    writes: 0,
    non_empty_writes: 0,
    rows_written: 0,
    write_errors: 0,
    last_write_at: null,
    last_non_empty_at: null,
    last_sample: null,
  };
  let coherentPromise = null;
  const cooperativeConfigCache = new Map([[identity, {value: config, updatedAt: Date.now()}]]);
  let cooperativeBusy = false, cooperativeLastPollAt = null, cooperativeLastError = null;
  let networkStatisticsCache = null, networkStatisticsCacheAt = 0;
  let networkStatisticsPromise = null;
  const networkNodeStatisticsCache = new Map();
  let liveAssociationCache = null, liveAssociationCacheAt = 0;
  let liveAssociationPromise = null;
  let cooperativeTotalSourceCount = 0, cooperativeSourceCount = 0, cooperativeAvailableSources = 0;
  function replaceNodes(updated) {
    saveRegistry(filename, updated);
    registryGeneration += 1;
    nodes = updated;
    cooperativeConfigCache.clear();
    cooperativeConfigCache.set(identity, {value: config, updatedAt: Date.now()});
    networkNodeStatisticsCache.clear();
    networkStatisticsCache = liveAssociationCache = null;
    networkStatisticsPromise = liveAssociationPromise = null;
    cooperativeTracker = new CooperativeDetectionTracker(cooperativeTracker.options);
    geographicFusion.reset();
    coherentMultisiteFuser?.reset();
    verifiedPeerFused = null;
    peerCoherentMultisite = null;
    peerCoherentMultisitePromise = null;
    coherentPromise = null;
    coherentBusy = false;
    cooperativeLastPollAt = cooperativeLastError = null;
    cooperativeTotalSourceCount = cooperativeSourceCount = cooperativeAvailableSources = 0;
  }
  const configuredBindAddress = net.isIP(config?.network?.ip || '') ? config.network.ip : '0.0.0.0';
  const localAddress = configuredBindAddress === '0.0.0.0' ? '127.0.0.1' :
    configuredBindAddress === '::' ? '::1' : configuredBindAddress;
  const localOrigin = `http://${net.isIP(localAddress) === 6 ? `[${localAddress}]` : localAddress}:${configuredApiPort(config)}`;
  const cooperativeEntries = () => [{id: identity, label: localLabel,
    expectedIdentity: identity, origin: localOrigin, local: true, role: localRole}, ...nodes.map(node => ({id: node.id,
    label: node.label, expectedIdentity: node.expectedIdentity, origin: node.origin, token: node.token,
    local: false, role: node.role || 'radar'}))];
  async function cooperativeRead(entry, pathname, timeoutMs = 900,
      maxBytes = 2 * 1024 * 1024) {
    const result = await probeJson(entry.origin, pathname, timeoutMs, maxBytes,
      entry.token ? {Authorization: `Bearer ${entry.token}`} : {},
      shutdownController.signal);
    if (result.identity !== entry.expectedIdentity) throw new Error(`Node identity mismatch: ${entry.id}`);
    return result.value;
  }
  async function cooperativeConfig(entry) {
    const cached = cooperativeConfigCache.get(entry.id);
    if (cached && (entry.local || Date.now() - cached.updatedAt < 60000)) return cached.value;
    const membership = nodes;
    const generation = registryGeneration;
    const value = await cooperativeRead(entry, '/api/runtime/config', 1500);
    if (!stopped && generation === registryGeneration && membership === nodes)
      cooperativeConfigCache.set(entry.id, {value, updatedAt: Date.now()});
    return value;
  }
  async function fetchPeerCoherentMultisite(membership, generation, remotePeers = null) {
    const peers = remotePeers ||
      cooperativeEntries().filter(entry => !entry.local && entry.role !== 'coordinator');
    const peerResults = (await Promise.all(peers.map(async entry => {
      try {
        const value = await cooperativeRead(entry, '/api/federation/coherent-multisite', 1200);
        if (value?.schema === 'vectorwarp-coherent-multisite-fusion-v1')
          return {node: entry.id, value, receivedAt: Date.now()};
      } catch (_) {}
      return null;
    }))).filter(Boolean);
    if (stopped || generation !== registryGeneration || membership !== nodes)
      return {staleRegistry: true, result: null};
    const activeCount = item => (Array.isArray(item.value.tracks) ? item.value.tracks : [])
      .filter(track => track?.state === 'COHERENT_MULTISITE_ACTIVE').length;
    peerResults.sort((left, right) =>
      Number(right.value.available === true) - Number(left.value.available === true) ||
      activeCount(right) - activeCount(left) ||
      (right.value.tracks?.length || 0) - (left.value.tracks?.length || 0) ||
      (Number(right.value.timestamp) || 0) - (Number(left.value.timestamp) || 0) ||
      right.receivedAt - left.receivedAt);
    if (!peerResults.length) return {staleRegistry: false, result: null};
    const best = peerResults[0];
    const provenance = normalizeProxiedCoherentSnapshot(best.value);
    return {
      staleRegistry: false,
      result: {
        receivedAt: best.receivedAt,
        value: {
          ...best.value,
          node_role: 'coordinator',
          local_fusion_executed: false,
          federation_proxied: true,
          federation_source_node: best.node,
          adsb_used_by_solver: false,
          ...provenance
        }
      }
    };
  }
  function startPeerCoherentMultisiteFetch(membership, generation, remotePeers = null) {
    if (stopped || generation !== registryGeneration || membership !== nodes)
      return Promise.resolve({staleRegistry: true, result: null});
    if (peerCoherentMultisitePromise) return peerCoherentMultisitePromise;
    coherentBusy = true;
    const task = (async () => {
      try {
        const fetched = await fetchPeerCoherentMultisite(membership, generation, remotePeers);
        if (stopped || fetched.staleRegistry || generation !== registryGeneration || membership !== nodes)
          return {staleRegistry: true, result: null};
        if (fetched.result) peerCoherentMultisite = fetched.result;
        return fetched;
      } catch (_) {
        return {staleRegistry: stopped || generation !== registryGeneration || membership !== nodes,
          result: null};
      } finally {
        if (peerCoherentMultisitePromise === task) {
          peerCoherentMultisitePromise = null;
          coherentBusy = false;
        }
      }
    })();
    peerCoherentMultisitePromise = task;
    return task;
  }
  function triggerCoherentRefresh(entries, membership, generation) {
    if (stopped || generation !== registryGeneration || membership !== nodes) return;
    if (localRole === 'coordinator') {
      if (coherentBusy || peerCoherentMultisitePromise) return;
      const remotePeers = entries.filter(entry => !entry.local);
      startPeerCoherentMultisiteFetch(membership, generation, remotePeers);
      return;
    }
    if (!coherentMultisiteFuser || coherentBusy || coherentPromise) return;
    coherentBusy = true;
    const task = (async () => {
      try {
        const coherentBundles = (await Promise.all(entries.map(async entry => {
          try {
            const value = await cooperativeRead(entry, '/api/radar/coherent-candidates', 1500);
            return value?.schema === 'vectorwarp-coherent-candidates-v1' &&
              value?.node_id === entry.expectedIdentity ?
              {...value, federation_peer_id: entry.expectedIdentity} : null;
          } catch (_) { return null; }
        }))).filter(Boolean);
        if (stopped || generation !== registryGeneration || membership !== nodes) return;
        if (coherentBundles.length) coherentMultisiteFuser.update(coherentBundles);
      } catch (_) {
        // Coherent candidate refresh is fault-isolated from legacy federation polling.
      } finally {
        if (coherentPromise === task) {
          coherentPromise = null;
          coherentBusy = false;
        }
      }
    })();
    coherentPromise = task;
  }
  async function cooperativeTick() {
    if (stopped || cooperativeBusy) return;
    cooperativeBusy = true;
    const membership = nodes;
    const generation = registryGeneration;
    try {
      const entries = cooperativeEntries().filter(entry => entry.role !== 'coordinator');
      const configurations = await Promise.all(entries.map(async entry => {
        try { return {entry, config: await cooperativeConfig(entry)}; }
        catch (_) { return {entry, config: null}; }
      }));
      if (stopped || generation !== registryGeneration || membership !== nodes) return;
      const observationBundles = (await Promise.all(entries.map(async entry => {
        try {
          const requestStartedAt = Date.now();
          const value = await cooperativeRead(entry, '/api/radar/observations', 1500);
          const receivedAt = Date.now();
          return value?.node_id === entry.expectedIdentity ? {...value,
            federation_transport: {request_started_at: requestStartedAt, received_at: receivedAt},
            federation_local: entry.local === true} : null;
        }
        catch (_) { return null; }
      }))).filter(Boolean);
      if (stopped || generation !== registryGeneration || membership !== nodes) return;
      const fedGeo = geographicFusion.update(observationBundles);
      const mccCfg = config?.process?.multi_illuminator?.multi_channel_coherent;
      const extBearingFile = String(mccCfg?.external_bearing_cue_file || '').trim();
      const extAllowedRoot = extBearingFile.startsWith('/tmp/') || extBearingFile.startsWith('/var/tmp/') || extBearingFile.startsWith('/run/') || extBearingFile.startsWith('/var/lib/vectorwarp/recordings/');
      const extBaseName = extBearingFile ? path.basename(extBearingFile).toLowerCase() : '';
      const extProtected = new Set(['nodes.json', 'config.json', 'geolocation-statistics.json', 'federated-geolocation-statistics.json', 'health-watchdog.json']);
      const extCollidesEvidence = extBaseName.startsWith('evidence-statistics');
      const extCollidesRegistry = extBearingFile && filename && path.resolve(extBearingFile) === path.resolve(filename);
      const extBearingActive = Boolean(mccCfg?.cross_tower_two_tower_bearing_cueing === true &&
          extBearingFile && extAllowedRoot && !extBearingFile.includes('..') && extBearingFile.endsWith('.json') &&
          !extCollidesRegistry && !extProtected.has(extBaseName) && !extCollidesEvidence);
      externalBearingStats.enabled = extBearingActive;
      externalBearingStats.file = extBearingActive ? extBearingFile : '';
      if (extBearingActive) {
        const nowMs = Date.now();
        // H9: Honor geographic fusion provenance per-lane — never suppress a healthy channel because a sibling lane was stale.
        const rejectedSourceKeys = new Set([...(fedGeo?.federation?.rejected_sources || []), ...(fedGeo?.federation?.rejected || [])].map(r => String(r?.source || '')));
        const freshBearings = [];
        for (const b of observationBundles) {
          if (!b || b.federation_local === true || !Array.isArray(b.bearings)) continue;
          if (b.geographic_provenance?.replay === true || b.geographic_provenance?.available === false) continue;
          if (b.node_id && rejectedSourceKeys.has(String(b.node_id))) continue;
          const rxAt = Number(b.federation_transport?.received_at);
          const sentAt = Number(b.federation_transport?.request_started_at ?? b.federation_transport?.sent_at);
          const genAt = Number(b.generated_at);
          // H10: Require finite generated_at and use request/response midpoint (same clock translation as geographic fusion).
          if (!Number.isFinite(rxAt) || rxAt <= 0 || !Number.isFinite(genAt) || genAt <= 0) continue;
          const midAt = (Number.isFinite(sentAt) && sentAt > 0 && sentAt <= rxAt) ? 0.5 * (sentAt + rxAt) : rxAt;
          for (const row of b.bearings) {
            if (!row || row.calibrated !== true || row.resolved !== true) continue;
            const rowLane = row.lane_id ?? row.illuminator ?? row.channel_id ?? 'primary';
            if (b.node_id && rejectedSourceKeys.has(`${b.node_id}:${rowLane}`)) continue;
            if (!row.receiver || !Number.isFinite(Number(row.receiver.latitude)) ||
                !Number.isFinite(Number(row.receiver.longitude)) || !Number.isFinite(Number(row.receiver.altitude)) ||
                Math.abs(Number(row.receiver.latitude)) > 90 || Math.abs(Number(row.receiver.longitude)) > 180) continue;
            const hasRowTs = row.timestamp_ms !== null && row.timestamp_ms !== undefined && row.timestamp_ms !== '' &&
              Number.isFinite(Number(row.timestamp_ms)) && Number(row.timestamp_ms) > 0;
            if (!hasRowTs) continue;
            const rawTs = Number(row.timestamp_ms);
            const sourceAge = genAt - rawTs;
            if (sourceAge < -250 || sourceAge > 3000) continue;
            const localTs = Math.round(midAt - Math.max(0, sourceAge));
            if ((nowMs - localTs) > 3000 || (localTs - nowMs) > 250) continue;
            freshBearings.push({
              ...row,
              node_id: b.node_id,
              replay: false,
              server_session_id: b.server_session_id || null,
              source_timestamp_ms: rawTs,
              timestamp_ms: localTs,
            });
          }
        }
        // M9: Bound exported rows so file never exceeds native 256 KiB read limit.
        if (freshBearings.length > 64) {
          freshBearings.sort((a, b) => (Number(a.uncertainty_deg) || 99) - (Number(b.uncertainty_deg) || 99));
          freshBearings.length = 64;
        }
        try {
          const fsMod = require('fs');
          const cryptoMod = require('crypto');
          const tmpPath = `${extBearingFile}.tmp.${process.pid}.${cryptoMod.randomBytes(6).toString('hex')}`;
          const flags = fsMod.constants.O_CREAT | fsMod.constants.O_EXCL | fsMod.constants.O_WRONLY |
            (fsMod.constants.O_NOFOLLOW || 0);
          const fd = fsMod.openSync(tmpPath, flags, 0o640);
          // M9: Enforce both row cap and byte cap (<200 KiB) so payload never exceeds native 256 KiB reader ceiling.
          let payload = JSON.stringify({schema_version: 1, timestamp_ms: nowMs, bearings: freshBearings});
          while (Buffer.byteLength(payload, 'utf8') > 200000 && freshBearings.length > 0) {
            freshBearings.pop();
            payload = JSON.stringify({schema_version: 1, timestamp_ms: nowMs, bearings: freshBearings});
          }
          try {
            fsMod.writeFileSync(fd, payload);
          } finally {
            fsMod.closeSync(fd);
          }
          fsMod.renameSync(tmpPath, extBearingFile);
          externalBearingStats.writes += 1;
          externalBearingStats.last_write_at = nowMs;
          if (freshBearings.length > 0) {
            externalBearingStats.non_empty_writes += 1;
            externalBearingStats.rows_written += freshBearings.length;
            externalBearingStats.last_non_empty_at = nowMs;
            const s = freshBearings[0];
            externalBearingStats.last_sample = {
              node_id: s.node_id || null,
              track_id: s.track_id || null,
              bearing_deg_true: Number(s.bearing_deg_true),
              uncertainty_deg: Number(s.uncertainty_deg),
              timestamp_ms: s.timestamp_ms,
            };
          }
        } catch (err) {
          externalBearingStats.write_errors += 1;
          if (process.env.VECTORWARP_DEBUG_FEDERATION) console.warn('[federation] external bearing write failed:', err?.message || err);
        }
      }
      if (typeof onGeolocation === 'function' && fedGeo?.available && Array.isArray(fedGeo.tracks) && fedGeo.tracks.length) {
        onGeolocation({timestamp: fedGeo.timestamp || Date.now(), source: 'federated_3d', tracks: fedGeo.tracks});
      }
      if (fedGeo?.available) {
        const recordedAt = Date.now();
        const isNewFrame = geolocationStatistics.record(fedGeo, null, recordedAt);
        const hasActive = (fedGeo.tracks || []).some(t => t.state === 'FUSED_ACTIVE' || t.state === 'FUSED_HORIZONTAL_ACTIVE');
        if (isNewFrame && hasActive && typeof getAdsbSnapshot === 'function' && !adsbValidationInFlight) {
          adsbValidationInFlight = true;
          const snapGen = generation, snapGeo = fedGeo;
          let timer = null;
          const cpiMs = Number.isFinite(config?.process?.data?.cpi) ? Math.max(1, config.process.data.cpi * 1000) : 500;
          const lagCpis = Number.isInteger(config?.truth?.adsb?.association_lag_cpis) ?
            Math.max(0, Math.min(8, config.truth.adsb.association_lag_cpis)) : 0;
          const adsbTimeoutMs = Math.max(2000, lagCpis * cpiMs + 1500);
          Promise.race([
            Promise.resolve(getAdsbSnapshot(snapGeo.validation_timestamp ?? snapGeo.timestamp)),
            new Promise(resolve => { timer = setTimeout(() => resolve(null), adsbTimeoutMs); timer.unref?.(); }),
          ]).then(truth => {
            if (stopped || snapGen !== registryGeneration || !truth) return;
            const adsbVal = validateFusionAgainstAdsb(snapGeo, truth);
            geolocationStatistics.recordValidation(adsbVal, recordedAt);
          }).catch(() => {}).finally(() => {
            if (timer) clearTimeout(timer);
            adsbValidationInFlight = false;
          });
        }
      }
      if (localRole === 'coordinator') {
        const remotePeers = entries.filter(entry => !entry.local);
        const peerResults = (await Promise.all(remotePeers.map(async entry => {
          try {
            const value = await cooperativeRead(entry, '/api/tracker/fused', 1200);
            const coordinatorReplay = config?.capture?.replay?.state === true;
            const hasExplicitProvenance = typeof value?.replay === 'boolean' ||
              typeof value?.geographic_provenance?.replay === 'boolean' ||
              typeof value?.geographic_provenance?.mode === 'string';
            const peerReplay = value?.replay === true || value?.geographic_provenance?.replay === true ||
              value?.geographic_provenance?.mode === 'replay';
            if (value?.available === true && hasExplicitProvenance && peerReplay === coordinatorReplay &&
                (value?.capture_epoch_verified === true || value?.alignment_qualified === true))
              return {node: entry.id, value, receivedAt: Date.now()};
          } catch (_) {}
          return null;
        }))).filter(Boolean);
        if (stopped || generation !== registryGeneration || membership !== nodes) return;
        peerResults.sort((left, right) =>
          Number(hasActiveTracks(right.value)) - Number(hasActiveTracks(left.value)) ||
          Number(hasOperationalTracks(right.value)) - Number(hasOperationalTracks(left.value)) ||
          Number(right.value.operational_localization === true) -
            Number(left.value.operational_localization === true) ||
          Number(right.value.horizontal_localization === true) -
            Number(left.value.horizontal_localization === true) ||
          ((right.value.tracks || []).filter(isDisplayableLocalizedTrack).length) -
            ((left.value.tracks || []).filter(isDisplayableLocalizedTrack).length) ||
          (Number(right.value.timestamp) || 0) - (Number(left.value.timestamp) || 0));
        if (peerResults.length) {
          const best = peerResults[0];
          verifiedPeerFused = {receivedAt: best.receivedAt,
            value: {...best.value, federation_source_node: best.node}};
        }
        triggerCoherentRefresh(entries, membership, generation);
      } else if (coherentMultisiteFuser) {
        triggerCoherentRefresh(entries, membership, generation);
      }
      const configuredSources = configurations.flatMap(({entry, config: value}) => value ?
        cooperativeSources(entry, value).map(source => ({...source, origin: entry.origin,
          expectedIdentity: entry.expectedIdentity, token: entry.token})) : []);
      cooperativeTotalSourceCount = configuredSources.length;
      const catalog = geometryCatalog(configuredSources,
        Number(process.env.VECTORWARP_COOPERATIVE_COLOCATION_M) || 100);
      const nodesByGeometry = new Map();
      for (const source of configuredSources) {
        const geometry = catalog.get(source.key);
        if (!geometry) continue;
        if (!nodesByGeometry.has(geometry)) nodesByGeometry.set(geometry, new Set());
        nodesByGeometry.get(geometry).add(source.node);
      }
      // Raw bins can cooperate only when another physical node observes the
      // same receiver/transmitter geometry. Distinct geometry goes through the
      // geographic solver instead of being silently mixed here.
      const sources = configuredSources.filter(source =>
        (nodesByGeometry.get(catalog.get(source.key))?.size || 0) >= 2);
      cooperativeSourceCount = sources.length;
      const frames = (await Promise.all(sources.map(async source => {
        try {
          const value = await cooperativeRead({id: source.node, origin: source.origin,
            expectedIdentity: source.expectedIdentity, token: source.token}, source.detection_path);
          return {source: source.key, frame: value};
        } catch (_) { return null; }
      }))).filter(Boolean);
      if (stopped || generation !== registryGeneration || membership !== nodes) return;
      cooperativeAvailableSources = frames.length;
      if (frames.length) cooperativeTracker.update(sources, frames);
      cooperativeLastPollAt = Date.now(); cooperativeLastError = null;
    } catch (error) {
      if (!stopped && generation === registryGeneration && membership === nodes) {
        cooperativeLastPollAt = Date.now(); cooperativeLastError = error.message;
      }
    } finally { cooperativeBusy = false; }
  }
  app.use((_req, res, next) => { if (identity) res.set('X-VectorWarp-Node-Id', identity); next(); });
  app.get('/api/federation/identity', (_req, res) => res.json({identity: identity || null,
    label: localLabel}));
  app.get('/api/federation/capabilities', (_req, res) => res.json(nodeCapabilities(config)));
  let active = 0;
  let discoveries = 0;
  app.get('/api/federation/nodes', (_req, res) => res.json({local_only: true, nodes: [
    {id: 'local', identity: identity || null, label: localLabel, local: true, role: localRole},
    ...nodes.map(({id, expectedIdentity, label, role}) =>
      ({id, identity: expectedIdentity, label, local: false, role}))]}));
  app.get('/api/federation/cooperative', (_req, res) => res.json({
    ...cooperativeTracker.snapshot(), coordinator: identity,
    polling: {last_poll_at: cooperativeLastPollAt, busy: cooperativeBusy,
      coherent_busy: coherentBusy,
      total_sources: cooperativeTotalSourceCount, shared_geometry_sources: cooperativeSourceCount,
      available_sources: cooperativeAvailableSources,
      error: cooperativeLastError}}));
  app.get('/api/federation/geographic-fusion', (_req, res) =>
    res.json(geographicFusion.snapshot()));
  app.get('/api/federation/coherent-multisite', async (_req, res) => {
    if (localRole === 'radar') {
      return res.json({
        ...coherentMultisiteFuser.snapshot(),
        node_role: 'radar',
        local_fusion_executed: true,
        federation_proxied: false
      });
    }
    const membership = nodes;
    const generation = registryGeneration;
    if (peerCoherentMultisite && Date.now() - peerCoherentMultisite.receivedAt < 750) {
      return res.json(peerCoherentMultisite.value);
    }
    const fetched = await startPeerCoherentMultisiteFetch(membership, generation);
    if (fetched.staleRegistry || generation !== registryGeneration || membership !== nodes) {
      return res.status(409).json({error: 'Node registry changed; retry the request'});
    }
    if (fetched.result) {
      return res.json(fetched.result.value);
    }
    return res.json({
      schema: 'vectorwarp-coherent-multisite-fusion-v1',
      available: false,
      node_role: 'coordinator',
      local_fusion_executed: false,
      federation_proxied: true,
      adsb_used_by_solver: false,
      selection_stage: 'none',
      pre_cfar_coherent_fusion: false,
      reason: 'No peer radar node returned a coherent multi-site fusion snapshot.',
      distinct_transmitter_sites: 0,
      tracks: [],
      hypotheses: []
    });
  });
  app.get('/api/federation/live-aircraft-associations', async (_req, res) => {
    const membership = nodes;
    let pending;
    try {
      if (liveAssociationCache && Date.now() - liveAssociationCacheAt < 750)
        return res.json(liveAssociationCache);
      if (!liveAssociationPromise) liveAssociationPromise = (async () => {
        const rows = await Promise.all(cooperativeEntries().map(async entry => {
          if (entry.role === 'coordinator') return null;
          try {
            const [status, value] = await Promise.all([
              cooperativeRead(entry, '/api/system/status?summary=1', 1500, 512 * 1024),
              cooperativeRead(entry, '/api/live-aircraft-associations', 1500, 512 * 1024)]);
            // The evidence owner intentionally retains active-pass history
            // across stops. A fresh wrapper timestamp cannot make those
            // historical detected/tracked flags current live evidence.
            if (status?.processorFresh !== true || status?.processor?.state !== 'live') return null;
            return {entry, value};
          }
          catch (_) { return null; }
        }));
        return {schema: 'vectorwarp-federated-live-aircraft-associations-v1', timestamp: Date.now(),
          associations: mergeLiveAircraftAssociations(rows.filter(Boolean))};
      })();
      pending = liveAssociationPromise;
      const value = await pending;
      if (membership !== nodes) return res.status(409).json({error: 'Node registry changed; retry the request'});
      liveAssociationCache = value;
      liveAssociationCacheAt = Date.now();
      res.json(liveAssociationCache);
    } finally { if (pending === liveAssociationPromise) liveAssociationPromise = null; }
  });
  app.get(localRole === 'coordinator' ? ['/api/statistics', '/api/federation/statistics-summary'] :
    '/api/federation/statistics-summary', async (_req, res) => {
    const membership = nodes;
    let pending;
    try {
      if (networkStatisticsCache && Date.now() - networkStatisticsCacheAt < 5000)
        return res.json(networkStatisticsCache);
      if (!networkStatisticsPromise) networkStatisticsPromise = (async () => {
        const rows = await Promise.all(cooperativeEntries().map(async entry => {
          if (entry.role === 'coordinator') return {id: entry.id, label: entry.label,
            role: 'coordinator', local: entry.local, available: false, channels: [], passes: []};
          try {
            // A busy radar host can serialize large local and peer pass
            // snapshots after an OOM/restart. Their callbacks share this event
            // loop, so keep this refresh bounded without falsely removing a
            // healthy node. Discovery and ordinary health probes stay strict.
            const timeoutMs = nodeStatisticsTimeout(entry);
            const [status, timing, scorecard, associationPasses] = await Promise.all([
              cooperativeRead(entry, '/api/system/status', timeoutMs),
              cooperativeRead(entry, '/api/timing', timeoutMs),
              cooperativeRead(entry,
                '/api/live-scorecard/association-basis?timing=provisional&compact=true',
                timeoutMs, FEDERATION_ASSOCIATION_MAX_BYTES),
              cooperativeRead(entry,
                '/api/association/passes?timing=provisional&transport=federation-v1', timeoutMs,
                FEDERATION_PASSES_MAX_BYTES)]);
            const value = compactNodeStatistics(entry, status, timing, scorecard,
              associationPasses);
            if (value.available && membership === nodes) networkNodeStatisticsCache.set(entry.id,
              {value, updatedAt: Date.now()});
            return value;
          } catch (error) {
            const cached = networkNodeStatisticsCache.get(entry.id);
            if (cached && Date.now() - cached.updatedAt <= 30000)
              return {...cached.value, stale: true, stale_reason: error.message};
            return {id: entry.id, label: entry.label, local: entry.local, role: entry.role,
              available: false, error: error.message, channels: [], passes: []};
          }
        }));
        return combineNodeStatistics(rows, cooperativeTracker.snapshot(), geolocationStatistics.summary());
      })();
      pending = networkStatisticsPromise;
      const value = await pending;
      if (membership !== nodes) return res.status(409).json({error: 'Node registry changed; retry the request'});
      networkStatisticsCache = value;
      networkStatisticsCacheAt = Date.now();
      res.json(networkStatisticsCache);
    } finally { if (pending === networkStatisticsPromise) networkStatisticsPromise = null; }
  });
  app.post('/api/federation/nodes', async (req, res) => {
    if (req.get('X-VectorWarp-Intent') !== 'local-node-add-v1')
      return res.status(428).json({error: 'Local-node intent header required'});
    if (discoveries >= 2) return res.status(503).json({error: 'Node discovery is busy'});
    discoveries++;
    try {
      if (nodes.length >= 16) return res.status(409).json({error: 'The local node limit is 16'});
      const discovered = await discoverLocalNode(req.body?.host, req.body?.port, req.body?.label);
      // Discovery awaits remote I/O. Recheck the live registry immediately
      // before the synchronous atomic save so concurrent additions cannot
      // exceed the bound or publish a duplicate identity.
      if (nodes.length >= 16) return res.status(409).json({error: 'The local node limit is 16'});
      if (discovered.id === identity || nodes.some(node => node.id === discovered.id ||
          node.expectedIdentity === discovered.id || node.origin === discovered.url))
        return res.status(409).json({error: 'That VectorWarp node is already connected'});
      const updated = [...nodes, {...discovered, origin: discovered.url, token: null,
        stored: discovered}];
      replaceNodes(updated);
      res.status(201).json({ok: true, node: {id: discovered.id, label: discovered.label,
        local: false}});
    } catch (error) { res.status(400).json({error: error.message}); }
    finally { discoveries--; }
  });
  app.delete('/api/federation/nodes/:id', (req, res) => {
    if (req.get('X-VectorWarp-Intent') !== 'local-node-remove-v1')
      return res.status(428).json({error: 'Local-node intent header required'});
    const kept = nodes.filter(node => node.id !== req.params.id);
    if (kept.length === nodes.length) return res.status(404).json({error: 'Node not found'});
    try { replaceNodes(kept); res.json({ok: true}); }
    catch (error) { res.status(500).json({error: 'The node registry could not be saved'}); }
  });
  const activeByNode = new Map();
  let aggregateActive = 0;
  app.get('/api/federation/aggregate', async (req, res) => {
    if (aggregateActive >= 2) return res.status(503).json({error: 'Aggregate busy'});
    aggregateActive++;
    const membership = nodes;
    const entries = [{id: 'local', label: localLabel, local: true},
      ...nodes.map(({id, label}) => ({id, label, local: false}))];
    const host = req.socket.localAddress;
    const port = req.socket.localPort;
    const pending = new Set();
    let cancelled = false, timedOut = false;
    const cancel = () => {
      cancelled = true;
      for (const request of pending) request.destroy(new Error('Aggregate cancelled'));
      pending.clear();
    };
    res.once('close', () => { if (!res.writableEnded) cancel(); });
    const aggregateDeadline = setTimeout(() => { timedOut = true; cancel(); }, 8000);
    const read = target => new Promise(resolve => {
      if (cancelled) return resolve(null);
      let done = false, size = 0, request; const chunks = [];
      const finish = value => { if (!done) { done = true; clearTimeout(deadline);
        if (request) pending.delete(request); resolve(value); } };
      request = http.get({host, port, path: target, timeout: 2500}, response => {
        response.on('error', () => finish(null));
        if (response.statusCode !== 200) {
          response.destroy();
          request.destroy();
          return finish(null);
        }
        response.on('data', chunk => { size += chunk.length; if (size > 512 * 1024) { response.destroy(); request.destroy(); finish(null); } else chunks.push(chunk); });
        response.on('end', () => { try { finish(JSON.parse(Buffer.concat(chunks))); } catch (_) { finish(null); } });
      });
      pending.add(request);
      const deadline = setTimeout(() => { request.destroy(); finish(null); }, 2500);
      request.on('error', () => finish(null));
    });
    let cursor = 0;
    const result = new Array(entries.length);
    async function worker() {
      while (cursor < entries.length) {
        const index = cursor++, entry = entries[index];
        const prefix = entry.local ? '' : `/api/federation/nodes/${encodeURIComponent(entry.id)}`;
        const status = await read(prefix + '/api/system/status?summary=1');
        if (status === null || cancelled) {
          result[index] = {...entry, available: false, status: null,
            layers: {locations: null, tracks: null}};
          continue;
        }
        const capabilities = await read(prefix + '/api/federation/capabilities');
        const supports = resource => !capabilities ||
          capabilities.schema !== 'vectorwarp-node-capabilities-v1' ||
          capabilities.resources?.includes(resource);
        const locations = supports('map') ? await read(prefix + '/api/locations') : null;
        const tracks = supports('tracks') ? await read(prefix + '/api/tracker') : null;
        result[index] = {...entry, available: true, status,
          capabilities, layers: {locations, tracks}};
      }
    }
    try { await Promise.all(Array.from({length: Math.min(2, entries.length)}, worker));
      if (!res.writableEnded && !res.destroyed) {
        if (membership !== nodes) return res.status(409).json({error: 'Node registry changed; retry the request'});
        res.json({nodes: result, timedOut,
          cooperative: cooperativeTracker.snapshot()});
      }
    } finally { clearTimeout(aggregateDeadline); cancel(); aggregateActive--; }
  });
  app.all('/api/federation/nodes/:id/*', (req, res) => {
    if (req.method !== 'GET') return res.status(405).json({error: 'Read only'});
    const node = nodes.find(item => item.id === req.params.id);
    const target = '/' + req.params[0];
    const recording = /^\/api\/recordings\/([A-Za-z0-9_-]{1,256})\/(file|package|replay-profile)$/.exec(target);
    const aircraftPhoto = /^\/api\/adsb\/aircraft-photo\/[0-9a-fA-F]{6}$/.test(target);
    const streaming = recording && recording[2] !== 'replay-profile';
    if (!node || (!READS.has(target) && !recording && !aircraftPhoto)) return res.status(404).json({error: 'Not available'});
    const range = req.get('Range');
    if (range && (!streaming || !/^bytes=\d{1,15}-\d{1,15}$/.test(range))) return res.status(416).json({error: 'Bounded range required'});
    if (range) { const [start, end] = range.slice(6).split('-').map(Number);
      if (!Number.isSafeInteger(start) || !Number.isSafeInteger(end) || end < start || end - start + 1 > 64 * 1024 * 1024)
        return res.status(416).json({error: 'Range too large'}); }
    if (active >= MAX_ACTIVE) return res.status(503).json({error: 'Federation busy'});
    if ((activeByNode.get(node.id) || 0) >= 4)
      return res.status(503).json({error: 'Node busy'});
    const query = req.originalUrl.includes('?') ? req.originalUrl.slice(req.originalUrl.indexOf('?')) : '';
    if (query.length > 2048) return res.status(400).json({error: 'Query too long'});
    active++;
    activeByNode.set(node.id, (activeByNode.get(node.id) || 0) + 1);
    const upstream = new URL(target + query, node.origin);
    const headers = {'Accept-Encoding': 'identity', ...(node.token ? {Authorization: `Bearer ${node.token}`} : {}), ...(range ? {Range: range} : {})};
    const request = (upstream.protocol === 'https:' ? https : http).get(upstream, {headers, timeout: 5000}, response => {
      if (response.headers['x-vectorwarp-node-id'] !== node.expectedIdentity) {
        response.destroy(); return res.status(502).json({error: 'Node identity mismatch'});
      }
      if (response.statusCode >= 300 && response.statusCode < 400) {
        response.destroy(); return res.status(502).json({error: 'Redirect rejected'});
      }
      if (streaming) {
        const length = Number(response.headers['content-length']);
        const contentRange = /^bytes (\d+)-(\d+)\/(\d+)$/.exec(response.headers['content-range'] || '');
        const requested = range && range.slice(6).split('-').map(Number);
        if (![200, 206].includes(response.statusCode) || !Number.isSafeInteger(length) || length < 0 || length > 64 * 1024 * 1024 ||
            (range && (response.statusCode !== 206 || !contentRange || Number(contentRange[1]) !== requested[0] ||
              Number(contentRange[2]) > requested[1] || Number(contentRange[2]) - Number(contentRange[1]) + 1 !== length ||
              Number(contentRange[3]) <= Number(contentRange[2])))) {
          response.destroy();
          return res.status(502).json({error: 'Recording response exceeds limits or lacks range support'});
        }
        res.status(response.statusCode).set('Content-Type', recording[2] === 'file' ? 'application/octet-stream' : 'application/vnd.vectorwarp.recording');
        res.set('Content-Disposition', `attachment; filename="${node.id}-${recording[1]}.${recording[2] === 'file' ? 'blah2iq' : 'vwr'}"`);
        res.set('Content-Length', String(length));
        if (response.headers['content-range'] && /^bytes \d+-\d+\/\d+$/.test(response.headers['content-range'])) res.set('Content-Range', response.headers['content-range']);
        if (response.headers['accept-ranges'] === 'bytes') res.set('Accept-Ranges', 'bytes');
        let sent = 0; response.on('data', chunk => { sent += chunk.length; if (sent > length) response.destroy(); });
        response.on('error', () => res.destroy());
        return response.pipe(res);
      }
      let size = 0; const chunks = [];
      const maximumBytes = target === '/api/config/migrations' ? 131072 : MAX_BYTES;
      response.on('data', chunk => { size += chunk.length; if (size > maximumBytes) response.destroy(new Error('Response too large')); else chunks.push(chunk); });
      response.on('end', () => {
        if (res.writableEnded) return;
        let body = Buffer.concat(chunks);
        if (target === '/api/runtime/config' && response.statusCode === 200) {
          try { body = Buffer.from(JSON.stringify(safeConfig(JSON.parse(body)))); }
          catch (_) { return res.status(502).json({error: 'Invalid upstream response'}); }
        }
        if (recording && recording[2] === 'replay-profile' && response.statusCode === 200) {
          try { const value = JSON.parse(body); body = Buffer.from(JSON.stringify({nodeId: node.id, recordingId: recording[1],
            sample_rate_hz: value.sample_rate_hz, frequency_hz: value.frequency_hz, channel_count: value.channel_count,
            reference_mode: value.reference_mode, limitations: value.limitations})); }
          catch (_) { return res.status(502).json({error: 'Invalid recording detail'}); }
        }
        res.status(response.statusCode || 502).type('application/json').send(body);
      });
      response.on('error', () => { if (!res.headersSent) res.status(502).json({error: 'Node unavailable'}); });
    });
    const deadline = setTimeout(() => request.destroy(new Error('Deadline exceeded')), streaming ? 60000 : 5000);
    request.on('timeout', () => request.destroy(new Error('Timeout')));
    request.on('error', () => { if (!res.headersSent) res.status(502).json({error: 'Node unavailable'}); });
    request.on('close', () => { clearTimeout(deadline); active--;
      const remaining = (activeByNode.get(node.id) || 1) - 1;
      if (remaining > 0) activeByNode.set(node.id, remaining);
      else activeByNode.delete(node.id);
    });
    res.on('close', () => { if (!res.writableEnded) request.destroy(); });
  });
  const cooperativeIntervalMs = Math.max(250, Math.min(2000,
    Math.round((Number(config?.process?.data?.cpi) || .5) * 1000)));
  const cooperativeInterval = setInterval(cooperativeTick, cooperativeIntervalMs);
  cooperativeInterval.unref();
  const cooperativeInitial = setTimeout(cooperativeTick, 1000);
  cooperativeInitial.unref();
  function stop() {
    if (stopped) return;
    stopped = true;
    registryGeneration += 1;
    clearInterval(cooperativeInterval);
    clearTimeout(cooperativeInitial);
    coherentPromise = null;
    coherentBusy = false;
    peerCoherentMultisitePromise = null;
    shutdownController.abort();
  }
  const verifiedPeerFusedSnapshot = (now = Date.now()) => {
    if (!verifiedPeerFused) return null;
    const staleAfterMs = Math.max(1500, 4 * (Number(config?.process?.data?.cpi) || .5) * 1000);
    if (now - verifiedPeerFused.receivedAt > staleAfterMs) return null;
    return verifiedPeerFused.value;
  };
  const coherentMultisiteSnapshot = (now = Date.now()) => {
    if (localRole === 'radar') {
      return {
        ...coherentMultisiteFuser.snapshot(now),
        node_role: 'radar',
        local_fusion_executed: true,
        federation_proxied: false
      };
    }
    const staleAfterMs = Math.max(1500, 4 * (Number(config?.process?.data?.cpi) || .5) * 1000);
    if (peerCoherentMultisite && now - peerCoherentMultisite.receivedAt <= staleAfterMs) {
      return peerCoherentMultisite.value;
    }
    return {
      schema: 'vectorwarp-coherent-multisite-fusion-v1',
      available: false,
      node_role: 'coordinator',
      local_fusion_executed: false,
      federation_proxied: true,
      adsb_used_by_solver: false,
      selection_stage: 'none',
      pre_cfar_coherent_fusion: false,
      reason: 'No peer radar node returned a coherent multi-site fusion snapshot.',
      distinct_transmitter_sites: 0,
      tracks: [],
      hypotheses: []
    };
  };
  return {geographicFusionSnapshot: () => geographicFusion.snapshot(),
    geolocationStatisticsSummary: () => geolocationStatistics.summary(),
    externalBearingCueStats: () => ({...externalBearingStats, last_sample: externalBearingStats.last_sample ? {...externalBearingStats.last_sample} : null}),
    flushGeolocationStatistics: () => geolocationStatistics.flush(),
    verifiedPeerFusedSnapshot, coherentMultisiteSnapshot,
    stop: () => { geolocationStatistics.flush(); stop(); }, close: () => { geolocationStatistics.flush(); stop(); }};
}
module.exports = {installNodeFederation, registry, safeConfig, nodeCapabilities, nodeRole, READS,
  localNodeOrigin, probeJson, discoverLocalNode, cooperativeSources, compactNodeStatistics,
  combineNodeStatistics, deduplicatePasses, alignNodeStatistics, defaultRegistryPath,
  configuredApiPort, mergeLiveAircraftAssociations, nodeStatisticsTimeout,
  selectFusedTrackerSnapshot, FEDERATION_ASSOCIATION_MAX_BYTES, FEDERATION_PASSES_MAX_BYTES};
