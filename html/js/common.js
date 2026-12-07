const DISTANCE_VIEW_KEY = 'vectorwarp-distance-view';

// Shared defaults for the legacy Plotly displays. Individual views retain
// their axes and responsive presentation, while colors and viewport behavior
// remain identical everywhere.
const vectorwarpPlotTheme = {
  layout(uirevision) {
    return {font: {color: '#f3eee9'}, autosize: true,
      margin: {l: 92, r: 50, b: 50, t: 10, pad: 0},
      hoverlabel: {namelength: 0}, plot_bgcolor: 'rgba(0,0,0,0)',
      paper_bgcolor: 'rgba(0,0,0,0)', annotations: [], uirevision,
      displayModeBar: false};
  },
  cartesianLayout(uirevision, xTitle, yTitle, {legend = false} = {}) {
    return {...this.layout(uirevision),
      xaxis: {gridcolor: '#47362e', zerolinecolor: '#47362e',
        title: {text: xTitle, font: {size: 18}}, showgrid: false, ticks: '', side: 'bottom'},
      yaxis: {gridcolor: '#47362e', zerolinecolor: '#47362e',
        title: {text: yTitle, font: {size: 18}}, showgrid: false, ticks: '', ticksuffix: ' ',
        categoryorder: 'total descending'},
      ...(legend ? {legend: {orientation: 'h', bgcolor: '#29201c', bordercolor: '#47362e',
        borderwidth: 1}} : {})};
  },
  config(scrollZoom = false) {
    return {responsive: true, displayModeBar: false, ...(scrollZoom ? {scrollZoom: true} : {})};
  }
};
if (typeof window !== 'undefined') window.VectorWarpPlotTheme = vectorwarpPlotTheme;

function initializeDistanceView() {
  if (typeof window === 'undefined' || typeof document === 'undefined' ||
      !document.body?.classList?.toggle) return;
  const requested = new URLSearchParams(window.location.search).get('distance_view');
  let enabled = requested === '1' || requested === 'true';
  if (requested === null) try { enabled = window.localStorage?.getItem(DISTANCE_VIEW_KEY) === 'true'; }
  catch (_) { enabled = false; }
  document.body.classList.toggle('distance-view', enabled);
  const control = document.getElementById('distance-view-toggle');
  if (control) {
    control.checked = enabled;
    control.addEventListener('change', () => {
      document.body.classList.toggle('distance-view', control.checked);
      try { window.localStorage?.setItem(DISTANCE_VIEW_KEY, String(control.checked)); } catch (_) {}
      window.dispatchEvent(new Event('resize'));
    });
  }
}

initializeDistanceView();

function ensureBrandFavicon() {
  if (!document.head || !document.createElement) return;
  const existing = document.querySelector('link[rel~="icon"]');
  if (existing) return;
  const favicon = document.createElement('link');
  favicon.rel = 'icon';
  favicon.href = '/favicon/vectorwarp-vw.svg';
  favicon.type = 'image/svg+xml';
  document.head.appendChild(favicon);
}

function renderAppHeader(active) {
  ensureBrandFavicon();
  const target = document.querySelector('.app-header');
  if (!target) return;
  const federationEmbed = new URLSearchParams(window.location.search).get('federationEmbed') === '1';
  if (federationEmbed) document.body.classList.add('federation-embed');
  const current = name => active === name ? ' aria-current="page"' : '';
  target.innerHTML = `<a class="brand" href="/"><img class="brand-logo" src="/favicon/vectorwarp-vw.svg" alt="VectorWarp"><span>VectorWarp</span></a><nav class="app-nav" aria-label="Primary navigation"><a href="/" class="${active === 'radar' ? 'active' : ''}"${current('radar')}>Live radar</a><a href="/display/locations" class="${active === 'map' ? 'active' : ''}"${current('map')}>Map</a><a href="/controller" class="${active === 'controller' ? 'active' : ''}"${current('controller')}>System</a><a href="/display/recordings" class="${active === 'recordings' ? 'active' : ''}"${current('recordings')}>Recordings</a><a href="/display/configuration" class="${active === 'settings' ? 'active' : ''}"${current('settings')}>Settings</a></nav><div class="service-statuses" aria-label="Service status"><div class="live-status" id="live-status" role="status" aria-live="polite"><span class="live-dot"></span>RADAR CONNECTING</div><div class="live-status" id="adsb-status" role="status" aria-live="polite" hidden><span class="live-dot"></span>ADS-B CONNECTING</div></div><div class="processor-alert" id="processor-alert" role="alert" hidden></div><a class="receiver-device-alert" id="receiver-device-alert" href="/display/configuration?setup=1" role="alert" hidden></a><div class="receiver-health-status" id="receiver-health-status" role="status" aria-live="polite" aria-atomic="true" hidden></div>`;
  restoreLiveStatusLabel(document.getElementById('live-status'), 'RADAR');
  if (restoreLiveStatusLabel(document.getElementById('adsb-status'), 'ADS-B'))
    document.getElementById('adsb-status').hidden = false;
  refreshLiveStatus();
  if (window.blah2LiveStatusTimer)
    window.clearInterval(window.blah2LiveStatusTimer);
  const compactDevice = typeof window !== 'undefined' && window.innerWidth <= 1024;
  window.blah2LiveStatusTimer = window.setInterval(refreshLiveStatus, compactDevice ? 5000 : 2500);
  // Hardware/software discovery can launch several bounded host probes. Never
  // run it from the shared header: every radar/display tab used to repeat those
  // probes every five minutes and starve the real-time processor. Receiver
  // setup exposes an explicit "Scan for receivers" action instead.
  if (window.blah2ReceiverDeviceTimer)
    window.clearInterval(window.blah2ReceiverDeviceTimer);
  window.blah2ReceiverDeviceTimer = null;
  routeApiLinks();
  addRecordingControl();
  addFullscreenControl();
  initializeIlluminatorDisplay();
}

const ILLUMINATOR_SELECTION_KEY = 'vectorwarp-selected-illuminator-v1';
const SCOPE_SELECTION_KEY = 'vectorwarp-selected-scope-v1';
const NODE_SCOPE_SELECTION_KEY = 'vectorwarp-selected-node-scope-v1';
let illuminatorContextPromise = null;
let illuminatorContext = {enabled: false, id: null, item: null, illuminators: []};
let illuminatorContextRetryTimer = null;
let sharedScopeState = {mode: 'none', value: '', isAll: false, isFusion: false,
  isAllNodes: false, nodeId: 'local', channelId: null, fleet: null};

function pageSelectorMode() {
  if (typeof document === 'undefined' || typeof window === 'undefined') return 'none';
  const body = document.body;
  const radarView = body?.dataset?.radarView;
  const insight = body?.dataset?.insightView;
  const consolidated = body?.dataset?.consolidatedView;
  const viewParam = new URLSearchParams(window.location.search).get('view');
  if (radarView === 'live') return 'live-radar';
  if (consolidated === 'signal') return viewParam === 'maxhold' ? 'channel' : 'node';
  if (consolidated === 'detection') return 'channel-all';
  if (consolidated === 'diagnostics') {
    const diagView = ['activity', 'timing', 'health'].includes(viewParam) ? viewParam : 'activity';
    return diagView === 'activity' ? 'channel-all' : diagView === 'health' ? 'node-all' : 'node';
  }
  if (['locations', 'statistics', 'detections', 'tracks', 'activity'].includes(insight)) return 'channel-all';
  if (insight === 'evaluation') return 'channel';
  if (['overview', 'recordings', 'calibration', 'health'].includes(insight)) return 'node-all';
  if (radarView) return 'channel';
  return 'none';
}

function illuminatorDisplayScope() {
  if (typeof document === 'undefined' || typeof window === 'undefined') return 'selected';
  const body = document.body;
  const insight = body?.dataset?.insightView;
  // System-level status, recordings, calibration and health describe one
  // acquisition pipeline per node and never require an RF channel choice.
  if (['overview', 'health', 'calibration', 'recordings'].includes(insight)) return 'aggregate';
  if (['detections', 'locations', 'evaluation', 'tracks', 'activity',
    'statistics'].includes(insight) || body?.dataset?.radarView) return 'selected';
  const consolidated = body?.dataset?.consolidatedView;
  const requested = new URLSearchParams(window.location.search).get('view');
  if (consolidated === 'diagnostics') return !requested || requested === 'activity' ? 'selected' : 'aggregate';
  if (consolidated === 'signal') return requested === 'maxhold' ? 'selected' : 'wideband';
  if (consolidated === 'detection') return 'selected';
  return 'none';
}

function storedChannelScope() {
  try { return window.localStorage?.getItem(SCOPE_SELECTION_KEY) || ''; }
  catch (_) { return ''; }
}

function storeChannelScope(value) {
  try {
    window.localStorage?.setItem(SCOPE_SELECTION_KEY, value);
    window.localStorage?.setItem('vectorwarp-live-radar-view', value === 'all' ? 'fusion' : 'channel');
  } catch (_) { /* Persistence is optional. */ }
}

function storedNodeScope() {
  try { return window.localStorage?.getItem(NODE_SCOPE_SELECTION_KEY) || ''; }
  catch (_) { return ''; }
}

function storeNodeScope(value) {
  try { window.localStorage?.setItem(NODE_SCOPE_SELECTION_KEY, value); }
  catch (_) { /* Persistence is optional. */ }
}

function resolveChannelAllScope(fleet, mode = pageSelectorMode()) {
  const channels = Array.isArray(fleet?.channels) ? fleet.channels : [];
  const nodes = (Array.isArray(fleet?.nodes) ? fleet.nodes : []).filter(node => node.role !== 'coordinator');
  const params = typeof window === 'undefined' ? new URLSearchParams() :
    new URLSearchParams(window.location.search);
  if (mode === 'live-radar') {
    const eligible = independentTransmitterSiteCount(channels.map(channel => channel.item || channel)) > 1;
    if (!eligible) return false;
    if (params.get('radar_view') === 'fusion' || params.get('scope') === 'all') return true;
    if (params.get('radar_view') === 'channel' || params.has('illuminator') ||
        params.get('scope') === 'local' || params.get('scope') === 'channel') return false;
    const saved = storedChannelScope();
    if (saved === 'all') return true;
    if (saved === 'channel') return false;
    try { return window.localStorage?.getItem('vectorwarp-live-radar-view') !== 'channel'; }
    catch (_) { return true; }
  }
  if (mode === 'channel-all') {
    const eligible = channels.length > 1 || nodes.length > 1;
    if (!eligible) return false;
    if (params.get('scope') === 'all') return true;
    if (params.get('scope') === 'local' || params.get('scope') === 'channel' ||
        params.has('illuminator')) return false;
    if (params.has('federationNode') && !params.has('scope')) return false;
    const saved = storedChannelScope();
    if (saved === 'channel') return false;
    return true;
  }
  return false;
}

function resolveNodeAllScope(fleet, mode = pageSelectorMode()) {
  if (mode !== 'node-all') return false;
  const nodes = (Array.isArray(fleet?.nodes) ? fleet.nodes : []).filter(node => node.role !== 'coordinator');
  if (nodes.length <= 1) return false;
  const params = typeof window === 'undefined' ? new URLSearchParams() :
    new URLSearchParams(window.location.search);
  if (params.get('nodeScope') === 'all') return true;
  if (params.has('federationNode')) return false;
  const saved = storedNodeScope();
  if (saved === 'single') return false;
  return true;
}

function getSharedScope() {
  return sharedScopeState;
}

function setSharedScope(next, dispatch = false) {
  sharedScopeState = {...sharedScopeState, ...next};
  if (typeof window !== 'undefined') {
    window.vectorwarpSharedScope = sharedScopeState;
    if (dispatch && typeof window.dispatchEvent === 'function' && typeof CustomEvent === 'function')
      window.dispatchEvent(new CustomEvent('vectorwarp:scope-change', {detail: sharedScopeState}));
  }
  return sharedScopeState;
}

function selectedIlluminatorFromStorage(nodeId = selectedNode()) {
  try { return window.localStorage?.getItem(ILLUMINATOR_SELECTION_KEY + ':' + nodeId) || ''; }
  catch (_) { return ''; }
}

function storeSelectedIlluminator(id, nodeId = selectedNode()) {
  try { window.localStorage?.setItem(ILLUMINATOR_SELECTION_KEY + ':' + nodeId, id); }
  catch (_) { /* Persistence is optional. */ }
}

function getIlluminatorContext() {
  if (illuminatorContextPromise) return illuminatorContextPromise;
  illuminatorContextPromise = fetchRadarJson(liveApiUrl('/api/illuminators/live')).then(async status => {
    let illuminators = status?.enabled === true && Array.isArray(status?.illuminators) ? status.illuminators.map(item =>
      ({...item, api_illuminator: item.api_illuminator !== false})) : [];
    if (!illuminators.length) {
      const config = await fetchRadarJson(liveApiUrl('/api/runtime/config'));
      const frequency = Number(config?.capture?.fc);
      const sampleRate = Number(config?.capture?.fs);
      illuminators = [{id: 'primary', standard: 'Single channel', api_illuminator: false,
        frequency_hz: Number.isFinite(frequency) ? frequency : null,
        output_sample_rate_hz: Number.isFinite(sampleRate) ? sampleRate : null,
        available: true}];
    }
    const requested = typeof window === 'undefined' ? '' :
      new URLSearchParams(window.location.search).get('illuminator') || '';
    const stored = typeof window === 'undefined' ? '' : selectedIlluminatorFromStorage();
    const item = illuminators.find(candidate => candidate.id === requested) ||
      illuminators.find(candidate => candidate.id === stored) ||
      illuminators.find(candidate => candidate.id === status?.primary) || illuminators[0] || null;
    illuminatorContext = {enabled: illuminators.length > 0, id: item?.id || null,
      item, illuminators, primary: status?.primary || null, catalogUnavailable: false};
    if (item) storeSelectedIlluminator(item.id);
    if (typeof window !== 'undefined') window.vectorwarpIlluminatorContext = illuminatorContext;
    return illuminatorContext;
  }).catch(() => {
    // A transient request delay must not permanently turn a multi-lane page
    // into an apparently single-stream page. Permit the next bounded refresh
    // to retry the catalog without disturbing the last confirmed selection.
    illuminatorContext = {...illuminatorContext, catalogUnavailable: true};
    illuminatorContextPromise = null;
    return illuminatorContext;
  });
  return illuminatorContextPromise;
}

function selectedIlluminatorUrl(path, context = illuminatorContext) {
  if (!context?.enabled || !context.id || context.item?.api_illuminator === false) return path;
  const url = new URL(path, typeof window === 'undefined' ?
    'http://vectorwarp.invalid' : window.location.href);
  url.searchParams.set('illuminator', context.id);
  return path.startsWith('http://') || path.startsWith('https://') ? url.href :
    `${url.pathname}${url.search}`;
}

let federatedChannelsPromise = null;
async function getFederatedChannels({fresh = false} = {}) {
  if (federatedChannelsPromise && !fresh) return federatedChannelsPromise;
  federatedChannelsPromise = (async () => {
    await discoverApiEndpoint();
    const response = await readResponse(`${apiEndpoint || ''}/api/federation/nodes`,
      {cache: 'no-store'}, 6000);
    const registry = await response.json();
    if (!response.ok || !Array.isArray(registry.nodes)) throw new Error('Local node catalog unavailable');
    const read = async (node, endpoint) => {
      const prefix = node.local ? '' : `/api/federation/nodes/${encodeURIComponent(node.id)}`;
      const result = await readResponse(`${apiEndpoint || ''}${prefix}${endpoint}`,
        {cache: 'no-store'}, 6000);
      if (!result.ok) throw new Error(`${node.label} unavailable`);
      return result.json();
    };
    const radarNodes = registry.nodes.filter(node => node.role !== 'coordinator');
    const rows = await Promise.all(radarNodes.map(async node => {
      try {
        const status = await read(node, '/api/illuminators/live');
        let items = status?.enabled === true && Array.isArray(status?.illuminators) ? status.illuminators.map(item =>
          ({...item, api_illuminator: item.api_illuminator !== false})) : [];
        if (!items.length) {
          const config = await read(node, '/api/runtime/config');
          const tx = config?.location?.tx || null;
          items = [{id: 'primary', standard: 'Single channel', api_illuminator: false,
            frequency_hz: Number(config?.capture?.fc),
            output_sample_rate_hz: Number(config?.capture?.fs),
            transmitter: tx, transmitter_site: tx?.name || null, available: true}];
        }
        return items.map(item => ({nodeId: node.id, nodeLabel: node.label,
          local: node.local === true, item}));
      } catch (_) { return []; }
    }));
    return {nodes: radarNodes, channels: rows.flat()};
  })().catch(error => { federatedChannelsPromise = null; throw error; });
  return federatedChannelsPromise;
}

function federatedChannelUrl(path, channel) {
  const prefix = channel?.local ? '' :
    `/api/federation/nodes/${encodeURIComponent(channel?.nodeId || '')}`;
  const url = new URL(prefix + path, typeof window === 'undefined' ?
    'http://vectorwarp.invalid' : window.location.href);
  if (channel?.item?.api_illuminator !== false && channel?.item?.id)
    url.searchParams.set('illuminator', channel.item.id);
  const relative = `${url.pathname}${url.search}`;
  return apiEndpoint ? `${apiEndpoint}${relative}` : relative;
}

// Fusion requires independent transmitter geometry, not merely multiple RF
// channels. Multiple carriers from one authoritative transmitter_site remain
// useful channel views but cannot localize a target as independent sites.
function independentTransmitterSiteCount(items = []) {
  return new Set((Array.isArray(items) ? items : [])
    .map(item => typeof item?.transmitter_site === 'string' ? item.transmitter_site.trim() : '')
    .filter(Boolean)).size;
}

function liveRadarCardPresentation(context, channelDescriptor) {
  const sites = context?.enabled ? independentTransmitterSiteCount(context.illuminators) : 0;
  if (sites > 1) return {
    meta: `VectorWarp Fusion View · ${sites} independent sites`,
    href: '/?radar_view=fusion'
  };
  if (context?.enabled && context.id) return {
    meta: `Selected channel · ${channelDescriptor}`,
    href: `/?illuminator=${encodeURIComponent(context.id)}`
  };
  return {meta: channelDescriptor, href: '/'};
}

