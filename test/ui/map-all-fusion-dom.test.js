'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const {JSDOM} = require('./jsdom');

const commonSrc = fs.readFileSync(path.resolve(__dirname, '../../html/js/common.js'), 'utf8');
const fusionSrc = fs.readFileSync(path.resolve(__dirname, '../../html/js/fusion_aircraft.js'), 'utf8');
const mapLayersSrc = fs.readFileSync(path.resolve(__dirname, '../../html/js/locations-map-layers.js'), 'utf8');
const insightsSrc = fs.readFileSync(path.resolve(__dirname, '../../html/js/insights.js'), 'utf8');
const recordingsSrc = fs.readFileSync(path.resolve(__dirname, '../../html/js/recordings.js'), 'utf8');

function createMockMap(container) {
  const sources = new Map();
  const layers = new Map();
  return {
    sources, layers,
    once(name, cb) { if (name === 'load') cb(); },
    on() {},
    isStyleLoaded: () => true,
    getStyle: () => ({layers: []}),
    getContainer: () => container,
    getSource: id => sources.get(id),
    addSource(id, def) {
      const src = {...def, _vectorwarpData: def.data, setData(data) { this._vectorwarpData = data; this.data = data; }};
      sources.set(id, src);
    },
    getLayer: id => layers.get(id),
    addLayer(layer) { layers.set(layer.id, layer); },
    getPitch: () => 0, getBearing: () => 0, getZoom: () => 9,
    getCenter: () => ({lat: 40.3, lng: -79.9}),
    project: ([lon, lat]) => ({x: (lon + 80.5) * 400, y: (40.8 - lat) * 400})
  };
}