function receiverChannelCount(device = {}) {
  const explicit = Number(device.channel_count ?? device.adapter?.channel_count);
  if (Number.isInteger(explicit) && explicit > 0) return explicit;
  for (const value of [device.gain, device.gainReduction, device.gain_lna,
    device.gain_vga, device.antenna, device.serial])
    if (Array.isArray(value) && value.length) return value.length;
  if (Array.isArray(device.surveillance_channels) && device.surveillance_channels.length)
    return new Set([Number.isInteger(device.reference_channel) ? device.reference_channel : 0,
      ...device.surveillance_channels.map(Number)]).size;
  return null;
}

function selectedIlluminatorConfig(config, context = illuminatorContext) {
  const item = context?.item;
  const profiles = typeof module !== 'undefined' && module.exports ?
    require('./config_profiles') : globalThis.VectorWarpConfigProfiles;
  const effective = (value, scaleNeighborhoods = false) => profiles ?
    profiles.effectiveDelayConfig(value, value.capture?.fs, {scaleNeighborhoods}) : value;
  if (!item) return effective(config);
  const configured = config?.process?.multi_illuminator?.illuminators?.find(candidate =>
    candidate?.id === item.id);
  const sampleRate = Number(configured?.output_sample_rate_hz ?? item.output_sample_rate_hz);
  const frequency = Number(configured?.frequency_hz ?? item.frequency_hz);
  const coherentLane = config?.process?.multi_illuminator?.enabled === true &&
    ['coherent_beam_bank', 'noise_whitened_beam_bank'].includes(config.process.surveillance_fusion?.mode);
  const explicitSite = configured?.transmitter_location ?? item.transmitter_location;
  const transmitter = coherentLane ? (explicitSite ? {...configured?.transmitter, ...explicitSite} : null) :
    configured?.transmitter;
  return effective({...config,
    capture: {...config?.capture,
      ...(Number.isFinite(sampleRate) && sampleRate > 0 ? {fs: sampleRate} : {}),
      ...(Number.isFinite(frequency) && frequency > 0 ? {fc: frequency} : {})},
    location: transmitter || coherentLane ? {...config?.location, tx: transmitter || {}} : config?.location}, true);
}

function illuminatorControlTarget() {
  return document.querySelector?.('.radar-toolbar') ||
    // History pages are inconsistent about wrapping their heading. Target the
    // bar itself so direct-<h1> and wrapped-title pages both get the selector.
    document.querySelector?.('.insight-topbar') ||
    document.querySelector?.('.controller-intro > div');
}

function populateChannelSelect(select, federated, {allValue = null, allLabel = 'Fusion / All'} = {}) {
  const nodes = (Array.isArray(federated?.nodes) ? federated.nodes : []).filter(node => node.role !== 'coordinator');
  const channels = Array.isArray(federated?.channels) ? federated.channels : [];
  const multipleNodes = nodes.length > 1;
  const elements = [];
  if (allValue) {
    const all = document.createElement('option');
    all.value = allValue;
    all.textContent = allLabel;
    elements.push(all);
  }
  const channelOption = channel => {
    const option = document.createElement('option');
    option.value = `${channel.nodeId}::${channel.item.id}`;
    const frequency = Number(channel.item.frequency_hz);
    const base = `${channel.item.id === 'primary' ? 'Primary' : channel.item.id}${Number.isFinite(frequency) ?
      ` · ${(frequency / 1e6).toFixed(1)} MHz` : ''}`;
    option.textContent = multipleNodes ? base : `${base}${channel.nodeLabel ? ` (${channel.nodeLabel})` : ''}`;
    return option;
  };
  if (multipleNodes && typeof document.createElement === 'function') {
    const groupedIds = new Set();
    for (const node of nodes) {
      const nodeChannels = channels.filter(channel => channel.nodeId === node.id);
      if (!nodeChannels.length) continue;
      groupedIds.add(node.id);
      const group = document.createElement('optgroup');
      group.label = node.label || node.id;
      nodeChannels.forEach(channel => group.appendChild(channelOption(channel)));
      elements.push(group);
    }
    for (const channel of channels)
      if (!groupedIds.has(channel.nodeId)) elements.push(channelOption(channel));
  } else {
    channels.forEach(channel => elements.push(channelOption(channel)));
  }
  select.replaceChildren(...elements);
}

function populateNodeSelect(select, nodes, {includeAll = false} = {}) {
  const elements = [];
  if (includeAll) {
    const all = document.createElement('option');
    all.value = '__all_nodes__';
    all.textContent = 'All nodes';
    elements.push(all);
  }
  for (const node of nodes) {
    const option = document.createElement('option');
    option.value = `node::${node.id}`;
    option.textContent = `${node.label || node.id}${node.local ? ' (local)' : ''}`;
    elements.push(option);
  }
  select.replaceChildren(...elements);
}

async function initializeIlluminatorDisplay() {
  const mode = pageSelectorMode();
  const scope = illuminatorDisplayScope();
  if (mode === 'none' || typeof document === 'undefined') return illuminatorContext;
  const isNodeMode = mode === 'node-all' || mode === 'node';
  const context = await getIlluminatorContext();
  if (!isNodeMode && (!context.enabled || context.catalogUnavailable) &&
      selectedNode() !== 'local') {
    try {
      const fleet = await getFederatedChannels({fresh: true});
      const fallback = fleet.channels.find(channel => channel.local) || fleet.channels[0];
      if (fallback && fallback.nodeId !== selectedNode()) {
        window.sessionStorage?.setItem('vectorwarp-node', fallback.nodeId);
        const location = new URL(window.location.href);
        if (fallback.local) location.searchParams.delete('federationNode');
        else location.searchParams.set('federationNode', fallback.nodeId);
        if (fallback.item.api_illuminator === false) location.searchParams.delete('illuminator');
        else location.searchParams.set('illuminator', fallback.item.id);
        window.location.replace(location.href);
        return context;
      }
    } catch (_) { /* Keep the unavailable node visible while discovery retries. */ }
  }
  // Recording controls render before the asynchronous lane catalog arrives.
  // Refresh their copy once scope is known so a global raw-IQ recording is
  // never presented as if it contained only the selected display lane.
  renderRecordingState();
  let federated = {nodes: [{id: selectedNode(), label: 'Local', local: selectedNode() === 'local'}],
    channels: context.illuminators.map(item => ({nodeId: selectedNode(),
      nodeLabel: 'Local', local: selectedNode() === 'local', item}))};
  try { federated = await getFederatedChannels({fresh: true}); } catch (_) { /* Current node remains usable. */ }
  const radarNodes = (federated.nodes || []).filter(node => node.role !== 'coordinator');

  const target = illuminatorControlTarget();
  const insertControl = element => {
    if (!target) return;
    const state = target.matches?.('.insight-topbar') ?
      target.querySelector?.('.view-state') : null;
    if (state) target.insertBefore(element, state);
    else target.appendChild(element);
  };

  // Node-scoped pages: System, Recordings, Calibration, Health, Timing, Spectrum.
  if (isNodeMode) {
    const allNodesActive = resolveNodeAllScope(federated, mode);
    setSharedScope({mode, value: allNodesActive ? '__all_nodes__' : `node::${selectedNode()}`,
      isAll: allNodesActive, isFusion: false, isAllNodes: allNodesActive,
      nodeId: allNodesActive ? null : selectedNode(), channelId: null, fleet: federated});
    if (!target || document.getElementById?.('shared-illuminator-control')) return context;
    if (radarNodes.length <= 1) {
      // On single-node Recordings, omit redundant scope badges; keep compact scope
      // indicator on wideband spectrum / pipeline views.
      if (document.body?.dataset?.insightView !== 'recordings') {
        const control = document.createElement('label');
        control.id = 'shared-illuminator-control';
        control.className = 'radar-overlay-control illuminator-scope-control';
        control.innerHTML = `<span>Scope</span><strong>${scope === 'wideband' ?
          'Global wideband' : 'All-lane pipeline'}</strong>`;
        insertControl(control);
      }
      window.dispatchEvent?.(new CustomEvent('vectorwarp:illuminator-catalog-ready', {detail: context}));
      return context;
    }
    const control = document.createElement('label');
    control.id = 'shared-illuminator-control';
    control.className = 'radar-overlay-control illuminator-scope-control';
    const label = document.createElement('span');
    label.textContent = mode === 'node-all' ? 'Node scope' : 'Node';
    const select = document.createElement('select');
    select.id = 'shared-illuminator-select';
    select.setAttribute('aria-label', label.textContent);
    populateNodeSelect(select, radarNodes, {includeAll: mode === 'node-all'});
    select.value = allNodesActive ? '__all_nodes__' : `node::${selectedNode()}`;
    select.addEventListener('change', () => {
      const location = new URL(window.location.href);
      if (mode === 'node-all' && select.value === '__all_nodes__') {
        storeNodeScope('all');
        const wasRemote = selectedNode() !== 'local';
        try { window.sessionStorage?.setItem('vectorwarp-node', 'local'); } catch (_) {}
        location.searchParams.delete('federationNode');
        location.searchParams.set('nodeScope', 'all');
        if (wasRemote) { window.location.assign(location.href); return; }
        window.history.pushState(null, '', location.href);
        setSharedScope({mode, value: '__all_nodes__', isAll: true, isFusion: false,
          isAllNodes: true, nodeId: null, channelId: null, fleet: federated}, true);
        return;
      }
      const nodeId = select.value.replace(/^node::/, '');
      storeNodeScope('single');
      try { window.sessionStorage?.setItem('vectorwarp-node', nodeId); } catch (_) {}
      location.searchParams.delete('nodeScope');
      if (nodeId === 'local') location.searchParams.delete('federationNode');
      else location.searchParams.set('federationNode', nodeId);
      if (nodeId !== selectedNode()) { window.location.assign(location.href); return; }
      window.history.pushState(null, '', location.href);
      setSharedScope({mode, value: `node::${nodeId}`, isAll: false, isFusion: false,
        isAllNodes: false, nodeId, channelId: null, fleet: federated}, true);
    });
    window.addEventListener('popstate', () => {
      const nextAll = resolveNodeAllScope(federated, mode);
      select.value = nextAll ? '__all_nodes__' : `node::${selectedNode()}`;
      setSharedScope({mode, value: select.value, isAll: nextAll, isFusion: false,
        isAllNodes: nextAll, nodeId: nextAll ? null : selectedNode(), channelId: null, fleet: federated}, true);
    });
    control.append(label, select);
    insertControl(control);
    window.dispatchEvent?.(new CustomEvent('vectorwarp:illuminator-catalog-ready', {detail: context}));
    return context;
  }

  // Channel-scoped & Fusion/All-capable pages.
  if (!target || document.getElementById?.('shared-illuminator-control')) {
    const initialAll = resolveChannelAllScope(federated, mode);
    const allValue = mode === 'live-radar' ? '__fusion__' : '__all__';
    setSharedScope({mode, value: initialAll ? allValue : `${selectedNode()}::${context.id}`,
      isAll: initialAll, isFusion: mode === 'live-radar' && initialAll, isAllNodes: false,
      nodeId: initialAll ? null : selectedNode(), channelId: initialAll ? null : context.id, fleet: federated});
    return context;
  }
  const control = document.createElement('label');
  control.id = 'shared-illuminator-control';
  control.className = 'radar-overlay-control illuminator-scope-control';
  if (!context.enabled && !federated.channels.length) {
    control.innerHTML = `<span>Scope</span><strong>${context.catalogUnavailable ?
      'Lane catalog delayed' : 'Single radar stream'}</strong>`;
    insertControl(control);
    if (context.catalogUnavailable && !illuminatorContextRetryTimer) {
      illuminatorContextRetryTimer = window.setTimeout(() => {
        illuminatorContextRetryTimer = null;
        control.remove?.();
        initializeIlluminatorDisplay();
      }, 2500);
    }
    return context;
  }
  const allChannels = federated.channels.length ? federated.channels :
    context.illuminators.map(item => ({nodeId: selectedNode(), nodeLabel: 'Local',
      local: selectedNode() === 'local', item}));
  const fusionEligible = mode === 'live-radar' &&
    independentTransmitterSiteCount(allChannels.map(channel => channel.item || channel)) > 1;
  const channelAllEligible = mode === 'channel-all' &&
    (allChannels.length > 1 || radarNodes.length > 1);
  const allValue = fusionEligible ? '__fusion__' : channelAllEligible ? '__all__' : null;
  const allLabel = 'Fusion / All';
  const label = document.createElement('span');
  const isStatistics = document.body?.dataset?.insightView === 'statistics';
  label.textContent = isStatistics && channelAllEligible ? 'Statistics scope' :
    fusionEligible ? 'View / channel' : channelAllEligible ? 'Scope / channel' : 'Selected channel';
  const select = document.createElement('select');
  select.id = 'shared-illuminator-select';
  select.setAttribute('aria-label', label.textContent);
  populateChannelSelect(select, {nodes: radarNodes, channels: allChannels}, {allValue, allLabel});

  const initialAll = Boolean(allValue) && resolveChannelAllScope({nodes: radarNodes, channels: allChannels}, mode);
  if (mode === 'live-radar' && initialAll) {
    const params = new URLSearchParams(window.location.search);
    if (!params.has('radar_view') && !params.has('illuminator')) {
      const canonical = new URL(window.location.href);
      canonical.searchParams.set('radar_view', 'fusion');
      window.history.replaceState({vectorwarpView: 'fusion'}, '', canonical.href);
    }
  }
  const initialValue = initialAll ? allValue : `${selectedNode()}::${context.id}`;
  select.value = initialValue;
  setSharedScope({mode, value: initialValue, isAll: initialAll,
    isFusion: mode === 'live-radar' && initialAll, isAllNodes: false,
    nodeId: initialAll ? null : selectedNode(), channelId: initialAll ? null : context.id,
    fleet: {nodes: radarNodes, channels: allChannels}});

  const referenceStatus = document.createElement('small');
  referenceStatus.className = 'atsc-reference-status';
  const renderReferenceStatus = item => {
    if (!['ATSC', 'ATSC-1.0', 'ATSC-3.0'].includes(item?.standard) ||
        (item.atsc_reference_mode || 'automatic') === 'raw') {
      referenceStatus.textContent = '';
      referenceStatus.hidden = true;
      return;
    }
    const metric = item.atsc_reference;
    const metricsAvailable = metric?.metrics_available ?? metric?.available;
    const pilotCandidate = metric?.pilot_candidate ?? metric?.candidate;
    referenceStatus.hidden = false;
    referenceStatus.textContent = !metric ? 'ATSC reference qualification pending · raw reference' :
      metric.effective_mode === 'pilot_projected' ?
        'ATSC pilot projected · raw clutter cancellation' :
      metric.reason === 'raw_control_not_beaten' ?
        'Automatic reference: raw control is better' :
      metricsAvailable === true ?
        `ATSC pilot ${pilotCandidate === true ? 'candidate rejected' : 'not qualified'} · raw reference` :
        `ATSC pilot unavailable${metric.fallback_reason || metric.reason ?
          ` (${metric.fallback_reason || metric.reason})` : ''} · raw reference`;
  };
  if (initialAll) referenceStatus.hidden = true;
  else renderReferenceStatus(context.item);
  const applySelection = id => {
    const item = illuminatorContext.illuminators.find(candidate => candidate.id === id) || illuminatorContext.item;
    if (!item) return;
    const changed = item.id !== illuminatorContext.id;
    illuminatorContext = {...illuminatorContext, id: item.id, item};
    illuminatorContextPromise = Promise.resolve(illuminatorContext);
    window.vectorwarpIlluminatorContext = illuminatorContext;
    select.value = `${selectedNode()}::${item.id}`;
    renderReferenceStatus(item);
    storeSelectedIlluminator(item.id);
    setSharedScope({mode, value: select.value, isAll: false, isFusion: false, isAllNodes: false,
      nodeId: selectedNode(), channelId: item.id, fleet: {nodes: radarNodes, channels: allChannels}}, true);
    if (changed) window.dispatchEvent(new CustomEvent('vectorwarp:illuminator-change', {detail: illuminatorContext}));
    else window.dispatchEvent(new CustomEvent('vectorwarp:statistics-scope-change'));
  };
  select.addEventListener('change', () => {
    const location = new URL(window.location.href);
    if (allValue && select.value === allValue) {
      storeChannelScope('all');
      location.searchParams.delete('illuminator');
      location.searchParams.delete('federationNode');
      if (mode === 'live-radar') {
        location.searchParams.delete('scope');
        location.searchParams.set('radar_view', 'fusion');
      } else {
        location.searchParams.set('scope', 'all');
      }
      try { window.sessionStorage?.setItem('vectorwarp-node', 'local'); } catch (_) {}
      window.history.pushState(null, '', location.href);
      referenceStatus.hidden = true;
      setSharedScope({mode, value: allValue, isAll: true, isFusion: mode === 'live-radar',
        isAllNodes: false, nodeId: null, channelId: null,
        fleet: {nodes: radarNodes, channels: allChannels}}, true);
      window.dispatchEvent(new CustomEvent('vectorwarp:statistics-scope-change'));
      return;
    }
    const [nodeId, channelId] = select.value.split('::');
    const selected = allChannels.find(channel => channel.nodeId === nodeId &&
      channel.item.id === channelId);
    storeChannelScope('channel');
    storeSelectedIlluminator(channelId, nodeId);
    if (selected && nodeId !== selectedNode()) {
      try { window.sessionStorage.setItem('vectorwarp-node', nodeId); } catch (_) { /* optional */ }
      location.searchParams.delete('scope');
      location.searchParams.delete('radar_view');
      if (nodeId === 'local') location.searchParams.delete('federationNode');
      else location.searchParams.set('federationNode', nodeId);
      if (selected.item.api_illuminator === false) location.searchParams.delete('illuminator');
      else location.searchParams.set('illuminator', channelId);
      window.location.assign(location.href);
      return;
    }
    location.searchParams.delete('scope');
    location.searchParams.delete('radar_view');
    const targetItem = selected?.item ||
      illuminatorContext.illuminators.find(candidate => candidate.id === channelId);
    if (targetItem?.api_illuminator === false) location.searchParams.delete('illuminator');
    else location.searchParams.set('illuminator', channelId);
    window.history.pushState(null, '', location.href);
    applySelection(channelId);
  });
  window.addEventListener('popstate', () => {
    const nextAll = Boolean(allValue) && resolveChannelAllScope({nodes: radarNodes, channels: allChannels}, mode);
    if (nextAll) {
      select.value = allValue;
      referenceStatus.hidden = true;
      setSharedScope({mode, value: allValue, isAll: true, isFusion: mode === 'live-radar',
        isAllNodes: false, nodeId: null, channelId: null,
        fleet: {nodes: radarNodes, channels: allChannels}}, true);
      window.dispatchEvent(new CustomEvent('vectorwarp:statistics-scope-change'));
      return;
    }
    const parameters = new URL(window.location.href).searchParams;
    const id = parameters.get('illuminator') || illuminatorContext.id;
    applySelection(id);
  });
  control.append(label, select, referenceStatus);
  insertControl(control);
  // The catalog can resolve after fullscreen was entered.
  const fullscreenPanel = document.fullscreenElement || document.webkitFullscreenElement ||
    document.querySelector?.('.fullscreen-target.fullscreen-fallback');
  if (fullscreenPanel?.classList?.contains('fullscreen-target') &&
      !fullscreenPanel.contains?.(control)) fullscreenPanel.appendChild(control);
  window.dispatchEvent(new CustomEvent('vectorwarp:illuminator-catalog-ready', {detail: context}));
  return context;
}

function addRadarViewControl(panel, target) {
  const active = document.body?.dataset?.radarView;
  if (!active || !panel || !target || panel.querySelector('.radar-view-control')) return;
  const views = [
    ['live', '/', 'Live delay–Doppler'],
    ['maxhold', '/display/signal?view=maxhold', 'Decaying max-hold'],
    ['range', '/display/detection?view=range', 'Range over time'],
    ['doppler', '/display/detection?view=doppler', 'Doppler over time'],
    ['range-doppler', '/display/detection?view=range-doppler', 'Range–Doppler']
  ];
  const control = document.createElement('details');
  control.className = 'radar-view-control';
  const summary = document.createElement('summary');
  summary.setAttribute('aria-label', 'Choose radar view');
  summary.setAttribute('title', 'Choose radar view');
  summary.innerHTML = '<svg viewBox="0 0 24 24" aria-hidden="true"><rect x="3" y="3" width="5" height="5"/><rect x="10" y="3" width="5" height="5"/><rect x="17" y="3" width="4" height="5"/><rect x="3" y="10" width="5" height="5"/><rect x="10" y="10" width="5" height="5"/><rect x="17" y="10" width="4" height="5"/><rect x="3" y="17" width="5" height="4"/><rect x="10" y="17" width="5" height="4"/><rect x="17" y="17" width="4" height="4"/></svg>';
  const menu = document.createElement('nav');
  menu.className = 'radar-view-menu';
  menu.setAttribute('aria-label', 'Radar views');
  menu.replaceChildren(...views.map(([key, href, label]) => {
    const link = document.createElement('a');
    link.href = href;
    link.textContent = label;
    if (key === active) link.setAttribute('aria-current', 'page');
    return link;
  }));
  control.append(summary, menu);
  target.appendChild(control);
}

// Discovery is read-only. A newly connected receiver is offered to the user,
// but the running receiver and saved configuration are never changed here.
async function refreshReceiverDevices() {
  const target = document.getElementById('receiver-device-alert');
  if (!target || document.hidden || window.blah2ReceiverDevicePending) return;
  window.blah2ReceiverDevicePending = true;
  try {
    const response = await fetchStatusResource(liveApiUrl('/api/receivers'), {cache: 'no-store'});
    if (!response.ok) throw new Error('Receiver discovery unavailable');
    const result = await response.json();
    const receivers = Array.isArray(result.receivers) ? result.receivers : [];
    const configured = receivers.find(receiver => receiver.capabilities?.configured)?.type;
    const alternatives = receivers.filter(receiver => receiver.capabilities?.detected === true &&
      (result.setupRequired || receiver.type !== configured));
    if (!alternatives.length) {
      target.hidden = true;
      target.textContent = '';
      return;
    }
    const labels = alternatives.map(receiver => receiver.label || receiver.type).join(', ');
    target.textContent = result.setupRequired ?
      `${labels} detected. Open Settings to finish receiver setup.` :
      `${labels} detected. Open Settings if you want to switch receivers; the active receiver was not changed.`;
    target.hidden = false;
  } catch (_) {
    target.hidden = true;
  } finally {
    window.blah2ReceiverDevicePending = false;
  }
}

function routeApiLinks() {
  document.querySelectorAll('a[href^="/api/"], a[data-api-path]').forEach(link => {
    const path = link.dataset.apiPath || new URL(link.getAttribute('href'), pageOrigin()).pathname;
    link.dataset.apiPath = path;
    link.href = liveApiUrl(path);
    link.target = '_blank';
    link.rel = 'noopener';
  });
}

let recordingState = {recording: false, requested: false, paused: false,
  acknowledged: false, startedAt: null, available: true};
let recordingRequestPending = false;

function recordingDuration(milliseconds) {
  const seconds = Math.max(0, Math.floor(milliseconds / 1000));
  const hours = Math.floor(seconds / 3600);
  const minutes = Math.floor((seconds % 3600) / 60);
  const remainder = seconds % 60;
  return [hours, minutes, remainder]
    .map(value => String(value).padStart(2, '0')).join(':');
}

function renderRecordingState() {
  const control = document.getElementById('recording-control');
  if (!control) return;
  const status = control.querySelector('.recording-status');
  const copy = control.querySelector('.recording-copy');
  const button = control.querySelector('.recording-toggle');
  const pause = control.querySelector('.recording-pause');
  const recordingScope = window.vectorwarpIlluminatorContext?.enabled ?
    ' Full-passband recording includes every illuminator lane.' : '';
  control.classList.toggle('recording', recordingState.recording);
  control.classList.toggle('unavailable', !recordingState.available);
  button.disabled = recordingRequestPending || !recordingState.available;
  if (pause) pause.disabled = recordingRequestPending ||
    (!recordingState.recording && !recordingState.paused);
  if (recordingState.pendingStop) {
    status.innerHTML = '<span class="recording-dot"></span>' +
      (recordingState.processorFresh ? 'Finalizing recording' : 'Recording status unavailable');
    copy.textContent = recordingState.processorFresh ? 'Waiting for the file to finish closing.' :
      'Recorder status is stale. Waiting for stop confirmation.';
    button.disabled = true; button.textContent = 'Waiting for stop';
    if (pause) pause.hidden = true;
    return;
  }
  if (!recordingState.available) {
    status.innerHTML = '<span class="recording-dot"></span>Recording unavailable';
    copy.textContent = recordingState.reason || 'The recording control cannot reach the VectorWarp API.';
    button.textContent = 'Unavailable';
    if (pause) pause.hidden = true;
    return;
  }
  if (pause) pause.hidden = false;
  if (recordingState.recording) {
    const elapsed = recordingState.startedAt ?
      recordingDuration(Date.now() - recordingState.startedAt) : 'Recording';
    status.innerHTML = `<span class="recording-dot"></span><strong>REC</strong><time>${elapsed}</time>`;
    copy.textContent = (recordingState.file ? `Writing ${recordingState.file}.` : 'Recording confirmed.') +
      recordingScope;
    button.textContent = 'Stop recording';
    if (pause) pause.textContent = 'Pause';
  } else if (recordingState.paused) {
    status.innerHTML = '<span class="recording-dot"></span><strong>PAUSED</strong>';
    copy.textContent = 'The previous file is safely finalized. Resume starts a new linked segment.';
    button.textContent = 'End session';
    if (pause) pause.textContent = 'Resume';
  } else if (recordingState.requested) {
    status.innerHTML = '<span class="recording-dot"></span>Starting recording';
    copy.textContent = recordingState.reason || 'Waiting for recording to start.';
    button.textContent = 'Cancel recording';
  } else {
    status.innerHTML = '<span class="recording-dot"></span>Not recording';
    copy.textContent = `Press Space to record raw IQ. Press again to stop.${recordingScope}`;
    button.textContent = 'Start recording';
  }
}

async function readRecordingState() {
  try {
    let response = await fetchStatusResource(liveApiUrl('/capture/status?summary=1'),
      {cache: 'no-store'});
    if (response.ok) {
      const state = await response.json();
      recordingState = {recording: state.recording === true, requested: state.requested === true,
        paused: state.paused === true,
        acknowledged: state.acknowledged === true,
        pendingStop: state.pendingStop === true, processorFresh: state.processorFresh === true,
        startedAt: Number.isFinite(state.startedAt) ? state.startedAt : null,
        available: state.supported !== false && state.available !== false, reason: state.recordingError || state.reason,
        file: state.recordingFile || ''};
    } else {
      response = await fetchStatusResource(liveApiUrl('/capture'), {cache: 'no-store'});
      if (!response.ok) throw new Error('Recording status unavailable');
      const active = (await response.text()).trim() === 'true';
      recordingState = {recording: active, requested: active, acknowledged: false,
        paused: false, startedAt: active ? recordingState.startedAt : null, available: true};
    }
  } catch (_) {
    recordingState.available = false;
    recordingState.processorFresh = false;
  }
  renderRecordingState();
}

async function toggleRecording() {
  if (recordingRequestPending || recordingState.pendingStop || !recordingState.available) return;
  recordingRequestPending = true;
  renderRecordingState();
  try {
    const response = await fetchStatusResource(liveApiUrl('/capture/toggle'),
      {method: 'POST', headers: {'X-VectorWarp-Intent': 'recording-toggle-v1'}, cache: 'no-store'});
    if (!response.ok) throw new Error('Recording control unavailable');
    await readRecordingState();
  } catch (_) {
    recordingState.available = false;
  } finally {
    recordingRequestPending = false;
    renderRecordingState();
  }
}

async function pauseRecording() {
  if (recordingRequestPending || recordingState.pendingStop ||
      (!recordingState.recording && !recordingState.paused)) return;
  recordingRequestPending = true; renderRecordingState();
  try {
    const response = await fetchStatusResource(liveApiUrl('/capture/pause'), {method: 'POST',
      headers: {'Content-Type': 'application/json', 'X-VectorWarp-Intent': 'recording-pause-v1'},
      body: JSON.stringify({paused: !recordingState.paused}), cache: 'no-store'});
    if (!response.ok) throw new Error('Recording pause unavailable');
    await readRecordingState();
  } catch (_) { await readRecordingState(); }
  finally { recordingRequestPending = false; renderRecordingState(); }
}

function addRecordingControl() {
  // Starting/stopping raw-IQ capture is an operational action, not a chart
  // feature. Only explicitly opted-in live radar pages may expose it.
  if (selectedNode() !== 'local' || document.body?.dataset.captureControls !== 'true') return;
  const visual = document.getElementById('data');
  if (!visual || document.getElementById('recording-control')) return;
  const panel = visual.closest('.panel') || visual.parentElement;
  const control = document.createElement('div');
  control.id = 'recording-control';
  control.className = 'recording-control';
  control.setAttribute('role', 'status');
  control.setAttribute('aria-live', 'polite');
  control.innerHTML = '<div class="recording-status"><span class="recording-dot"></span>Checking recording…</div><div class="recording-copy">Press Space to start. Press again to stop. <a href="/display/recordings">Browse recordings</a></div><button class="recording-pause button-secondary" type="button" hidden>Pause</button><button class="recording-toggle" type="button">Start recording</button>';
  control.querySelector('.recording-pause').addEventListener('click', pauseRecording);
  control.querySelector('.recording-toggle')
    .addEventListener('click', toggleRecording);
  panel.classList.add('recording-panel');
  panel.appendChild(control);
  if (!window.blah2RecordingKeyboardInstalled) {
    window.blah2RecordingKeyboardInstalled = true;
    document.addEventListener('keydown', event => {
      const tag = event.target?.tagName?.toLowerCase();
      if (event.code !== 'Space' || event.repeat || event.altKey ||
          event.ctrlKey || event.metaKey || event.shiftKey ||
          ['input', 'textarea', 'select', 'button'].includes(tag) ||
          event.target?.isContentEditable) return;
      event.preventDefault();
      toggleRecording();
    });
  }
  readRecordingState();
  if (window.blah2RecordingRenderTimer)
    window.clearInterval(window.blah2RecordingRenderTimer);
  window.blah2RecordingRenderTimer = window.setInterval(
    renderRecordingState, 1000);
  if (window.blah2RecordingSyncTimer)
    window.clearInterval(window.blah2RecordingSyncTimer);
  window.blah2RecordingSyncTimer = window.setInterval(
    readRecordingState, 4000);
}

function addFullscreenControl() {
  const visual = document.getElementById('data');
  if (!visual || document.querySelector('.fullscreen-button')) return;
  const panel = visual.closest('.panel') || visual.parentElement;
  const button = document.createElement('button');
  button.className = 'fullscreen-button';
  button.type = 'button';
  const labelFullscreen = active => {
    const label = active ? 'Exit fullscreen' : 'Fullscreen';
    button.textContent = active ? '×' : '⛶';
    button.setAttribute('aria-label', label);
    button.setAttribute('title', label);
  };
  labelFullscreen(false);
  const fullscreenElement = () => document.fullscreenElement || document.webkitFullscreenElement;
  const fallbackActive = () => panel.classList.contains('fullscreen-fallback');
  const moveChannelControl = active => {
    const control = document.getElementById('shared-illuminator-control');
    if (!control) return;
    if (active) panel.appendChild(control);
    else {
      const target = illuminatorControlTarget();
      const state = target?.querySelector?.('.view-state');
      if (state) target.insertBefore(control, state);
      else target?.appendChild(control);
    }
  };
  const setFallback = active => {
    moveChannelControl(active);
    panel.classList.toggle('fullscreen-fallback', active);
    document.documentElement.classList.toggle('fullscreen-page', active);
    document.body.classList.toggle('fullscreen-page', active);
    labelFullscreen(active);
  };
  button.addEventListener('click', async () => {
    if (fallbackActive()) {
      setFallback(false);
      return;
    }
    const exitFullscreen = document.exitFullscreen || document.webkitExitFullscreen;
    const requestFullscreen = panel.requestFullscreen || panel.webkitRequestFullscreen;
    try {
      if (fullscreenElement() && exitFullscreen) await exitFullscreen.call(document);
      else if (requestFullscreen) await requestFullscreen.call(panel);
      else setFallback(true);
    } catch (_) {
      // iPhone Safari does not expose element fullscreen. Keep the radar usable
      // with an in-page fullscreen mode instead of leaving a dead control.
      setFallback(true);
    }
  });
  panel.classList.add('fullscreen-target');
  panel.classList.add('has-fullscreen');
  const toolbar = typeof panel.querySelector === 'function' ? panel.querySelector('.radar-toolbar') : null;
  const controlTarget = toolbar || panel;
  addRadarViewControl(panel, controlTarget);
  controlTarget.appendChild(button);
  let resizePending = false;
  let resizeInFlight = false;
  let resizeRequested = false;
  let waitingForMap = false;
  const resizePlot = () => {
    if (resizePending) return;
    if (resizeInFlight) { resizeRequested = true; return; }
    resizePending = true;
    window.requestAnimationFrame(() => {
      resizePending = false;
      if (!window.Plotly || !visual._fullLayout) return;
      // ResizeObserver can fire while Plotly is still creating its Mapbox
      // style. A concurrent relayout then tries to add sources before load.
      const mapbox = visual._fullLayout.mapbox;
      const map = mapbox?._subplot?.map;
      if (mapbox && (!map || !map.isStyleLoaded())) {
        if (!waitingForMap && visual.once) {
          waitingForMap = true;
          visual.once('plotly_afterplot', () => {
            waitingForMap = false;
            resizePlot();
          });
        }
        return;
      }
      const bounds = visual.getBoundingClientRect();
      if (bounds.width < 1 || bounds.height < 1) return;
      const width = Math.floor(bounds.width), height = Math.floor(bounds.height);
      if (visual.layout?.width === width && visual.layout?.height === height) return;
      try {
        resizeInFlight = true;
        Promise.resolve(window.Plotly.relayout(visual, {
          width,
          height,
          autosize: true
        })).catch(error => {
          window.blah2PlotResizeError = error?.message || String(error);
        }).finally(() => {
          resizeInFlight = false;
          if (resizeRequested) { resizeRequested = false; resizePlot(); }
        });
      } catch (error) {
        resizeInFlight = false;
        window.blah2PlotResizeError = error?.message || String(error);
      }
    });
  };
  if (window.ResizeObserver) {
    const observer = new window.ResizeObserver(resizePlot);
    observer.observe(panel);
    observer.observe(visual);
  }
  window.addEventListener('resize', resizePlot);
  const fullscreenChanged = () => {
    labelFullscreen(Boolean(fullscreenElement()));
    moveChannelControl(fullscreenElement() === panel);
    resizePlot();
    window.setTimeout(resizePlot, 120);
    window.setTimeout(resizePlot, 360);
  };
  document.addEventListener('fullscreenchange', fullscreenChanged);
  document.addEventListener('webkitfullscreenchange', fullscreenChanged);
  document.addEventListener('keydown', event => {
    if (event.key === 'Escape' && fallbackActive()) setFallback(false);
  });
}

function configuredApiPort() {
  try {
    const requested = new URLSearchParams(window.location.search).get('apiPort');
    if (/^\d{1,5}$/.test(requested || '') &&
        Number(requested) >= 1 && Number(requested) <= 65535) {
      window.localStorage.setItem('blah2-api-port', requested);
      return requested;
    }
    if (/^\d{1,5}$/.test(window.BLAH2_API_PORT || '')) return String(window.BLAH2_API_PORT);
    const saved = window.localStorage.getItem('blah2-api-port');
    if (/^\d{1,5}$/.test(saved || '') &&
        Number(saved) >= 1 && Number(saved) <= 65535) return saved;
  } catch (_) { /* Storage can be disabled by browser policy. */ }
  return '3000';
}

function rememberApiPort(config) {
  const port = Number(config?.network?.ports?.api);
  if (!Number.isInteger(port) || port < 1 || port > 65535) return;
  try { window.localStorage.setItem('blah2-api-port', String(port)); }
  catch (_) { /* Storage can be disabled by browser policy. */ }
  apiEndpoint = null;
}

let apiEndpoint = null;
let apiDiscovery = null;

function localApiUrl(path) {
  return apiEndpoint ? `${apiEndpoint}${path}` : path;
}