async function testMapAllFusionAndSingleChannel() {
  const dom = new JSDOM(`<!doctype html><body data-insight-view="locations">
    <header class="app-header"></header>
    <section class="insight-topbar"><div><h1>Map</h1></div><span class="view-state" id="view-state">Connecting</span></section>
    <div id="view-root"></div></body>`, {
    url: 'http://homeportal.local:3000/display/locations/',
    runScripts: 'outside-only'
  });
  const {window} = dom;
  const storage = new Map();
  const session = new Map();
  Object.defineProperty(window, 'localStorage', {value: {
    getItem: k => storage.get(k) ?? null,
    setItem: (k, v) => storage.set(k, String(v)),
    removeItem: k => storage.delete(k)
  }});
  Object.defineProperty(window, 'sessionStorage', {value: {
    getItem: k => session.get(k) ?? null,
    setItem: (k, v) => session.set(k, String(v)),
    removeItem: k => session.delete(k)
  }});
  window.requestAnimationFrame = cb => cb();

  const requests = [];
  let inFlightHp = 0, maxInFlightHp = 0;

  const homePortalConfig = {
    capture: {fc: 527e6, fs: 2400000, device: {type: 'Usrp', channel_count: 2}},
    location: {
      rx: {name: 'HomePortal RX', latitude: 40.44, longitude: -79.99, altitude: 280},
      tx: {name: 'WTAE', latitude: 40.39, longitude: -79.88, altitude: 450}
    },
    process: {
      data: {cpi: 0.5},
      ambiguity: {delayMin: 0, delayMax: 245, dopplerMin: -300, dopplerMax: 300},
      tracker: {enable: true},
      multi_illuminator: {
        enabled: true,
        illuminators: [
          {id: 'wtae', enabled: true, frequency_hz: 527e6, output_sample_rate_hz: 2400000,
            transmitter: {name: 'WTAE', latitude: 40.39, longitude: -79.88, altitude: 450},
            transmitter_site: 'wtae-site'},
          {id: 'kdka', enabled: true, frequency_hz: 539e6, output_sample_rate_hz: 2400000,
            transmitter: {name: 'KDKA', latitude: 40.49, longitude: -80.02, altitude: 420},
            transmitter_site: 'kdka-site'}
        ]
      }
    },
    truth: {adsb: {enabled: true}, remote_id: {enabled: false}}
  };

  const hpConfig = {
    capture: {fc: 509e6, fs: 2400000, device: {type: 'Kraken', channel_count: 5}},
    location: {
      rx: {name: 'HP KrakenSDR RX', latitude: 40.35, longitude: -80.12, altitude: 310},
      tx: {name: 'WPXI', latitude: 40.48, longitude: -80.01, altitude: 400}
    },
    process: {
      data: {cpi: 0.5},
      ambiguity: {delayMin: 0, delayMax: 245, dopplerMin: -300, dopplerMax: 300},
      tracker: {enable: true},
      bearing: {enable: true}
    },
    truth: {adsb: {enabled: true}, remote_id: {enabled: false}}
  };

  const responses = {
    '/api/system/status': {serverId: 'homeportal', radar: 'receiving', adsbEnabled: true, processorFresh: true, processor: {state: 'live'}},
    '/api/federation/nodes': {nodes: [
      {id: 'local', label: 'HomePortal', local: true},
      {id: 'hp', label: 'HP', local: false}
    ]},
    '/api/illuminators/live': {
      enabled: true, primary: 'wtae',
      illuminators: homePortalConfig.process.multi_illuminator.illuminators
    },
    '/api/federation/nodes/hp/api/illuminators/live': {enabled: false, illuminators: []},
    '/api/runtime/config': homePortalConfig,
    '/api/federation/nodes/hp/api/runtime/config': hpConfig,
    '/api/tracker/fused': {
      available: true, timestamp: 10000,
      tracks: [{
        id: 'FUSED-1', state: 'FUSED_ACTIVE', latitude: 40.42, longitude: -79.95, altitude: 3000,
        velocity_east_km_s: 0.1, velocity_north_km_s: 0.05,
        contributors: [{illuminator: 'wtae'}, {illuminator: 'kdka'}]
      }],
      validation: {held_out_truth: true, adsb_used_by_solver: false, target_kind: 'operational-fused-tracks',
        matches: [{candidate_id: 'FUSED-1', adsb_hex: 'a1b2c3', adsb_flight: 'FUSED123'}]}
    },
    '/api/adsb': {
      now: Date.now() / 1000,
      aircraft: [
        {hex: 'a1b2c3', flight: 'FUSED123', lat: 40.42, lon: -79.95, alt_baro: 10000, gs: 220, track: 65, seen_pos: 0.5},
        {hex: 'd4e5f6', flight: 'MULTI456', lat: 40.40, lon: -80.05, alt_baro: 15000, gs: 250, track: 180, seen_pos: 0.4}
      ]
    },
    '/api/federation/live-aircraft-associations': {
      associations: [
        {hex: 'd4e5f6', tracked: true, detected: true, channels: ['wtae', 'hp:primary']}
      ]
    },
    '/api/radar/observations': {
      node_id: 'homeportal',
      channels: [
        {id: 'wtae', receiver: homePortalConfig.location.rx, transmitter: homePortalConfig.process.multi_illuminator.illuminators[0].transmitter,
          delay_reference_sample_rate_hz: 2400000, tracks: {timestamp: 10000, data: [{id: 'T1', state: 'ACTIVE', delay: 80, doppler: 35}]}},
        {id: 'kdka', receiver: homePortalConfig.location.rx, transmitter: homePortalConfig.process.multi_illuminator.illuminators[1].transmitter,
          delay_reference_sample_rate_hz: 2400000, tracks: {timestamp: 10000, data: [{id: 'T2', state: 'CONFIRMED', delay: 95, doppler: -20}]}}
      ]
    },
    '/api/federation/nodes/hp/api/radar/observations': {
      node_id: 'hp',
      channels: [
        {id: 'primary', receiver: hpConfig.location.rx, transmitter: hpConfig.location.tx,
          delay_reference_sample_rate_hz: 2400000, tracks: {timestamp: 10000, data: [{id: 'H1', state: 'ACTIVE', delay: 60, doppler: 18}]}}
      ]
    },
    '/api/locations': {enabled: false, available: false, data: []},
    '/api/federation/nodes/hp/api/locations': {
      enabled: true, available: true,
      data: [{
        id: 'H1', state: 'ACTIVE', publishable: true, resolved: true, bearing_deg_true: 72, uncertainty_deg: 6,
        location: {latitude: 40.39, longitude: -80.04},
        uncertainty_corridor: [{latitude: 40.38, longitude: -80.05}, {latitude: 40.40, longitude: -80.03}]
      }]
    },
    '/api/radar/coverage': {
      bins: 72, supporting_passes: 5,
      points: [{bin: 0, ground_range_km: 40, latitude: 40.8, longitude: -79.99}, {bin: 1, ground_range_km: 42, latitude: 40.79, longitude: -79.94}]
    },
    '/api/federation/nodes/hp/api/radar/coverage': {
      bins: 72, supporting_passes: 3,
      points: [{bin: 18, ground_range_km: 35, latitude: 40.35, longitude: -79.71}, {bin: 19, ground_range_km: 36, latitude: 40.32, longitude: -79.71}]
    },
    '/api/map/imagery': {}
  };

  window.fetch = async url => {
    const parsed = new URL(url, 'http://homeportal.local:3000');
    const isHp = parsed.pathname.startsWith('/api/federation/nodes/hp/');
    requests.push(parsed.pathname + parsed.search);
    if (isHp) { inFlightHp++; maxInFlightHp = Math.max(maxInFlightHp, inFlightHp); }
    await new Promise(resolve => setImmediate(resolve));
    if (isHp) inFlightHp--;
    const payload = responses[parsed.pathname];
    if (payload === undefined) return {ok: false, status: 404, text: async () => ''};
    return {ok: true, status: 200, text: async () => JSON.stringify(payload)};
  };

  let createdMap = null;
  window.vectorwarpMapLibreReady = Promise.resolve({
    Map: class {
      constructor(opts) {
        createdMap = createMockMap(opts.container);
        Object.assign(this, createdMap);
      }
    }
  });

  const ctx = dom.getInternalVMContext();
  vm.runInContext(commonSrc, ctx);
  vm.runInContext(fusionSrc, ctx);
  vm.runInContext(mapLayersSrc, ctx);

  // Initialize shared selector first — should build <optgroup> for HomePortal and HP,
  // with Fusion / All (__all__) selected by default!
  await window.initializeIlluminatorDisplay();
  const select = window.document.getElementById('shared-illuminator-select');
  assert.ok(select, 'Map renders the shared scope/channel selector');
  assert.equal(select.value, '__all__', 'Map defaults to Fusion / All when multiple channels/nodes exist');
  const groups = [...select.querySelectorAll('optgroup')];
  assert.deepEqual(groups.map(g => g.label), ['HomePortal', 'HP'],
    'Multi-node selector groups channels cleanly under each node optgroup');
  assert.deepEqual([...select.querySelectorAll('option')].map(o => o.value), [
    '__all__', 'local::wtae', 'local::kdka', 'hp::primary'
  ], 'Selector lists Fusion / All plus all channels from HomePortal and HP');

  let refreshFn = null;
  window.startRadarUpdates = fn => { refreshFn = fn; return {stop() {}}; };
  vm.runInContext(insightsSrc, ctx);
  await refreshFn();

  // Verify coordinator reads were direct local (never proxied to HP!)
  assert.ok(requests.some(u => u === '/api/tracker/fused'), 'Fused tracks fetched from local coordinator');
  assert.ok(!requests.some(u => u.includes('/nodes/hp/api/tracker/fused')), 'Fused tracks never proxied to remote node');
  assert.ok(requests.some(u => u.startsWith('/api/adsb?presentation=latest')), 'ADS-B fetched with presentation=latest');
  assert.ok(requests.some(u => u === '/api/federation/live-aircraft-associations'), 'Federated associations fetched');
  assert.ok(maxInFlightHp <= 3, `Remote HP concurrency stayed strictly bounded (${maxInFlightHp} <= 3)`);

  // Verify all sites (HomePortal RX + HP RX + WTAE + KDKA + WPXI) rendered
  const siteLabels = [...window.document.querySelectorAll('.location-site-name')].map(n => n.textContent);
  assert.ok(siteLabels.some(name => name.includes('HomePortal RX')), 'HomePortal RX site marker rendered');
  assert.ok(siteLabels.some(name => name.includes('HP KrakenSDR RX')), 'HP KrakenSDR RX site marker rendered');
  assert.ok(siteLabels.includes('WTAE') && siteLabels.includes('KDKA') && siteLabels.includes('WPXI'),
    `All TX sites rendered: ${JSON.stringify(siteLabels)}`);

  // Verify all 3 channel radar ellipses rendered and tagged with node + channel
  const cages = [...window.document.querySelectorAll('.location-radar-track-cage')];
  assert.equal(cages.length, 3, 'All channels across HomePortal (2) and HP (1) render ellipses');
  assert.deepEqual(cages.map(c => `${c.getAttribute('data-node')}:${c.getAttribute('data-channel')}`).sort(), [
    'HP:primary', 'HomePortal:kdka', 'HomePortal:wtae'
  ], 'Ellipses are tagged with their originating node and channel');

  // Verify HP KrakenSDR bearing corridors rendered right alongside HomePortal ellipses & fused tracks!
  const bearingFeatures = createdMap.getSource('vectorwarp-bearing-overlays')._vectorwarpData.features;
  assert.ok(bearingFeatures.some(f => f.properties.kind === 'corridor' && f.properties.track === 'HP:H1'),
    'HP KrakenSDR bearing corridor rendered in Map Fusion / All mode');
  assert.ok(bearingFeatures.some(f => f.properties.kind === 'resolved' && f.properties.track === 'HP:H1'),
    'HP KrakenSDR resolved bearing fix rendered in Map Fusion / All mode');

  // Verify unioned coverage includes sectors centered on both HomePortal RX and HP RX!
  const coverageFeatures = createdMap.getSource('vectorwarp-radar-coverage')._vectorwarpData.features;
  assert.equal(coverageFeatures.length, 2, 'Unioned 24h coverage renders sectors for both HomePortal and HP');
  assert.deepEqual(Array.from(coverageFeatures, f => f.properties.node).sort(), ['hp', 'local'],
    'Each node’s coverage polygon is anchored to its own receiver');

  // Verify fused radar position + multi-channel ADS-B radar association rendered
  const markers = [...window.document.querySelectorAll('.location-aircraft-marker')];
  assert.equal(markers.length, 2, 'Both aircraft rendered (1 independent radar position + 1 radar-tracked ADS-B)');
  assert.ok(markers.some(m => m.dataset.positionSource === 'radar'), 'Independent fused radar position rendered');
  assert.ok(markers.some(m => m.classList.contains('radar-tracked') && m.dataset.positionSource === 'adsb'),
    'Multi-channel ADS-B radar association marked on aircraft');

  // Now switch selector to single local channel (local::wtae) and verify scope persistence & single-channel mode!
  select.value = 'local::wtae';
  select.dispatchEvent(new window.Event('change'));
  assert.equal(storage.get('vectorwarp-selected-scope-v1'), 'channel', 'Switching to single channel persists scope');
  assert.equal(storage.get('vectorwarp-selected-illuminator-v1:local'), 'wtae');
  assert.match(window.location.search, /illuminator=wtae/);

  dom.window.close();
}