function nodeApiUrl(node, path) {
  const id = typeof node === 'string' ? node : node?.id;
  const isLocal = !node || node === 'local' || node?.local === true || id === 'local';
  const prefix = isLocal ? '' : `/api/federation/nodes/${encodeURIComponent(id)}`;
  return localApiUrl(`${prefix}${path}`);
}

function liveApiUrl(path) {
  const node = selectedNode();
  const mapped = node !== 'local' && /^\/(api|stash|capture)(\/|$)/.test(path) &&
    !path.startsWith('/api/federation/') &&
    !path.startsWith('/api/tracker/fused') ? `/api/federation/nodes/${encodeURIComponent(node)}${path}` : path;
  return apiEndpoint ? `${apiEndpoint}${mapped}` : mapped;
}

function selectedNode() {
  try {
    const normalized = (window.location.pathname || '/').replace(/\/index\.html$/, '')
      .replace(/\/+$/, '') || '/';
    // Settings mutations always target the local installation, without erasing
    // the persisted node selection for other pages.
    if (normalized === '/display/configuration') return 'local';
    const id = new URLSearchParams(window.location.search).get('federationNode') || window.sessionStorage.getItem('vectorwarp-node');
    return /^[a-z0-9][a-z0-9_-]{0,63}$/.test(id || '') ? id : 'local'; }
  catch (_) { return 'local'; }
}


function pageOrigin() {
  return window.location.origin || `${window.location.protocol}//${window.location.hostname}${window.location.port ? `:${window.location.port}` : ''}`;
}

// Mobile browsers and remote LAN/VPN routes can briefly take longer than a
// local desktop request without the radar being unavailable.  Keep a bounded
// timeout, but do not turn normal network jitter into a page-wide failure.
async function readResponse(url, options = {}, timeoutMs = 5000) {
  const controller = new AbortController();
  let timeout;
  try {
    return await Promise.race([
      (async () => {
        const response = await fetch(url, {...options, signal: controller.signal});
        const body = await response.text();
        return {ok: response.ok, status: response.status, headers: response.headers,
          text: async () => body, json: async () => JSON.parse(body)};
      })(),
      new Promise((_, reject) => {
        timeout = window.setTimeout(() => {
          controller.abort();
          reject(new Error('Request timed out'));
        }, timeoutMs);
      })
    ]);
  } finally {
    window.clearTimeout(timeout);
  }
}

async function discoverApiEndpoint() {
  if (apiEndpoint !== null) return apiEndpoint;
  if (!apiDiscovery) apiDiscovery = (async () => {
    const origin = pageOrigin();
    const direct = new URL(origin);
    direct.port = configuredApiPort();
    const requested = new URLSearchParams(window.location.search).get('apiPort');
    const explicitPort = /^\d+$/.test(requested || '') && Number(requested) > 0 && Number(requested) <= 65535;
    const candidates = window.location.protocol === 'https:' ? [origin] :
      explicitPort ? [direct.origin, origin] : [origin, direct.origin];
    for (const base of new Set(candidates)) {
      try {
        const response = await readResponse(`${base}/api/system/status`, {cache: 'no-store'});
        if (!response.ok) continue;
        const status = await response.json();
        if (typeof status.serverId !== 'string' || typeof status.radar !== 'string') continue;
        apiEndpoint = base === origin ? '' : base;
        if (typeof document !== 'undefined' && document.querySelectorAll) routeApiLinks();
        return apiEndpoint;
      } catch (_) { /* A static web server need not serve the API itself. */ }
    }
    throw new Error('VectorWarp API unavailable. Check its address or reverse-proxy routes.');
  })().finally(() => { apiDiscovery = null; });
  return apiDiscovery;
}

async function fetchStatusResource(url, options = {}, timeoutMs = 5000) {
  const {direct, ...fetchOptions} = options || {};
  if (!direct && selectedNode() !== 'local' && !['GET', 'HEAD'].includes((fetchOptions.method || 'GET').toUpperCase()))
    throw new Error('Remote nodes are read-only');
  const parsed = new URL(url, pageOrigin());
  const internal = /^\/(api|stash|capture)(\/|$)/.test(parsed.pathname) &&
    parsed.hostname === new URL(pageOrigin()).hostname;
  if (!internal) return readResponse(url, fetchOptions, timeoutMs);
  await discoverApiEndpoint();
  try {
    // URLs created before discovery/restart must also follow the selected API.
    const target = direct ? localApiUrl(parsed.pathname + parsed.search) :
      liveApiUrl(parsed.pathname + parsed.search);
    return await readResponse(target, fetchOptions, timeoutMs);
  } catch (error) {
    // A slow response does not invalidate a successfully discovered endpoint.
    // Clearing it here caused every timeout to start another discovery request,
    // amplifying a brief mobile-network delay into a refresh storm.  Real
    // transport failures still trigger discovery on the next request.  Writes
    // are never replayed in either case.
    if (error?.message !== 'Request timed out') apiEndpoint = null;
    throw error;
  }
}

// Keep useful read-only API snapshots on the device between page navigations.
// HTTP remains authoritative: live radar data is refreshed immediately in the
// background and may only bridge a short transport interruption. Long-lived
// entries are limited to metadata whose meaning does not change every CPI.
const clientJsonMemoryCache = new Map();
const clientJsonRequests = new Map();
const CLIENT_JSON_CACHE_PREFIX = 'vectorwarp-json-v2:';

function clientJsonCachePolicy(url) {
  const parsed = new URL(url, pageOrigin());
  // Preserve the underlying resource's freshness rules through the fixed
  // federation prefix. Remote live frames must not inherit the generic
  // five-minute stale fallback merely because the portal proxied them.
  const path = parsed.pathname.replace(
    /^\/api\/federation\/nodes\/[a-z0-9][a-z0-9_-]{0,63}(?=\/(?:api|stash|capture)(?:\/|$))/, '');
  // Fusion positions and association flags are live state. A failed request
  // must not replay stale positions as motion or old flags as current evidence.
  if (['/api/tracker/fused', '/api/live-aircraft-associations',
    '/api/federation/live-aircraft-associations'].includes(path))
    return {freshMs: 0, staleMs: 0, storage: null};
  if (path === '/api/adsb' && parsed.searchParams.get('presentation') === 'latest')
    return {freshMs: 0, staleMs: 0, storage: null};
  if (/^\/(?:stash|capture)(?:\/|$)/.test(path) ||
      /^\/api\/(?:iqdata|spectrum)(?:\/|$)/.test(path))
    return {freshMs: 0, staleMs: 0, storage: null};
  if (/^\/api\/adsb\/aircraft-photo\//.test(path))
    return {freshMs: 24 * 3600000, staleMs: 30 * 86400000, storage: 'local'};
  if (path === '/api/radar/coverage' || path === '/api/map/imagery')
    return {freshMs: path === '/api/radar/coverage' ? 30000 : 3600000,
      staleMs: 7 * 86400000, storage: 'local'};
  if (/^\/api\/(?:runtime\/config|config\/capabilities|receiver-profiles)(?:\/|$)/.test(path))
    return {freshMs: 2000, staleMs: 24 * 3600000, storage: 'session'};
  if (/^\/api\/(?:adsb(?:\/delay-doppler)?|detection|tracker|bearing|locations|timing)(?:\/|$)/.test(path))
    return {freshMs: 100, staleMs: 30000, storage: 'session'};
  if (path === '/api/system/status' || path === '/api/adsb/status')
    return {freshMs: 1000, staleMs: 15000, storage: 'session'};
  return {freshMs: 1000, staleMs: 300000, storage: 'session'};
}

function clientJsonStorage(kind) {
  if (typeof window === 'undefined') return null;
  try { return kind === 'local' ? window.localStorage : kind === 'session' ? window.sessionStorage : null; }
  catch (_) { return null; }
}

function clientJsonKey(url, options = {}) {
  const parsed = new URL(url, pageOrigin());
  const scope = options?.direct ? 'direct' : selectedNode();
  return `${scope}:${parsed.pathname}${parsed.search}`;
}

function readClientJsonCache(key, policy) {
  const memory = clientJsonMemoryCache.get(key);
  if (memory && Date.now() - memory.at <= policy.staleMs) return memory;
  if (memory) clientJsonMemoryCache.delete(key);
  const storage = clientJsonStorage(policy.storage);
  if (!storage) return null;
  try {
    const entry = JSON.parse(storage.getItem(CLIENT_JSON_CACHE_PREFIX + key) || 'null');
    if (!entry || !Number.isFinite(entry.at) || Date.now() - entry.at > policy.staleMs) {
      storage.removeItem(CLIENT_JSON_CACHE_PREFIX + key);
      return null;
    }
    clientJsonMemoryCache.set(key, entry);
    return entry;
  } catch (_) { return null; }
}

function writeClientJsonCache(key, value, policy) {
  const entry = {at: Date.now(), value};
  clientJsonMemoryCache.set(key, entry);
  const storage = clientJsonStorage(policy.storage);
  if (!storage) return;
  try {
    const serialized = JSON.stringify(entry);
    // Do not evict map tiles or user preferences for a giant API payload.
    if (serialized.length <= 750000) storage.setItem(CLIENT_JSON_CACHE_PREFIX + key, serialized);
  } catch (_) { /* A full/private browser cache must not affect live data. */ }
}

async function fetchCachedJsonResource(url, options = {}, overrides = {}) {
  const method = String(options.method || 'GET').toUpperCase();
  if (method !== 'GET') {
    const response = await fetchStatusResource(url, options, overrides.timeoutMs || 5000);
    if (!response.ok) throw new Error(`${url} returned ${response.status}`);
    const text = await response.text();
    return text.trim() ? JSON.parse(text) : null;
  }
  const policy = {...clientJsonCachePolicy(url), ...overrides};
  const key = clientJsonKey(url, options);
  const cached = readClientJsonCache(key, policy);
  const age = cached ? Date.now() - cached.at : Infinity;
  if (cached && age <= policy.freshMs) return cached.value;
  const refresh = () => {
    if (clientJsonRequests.has(key)) return clientJsonRequests.get(key);
    const request = fetchStatusResource(url, {...options, cache: 'no-store'}, policy.timeoutMs || 5000)
      .then(async response => {
        if (!response.ok) throw new Error(`${url} returned ${response.status}`);
        const text = await response.text();
        const value = text.trim() ? JSON.parse(text) : null;
        writeClientJsonCache(key, value, policy);
        return value;
      }).finally(() => clientJsonRequests.delete(key));
    clientJsonRequests.set(key, request);
    return request;
  };
  if (cached && age <= policy.staleMs && overrides.awaitFresh !== true) {
    refresh().catch(() => {});
    return cached.value;
  }
  try { return await refresh(); }
  catch (error) {
    if (cached && age <= policy.staleMs) return cached.value;
    throw error;
  }
}

// The SDK reports overload events, not measured clipping or overall RF quality.
// Counts keep events visible even if detection and recovery occur between polls.
function rspDuoOverloadStatus(status, expected = false, now = Date.now()) {
  const processor = status?.processor;
  const unavailable = message => ({visible: true, severity: 'unavailable', message, channels: []});
  if (processor?.receiver !== 'RspDuo') return expected ? unavailable(processor ?
    'RSPduo is not the running receiver. Overload status unavailable.' :
    'No current RSPduo status. Overload status unavailable.') : {visible: false};
  if (processor.input === 'replay')
    return unavailable('Replay is running. Live RSPduo overload status unavailable.');
  if (status.processorFresh !== true)
    return unavailable('RSPduo status is stale. Current overload state is unknown.');
  if (['scheduled', 'running'].includes(status.restart?.state))
    return unavailable('Receiver restarting. Current overload state is unknown.');
  if (processor.input !== 'live' || processor.state !== 'live')
    return unavailable(processor.state === 'stopped' ?
      'Receiver stopped. Current overload state is unknown.' :
      'Receiver is not capturing live input. Current overload state is unknown.');
  const health = processor.receiverHealth;
  const count = value => Number.isSafeInteger(value) && value >= 0;
  const validChannel = channel => channel && typeof channel.active === 'boolean' &&
    ['detectedCount', 'correctedCount', 'lastDetectedAt', 'lastCorrectedAt'].every(key => count(channel[key])) &&
    channel.correctedCount <= channel.detectedCount &&
    channel.detectedCount - channel.correctedCount === (channel.active ? 1 : 0) &&
    (channel.detectedCount === 0) === (channel.lastDetectedAt === 0) &&
    (channel.correctedCount === 0) === (channel.lastCorrectedAt === 0);
  if (health?.schema !== 1 || health.receiver !== 'RspDuo' ||
      !count(health.ackFailures) || !['A', 'B'].every(key => validChannel(health.overload?.[key])))
    return unavailable('RSPduo overload telemetry unavailable. An older installed receiver module may need a rebuild.');
  if (health.monitoring !== true)
    return unavailable('RSPduo overload monitoring is not active. Current overload state is unknown.');
  const channels = ['A', 'B'].map(key => {
    const channel = health.overload[key];
    const recovered = channel.correctedCount > 0;
    const recent = recovered && channel.lastCorrectedAt > 0 &&
      now >= channel.lastCorrectedAt && now - channel.lastCorrectedAt < 60000;
    return {...channel, label: `${key} (${key === 'A' ? 'reference' : 'surveillance'})`,
      state: channel.active ? 'Overload active' : recent ? 'Recently recovered' :
        recovered ? 'Recovered' : channel.detectedCount > 0 ? 'Overload reported earlier' : 'No overload reported'};
  });
  const severity = channels.some(channel => channel.active) ? 'bad' :
    health.ackFailures || channels.some(channel => channel.detectedCount || channel.correctedCount) ? 'warning' : 'neutral';
  const message = channels.map(channel => `${channel.label}: ${channel.state.toLowerCase()}` +
    (channel.detectedCount ? ` (${channel.detectedCount} detected)` : '')).join(' · ') +
    (health.ackFailures ? ` · SDK acknowledgement failures: ${health.ackFailures}; overload reports may be incomplete.` : '');
  return {visible: true, severity, message, channels, ackFailures: health.ackFailures};
}

function renderReceiverHealth(status, target = document.getElementById('receiver-health-status'), detailed = false) {
  if (!target) return;
  const input = status?.processor?.receiverHealth?.inputQuality;
  if (input && Array.isArray(input.channels)) {
    const channels = input.channels.filter(channel => Number(channel.sampledComponents) >= 65536);
    if (channels.length) {
      const unsafe = channels.filter(channel => channel.railFraction > .00001 ||
        channel.p999Fraction > .70);
      const view = {visible: unsafe.length > 0, severity: 'bad', channels: unsafe,
        message: unsafe.map(channel => `input ${channel.channel}: gain ${channel.gainDb} dB, ` +
          `p99.9 ${(100 * channel.p999Fraction).toFixed(1)}%, ` +
          `clipped ${(100 * channel.railFraction).toFixed(4)}%`).join(' · ')};
      const receiver = status?.processor?.receiver || input.receiver || 'Receiver';
      target.dataset.receiver = receiver; target.hidden = !view.visible;
      const signature = JSON.stringify(view);
      if (target.dataset.healthView === signature) return;
      target.dataset.healthView = signature; target.dataset.severity = view.severity;
      target.replaceChildren();
      if (view.visible) {
        const message = document.createElement(detailed ? 'p' : 'span');
        message.textContent = `${receiver} RF input degraded · ${view.message}`;
        target.appendChild(message);
        const link = document.createElement('a'); link.href = '/display/configuration';
        link.textContent = 'Receiver gain settings'; target.appendChild(link);
      }
      return;
    }
  }
  const expectsOverload = detailed || status?.processor?.receiver === 'RspDuo' ||
    (!status?.processor && target.dataset.receiver === 'RspDuo');
  if (!expectsOverload) {
    target.dataset.receiver = ''; target.hidden = true; target.replaceChildren();
    return;
  }
  const expected = detailed || expectsOverload;
  const view = rspDuoOverloadStatus(status, expected);
  target.dataset.receiver = view.visible ? 'RspDuo' : '';
  target.hidden = !view.visible;
  // Avoid re-announcing identical status every two seconds to screen readers.
  const signature = JSON.stringify(view);
  if (target.dataset.healthView === signature) return;
  target.dataset.healthView = signature;
  target.dataset.severity = view.severity || '';
  target.replaceChildren();
  if (!view.visible) return;
  const message = document.createElement(detailed ? 'p' : 'span');
  message.textContent = detailed ? view.message : `RSPduo overload · ${view.message}`;
  if (detailed) {
    const heading = document.createElement('h3');
    heading.textContent = 'RSPduo overload check';
    message.setAttribute('role', 'status');
    message.setAttribute('aria-live', 'polite');
    target.append(heading, message);
    const channels = document.createElement('div');
    channels.className = 'receiver-health-channels';
    const eventTime = timestamp => timestamp ? new Date(timestamp).toLocaleString() : 'None reported';
    for (const channel of view.channels) {
      const card = document.createElement('div');
      const title = document.createElement('strong');
      title.textContent = channel.label;
      const state = document.createElement('p');
      state.textContent = channel.state;
      const counts = document.createElement('p');
      counts.textContent = `Detected: ${channel.detectedCount} · Recovered: ${channel.correctedCount}`;
      const times = document.createElement('p');
      times.textContent = `Last detected: ${eventTime(channel.lastDetectedAt)}. Last recovered: ${eventTime(channel.lastCorrectedAt)}.`;
      card.append(title, state, counts, times); channels.appendChild(card);
    }
    target.appendChild(channels);
    const help = document.createElement('p');
    help.textContent = 'Counts reset when receiver capture starts. SDRplay overload events do not prove continuous ADC clipping. “No overload reported” does not guarantee RF quality. ' +
      'If overload repeats, increase the affected channel’s gain reduction with AGC off, or choose a higher LNA state to reduce RF gain. With AGC on, try a more negative AGC target. Use Save & Restart, then check both channels again.';
    const guidance = document.createElement('details');
    const summary = document.createElement('summary'); summary.textContent = 'Overload guidance';
    guidance.append(summary, help);
    target.appendChild(guidance);
  } else {
    target.appendChild(message);
    const link = document.createElement('a');
    link.href = '/display/configuration';
    link.textContent = 'Receiver gain settings';
    target.appendChild(link);
  }
}

function replayTime(samples, rate) {
  const seconds = rate > 0 ? Math.max(0, samples / rate) : 0;
  return `${Math.floor(seconds / 60)}:${String(Math.floor(seconds % 60)).padStart(2, '0')}`;
}
async function replayCommand(action, seconds) {
  const response = await fetchStatusResource(liveApiUrl('/api/replay/control'), {
    method: 'POST', cache: 'no-store', headers: {'Content-Type': 'application/json',
      'X-VectorWarp-Intent': 'replay-control-v1'},
    body: JSON.stringify(seconds === undefined ? {action} : {action, seconds})});
  if (!response.ok) throw new Error((await response.json().catch(() => ({}))).error || 'Replay control failed');
}
function renderReplayTransport(processor) {
  let bar = document.getElementById('replay-transport');
  const remoteOrEmbedded = selectedNode() !== 'local' ||
    new URLSearchParams(window.location.search).get('federationEmbed') === '1';
  // Replay mutation is intentionally local-only. Hiding the transport also
  // prevents remote/aggregate views from polling an endpoint the read-only
  // federation allowlist deliberately does not expose.
  if (remoteOrEmbedded) processor = null;
  if (processor?.input !== 'replay') {
    if (bar) bar.hidden = true;
    if (window.blah2ReplayStatusTimer) {
      window.clearInterval(window.blah2ReplayStatusTimer);
      window.blah2ReplayStatusTimer = null;
    }
    return;
  }
  if (!document.body || typeof document.createElement !== 'function') return;
  if (!bar) {
    bar = document.createElement('aside'); bar.id = 'replay-transport'; bar.className = 'replay-transport';
    bar.setAttribute('aria-label', 'Recording playback');
    bar.innerHTML = '<button data-replay="skip" data-seconds="-10" title="Back 10 seconds">−10</button><button class="replay-play" data-replay="pause">Pause</button><button data-replay="skip" data-seconds="10" title="Forward 10 seconds">+10</button><span class="replay-current">0:00</span><input class="replay-scrubber" type="range" min="0" max="1" step="0.001" value="0" aria-label="Recording position"><span class="replay-total">0:00</span>';
    document.body.appendChild(bar);
    bar.addEventListener('click', async event => {
      const button = event.target.closest('button[data-replay]'); if (!button) return;
      button.disabled = true;
      try { await replayCommand(button.dataset.replay, button.dataset.seconds === undefined ? undefined : Number(button.dataset.seconds)); }
      catch (error) { button.title = error.message; }
      finally { button.disabled = false; }
    });
    bar.querySelector('.replay-scrubber').addEventListener('change', event =>
      replayCommand('seek', Number(event.target.value)).catch(() => {}));
  }
  bar.hidden = false;
  const rate = processor.sampleRate || 1, total = processor.totalSamples || 0;
  const position = Math.min(total, processor.positionSamples || 0);
  const scrubber = bar.querySelector('.replay-scrubber');
  if (document.activeElement !== scrubber) scrubber.value = String(position / rate);
  scrubber.max = String(total / rate || 1);
  bar.querySelector('.replay-current').textContent = replayTime(position, rate);
  bar.querySelector('.replay-total').textContent = replayTime(total, rate);
  const play = bar.querySelector('.replay-play'), paused = processor.state === 'paused';
  play.textContent = paused ? 'Play' : 'Pause'; play.dataset.replay = paused ? 'play' : 'pause';
  if (!window.blah2ReplayStatusTimer) window.blah2ReplayStatusTimer = window.setInterval(async () => {
    if (document.hidden || window.blah2ReplayStatusPending) return;
    window.blah2ReplayStatusPending = true;
    try {
      const response = await fetchStatusResource(liveApiUrl('/api/replay/status'), {cache: 'no-store'});
      const value = response.ok ? await response.json() : null;
      if (!value?.active) return renderReplayTransport(null);
      renderReplayTransport({input: 'replay', state: value.state,
        positionSamples: value.position_samples, totalSamples: value.total_samples,
        sampleRate: value.sample_rate_hz});
    } catch (_) { /* The normal health poll retains the last known position. */ }
    finally { window.blah2ReplayStatusPending = false; }
  }, 500);
}

// Acknowledgement is browser-local; the API retains the migration evidence.
const acknowledgedConfigMigrations = new Set();
function showConfigMigrations(receipts, history = false, evidence = {}) {
  // Read-only wall displays cannot review or apply migrations. A modal here
  // obscures live radar and leaks operator-only command details onto kiosks.
  if (!history && document.body?.classList?.contains('distance-view')) return;
  if (!Array.isArray(receipts)) receipts = [];
  const prefix = `vectorwarp:config-migration:v1:${new URL(liveApiUrl('/api/config'), window.location.href).href}:`;
  const unseen = receipt => {
    const key = prefix + receipt.id;
    if (acknowledgedConfigMigrations.has(key)) return false;
    try { if (window.localStorage.getItem(key) === 'seen') return false; } catch (_) {}
    return true;
  };
  const selected = receipts.filter(receipt => receipt && typeof receipt.id === 'string' &&
    Array.isArray(receipt.changes) && receipt.changes.length && (history || unseen(receipt)));
  const review = evidence.radarPlanReview?.required && typeof evidence.radarPlanReview.id === 'string' ?
    {...evidence.radarPlanReview, id: `plan-review:${evidence.radarPlanReview.id}`} : null;
  const showReview = review && (history || unseen(review));
  if ((!selected.length && !showReview && !(history && (evidence.configMigrationError || evidence.configMigrationOmitted > 0))) ||
      document.getElementById('config-migration-dialog') ||
      document.querySelector('dialog[open]')) return;
  const previouslyFocused = document.activeElement;
  const dialog = document.createElement('dialog');
  dialog.id = 'config-migration-dialog';
  dialog.className = 'site-dialog config-migration-dialog';
  dialog.setAttribute('aria-labelledby', 'config-migration-title');
  const title = document.createElement('h2');
  title.tabIndex = -1;
  title.id = 'config-migration-title'; title.textContent = history ? 'Upgrade changes' :
    showReview && !selected.length ? 'Radar plan review required' : 'Configuration updated';
  dialog.appendChild(title);
  if (history && (evidence.configMigrationError || evidence.configMigrationOmitted > 0)) {
    const note = document.createElement('p');
    note.textContent = evidence.configMigrationError ? `Upgrade history unavailable: ${evidence.configMigrationError}` :
      `${evidence.configMigrationOmitted} earlier receipts are no longer retained.`;
    dialog.appendChild(note);
  }
  const value = (entry, present) => present === false ? 'not set' : JSON.stringify(entry);
  if (showReview) {
    const message = document.createElement('p'); message.textContent = review.message;
    const instructions = document.createElement('p'); instructions.textContent = review.instructions;
    const destination = document.createElement('p'); destination.textContent = `Reviewed pin destination: ${review.contractFile}`;
    dialog.append(message, instructions, destination);
    for (const [label, command] of [['Preview command arguments', review.previewCommand],
      ['Verify reviewed file command arguments', review.acceptCommand]]) {
      if (!Array.isArray(command)) continue;
      const heading = document.createElement('h3'); heading.textContent = label;
      const code = document.createElement('pre'); code.textContent = JSON.stringify(command, null, 2);
      dialog.append(heading, code);
    }
  }
  for (const receipt of selected) {
    const heading = document.createElement('h3');
    heading.textContent = receipt.standard || 'Upgrade changes';
    dialog.appendChild(heading);
    if (receipt.createdAt) {
      const date = document.createElement('time');
      date.dateTime = receipt.createdAt; date.textContent = receipt.createdAt;
      dialog.appendChild(date);
    }
    const changes = document.createElement('ul');
    for (const change of receipt.changes) {
      const row = document.createElement('li');
      const field = document.createElement('code'); field.textContent = change.path;
      const transition = document.createElement('div');
      transition.textContent = `${value(change.before, change.beforePresent)} → ${value(change.after, change.afterPresent)}`;
      const reason = document.createElement('p'); reason.textContent = change.reason || '';
      row.append(field, transition, reason); changes.appendChild(row);
    }
    dialog.appendChild(changes);
  }
  const link = document.createElement('a');
  link.href = liveApiUrl('/api/config/migrations');
  link.target = '_blank'; link.rel = 'noreferrer'; link.textContent = 'View migration receipts (JSON)';
  const actions = document.createElement('div'); actions.className = 'site-dialog-actions';
  const close = document.createElement('button');
  close.type = 'button'; close.className = 'button-primary'; close.textContent = 'Got it';
  const acknowledge = () => {
    for (const receipt of [...selected, ...(showReview ? [review] : [])]) {
      const key = prefix + receipt.id; acknowledgedConfigMigrations.add(key);
      try { window.localStorage.setItem(key, 'seen'); } catch (_) {}
    }
    if (typeof dialog.close === 'function') dialog.close();
    dialog.remove(); previouslyFocused?.focus();
  };
  close.addEventListener('click', acknowledge);
  dialog.addEventListener('cancel', event => { event.preventDefault(); acknowledge(); });
  actions.appendChild(close); dialog.append(link, actions); document.body.appendChild(dialog);
  if (typeof dialog.showModal === 'function') dialog.showModal(); else dialog.setAttribute('open', '');
  title.focus({preventScroll: true});
  dialog.scrollTop = 0;
}

function renderConfigMigrationHistory(target, receipts, evidence = {}) {
  if (!receipts?.length && !evidence.configMigrationError && !evidence.configMigrationOmitted && !evidence.radarPlanReview?.required) return;
  const button = document.createElement('button');
  button.type = 'button'; button.className = 'button-secondary';
  button.id = 'config-migration-history';
  button.textContent = evidence.radarPlanReview?.required ? 'Review radar plan' :
    evidence.configMigrationError ? 'Upgrade history needs attention' : 'Upgrade changes';
  button.addEventListener('click', () => showConfigMigrations(receipts, true, evidence));
  target.appendChild(button);
  showConfigMigrations(receipts, false, evidence);
}

async function refreshLiveStatus() {
  const radarLabel = document.getElementById('live-status');
  const adsbLabel = document.getElementById('adsb-status');
  const processorAlert = document.getElementById('processor-alert');
  if (!radarLabel || document.hidden || window.blah2LiveStatusPending) return;
  window.blah2LiveStatusPending = true;
  try {
    const response = await fetchStatusResource(liveApiUrl('/api/system/status?summary=1'), {cache: 'no-store'});
    if (!response.ok) throw new Error('Radar status unavailable');
    const status = await response.json();
    showConfigMigrations(status.configMigrations, false, status);
    renderReceiverHealth(status);
    const processor = status.processorFresh ? status.processor : null;
    renderReplayTransport(processor);
    const replay = processor?.input === 'replay' ? processor : null;
    const restarting = ['scheduled', 'running'].includes(status.restart?.state);
    let label;
    if (processor?.state === 'error') {
      label = replay ? 'REPLAY ERROR' : 'INPUT ERROR';
    } else if (replay) {
      const progress = replay.totalSamples > 0 ? ` ${Math.min(100, Math.floor(100 * replay.positionSamples / replay.totalSamples))}%` : '';
      label = replay.state === 'error' ? 'REPLAY ERROR' : replay.state === 'complete' ? 'REPLAY COMPLETE' :
        replay.state === 'stopped' ? 'REPLAY STOPPED' : `REPLAY ${replay.state.toUpperCase()}${progress}`;
    } else label = restarting ? 'RESTARTING' : status.errors?.length ? 'ERROR' :
      status.radar === 'receiving' ? 'ONLINE' : status.radar === 'degraded' ?
        'RF DEGRADED' : status.radar === 'stale' ? 'STALE' : 'OFFLINE';
    updateLiveStatusLabel(radarLabel, 'RADAR', label, label === 'ONLINE');
    radarLabel.title = processor?.error || status.errors?.[0] || status.message || '';
    rememberLiveStatus('RADAR', label, label === 'ONLINE', radarLabel.title);
    if (processorAlert) {
      processorAlert.textContent = processor?.error || '';
      processorAlert.hidden = !processor?.error;
    }
    window.blah2AdsbEnabled = replay ? status.recordedAdsb === true : status.adsbEnabled === true;
    if (adsbLabel) {
      adsbLabel.hidden = !window.blah2AdsbEnabled;
      const adsbDue = !window.blah2AdsbStatusAt || Date.now() - window.blah2AdsbStatusAt >= 10000;
      if (window.blah2AdsbEnabled && adsbDue) {
        try {
          const adsbResponse = await fetchStatusResource(liveApiUrl('/api/adsb/status'), {cache: 'no-store'});
          if (!adsbResponse.ok) throw new Error('ADS-B status unavailable');
          const feeds = await adsbResponse.json();
          window.blah2AdsbStatusAt = Date.now();
          const label = feeds.online ? 'ONLINE' : feeds.aircraft?.available || feeds.delayDoppler?.available ? 'PARTIAL' : 'OFFLINE';
          updateLiveStatusLabel(adsbLabel, 'ADS-B', label, feeds.online);
          adsbLabel.title = [feeds.aircraft?.message, feeds.delayDoppler?.message].filter(Boolean).join(' · ');
          rememberLiveStatus('ADS-B', label, feeds.online, adsbLabel.title);
        } catch (_) {
          if (!restoreLiveStatusLabel(adsbLabel, 'ADS-B'))
            updateLiveStatusLabel(adsbLabel, 'ADS-B', 'STATUS DELAYED', false);
        }
      }
    }
  } catch (_) {
    renderReplayTransport(null);
    renderReceiverHealth(null);
    if (!restoreLiveStatusLabel(radarLabel, 'RADAR'))
      updateLiveStatusLabel(radarLabel, 'RADAR', 'STATUS DELAYED', false);
    if (adsbLabel && window.blah2AdsbEnabled) {
      adsbLabel.hidden = false;
      if (!restoreLiveStatusLabel(adsbLabel, 'ADS-B'))
        updateLiveStatusLabel(adsbLabel, 'ADS-B', 'STATUS DELAYED', false);
    }
    if (processorAlert) processorAlert.hidden = true;
  } finally {
    window.blah2LiveStatusPending = false;
  }
}

// Do not rebuild status DOM on every poll. Keeping the same nodes avoids
// unnecessary layout/paint work in the shared header and prevents a status
// tick from disturbing an open mobile menu or the browser's scroll anchor.
function updateLiveStatusLabel(target, prefix, label, healthy) {
  if (!target) return;
  const signature = `${prefix}:${label}:${healthy ? 'healthy' : 'degraded'}`;
  if (target._vectorwarpStatusSignature === signature) return;
  target._vectorwarpStatusSignature = signature;
  const dot = document.createElement('span');
  dot.className = `live-dot${healthy ? '' : ' offline'}`;
  target.replaceChildren(dot, document.createTextNode(`${prefix} ${label}`));
}

const LIVE_STATUS_CACHE_KEY = 'vectorwarp:service-status:v1';
const LIVE_STATUS_CACHE_AGE_MS = 30000;
function readLiveStatusCache() {
  try { return JSON.parse(window.sessionStorage?.getItem(
    `${LIVE_STATUS_CACHE_KEY}:${selectedNode()}`) || '{}'); }
  catch (_) { return {}; }
}
function rememberLiveStatus(prefix, label, healthy, title = '') {
  try {
    const cache = readLiveStatusCache();
    cache[prefix] = {label, healthy: healthy === true, title, at: Date.now()};
    window.sessionStorage?.setItem(`${LIVE_STATUS_CACHE_KEY}:${selectedNode()}`,
      JSON.stringify(cache));
  } catch (_) { /* Status continuity must not depend on browser storage. */ }
}
function restoreLiveStatusLabel(target, prefix, now = Date.now()) {
  const cached = readLiveStatusCache()[prefix];
  if (!target || !cached || !Number.isFinite(cached.at) ||
      now - cached.at < 0 || now - cached.at > LIVE_STATUS_CACHE_AGE_MS) return false;
  updateLiveStatusLabel(target, prefix, cached.label, cached.healthy);
  target.title = cached.title || 'Last confirmed status; checking for an update.';
  return true;
}

// Only the API's loaded configuration controls display cadence. An editor draft
// or a saved file awaiting restart must not change how old frames are displayed.
let radarRuntimeCache = null;
let radarRuntimeReadAt = -Infinity;
let radarRuntimePending = null;

async function fetchRadarJson(url) {
  // The scheduler already bounds this read to once every two seconds. Do not
  // layer stale-while-revalidate on top or a restarted CPI can remain hidden
  // for another complete cache window.
  return fetchCachedJsonResource(url, {}, {freshMs: 0, awaitFresh: true});
}

function radarPresentationUrl(path) {
  const url = new URL(path, typeof window === 'undefined' ?
    'http://vectorwarp.invalid' : window.location.href);
  url.searchParams.set('presentation', 'aligned');
  return path.startsWith('http://') || path.startsWith('https://') ? url.href :
    `${url.pathname}${url.search}`;
}

function radarFrameUrl(path, timestamp) {
  if (!Number.isSafeInteger(Number(timestamp)) || Number(timestamp) < 0) return path;
  const url = new URL(path, typeof window === 'undefined' ?
    'http://vectorwarp.invalid' : window.location.href);
  url.searchParams.set('frame_timestamp', String(Number(timestamp)));
  return path.startsWith('http://') || path.startsWith('https://') ? url.href :
    `${url.pathname}${url.search}`;
}

// One display transport contract. Renderers retain their coordinate/trace math;
// a page or channel must not introduce another alignment or cache policy.
const radarDisplayLanes = Object.freeze({
  map: {scope: 'selected', aligned: true, fresh: true},
  detection: {path: '/api/detection', scope: 'selected', aligned: true, fresh: true},
  timing: {path: '/stash/timing', scope: 'global', aligned: true, fresh: true},
  spectrum: {path: '/stash/iqdata', scope: 'global', aligned: true, fresh: true, startup: 'wideband'},
  geographic: {scope: 'view', aligned: 'products', resources: {
    config: () => readRadarDisplayConfig('geographic'), tracker: '/api/tracker',
    coverage: ({coverage, altitude}) => coverage ? readRadarDisplay('geographic',
      `/api/radar/coverage?hours=24&bins=72&altitude=${encodeURIComponent(altitude)}`).catch(() => null) : null,
    laneContext: () => getIlluminatorContext(), fused: ['/api/tracker/fused', null]
  }},
  network: {scope: 'global', intervalMs: 1000,
    history: {fused: new Map(), adsb: new Map(), trails: new Map()}, resources: {
    result: ['/api/tracker/fused', {available: false}], config: () => getRadarRuntimeConfig(),
    cooperative: ['/api/federation/cooperative', null],
    // Fusion is a live geographic display, not a scoring consumer. Request the
    // coherent last-validated presentation set; the bare endpoint intentionally
    // uses the stricter evaluation clock and can contain only a small fragment
    // of aircraft on each refresh.
    adsbData: ['/api/adsb?presentation=latest', null],
    associationData: ['/api/federation/live-aircraft-associations', null]
  }}
});

function selectedDisplayProduct(lane, path) {
  return lane.scope === 'selected' || lane.scope === 'view' &&
    illuminatorDisplayScope() === 'selected' &&
    /^\/api\/(?:detection|tracker|bearing|locations|adsb\/delay-doppler|live-scorecard(?:\/provisional)?|statistics|radar\/coverage)(?:[/?]|$)/.test(path);
}

function radarDisplayUrl(name, path = radarDisplayLanes[name].path,
    context = illuminatorContext, timestamp = undefined) {
  const lane = radarDisplayLanes[name];
  let url = selectedDisplayProduct(lane, path) ? selectedIlluminatorUrl(path, context) : path;
  if (lane.aligned === true || lane.aligned === 'products' &&
      /^\/api\/(?:adsb(?:\/delay-doppler)?|detection|tracker|bearing|locations|timing|iqdata)(?:[/?]|$)/.test(url))
    url = radarPresentationUrl(url);
  return liveApiUrl(radarFrameUrl(url, timestamp));
}

async function readRadarDisplay(name, path = radarDisplayLanes[name].path,
    {awaitFresh = radarDisplayLanes[name].fresh, timestamp} = {}) {
  const lane = radarDisplayLanes[name];
  const context = lane.scope === 'global' ? null : await getIlluminatorContext();
  const result = await fetchCachedJsonResource(radarDisplayUrl(name, path, context, timestamp), {},
    awaitFresh ? {freshMs: 0, awaitFresh: true} : {});
  if (selectedDisplayProduct(lane, path) && (await getIlluminatorContext()).id !== context.id)
    throw new Error('Channel changed during refresh');
  return result;
}

async function readRadarDisplayConfig(name) {
  const config = await getRadarRuntimeConfig();
  return radarDisplayLanes[name].scope === 'view' && illuminatorDisplayScope() === 'selected' ?
    selectedIlluminatorConfig(config) : config;
}

async function readRadarDisplayBundle(name, options = {}) {
  const entries = await Promise.all(Object.entries(radarDisplayLanes[name].resources).map(async ([key, resource]) => {
    const value = typeof resource === 'function' ? await resource(options) :
      await readRadarDisplay(name, Array.isArray(resource) ? resource[0] : resource, {awaitFresh: true})
        .catch(error => { if (Array.isArray(resource)) return resource[1]; throw error; });
    return [key, value];
  }));
  const bundle = Object.fromEntries(entries);
  if (name === 'geographic') {
    bundle.frameTimestamp = Number.isSafeInteger(Number(bundle.tracker?.timestamp)) ? Number(bundle.tracker.timestamp) : null;
    bundle.detection = await readRadarDisplay(name, '/api/detection', {awaitFresh: true, timestamp: bundle.frameTimestamp});
  }
  return bundle;
}

function appendRadarTrail(histories, id, sample, {gap, slack, speed, count, age = Infinity, replace = false}) {
  let history = histories.get(id) || [];
  const last = history.at(-1), dt = last ? (sample.stamp - last.stamp) / 1000 : null;
  if (last && replace && last.stamp === sample.stamp) history[history.length - 1] = sample;
  else {
    if (last && (!(dt > 0) || dt > gap ||
        Math.hypot(sample.point[0] - last.point[0], sample.point[1] - last.point[1]) > slack + speed * dt)) history = [];
    history.push(sample);
  }
  history = (Number.isFinite(age) ? history.filter(point => sample.stamp - point.stamp <= age) : history).slice(-count);
  histories.set(id, history);
  return history;
}

// The network lane owns temporal state. Projection and operational-track
// qualification remain the existing renderer/model adapters.
function updateNetworkDisplayHistory(bundle, {project, model, fusedTracks = model.operationalTracks(bundle.result, bundle.config?.location?.rx)}) {
  const {result, config, adsbData, associationData} = bundle;
  const {fused, adsb, trails} = radarDisplayLanes.network.history;
  const receiver = config?.location?.rx, now = Date.now(), current = new Set();
  const finite = value => value !== null && value !== undefined && value !== '' && Number.isFinite(Number(value));
  const baseAgeSeconds = Math.max(0, Number(config?.truth?.adsb?.max_position_age ?? 5));
  const presentationAgeSeconds = finite(adsbData?.vectorwarp_presentation?.max_position_age_s) ?
    Math.max(0, Number(adsbData.vectorwarp_presentation.max_position_age_s)) :
    baseAgeSeconds;
  const coastGraceMs = Math.min(8000, Math.max(3000, presentationAgeSeconds * 250));
  const observationAt = item => {
    const explicit = item?.vectorwarp?.observation_position_timestamp_s;
    if (finite(explicit)) return Number(explicit) * 1000;
    const snapshot = adsbData?.now, age = finite(item?.seen_pos) ? Number(item.seen_pos) :
      finite(item?.seen) ? Number(item.seen) : 0;
    return finite(snapshot) ? (Number(snapshot) - age) * 1000 : now - age * 1000;
  };
  const associations = new Map((associationData?.associations || []).filter(item => item?.hex)
    .map(item => [String(item.hex).trim().toLowerCase(), item]));
  (Array.isArray(adsbData?.aircraft) ? adsbData.aircraft : []).forEach((item, index) => {
    const key = String(item.hex || item.flight || `anonymous-${index}`).trim().toLowerCase();
    const point = project(item, receiver), observedAt = observationAt(item);
    if (!point || Math.hypot(...point) > 65) return;
    if (!finite(observedAt) || observedAt > now + 1000 || now - observedAt > presentationAgeSeconds * 1000) return;
    current.add(key);
    const onGroundItem = String(item.alt_baro ?? '').trim().toLowerCase() === 'ground' ||
      String(item.alt_geom ?? '').trim().toLowerCase() === 'ground' ||
      item.on_ground === true || item.ground === true ||
      /^C[123]$/i.test(String(item.category ?? '').trim());
    if (onGroundItem) { adsb.delete(key); trails.delete(key); return; }
    const prior = adsb.get(key);
    const mergedItem = prior?.item && now - prior.lastSeen <= 15000 &&
      (!finite(item.gs) || !finite(item.track)) && finite(prior.item.gs) && finite(prior.item.track) ?
      {...item, gs: finite(item.gs) ? item.gs : prior.item.gs,
        track: finite(item.track) ? item.track : prior.item.track} : item;
    const movedOrNewer = !prior || observedAt > prior.observedAt ||
      point[0] !== prior.point[0] || point[1] !== prior.point[1];
    const hasVelocity = finite(mergedItem.gs) && finite(mergedItem.track);
    const expiryMs = hasVelocity ? presentationAgeSeconds * 1000 + coastGraceMs :
      presentationAgeSeconds * 1000;
    if (!prior || observedAt >= prior.observedAt)
      adsb.set(key, {item: mergedItem, point, observedAt,
        lastSeen: movedOrNewer ? now : prior.lastSeen,
        expiresAt: observedAt + expiryMs});
  });
  bundle.adsbAircraft = [];
  for (const [key, entry] of adsb) {
    if (now > entry.expiresAt) { adsb.delete(key); trails.delete(key); continue; }
    const ageSeconds = Math.max(0, (now - entry.lastSeen) / 1000), point = [...entry.point];
    if (ageSeconds > 0 && finite(entry.item.gs) && finite(entry.item.track)) {
      const distance = Number(entry.item.gs) * 1.852 / 3600 * ageSeconds;
      const heading = Number(entry.item.track) * Math.PI / 180;
      point[0] += distance * Math.sin(heading);
      point[1] += distance * Math.cos(heading);
    }
    if (Math.hypot(...point) > 60) continue;
    const association = associations.get(key) || null, coasting = !current.has(key);
    const trail = appendRadarTrail(trails, key, {point: [...point], stamp: now, coasting, association},
      {gap: 25, slack: .5, speed: .65, count: 180, age: 180000});
    bundle.adsbAircraft.push({key, item: entry.item, point, trail, association, coasting, ageSeconds});
  }
  bundle.fusedTracks = fusedTracks;
  bundle.trackPoints = bundle.fusedTracks.map(item => model.radarPoint(item, receiver));
  const active = new Set(bundle.fusedTracks.map(item => item.id));
  if (result?.available !== true) fused.clear();
  for (const id of fused.keys()) if (!active.has(id)) fused.delete(id);
  bundle.fusedTracks.forEach((item, index) => {
    if (bundle.trackPoints[index]) appendRadarTrail(fused, item.id,
      {point: bundle.trackPoints[index], stamp: Number(item.measurement_timestamp ?? item.timestamp ?? result.timestamp)},
      {gap: 3, slack: .25, speed: .55, count: 20, replace: true});
  });
  bundle.fusedHistory = fused;
}

// Position feeds and lane geometry join only at the tracker frame. A failed
// truth source never discards a successful source or borrows its geometry.
async function readRadarDisplayTruth(config, timestamp) {
  const finite = value => value !== null && value !== undefined && value !== '' &&
    typeof value !== 'boolean' && Number.isFinite(Number(value));
  const results = await Promise.allSettled(['adsb', 'remote-id'].map(async source => {
    if (config?.truth?.[source.replace('-', '_')]?.enabled !== true) return [];
    const base = `/api/${source}`, options = {awaitFresh: true, timestamp};
    const [feed, geometry] = await Promise.all([
      readRadarDisplay('geographic', base, options),
      source === 'adsb' || !window.vectorwarpIlluminatorContext?.enabled ?
        readRadarDisplay('geographic', `${base}/delay-doppler?overlay=1`, options) : {}
    ]);
    const byId = new Map(Object.entries(geometry || {}).map(([id, item]) =>
      [String(item?.hex || id || '').toUpperCase(), item]));
    return (feed?.disabledForReplay || !Array.isArray(feed?.aircraft) ? [] : feed.aircraft)
      .filter(item => finite(item.lat) && finite(item.lon) && (finite(item.seen_pos) ? Number(item.seen_pos) : 0) < 120)
      .map(item => {
        const row = byId.get(String(item.hex || '').toUpperCase());
        return {...item, ...row, _lane_geometry_current: finite(row?.delay) && finite(row?.doppler)};
      });
  }));
  const aircraft = results.flatMap(result => result.status === 'fulfilled' ? result.value : []);
  const failed = results.filter(result => result.status === 'rejected');
  if (!aircraft.length && failed.length) throw failed[0].reason;
  return {aircraft, aircraftError: failed.length ? 'Some aircraft sources are temporarily unavailable' : null};
}

function ensureRadarDisplayMap(name, graph, viewport, style, ready) {
  if (graph._vectorwarpMapReady) return graph._vectorwarpMapReady;
  graph._vectorwarpMapReady = create().catch(error => {
    graph._vectorwarpMap?.remove?.();
    delete graph._vectorwarpMap;
    delete graph._vectorwarpMapReady;
    throw error;
  });
  return graph._vectorwarpMapReady;
  async function create() {
    const maplibre = await (window.vectorwarpMapLibreReady || Promise.resolve(window.maplibregl));
    if (!maplibre?.Map) throw new Error('Map renderer could not load');
    let imageryManifest = {};
    try { imageryManifest = await readRadarDisplay(name, '/api/map/imagery'); } catch (_) {}
    let savedCamera = null;
    try {
      const candidate = JSON.parse(localStorage.getItem('vectorwarp-map-camera-v1') || 'null');
      if (candidate?.key === viewport.key && Array.isArray(candidate.center) &&
          candidate.center.length === 2 && candidate.center.every(Number.isFinite)) savedCamera = candidate;
    } catch (_) { /* Camera persistence is optional. */ }
    const map = new maplibre.Map({
      container: graph,
      style: style(imageryManifest),
      center: savedCamera?.center || [viewport.center.lon, viewport.center.lat],
      zoom: Number.isFinite(savedCamera?.zoom) ? savedCamera.zoom : viewport.zoom,
      pitch: Number.isFinite(savedCamera?.pitch) ? savedCamera.pitch : 0,
      bearing: Number.isFinite(savedCamera?.bearing) ? savedCamera.bearing : 0,
      minPitch: 0,
      maxPitch: 85,
      attributionControl: true,
      cooperativeGestures: false,
      renderWorldCopies: false,
      dragRotate: true,
      touchPitch: true,
      // Keep several neighboring zoom rings resident so turning the camera
      // reuses tiles instead of unloading and fetching the same view again.
      // The explicit cap remains suitable for mobile memory budgets.
      maxTileCacheZoomLevels: 8,
      maxTileCacheSize: 192,
      fadeDuration: 220
    });
    graph._vectorwarpMap = map;
    map.on('moveend', () => {
      try {
        const center = map.getCenter();
        localStorage.setItem('vectorwarp-map-camera-v1', JSON.stringify({key: viewport.key,
          center: [center.lng, center.lat], zoom: map.getZoom(), pitch: map.getPitch(),
          bearing: map.getBearing(), at: Date.now()}));
      } catch (_) { /* Camera persistence is optional. */ }
    });
    graph.dataset.mapRenderer = 'maplibre-terrain';
    if (maplibre.NavigationControl && map.addControl) {
      const compass = new maplibre.NavigationControl({
        showCompass: true, showZoom: false, visualizePitch: true
      });
      map.addControl(compass, 'top-left');
      graph.dataset.mapCompass = 'bearing-and-pitch';
    }
    await new Promise((resolve, reject) => {
      const timeout = window.setTimeout(() => reject(new Error('Map renderer timed out')), 15000);
      map.once('load', () => { window.clearTimeout(timeout); resolve(); });
      map.once('error', event => {
        // A missing terrain tile must not prevent the base map and live radar
        // overlays from loading. Only fail before the style itself exists.
        if (!map.isStyleLoaded?.() && !map.getStyle?.()) {
          window.clearTimeout(timeout);
          reject(event?.error || new Error('Map renderer failed'));
        }
      });
    });
    ready(map);
    return map;
  }
}

// Statistics refresh every 30 s. Bridge at most two missed polls without
// confusing a cached historical summary with fresh processor evidence.
const federatedStatisticsSnapshots = new Map();
const FEDERATED_STATISTICS_STALE_MS = 90000;
function fetchLocalJson(path, overrides = {}) {
  return fetchCachedJsonResource(localApiUrl(path), {direct: true}, overrides);
}

function fetchNodeJson(node, path, overrides = {}) {
  return fetchCachedJsonResource(nodeApiUrl(node, path), {direct: true}, overrides);
}

async function readFederatedRadar(path, fleet) {
  const nodes = (Array.isArray(fleet?.nodes) ? fleet.nodes :
    [{id: 'local', label: 'Local', local: true}]).filter(node => node.role !== 'coordinator');
  const now = Date.now();
  for (const [key, cached] of federatedStatisticsSnapshots)
    if (now - cached.at > FEDERATED_STATISTICS_STALE_MS) federatedStatisticsSnapshots.delete(key);
  const settled = await Promise.allSettled(nodes.map(async node => {
    const key = `${node.local === true ? 'local' : node.id}:${path}`;
    // Always address local nodes directly and remote nodes via their explicit
    // federation prefix so a remote selectedNode() never rewrites local reads.
    const read = resource => fetchCachedJsonResource(nodeApiUrl(node, resource), {direct: true},
      {freshMs: 0, staleMs: 0, awaitFresh: true, storage: null});
    const [statusResult, valueResult] = await Promise.allSettled([
      read('/api/system/status?summary=1'), read(path)]);
    // A reachable API can retain old scorecards after observation stops.
    // A node can legitimately report degraded tracking/RF performance while
    // its processor is still publishing fresh radar products.  Degraded is a
    // quality warning, not a transport outage, and must not erase every lane
    // from federated displays.
    if (statusResult.status === 'fulfilled' && (statusResult.value?.processorFresh !== true ||
        statusResult.value?.processor?.state !== 'live')) {
      federatedStatisticsSnapshots.delete(key);
      const error = new Error(`${node.label || node.id} is not receiving fresh radar frames`);
      error.radarUnavailable = true;
      throw error;
    }
    if (statusResult.status === 'fulfilled' &&
        statusResult.value?.evidenceHealth?.status === 'degraded') {
      federatedStatisticsSnapshots.delete(key);
      const error = new Error(`${node.label || node.id} cannot persist radar statistics`);
      error.statisticsUnavailable = true;
      throw error;
    }
    if (statusResult.status === 'rejected' || valueResult.status === 'rejected') {
      const cached = federatedStatisticsSnapshots.get(key);
      if (cached) return {...cached.row, stale: true, stale_at: cached.at};
      throw (statusResult.reason || valueResult.reason);
    }
    const row = {node, value: valueResult.value};
    federatedStatisticsSnapshots.set(key, {at: Date.now(), row});
    // A page can switch scopes; retain a bounded number of node/path snapshots.
    while (federatedStatisticsSnapshots.size > 32)
      federatedStatisticsSnapshots.delete(federatedStatisticsSnapshots.keys().next().value);
    return row;
  }));
  const rows = settled.filter(result => result.status === 'fulfilled').map(result => result.value);
  rows.unavailableNodes = nodes.filter((node, index) =>
    settled[index].reason?.radarUnavailable === true).map(node => node.id);
  rows.statisticsUnavailableNodes = nodes.filter((node, index) =>
    settled[index].reason?.statisticsUnavailable === true).map(node => node.id);
  return rows;
}

async function startRadarDisplay(name, render, {url, configure, unavailable, paused = false} = {}) {
  const lane = radarDisplayLanes[name];
  if (lane.scope === 'selected') {
    window.addEventListener('vectorwarp:illuminator-change', event => { void configure(event.detail); });
    await configure(await getIlluminatorContext());
  }
  if (!lane.intervalMs) url ??= radarDisplayUrl(name);
  if (lane.startup === 'wideband') {
    const runtime = await getRadarRuntimeConfig();
    if (runtime?.process?.multi_illuminator?.enabled === true) {
      try {
        const first = await fetchRadarJson(url);
        const latest = Array.isArray(first?.timestamp) ? Number(first.timestamp.at(-1)) : Number(first?.timestamp);
        const timestampMs = latest < 1e11 ? latest * 1000 : latest;
        const freshnessMs = Math.max(10000, Number(runtime?.process?.data?.cpi || 1) * 3000);
        if (!first?.frequency?.[0]?.length || !Array.isArray(first?.spectrum) ||
            !Number.isFinite(timestampMs) || Math.abs(Date.now() - timestampMs) > freshnessMs)
          throw new Error('Wideband spectrum unavailable');
        await render(first);
      } catch (_) { unavailable(); return null; }
    }
  }
  let updates;
  const controller = {
    start() {
      if (updates && lane.intervalMs) updates.start();
      return updates ||= lane.intervalMs ? startRadarUpdates(render, lane.intervalMs, {fixed: true}) : startRadarPlot(url, render);
    },
    stop() { updates?.stop(); if (!lane.intervalMs) updates = null; },
    refresh() { return updates?.refresh(); }
  };
  if (!paused) controller.start();
  return controller;
}

async function getRadarRuntimeConfig() {
  if (radarRuntimeCache && Date.now() - radarRuntimeReadAt < 2000) return radarRuntimeCache;
  if (!radarRuntimePending) {
    radarRuntimePending = fetchRadarJson(liveApiUrl('/api/runtime/config')).then(config => {
      if (!config || typeof config !== 'object') throw new Error('Running configuration unavailable');
      radarRuntimeCache = config;
      radarRuntimeReadAt = Date.now();
      return config;
    }).finally(() => { radarRuntimePending = null; });
  }
  return radarRuntimePending;
}

function radarFrameIntervalMs(config) {
  const seconds = config?.process?.data?.cpi;
  // Browsers cannot paint arbitrarily fast; do not flood the API for tiny CPIs.
  return typeof seconds === 'number' && Number.isFinite(seconds) && seconds > 0 ?
    Math.min(2147483647, Math.max(16, seconds * 1000)) : 1000;
}

function startRadarUpdates(update, minimumIntervalMs = 16, {fixed = false} = {}) {
  let stopped = false;
  let running = false;
  let timer;
  let due = 0;
  let interval = null;
  let loadedConfig = null;
  async function tick() {
    if (stopped || running) return;
    // Background tabs cannot paint a useful radar frame.  Pausing here avoids
    // redundant heatmap compression, transfer and Plotly work while another
    // visible tab continues normally. Resume immediately when shown again.
    if (!fixed && typeof document !== 'undefined' && document.hidden) {
      timer = window.setTimeout(tick, 1000);
      return;
    }
    running = true;
    try {
      if (!fixed) try { loadedConfig = await getRadarRuntimeConfig(); } catch (_) { /* Retry after an API restart. */ }
      if (stopped) return;
      const nextInterval = fixed ? minimumIntervalMs : Math.max(minimumIntervalMs, radarFrameIntervalMs(loadedConfig));
      if (interval !== nextInterval) { interval = nextInterval; due = 0; }
      if (Date.now() >= due) {
        due = Date.now() + interval;
        await update(loadedConfig);
        window.blah2FrameError = null;
      }
    } catch (error) {
      window.blah2FrameError = error?.message || String(error);
    } finally {
      running = false;
      // Account for request/render time; never run overlapping updates or queue
      // missed frames. Slow CPI renders start a fresh interval; a fixed clock
      // resumes at its next beat. Long CPIs still check for restarted config.
      if (interval !== null && due <= Date.now()) due = fixed ?
        due + (Math.floor((Date.now() - due) / interval) + 1) * interval : Date.now() + interval;
      if (!stopped) timer = window.setTimeout(tick,
        Math.max(16, Math.min(2000, due - Date.now())));
    }
  }
  const refresh = () => {
    if (stopped || fixed && running) return;
    due = 0;
    window.clearTimeout(timer);
    return tick();
  };
  const visibilityChanged = () => { if (!document.hidden) void refresh(); };
  if (!fixed && typeof document !== 'undefined')
    document.addEventListener?.('visibilitychange', visibilityChanged);
  tick();
  return {refresh, start() { if (stopped) { stopped = false; void refresh(); } }, stop() {
    stopped = true;
    window.clearTimeout(timer);
    if (!fixed && typeof document !== 'undefined')
      document.removeEventListener?.('visibilitychange', visibilityChanged);
  }};
}

function startRadarPlot(url, render) {
  let renderedTimestamp;
  let consecutiveFailures = 0;
  const target = typeof document === 'undefined' ? null : document.getElementById('data');
  const panel = target?.closest?.('.panel') || target?.parentElement;
  let status = panel?.querySelector?.('.plot-state');
  if (panel && !status) {
    status = document.createElement('div');
    status.className = 'plot-state loading';
    status.setAttribute('role', 'status');
    status.setAttribute('aria-live', 'polite');
    status.textContent = 'Loading live data…';
    panel.appendChild(status);
  }
  target?.setAttribute?.('aria-busy', 'true');
  // A full heatmap is materially heavier than a status card.  Tablets and
  // phones should display fresh radar data without continuously parsing and
  // repainting faster than their browser can keep up.
  // The compact map keeps mobile rendering bounded; cadence should still
  // follow the running CPI instead of imposing a separate one-second clock.
  const minimumIntervalMs = 100;
  return startRadarUpdates(async () => {
    try {
      const requestUrl = typeof url === 'function' ? url() : url;
      const data = await fetchRadarJson(requestUrl);
      if (typeof url === 'function' && requestUrl !== url()) return;
      if (!data || typeof data !== 'object' || Array.isArray(data)) {
        if (status && renderedTimestamp === undefined) {
          status.className = 'plot-state waiting';
          status.textContent = 'Waiting for the first radar frame…';
        }
        target?.setAttribute?.('aria-busy', 'false');
        return;
      }
      const stamp = data.frameTimestamp ?? data.timestamp;
      if (stamp === undefined || stamp === null) return;
      const key = JSON.stringify(stamp);
      const frameKey = `${requestUrl}:${key}`;
      if (frameKey === renderedTimestamp) return;
      const complete = await render(data);
      // Failed fetches/renders can be retried on the next tick.
      if (complete !== false) {
        renderedTimestamp = frameKey;
        consecutiveFailures = 0;
        target?.setAttribute?.('aria-busy', 'false');
        if (status) status.hidden = true;
      } else {
        target?.setAttribute?.('aria-busy', 'false');
        if (status) {
          status.hidden = false;
          status.className = 'plot-state waiting';
          status.textContent = renderedTimestamp === undefined ?
            'Waiting for a complete aligned map, detection, and tracker frame…' :
            'New map arrived before its exact overlays. Showing the last complete frame and retrying…';
        }
      }
    } catch (error) {
      consecutiveFailures++;
      if (status && consecutiveFailures >= 3) {
        status.hidden = false;
        status.className = 'plot-state error';
        status.textContent = renderedTimestamp === undefined ?
          'Live radar data is unavailable. Retrying automatically…' :
          'Refresh delayed. Showing the last valid radar frame while retrying…';
      }
      throw error;
    }
  }, minimumIntervalMs);
}

async function renderRuntimeSummary() {
  const target = document.getElementById('runtime-summary');
  try {
    const config = await getRadarRuntimeConfig();
    const laneContext = await getIlluminatorContext();
    const selectedConfig = selectedIlluminatorConfig(config, laneContext);
    const capture = config.capture || {};
    const device = capture.device || {};
    const process = config.process || {};
    const channels = receiverChannelCount(device) || '?';
    const cpi = process.data?.cpi;
    const ambiguity = process.ambiguity || {};
    const detection = process.detection || {};
    const tracker = process.tracker || {};
    const synthesis = process.reference_synthesis || {};
    const referenceInputs = synthesis.channels?.length || channels;
    const reference = synthesis.mode === 'array_eigenbeam' ?
      `Synthesized reference · ${referenceInputs} inputs` :
      `Reference channel ${device.reference_channel ?? 0}`;
    const frequency = Number.isFinite(Number(capture.fc)) ?
      `${(Number(capture.fc) / 1000000).toFixed(3)} MHz` : 'Frequency unavailable';
    const hardware = device.type || 'Receiver';
    const receiver = selectedConfig.location?.rx?.name || 'Receiver site';
    const transmitter = selectedConfig.location?.tx?.name || 'Illuminator site';
    const lanes = laneContext.enabled ? laneContext.illuminators.length : 0;
    const laneFrequencyHz = Number(laneContext.item?.frequency_hz);
    const laneRateHz = Number(laneContext.item?.output_sample_rate_hz);
    const laneName = laneContext.id || 'Radar';
    const laneFrequency = Number.isFinite(laneFrequencyHz) ?
      `${(laneFrequencyHz / 1000000).toFixed(3)} MHz` : frequency;
    const laneRate = Number.isFinite(laneRateHz) ?
      `${(laneRateHz / 1000).toFixed(0)} kS/s` : '';
    const laneDescriptor = laneContext.enabled ?
      `${laneName} · ${laneFrequency}${laneRate ? ` · ${laneRate}` : ''}` :
      `${hardware} · ${frequency} · ${channels} channels`;
    const liveRadarCard = liveRadarCardPresentation(laneContext, laneDescriptor);
    const lanePrefix = laneContext.enabled ? `${laneName} · ` : '';
    const globalCapture = laneContext.enabled ?
      `${hardware} · ${frequency} wideband capture · ${channels} channels · ${lanes} lanes` :
      `${hardware} · ${frequency} · ${channels} channels`;
    const spectrum = process.spectrum?.enable === false ?
      'Disabled in settings' : `${reference} spectrum history`;
    const adsb = config.truth?.adsb || {};
    const values = {
      'runtime-summary': globalCapture,
      'display-overview-meta': laneContext.enabled ? laneDescriptor : `${receiver} · ${frequency}`,
      'display-detections-meta': detection.enable === false ? 'Detector disabled' :
        `${lanePrefix}Detector enabled${Number.isFinite(Number(detection.pfa)) ? ` · PFA ${detection.pfa}` : ''}${detection.track_before_detect?.enable === true && detection.track_before_detect?.phase_coherent === true ? ' · Phase-coherent' : ''}`,
      'display-tracks-meta': tracker.enable === true ?
        `${lanePrefix}Enabled · ${tracker.initiate?.M ?? '—'} of ${tracker.initiate?.N ?? '—'} frames to initiate` : 'Disabled in settings',
      'display-health-meta': cpi ? `${Number(cpi)} s per frame · ${channels} channels${lanes ? ` · ${lanes} lanes` : ''}` : `${hardware} · ${channels} channels`,
      'display-site-meta': `${receiver} · ${transmitter}`,
      'display-locations-meta': `${lanePrefix}Live delay ellipses · ${receiver} and ${transmitter}`,
      'display-evaluation-meta': adsb.enabled === true ?
        `Enabled${Number.isFinite(Number(adsb.display_range_km)) ? ` · ${adsb.display_range_km} km range` : ''} · comparison only` : 'Disabled in settings',
      'display-live-meta': liveRadarCard.meta,
      'display-maxhold-meta': `${lanePrefix}${ambiguity.delayMin ?? '—'}–${ambiguity.delayMax ?? '—'} delay bins · ${ambiguity.dopplerMin ?? '—'}–${ambiguity.dopplerMax ?? '—'} Hz`,
      'display-spectrum-meta': laneContext.enabled ? `Global wideband · ${frequency} capture` : spectrum,
      'display-range-meta': `${lanePrefix}${receiver} receiver · ${transmitter} illuminator`,
      'display-doppler-meta': `${ambiguity.dopplerMin ?? '—'}–${ambiguity.dopplerMax ?? '—'} Hz search window`,
      'display-scatter-meta': `${ambiguity.delayMin ?? '—'}–${ambiguity.delayMax ?? '—'} bins · ${ambiguity.dopplerMin ?? '—'}–${ambiguity.dopplerMax ?? '—'} Hz`,
      'display-timing-meta': cpi ? `${Number(cpi)} s per frame${lanes ? ` · all ${lanes} lanes` : ''}` : 'Timing from active configuration',
      'display-config-meta': `${hardware} · ${channels} channels · ${reference}`
    };
    Object.entries(values).forEach(([id, value]) => {
      const element = document.getElementById(id);
      if (element) element.textContent = value;
    });
    const liveRadarLink = document.getElementById('display-live-meta')?.closest?.('a');
    if (liveRadarLink) liveRadarLink.href = liveRadarCard.href;
  } catch (_) {
    if (target) target.textContent = 'Live receiver configuration unavailable';
  }
}

// Original, license-neutral aircraft classification shared by every ADS-B view.
// ICAO emitter categories are preferred; type-code/description fallbacks keep
// mixed tar1090 and public-exchange feeds useful without a separate database.
function aircraftKind(aircraft = {}) {
  const category = String(aircraft.category || '').toUpperCase();
  const type = String(aircraft.t || aircraft.aircraft_type || '').toUpperCase();
  const description = String(aircraft.desc || '').toLowerCase();
  if (category === 'A7' || /^H\d/.test(type) || /helicopter|rotorcraft/.test(description)) return 'rotorcraft';
  if (category === 'B6' || /(?:^|\W)(?:uav|drone)(?:\W|$)/.test(description)) return 'drone';
  if (/^(?:GLID|GLIM)$/.test(type) || /glider|sailplane/.test(description)) return 'glider';
  if (/^C[12]$/.test(category) || /ground|surface|vehicle/.test(description)) return 'ground';
  if (category === 'A5' || /heavy/.test(description)) return 'heavy';
  if (/^A[34]$/.test(category) || /large|wide.?body/.test(description)) return 'airliner';
  if (/^(?:A[12]|B[134])$/.test(category) || /light|small|ultralight/.test(description)) return 'light';
  return 'aircraft';
}

function aircraftPlotSymbol(aircraft) {
  return ({rotorcraft: 'star', drone: 'diamond', glider: 'triangle-up-open', ground: 'square',
    heavy: 'triangle-up', airliner: 'triangle-up', light: 'triangle-up-open', aircraft: 'circle-open'})[aircraftKind(aircraft)];
}

function aircraftLabel(aircraft = {}) {
  return String(aircraft.flight || aircraft.callsign || aircraft.r || aircraft.hex || 'Aircraft').trim();
}

function aircraftInfo(aircraft = {}) {
  const finiteValue = value => value === null || value === undefined || value === '' ? null :
    Number.isFinite(Number(value)) ? Number(value) : null;
  const position = aircraft.position && typeof aircraft.position === 'object' ? aircraft.position : {};
  const altitude = finiteValue(aircraft.alt_geom) ?? finiteValue(aircraft.alt_baro) ??
    finiteValue(position.altitude_geom_ft) ?? finiteValue(position.altitude_baro_ft);
  const verticalRate = finiteValue(aircraft.geom_rate) ?? finiteValue(aircraft.baro_rate) ??
    finiteValue(position.geom_rate_fpm) ?? finiteValue(position.baro_rate_fpm);
  const rawPositionSource = String(aircraft.position_source ||
    aircraft.vectorwarp?.position_source || aircraft.provenance?.position_source || '').toUpperCase();
  const positionSource = rawPositionSource === 'MLAT' || String(aircraft.type || '').toLowerCase() === 'mlat' ?
    'MLAT' : rawPositionSource === 'ADSB_DIRECT' ? 'ADS-B' : rawPositionSource === 'REMOTE_ID' ?
      'Remote ID' : rawPositionSource || 'ADS-B';
  const provider = String(aircraft.vectorwarp?.provider || aircraft.provenance?.provider ||
    aircraft.vectorwarp?.source_id || aircraft.provenance?.source_id || '').replace(/^exchange:/, '');
  const selectedSource = String(aircraft.vectorwarp?.source_id ||
    aircraft.provenance?.source_id || '');
  const sourceLabel = value => {
    const raw = String(value || '').replace(/^exchange:/, '');
    try { return new URL(raw).hostname || raw; } catch (_) { return raw; }
  };
  const corroboratedProviders = [...new Set((aircraft.vectorwarp?.agreeing_sources ||
    aircraft.provenance?.agreeing_sources || []).filter(source => String(source) !== selectedSource)
    .map(sourceLabel).filter(Boolean))];
  return {
    label: aircraftLabel(aircraft), registration: String(aircraft.r || '').trim(),
    type: String(aircraft.t || aircraft.aircraft_type || '').trim(),
    description: String(aircraft.desc || '').trim(), category: String(aircraft.category || position.category || '').trim(),
    hex: String(aircraft.hex || aircraft.id || '').trim().toUpperCase(), altitude,
    speed: finiteValue(aircraft.gs) ?? finiteValue(position.ground_speed_kt),
    // Ground track is the direction of travel and is therefore the correct
    // orientation for a moving map marker. Fall back to true/magnetic heading
    // only when the feed does not provide a track.
    heading: finiteValue(aircraft.track) ?? finiteValue(position.track_deg_true) ??
      finiteValue(aircraft.true_heading) ?? finiteValue(position.true_heading_deg) ??
      finiteValue(aircraft.mag_heading) ?? finiteValue(position.mag_heading_deg), verticalRate,
    squawk: String(aircraft.squawk || position.squawk || '').trim(),
    signal: finiteValue(aircraft.rssi) ?? finiteValue(position.rssi_dbfs),
    age: finiteValue(aircraft.seen_pos) ?? finiteValue(position.seen_pos_s), delay: finiteValue(aircraft.delay),
    doppler: finiteValue(aircraft.doppler), positionSource, provider,
    corroboratedProviders
  };
}

function aircraftScreenRotation(trackDegTrue, mapBearingDeg = 0) {
  if (trackDegTrue === null || trackDegTrue === undefined || trackDegTrue === '') return null;
  const track = Number(trackDegTrue);
  const bearing = Number(mapBearingDeg);
  if (!Number.isFinite(track)) return null;
  const relative = track - (Number.isFinite(bearing) ? bearing : 0);
  return ((relative % 360) + 360) % 360;
}

// ADS-B supplies direction of travel rather than pitch attitude. Derive a
// bounded flight-path angle so the map can show climbs and descents in 3D.
function aircraftFlightPathAngle(verticalRateFpm, groundSpeedKnots) {
  const vertical = Number(verticalRateFpm);
  const speed = Number(groundSpeedKnots);
  if (!Number.isFinite(vertical)) return 0;
  const horizontalFpm = Number.isFinite(speed) && speed > 0 ? speed * 6076.11549 / 60 : 0;
  const angle = horizontalFpm > 1 ? Math.atan2(vertical, horizontalFpm) * 180 / Math.PI :
    Math.sign(vertical) * Math.min(20, Math.abs(vertical) / 100);
  return Math.max(-20, Math.min(20, angle));
}

function aircraftIdentity(aircraft = {}) {
  const info = aircraftInfo(aircraft);
  return info.hex || info.label || null;
}

// Keep a compact browser-side trail without asking the live API for historical
// positions. Repeated CPIs at the same position do not grow the history.
function updateAircraftTrackHistories(histories, rows = [], options = {}) {
  const target = histories && typeof histories.get === 'function' &&
    typeof histories.set === 'function' ? histories : new Map();
  const now = Number.isFinite(options.now) ? options.now : Date.now();
  const maxAgeMs = Number.isFinite(options.maxAgeMs) ? Math.max(1000, options.maxAgeMs) : 15 * 60 * 1000;
  const maxPoints = Number.isFinite(options.maxPoints) ? Math.max(2, options.maxPoints) : 180;
  for (const row of Array.isArray(rows) ? rows : []) {
    const id = aircraftIdentity(row);
    const lat = Number(row?.lat), lon = Number(row?.lon);
    if (!id || !Number.isFinite(lat) || !Number.isFinite(lon) || row?._snapshot_stale) continue;
    const altitude = aircraftInfo(row).altitude;
    const history = target.get(id) || [];
    const previous = history[history.length - 1];
    if (!previous || previous.lat !== lat || previous.lon !== lon || previous.altitude !== altitude)
      history.push({lat, lon, altitude, at: now});
    target.set(id, history.filter(point => now - point.at <= maxAgeMs).slice(-maxPoints));
  }
  for (const [id, history] of target) {
    const recent = history.filter(point => now - point.at <= maxAgeMs).slice(-maxPoints);
    if (recent.length) target.set(id, recent); else target.delete(id);
  }
  return target;
}

function selectRadarAssociatedAircraft(currentId, rows = [], enabled = false) {
  if (!enabled) return currentId || null;
  const associated = (Array.isArray(rows) ? rows : []).filter(row => row?.radar_track_id);
  if (associated.some(row => aircraftIdentity(row) === currentId)) return currentId;
  associated.sort((left, right) => {
    const priority = row => ['ACTIVE', 'CONFIRMED'].includes(String(row?.radar_track_state).toUpperCase()) ? 0 : 1;
    return priority(left) - priority(right) ||
      Number(Boolean(left?._snapshot_stale)) - Number(Boolean(right?._snapshot_stale)) ||
      (aircraftInfo(left).age ?? Infinity) - (aircraftInfo(right).age ?? Infinity);
  });
  return associated.length ? aircraftIdentity(associated[0]) : (currentId || null);
}

// Warm near the surface, then pink/purple/indigo with increasing altitude.
// Ground and unknown-altitude targets remain neutral instead of implying data.
function aircraftAltitudeColor(aircraft = {}) {
  const info = aircraftInfo(aircraft);
  // Track-history points use the normalized `altitude` field while live feed
  // rows use alt_baro/alt_geom. Accept both so markers, legends, and trails
  // always share one continuous altitude palette.
  const normalizedAltitude = aircraft.altitude !== null && aircraft.altitude !== undefined &&
    aircraft.altitude !== '' && Number.isFinite(Number(aircraft.altitude)) ? Number(aircraft.altitude) : null;
  const rawAltitude = aircraft.alt_baro ?? aircraft.alt_geom ?? aircraft.altitude ??
    aircraft.position?.altitude_baro_ft;
  if (aircraftKind(aircraft) === 'ground' || String(rawAltitude).toLowerCase() === 'ground')
    return '#8f9994';
  const colorAltitude = info.altitude ?? normalizedAltitude;
  if (!Number.isFinite(colorAltitude)) return '#a7b0ac';
  const stops = [[0,[243,154,74]],[5000,[242,184,75]],[10000,[227,106,114]],
    [20000,[196,95,202]],[30000,[143,102,229]],[40000,[102,88,211]],
    [50000,[224,90,122]]];
  const altitude = Math.max(0, Math.min(50000, colorAltitude));
  let upper = stops.findIndex(stop => altitude <= stop[0]);
  if (upper <= 0) upper = 1;
  const [lowAltitude, low] = stops[upper - 1];
  const [highAltitude, high] = stops[upper];
  const ratio = (altitude - lowAltitude) / (highAltitude - lowAltitude);
  const channel = index => Math.round(low[index] + (high[index] - low[index]) * ratio)
    .toString(16).padStart(2, '0');
  return `#${channel(0)}${channel(1)}${channel(2)}`;
}

// Display semantics only. Geographic views retain the canonical Map artwork;
// delay–Doppler views use coordinate-appropriate circles with the same colors.
// A support ring describes evidence, while a white outline describes selection.
const radarVisualSemantics = Object.freeze({
  colors: Object.freeze({detection: '#f4b183', track: '#ff7a45', coasting: '#ff7a45',
    support: '#5be7ff', selected: '#ffffff', remoteId: '#20dddc',
    independent: '#ff8754', adsbFallback: '#4dd4b0'}),
  labels: Object.freeze({detection: 'Detection', track: 'Radar track', coasting: 'Coasting',
    adsb: 'ADS-B position', independent: 'Independent radar position', remoteId: 'Remote ID',
    adsbOnly: 'ADS-B only', detected: 'Radar detected', tracked: 'Radar tracked',
    multiChannel: 'Multi-channel support'}),
  legendOrder: Object.freeze(['detection', 'track', 'coasting', 'adsb', 'remoteId']),
  legendRank: Object.freeze({detection: 10, track: 20, coasting: 30, adsb: 40, remoteId: 50}),
  aircraftColor: aircraftAltitudeColor,
  aircraftSvgMarkup
});
if (typeof window !== 'undefined') window.VectorWarpVisualSemantics = radarVisualSemantics;

const aircraftSnapshotCaches = new Map();
function stabilizeAircraftSnapshots(rows = [], options = {}) {
  const scope = String(options.scope || 'default');
  const now = Number.isFinite(options.now) ? options.now : Date.now();
  const graceMs = Number.isFinite(options.graceMs) ? Math.max(0, options.graceMs) : 10000;
  let cache = aircraftSnapshotCaches.get(scope);
  if (!cache) {
    cache = new Map();
    try {
      const stored = JSON.parse(sessionStorage.getItem(`vectorwarp-aircraft-${scope}`) || '[]');
      for (const entry of stored) if (entry?.id && entry?.seenAt && entry?.row)
        cache.set(entry.id, {seenAt: entry.seenAt, row: entry.row});
    } catch (_) { /* Session storage is optional. */ }
    aircraftSnapshotCaches.set(scope, cache);
  }
  for (const row of Array.isArray(rows) ? rows : []) {
    if (!row || typeof row !== 'object') continue;
    const info = aircraftInfo(row);
    const id = info.hex || String(row.id || info.label || '').trim();
    if (!id) continue;
    const previous = cache.get(id)?.row || {};
    cache.set(id, {seenAt: now, row: {...previous, ...row, _snapshot_stale: false}});
  }
  for (const [id, entry] of cache)
    if (now - entry.seenAt > Math.max(graceMs, 30 * 60 * 1000)) cache.delete(id);
  const visible = [...cache.values()].filter(entry => now - entry.seenAt <= graceMs)
    .map(entry => ({...entry.row, _snapshot_stale: now > entry.seenAt,
      _snapshot_age_ms: now - entry.seenAt}));
  try {
    sessionStorage.setItem(`vectorwarp-aircraft-${scope}`, JSON.stringify([...cache.entries()]
      .map(([id, entry]) => ({id, ...entry}))));
  } catch (_) { /* Browsers may disable or fill session storage. */ }
  return visible;
}

function aircraftPlotData(aircraft = {}) {
  const info = aircraftInfo(aircraft);
  return [info.label, info.registration, info.type, info.description, info.hex,
    info.altitude, info.speed, info.heading, info.verticalRate, info.squawk,
    info.signal, info.age, info.category, info.positionSource, info.provider];
}

function aircraftHoverText(aircraft = {}, geometry = {}) {
  const info = aircraftInfo(aircraft);
  const safe = value => String(value ?? '').replace(/[&<>"']/g, character => ({
    '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'
  })[character]);
  const value = (input, digits = 0, suffix = '') => Number.isFinite(input) ?
    `${Number(input).toLocaleString(undefined, {minimumFractionDigits: digits,
      maximumFractionDigits: digits})}${suffix}` : '—';
  const lines = [`<b>${safe(info.label)}</b>`,
    `Registration ${safe(info.registration || '—')} · Type ${safe(info.type || '—')}`,
    info.description ? safe(info.description) : null,
    `ICAO ${safe(info.hex || '—')} · Category ${safe(info.category || '—')}`,
    `Altitude ${value(info.altitude, 0, ' ft')} · Speed ${value(info.speed, 0, ' kt')}`,
    `Heading ${value(info.heading, 0, '°')} · Vertical rate ${value(info.verticalRate, 0, ' ft/min')}`,
    `Squawk ${safe(info.squawk || '—')} · Signal ${value(info.signal, 1, ' dBFS')}`,
    `Position ${safe(info.positionSource)}${info.provider ? ` · ${safe(info.provider)}` : ''}`,
    info.corroboratedProviders.length ?
      `Corroborated by ${safe(info.corroboratedProviders.join(', '))}` : null,
    `Position age ${value(info.age, 1, ' s')}`];
  if (Number.isFinite(geometry.delay) || Number.isFinite(geometry.doppler))
    lines.push(`Bistatic range ${value(geometry.delay, 2, ' km')} · Doppler ${value(geometry.doppler, 1, ' Hz')}`);
  return lines.filter(Boolean).join('<br>');
}