async function testRecordingsAllNodesMode() {
  const html = fs.readFileSync(path.resolve(__dirname, '../../html/display/recordings/index.html'), 'utf8')
    .replace(/<script[\s\S]*?<\/script>/g, '');
  const dom = new JSDOM(html, {url: 'http://homeportal.local:3000/display/recordings/', runScripts: 'outside-only'});
  const {window} = dom;
  const storage = new Map(), session = new Map();
  Object.defineProperty(window, 'localStorage', {value: {getItem: k => storage.get(k) ?? null, setItem: (k, v) => storage.set(k, String(v))}});
  Object.defineProperty(window, 'sessionStorage', {value: {getItem: k => session.get(k) ?? null, setItem: (k, v) => session.set(k, String(v))}});

  const recResponses = {
    '/api/system/status': {serverId: 'homeportal', radar: 'receiving'},
    '/api/federation/nodes': {nodes: [{id: 'local', label: 'HomePortal', local: true}, {id: 'hp', label: 'HP', local: false}]},
    '/api/illuminators/live': {enabled: true, primary: 'wtae', illuminators: [{id: 'wtae', frequency_hz: 527e6}]},
    '/api/federation/nodes/hp/api/illuminators/live': {enabled: false, illuminators: []},
    '/api/federation/nodes/hp/api/runtime/config': {capture: {fc: 509e6, fs: 2400000}},
    '/api/recordings': {total: 1, offset: 0, limit: 24, storage: {recording_bytes: 2048, free_bytes: 500000}, retention: {automaticCleanup: false, minimumFreeGb: 5},
      recordings: [{id: 'rec-local', filename: 'local.blah2iq', replay_file: '/rec/local.blah2iq', title: 'LOCAL1', created_at: 2000, duration_seconds: 5, size_bytes: 2048, frequency_hz: 527e6, receiver: 'Usrp', channels: 2, kind: 'manual', complete: true, aircraft: []}]},
    '/api/federation/nodes/hp/api/recordings': {total: 1, offset: 0, limit: 24, storage: {recording_bytes: 4096, free_bytes: 300000}, retention: {automaticCleanup: false, minimumFreeGb: 5},
      recordings: [{id: 'rec-hp', filename: 'hp.blah2iq', replay_file: '/rec/hp.blah2iq', title: 'HP1', created_at: 3000, duration_seconds: 6, size_bytes: 4096, frequency_hz: 509e6, receiver: 'Kraken', channels: 5, kind: 'automatic', complete: true, aircraft: []}]}
  };
  window.fetch = async url => {
    const parsed = new URL(url, 'http://homeportal.local:3000');
    const payload = recResponses[parsed.pathname];
    if (!payload) return {ok: false, status: 404, text: async () => ''};
    return {ok: true, status: 200, text: async () => JSON.stringify(payload)};
  };

  const ctx = dom.getInternalVMContext();
  vm.runInContext(commonSrc, ctx);
  vm.runInContext(recordingsSrc, ctx);
  assert.equal(window.pageSelectorMode(), 'node-all', 'Recordings uses node-all selector, never per-ATSC-channel');
  await window.initializeIlluminatorDisplay();
  const select = window.document.getElementById('shared-illuminator-select');
  assert.ok(select, 'Multi-node Recordings exposes node selector');
  assert.deepEqual([...select.querySelectorAll('option')].map(o => o.value), ['__all_nodes__', 'node::local', 'node::hp'],
    'Recordings selector lists All nodes + each node, not ATSC lanes');
  assert.equal(select.value, '__all_nodes__');

  window.renderRecordings();
  await new Promise(resolve => setTimeout(resolve, 30));
  const cards = [...window.document.querySelectorAll('.recording-card')];
  assert.equal(cards.length, 2, 'All-nodes Recordings merges HomePortal and HP libraries');
  assert.match(cards[0].textContent, /HP1.*HP/, 'Newest recording (HP) appears first with node badge');
  assert.ok(cards[0].querySelector('a[href*="/api/federation/nodes/hp/api/recordings/rec-hp/package"]'),
    'Remote HP recording offers federated package download');
  assert.ok(cards[1].querySelector('.recording-replay') && cards[1].querySelector('.recording-delete'),
    'Local HomePortal recording retains Replay/Share/Delete actions');
  dom.window.close();
}

(async () => {
  await testMapAllFusionAndSingleChannel();
  await testRecordingsAllNodesMode();
  console.log('Map Fusion/All multi-node integration & Recordings All-nodes DOM tests passed.');
})().catch(error => { console.error(error); process.exitCode = 1; });