const aircraftHoverTemplate = '<b>%{customdata[0]}</b><br>' +
  'Registration %{customdata[1]} · Type %{customdata[2]}<br>' +
  '%{customdata[3]}<br>ICAO %{customdata[4]} · Category %{customdata[12]}<br>' +
  'Altitude %{customdata[5]:,.0f} ft · Speed %{customdata[6]:.0f} kt<br>' +
  'Heading %{customdata[7]:.0f}° · Vertical rate %{customdata[8]:+.0f} ft/min<br>' +
  'Squawk %{customdata[9]} · Signal %{customdata[10]:.1f} dBFS<br>' +
  'Position age %{customdata[11]:.1f} s<extra></extra>';

function aircraftSvgMarkup(aircraft, color = '#4dd4b0') {
  const kind = aircraftKind(aircraft);
  const layered = (shape, options = {}) => {
    const attributes = options.attributes || '';
    return `<svg class="aircraft-3d-svg" viewBox="0 0 ${options.viewBox || '100 100'}" width="38" height="38" aria-hidden="true"><g class="aircraft-3d-depth" color="${color}" fill="${options.fill || color}" stroke="${options.stroke || color}" ${attributes} transform="translate(4 6)">${shape}</g><g class="aircraft-3d-top" color="${color}" fill="${options.fill || color}" stroke="${options.stroke || color}" ${attributes}>${shape}</g><path class="aircraft-3d-highlight" d="M50 5 53 24 50 20 47 24Z"/></svg>`;
  };
  if (kind === 'rotorcraft') {
    // Original VectorWarp planform: a compact, single-color rotor silhouette
    // that remains recognizable at map scale. The straight boom deliberately
    // avoids the split-tail "chicken bone" shape of generic helicopter glyphs.
    return layered('<path d="M10 8 90 70M90 8 10 70" fill="none" stroke-width="5"/><path d="M50 17c10 0 15 8 14 21-1 10-5 17-11 21v35h-6V59c-7-4-10-11-11-21-1-13 4-21 14-21Z"/><path d="M39 90h22v6H39z"/><circle cx="50" cy="39" r="5"/>',
      {attributes: 'stroke-linecap="round" stroke-linejoin="round"'});
  }
  // Original VectorWarp top-down planforms. These stay license-neutral while
  // preserving recognisable proportions at the map's normal 38 px scale.
  const planforms = {
    airliner: '<path d="M47 4Q50 0 53 4L56 33 91 54 90 61 56 49 55 77 69 89 68 94 51 88 32 94 31 89 45 77 44 49 10 61 9 54 44 33Z"/><path d="M31 48q-6 0-7 6t8 7l5-2-1-9zm38 0q6 0 7 6t-8 7l-5-2 1-9z" opacity=".55"/>',
    aircraft: '<path d="M47 4Q50 0 53 4L56 33 91 54 90 61 56 49 55 77 69 89 68 94 51 88 32 94 31 89 45 77 44 49 10 61 9 54 44 33Z"/>',
    heavy: '<path d="M46 3Q50-1 54 3L58 31 97 53 96 61 57 49 56 77 72 89 71 95 50 88 29 95 28 89 44 77 43 49 4 61 3 53 42 31Z"/><path d="M18 51q-5 0-6 5t7 6l4-2v-8zm18-6q-5 0-6 6t7 6l4-2-1-9zm46 6q5 0 6 5t-7 6l-4-2v-8zm-18-6q5 0 6 6t-7 6l-4-2 1-9z" opacity=".55"/>',
    light: '<path d="M46 17Q50 10 54 17L56 37 88 44 89 53 57 51 56 75 67 86 66 91 50 86 34 91 33 86 44 75 43 51 11 53 12 44 44 37Z"/><path d="M48 5h4v10h-4zM31 8h38v4H31z"/>',
    glider: '<path d="M47 7Q50 2 53 7L54 40c13 1 29 3 45 7v6c-16-1-31-2-45-1l1 26 13 10-2 5-16-6-16 6-2-5 13-10 1-26c-14-1-29 0-45 1v-6c16-4 32-6 45-7Z"/><path d="M47 17q3-7 6 0v18h-6Z" opacity=".55"/>',
    drone: '<path d="M47 8Q50 3 53 8L55 37 94 48v7l-39-5 1 27 16 11-4 6-18-9-18 9-4-6 16-11 1-27-39 5v-7l39-11Z"/><path d="M46 25h8l3 17-7 8-7-8Z" opacity=".55"/><path d="M29 83h42M50 74v24m-6-23-15 13m27-13 15 13" fill="none" stroke="currentColor" stroke-width="3" stroke-linecap="round"/>'
  };
  if (planforms[kind])
    return layered(planforms[kind], {attributes: 'stroke-width="2" stroke-linecap="round" stroke-linejoin="round"'});
  // Ground vehicles retain the compact MIT-licensed Tabler glyph.
  const paths = {
    ground: '<path d="M5 17a2 2 0 1 0 4 0 2 2 0 1 0-4 0M15 17a2 2 0 1 0 4 0 2 2 0 1 0-4 0M5 17H3V6a1 1 0 0 1 1-1h9v12M9 17h6M19 17h2v-6h-8M13 6h5l3 5"/>',
  };
  return `<svg viewBox="0 0 24 24" width="38" height="38" aria-hidden="true"><g fill="none" stroke="${color}" stroke-width="2" stroke-linecap="round" stroke-linejoin="round">${paths[kind] || paths.ground}</g></svg>`;
}

function siteSvgMarkup(kind = 'receiver') {
  if (kind === 'transmitter') return '<svg class="site-3d-svg" viewBox="0 0 64 72" width="42" height="48" aria-hidden="true"><path class="site-3d-shadow" d="m17 64 18-9 18 9-18 7Z"/><path class="site-3d-side" d="M32 8 49 62 35 69 35 18Z"/><path class="site-3d-front" d="M32 8 15 62 29 69 32 18ZM21 46h22M18 58h28M25 34h14"/><path class="site-3d-accent" d="M32 8v-5M19 12a18 18 0 0 0 0 25M45 12a18 18 0 0 1 0 25M13 7a26 26 0 0 0 0 35M51 7a26 26 0 0 1 0 35"/></svg>';
  return '<svg class="site-3d-svg" viewBox="0 0 64 72" width="42" height="48" aria-hidden="true"><path class="site-3d-shadow" d="m10 61 23-11 23 11-23 10Z"/><path class="site-3d-side" d="m33 50 23 11-23 10Z"/><path class="site-3d-front" d="m10 61 23-11v21Z"/><path class="site-3d-mast" d="M30 54V22h6v32M18 34l15-8 15 8-15 8ZM24 46l9-5 9 5-9 5Z"/><circle class="site-3d-accent-fill" cx="33" cy="17" r="5"/><path class="site-3d-accent" d="M22 17a11 11 0 0 1 22 0M16 17a17 17 0 0 1 34 0"/></svg>';
}

if (typeof module !== 'undefined')
  module.exports = {configuredApiPort, liveApiUrl, localApiUrl, nodeApiUrl,
    fetchLocalJson, fetchNodeJson,
    recordingDuration, rememberApiPort, radarFrameIntervalMs, startRadarUpdates,
    startRadarPlot, getRadarRuntimeConfig, radarPresentationUrl, radarFrameUrl,
    radarDisplayLanes, radarDisplayUrl, readRadarDisplay, readFederatedRadar, startRadarDisplay,
    readRadarDisplayBundle, readRadarDisplayConfig, readRadarDisplayTruth, ensureRadarDisplayMap, selectedNode,
    discoverApiEndpoint, fetchStatusResource,
    fetchCachedJsonResource, clientJsonCachePolicy,
    refreshLiveStatus, refreshReceiverDevices, updateLiveStatusLabel, aircraftKind, aircraftPlotSymbol,
    aircraftLabel, aircraftInfo, aircraftIdentity, aircraftScreenRotation, aircraftFlightPathAngle,
    aircraftPlotData, aircraftHoverText, aircraftHoverTemplate, aircraftSvgMarkup, aircraftAltitudeColor,
    radarVisualSemantics,
    siteSvgMarkup, pageSelectorMode, illuminatorDisplayScope, getSharedScope, setSharedScope,
    resolveChannelAllScope, resolveNodeAllScope, getIlluminatorContext, getFederatedChannels,
    federatedChannelUrl, selectedIlluminatorUrl, selectedIlluminatorConfig, initializeIlluminatorDisplay,
    independentTransmitterSiteCount, liveRadarCardPresentation,
    receiverChannelCount,
    stabilizeAircraftSnapshots, updateAircraftTrackHistories, selectRadarAssociatedAircraft,
    vectorwarpPlotTheme};
