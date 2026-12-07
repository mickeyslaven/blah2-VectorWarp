'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const model = require('../../html/js/fusion_aircraft.js');
const receiver={latitude:40,longitude:-80};
const plain={hex:'abc123',flight:'PLAIN',lat:40.1,lon:-80.1,alt_baro:21000,radar_track_id:9};
const matched={hex:'def456',flight:'MATCHED',lat:40.2,lon:-80.2,alt_baro:33000,
  gs:500,track:180,geom_rate:3000,delay:99,doppler:99,t:'A320'};
const track={id:'F1',state:'FUSED_ACTIVE',latitude:40.3,longitude:-80.3,altitude:2000,
  velocity_east_km_s:.1,velocity_north_km_s:0,contributors:[{illuminator:'a'},{illuminator:'b'}]};
const envelope={id:'E1',state:'ENVELOPE_SUPPORTED',operational_position:false,
  representative_is_fix:false,latitude:40.1,longitude:-80.1,
  position_envelope:{horizontal_radius_km:4}};
const result={available:true,tracks:[track],position_candidates:[envelope],
  validation:{held_out_truth:true,adsb_used_by_solver:false,target_kind:'operational-fused-tracks',
    matches:[{candidate_id:'F1',adsb_hex:'def456'}]}};
const merged=model.mapAircraft([plain,matched],result,receiver);
assert.equal(merged.length,2,'explicitly associated aircraft has exactly one geographic record');
assert.equal(merged[0],plain,'unmatched ADS-B object is preserved without rewriting its icon inputs');
const radar=merged[1];
assert.equal(radar.lat,40.3);assert.equal(radar.lon,-80.3);
assert.equal(radar.alt_geom,2000/.3048);assert.equal(radar.track,90);
assert.equal(radar.t,'A320','identity metadata can retain the canonical aircraft class');
assert.equal(radar.flight,'MATCHED','identity merge retains the existing callsign');
assert.equal(radar.alt_baro,undefined);assert.equal(radar.geom_rate,null);
assert.equal(radar.delay,undefined);assert.equal(radar.doppler,undefined,'ADS-B geometry never becomes radar geometry');
assert.equal(radar._radar_position.state,'tracked');assert.deepEqual(radar._radar_position.channels,['a','b']);
assert.deepEqual(model.mapAircraft([plain,matched],{...result,available:false},receiver),[plain,matched]);
assert.equal(model.envelopeGeoJson(result,receiver).features.length,0,'diagnostic regions default off');
const region=model.envelopeGeoJson(result,receiver,true).features[0];
assert.equal(region.geometry.type,'Polygon');assert.equal(region.geometry.coordinates[0].length,65);
assert.deepEqual(region.geometry.coordinates[0][0],region.geometry.coordinates[0].at(-1));
assert.equal(region.properties.operational_position,false);
const narrow=model.envelopeGeoJson({...result,position_candidates:[{...envelope,
  position_envelope:{horizontal_radius_km:1}}]},receiver,true).features[0];
const width=feature=>Math.max(...feature.geometry.coordinates[0].map(p=>p[0]))-Math.min(...feature.geometry.coordinates[0].map(p=>p[0]));
assert.ok(width(narrow)<width(region)/3,'additional constraints shrink the displayed bound');
assert.equal(model.envelopeGeoJson({...result,available:false},receiver,true).features.length,0);
assert.equal(model.envelopeGeoJson({...result,position_candidates:[{...envelope,state:'ENVELOPE_STALE'}]},receiver,true).features.length,0);
const qualified={...envelope,operational_position:true,representative_is_fix:true,resolved:true,
  qualification:{qualified:true}};
assert.equal(model.mapAircraft([],{available:true,tracks:[],position_candidates:[qualified]},receiver).length,1,
  'only an explicit operational fix can become an aircraft glyph');
assert.equal(model.envelopeGeoJson({available:true,position_candidates:[qualified]},receiver,true).features.length,0);
const source=fs.readFileSync(require.resolve('../../html/js/insights.js'),'utf8');
const mapLayers=fs.readFileSync(require.resolve('../../html/js/locations-map-layers.js'),'utf8');
assert.doesNotMatch(source,/vectorwarp-fused-track-hypotheses|vectorwarp-fusion-ambiguous-hypotheses/,'no duplicate fused point layers');
assert.match(source,/syncBearingOverlayLayers\(map, bearingRows\)/);
assert.match(mapLayers,/function syncBearingOverlayLayers\(map, rows\)/);
assert.match(source,/selectedIsRadar \? radarAircraftTrackHistories : aircraftTrackHistories/,'position-source trails stay separate');
assert.match(source,/item\._radar_position \? radarVisualSemantics.colors.independent : aircraftAltitudeColor\(item\)/);
const page=fs.readFileSync(require.resolve('../../html/display/locations/index.html'),'utf8');
assert.match(page,/fusion_aircraft\.js\?v=[\w.-]+.*insights\.js\?v=[\w.-]+/);
const mapLayerWindow = {};
vm.runInNewContext(mapLayers, {window: mapLayerWindow});
const layers = mapLayerWindow.VectorWarpLocationMapLayers.createMapLayers({
  finite: value => Number.isFinite(Number(value)) ? Number(value) : null,
  array: value => Array.isArray(value) ? value : []
});
function fakeMap({throwOnLayer = false} = {}) {
  const sources = new Map(), mapLayers = new Map();
  return {sources, mapLayers,
    getSource: id => sources.get(id), getLayer: id => mapLayers.get(id),
    addSource(id, definition) {
      const source = {definition, updates: [], setData(data) { this.updates.push(data); }};
      sources.set(id, source);
    },
    addLayer(layer) {
      if (throwOnLayer) throw new Error('style mutation unavailable');
      mapLayers.set(layer.id, layer);
    }};
}
const coverage = {bins: 72, points: [
  {bin: 71, longitude: -80.1, latitude: 40}, {bin: 0, longitude: -80, latitude: 40.1},
  {bin: 1, longitude: -79.9, latitude: 40}, {bin: 4, longitude: -80, latitude: 39.9}
]};
assert.deepEqual(JSON.parse(JSON.stringify(layers.contiguousCoverageRuns(coverage,
  point => point.bin, Number.isFinite).map(run => run.map(row => row.bin)))), [[71, 0, 1], [4]],
  'coverage bins wrap at north and leave unsupported gaps separate');
const layerMap = fakeMap();
assert.equal(layers.syncRadarCoverageLayer(layerMap, coverage, receiver), true);
const coverageSource = layerMap.getSource('vectorwarp-radar-coverage');
assert.equal(layerMap.mapLayers.size, 2, 'coverage creates each MapLibre layer once');
assert.equal(layers.syncRadarCoverageLayer(layerMap, coverage, receiver), true);
assert.equal(layerMap.getSource('vectorwarp-radar-coverage'), coverageSource,
  'refresh retains the geographic coverage source identity');
assert.equal(coverageSource.updates.length, 1, 'refresh updates the existing coverage source');
assert.equal(layerMap.mapLayers.size, 2, 'refresh does not duplicate coverage layers');
layers.syncBearingOverlayLayers(layerMap, [{id: 'track', uncertainty_corridor: [
  {longitude: -80, latitude: 40}, {longitude: -79.9, latitude: 40.1}
]}]);
const bearingSource = layerMap.getSource('vectorwarp-bearing-overlays');
const bearingLayerCount = layerMap.mapLayers.size;
layers.syncBearingOverlayLayers(layerMap, []);
assert.equal(layerMap.getSource('vectorwarp-bearing-overlays'), bearingSource,
  'bearing refresh retains its source identity');
assert.equal(bearingSource.updates.length, 1, 'bearing refresh uses setData');
assert.equal(layerMap.mapLayers.size, bearingLayerCount, 'bearing layers remain idempotent');
assert.equal(layers.syncRadarCoverageLayer(fakeMap({throwOnLayer: true}), coverage, receiver), false,
  'renderer layer mutation failures retain the SVG compatibility fallback');
const malformedReceiver = {get longitude() { throw new Error('bad coverage data'); }, latitude: 40};
assert.throws(() => layers.syncRadarCoverageLayer(fakeMap(), coverage, malformedReceiver),
  /bad coverage data/, 'coverage construction failures are not swallowed as renderer failures');

// Full DOM regression test: multi-node federated /display/locations defaults to Fusion / All,
// aggregates sites, track ellipses, detections, federated associations, independent radar positions,
// and multi-node coverage, and switches cleanly to a single channel and back.
(async () => {
  const {JSDOM} = require('./jsdom');
  const dom = new JSDOM(`<!doctype html><body data-insight-view="locations">
    <div class="insight-topbar"><h1>Map</h1><span id="view-state" class="view-state"></span></div>
    <main id="view-root"></main></body>`, {url: 'http://radar.test/display/locations'});
  const loc = new URL('http://radar.test/display/locations');
  const localStore = new Map();
  const sessionStore = new Map([['vectorwarp-node', 'remote-b']]);
  const mapSources = new Map(), mapLayersMap = new Map();
  class MockMap {
    constructor(options) { this.options = options; this.container = options.container; }
    once(name, fn) { if (name === 'load') fn(); }
    on() {}
    isStyleLoaded() { return true; }
    getStyle() { return this.options.style; }
    getContainer() { return this.container; }
    getCenter() { return {lat: 40.1, lng: -80.0}; }
    getZoom() { return 9; }
    getPitch() { return 0; }
    getBearing() { return 0; }
    project([lon, lat]) { return {x: (lon + 80.5) * 500, y: (40.5 - lat) * 500}; }
    getSource(id) { return mapSources.get(id); }
    addSource(id, def) { mapSources.set(id, {...def, _vectorwarpData: def.data, setData(d) { this._vectorwarpData = d; }}); }
    getLayer(id) { return mapLayersMap.get(id); }
    addLayer(layer) { mapLayersMap.set(layer.id, layer); }
  }
  const fakeWindow = {
    location: {
      get href() { return loc.href; }, get pathname() { return loc.pathname; },
      get search() { return loc.search; }, get origin() { return loc.origin; },
      get protocol() { return loc.protocol; }, get hostname() { return loc.hostname; },
      get port() { return loc.port; }, assign(v) { loc.href = v; }, replace(v) { loc.href = v; }, reload() {}
    },
    innerWidth: 1280, setTimeout, clearTimeout, setInterval: () => 0, clearInterval: () => {},
    requestAnimationFrame: fn => { fn(); return 1; },
    matchMedia: () => ({matches: false, addEventListener() {}, removeEventListener() {}}),
    history: {
      pushState(_s, _t, next) { loc.href = new URL(next, loc.href).href; },
      replaceState(_s, _t, next) { loc.href = new URL(next, loc.href).href; }
    },
    localStorage: {getItem: k => localStore.get(k) ?? null, setItem: (k, v) => localStore.set(k, String(v)), removeItem: k => localStore.delete(k)},
    sessionStorage: {getItem: k => sessionStore.get(k) ?? null, setItem: (k, v) => sessionStore.set(k, String(v))},
    addEventListener: (t, fn) => dom.window.addEventListener(t, fn),
    dispatchEvent: ev => dom.window.dispatchEvent(ev),
    vectorwarpMapLibreReady: Promise.resolve({Map: MockMap})
  };
  const localConfig = {
    capture: {fc: 509e6, fs: 2400000, device: {type: 'Kraken'}},
    location: {rx: {name: 'Local RX', latitude: 40.0, longitude: -80.0}, tx: {name: 'TX-A', latitude: 40.1, longitude: -80.2}},
    process: {data: {cpi: .5}, ambiguity: {delayMax: 200}, tracker: {enable: true},
      multi_illuminator: {enabled: true, illuminators: [
        {id: 'ch-a', frequency_hz: 509e6, output_sample_rate_hz: 2400000, transmitter: {name: 'TX-A', latitude: 40.1, longitude: -80.2}},
        {id: 'ch-b', frequency_hz: 515e6, output_sample_rate_hz: 2400000, transmitter: {name: 'TX-B', latitude: 40.2, longitude: -79.8}}
      ]}},
    truth: {adsb: {enabled: true}}
  };
  const remoteConfig = {
    capture: {fc: 527e6, fs: 2400000, device: {type: 'RspDuo'}},
    location: {rx: {name: 'Remote RX', latitude: 40.3, longitude: -80.3}, tx: {name: 'TX-R', latitude: 40.35, longitude: -80.1}},
    process: {data: {cpi: .5}, ambiguity: {delayMax: 200}, tracker: {enable: true}},
    truth: {adsb: {enabled: false}}
  };
  const requestedUrls = [];
  const ctx = vm.createContext({
    URL, URLSearchParams, AbortController, console, Date,
    CustomEvent: dom.window.CustomEvent, Event: dom.window.Event,
    document: dom.window.document, window: fakeWindow,
    localStorage: fakeWindow.localStorage, sessionStorage: fakeWindow.sessionStorage,
    fetch: async rawUrl => {
      const u = new URL(rawUrl, loc.origin);
      requestedUrls.push(u.pathname + u.search);
      const ok = body => ({ok: true, status: 200, text: async () => JSON.stringify(body)});
      const p = u.pathname, ill = u.searchParams.get('illuminator');
      if (p === '/api/system/status') return ok({serverId: 'map-fed-test', radar: 'receiving'});
      if (p === '/api/federation/nodes') return ok({nodes: [
        {id: 'local', label: 'Local', local: true},
        {id: 'remote-b', label: 'Remote B', local: false}
      ]});
      if (p === '/api/illuminators/live') return ok({enabled: true, primary: 'ch-a', illuminators: [
        {id: 'ch-a', frequency_hz: 509e6, output_sample_rate_hz: 2400000, transmitter: localConfig.process.multi_illuminator.illuminators[0].transmitter},
        {id: 'ch-b', frequency_hz: 515e6, output_sample_rate_hz: 2400000, transmitter: localConfig.process.multi_illuminator.illuminators[1].transmitter}
      ]});
      if (p === '/api/federation/nodes/remote-b/api/illuminators/live') return ok({enabled: false, illuminators: []});
      if (p === '/api/runtime/config') return ok(localConfig);
      if (p === '/api/federation/nodes/remote-b/api/runtime/config') return ok(remoteConfig);
      if (p === '/api/tracker/fused') return ok({
        available: true, tracks: [{id: 'F1', state: 'FUSED_ACTIVE', latitude: 40.12, longitude: -80.04,
          altitude: 3000, velocity_east_km_s: .1, velocity_north_km_s: 0, contributors: [{illuminator: 'ch-a'}, {illuminator: 'primary'}]}],
        position_candidates: [],
        validation: {held_out_truth: true, adsb_used_by_solver: false, target_kind: 'operational-fused-tracks',
          matches: [{candidate_id: 'F1', adsb_hex: 'match1', adsb_flight: 'FUSED1'}]}
      });
      if (p === '/api/federation/live-aircraft-associations') return ok({associations: [
        {hex: 'fed1', tracked: true, detected: true, channels: ['ch-a', 'primary'], sources: ['Local', 'Remote B']}
      ]});
      if (p === '/api/tracker') {
        if (ill === 'ch-b') return ok({timestamp: 200, data: [{id: 'T2', state: 'CONFIRMED', delay: 120, doppler: -20}]});
        return ok({timestamp: 100, data: [{id: 'T1', state: 'ACTIVE', delay: 80, doppler: 35}]});
      }
      if (p === '/api/federation/nodes/remote-b/api/tracker')
        return ok({timestamp: 300, data: [{id: 'R1', state: 'ACTIVE', delay: 95, doppler: 12}]});
      if (p === '/api/detection') {
        if (ill === 'ch-b') return ok({timestamp: 200, delay: [12.5, 18.0], doppler: [-20, -15], snr: [14, 11]});
        return ok({timestamp: 100, delay: [9.5], doppler: [35], snr: [16]});
      }
      if (p === '/api/federation/nodes/remote-b/api/detection')
        return ok({timestamp: 300, delay: [11.2], doppler: [12], snr: [15]});
      if (p === '/api/radar/coverage') return ok({aggregate: true, illuminators: [
        {bins: 72, supporting_passes: 4, points: [{bin: 0, latitude: 40.15, longitude: -80.0, ground_range_km: 16.6}]},
        {bins: 72, supporting_passes: 3, points: [{bin: 0, latitude: 40.30, longitude: -80.0, ground_range_km: 33.2}]}
      ]});
      if (p === '/api/federation/nodes/remote-b/api/radar/coverage')
        return ok({bins: 72, supporting_passes: 5, points: [{bin: 18, latitude: 40.0, longitude: -79.5, ground_range_km: 42.5}]});
      if (p === '/api/adsb') return ok({aircraft: [
        {hex: 'fed1', flight: 'FED01', lat: 40.08, lon: -80.05, alt_baro: 12000, gs: 210, track: 90, seen_pos: 1},
        {hex: 'match1', flight: 'FUSED1', lat: 40.11, lon: -80.03, alt_baro: 10000, gs: 200, track: 85, seen_pos: 1},
        {hex: 'plain1', flight: 'PLAIN1', lat: 40.20, lon: -80.10, alt_baro: 25000, gs: 380, track: 180, seen_pos: 1}
      ]});
      if (p === '/api/adsb/delay-doppler') return ok({FED1: {hex: 'FED1', delay: 10, doppler: 35}});
      return ok({});
    }
  });
  vm.runInContext(fs.readFileSync(require.resolve('../../html/js/common.js'), 'utf8'), ctx, {filename: 'common.js'});
  vm.runInContext(fs.readFileSync(require.resolve('../../html/js/fusion_aircraft.js'), 'utf8'), ctx, {filename: 'fusion_aircraft.js'});
  vm.runInContext(fs.readFileSync(require.resolve('../../html/js/locations-map-layers.js'), 'utf8'), ctx, {filename: 'locations-map-layers.js'});
  await ctx.initializeIlluminatorDisplay();
  let runRefresh;
  ctx.startRadarUpdates = fn => { runRefresh = fn; return {stop() {}}; };
  vm.runInContext(fs.readFileSync(require.resolve('../../html/js/insights.js'), 'utf8'), ctx, {filename: 'insights.js'});
  await runRefresh();
  assert.equal(fakeWindow.blah2ViewLastError, null, 'federated map render must succeed cleanly');
  const select = dom.window.document.getElementById('shared-illuminator-select');
  assert.equal(select.value, '__all__', 'federated Map defaults to Fusion / All');
  assert.equal(ctx.selectedNode(), 'local', 'Fusion / All resets stale remote sessionStorage to local');
  assert.ok(requestedUrls.some(u => u === '/api/tracker/fused'), 'fetches coordinator /api/tracker/fused');
  assert.ok(!requestedUrls.some(u => u.includes('/api/tracker/fused?illuminator=')), '/api/tracker/fused never gets ?illuminator=');
  const layer = dom.window.document.querySelector('.location-aircraft-layer');
  assert.equal(layer._siteMarkers.size, 5, 'renders all 2 receivers + 3 transmitters across both federated nodes');
  assert.equal(layer._radarTrackPaths.size, 3, 'renders bistatic ellipses for all 3 channels across both nodes');
  assert.deepEqual([...layer._radarTrackPaths.keys()].sort(), ['local:ch-a:T1', 'local:ch-b:T2', 'remote-b:primary:R1']);
  for (const record of layer._radarTrackPaths.values())
    assert.ok(record.path.getAttribute('d').length > 20, 'each federated bistatic ellipse has rendered SVG geometry');
  const summaryCards = Object.fromEntries([...dom.window.document.querySelectorAll('#view-summary .metric-card')]
    .map(card => [card.querySelector('span').textContent, card.querySelector('strong').textContent]));
  assert.equal(summaryCards['Radar ellipses'], '3');
  assert.equal(summaryCards['Independent radar positions'], '1');
  assert.equal(summaryCards['Detections'], '4', 'sums detections across all federated channels');
  assert.equal(summaryCards['All channels coverage passes'], '12', 'sums supporting_passes across unwrapped aggregate + remote coverage');
  const mergedCoverage = mapSources.get('vectorwarp-radar-coverage')._vectorwarpData;
  assert.equal(mergedCoverage.features.length, 2, 'merged coverage preserves farthest bin 0 and remote bin 18');
  assert.equal(mergedCoverage.features[0].geometry.coordinates[1][1], 40.3, 'bin 0 keeps farthest confirmed reach');
  const fedMarker = layer._aircraftMarkers.get('FED1');
  assert.ok(fedMarker.marker.classList.contains('radar-tracked'), 'federated association applies cyan radar-tracked ring');
  fedMarker.icon.click();
  assert.match(dom.window.document.getElementById('selected-aircraft-detail').textContent,
    /Local, Remote B · ch-a, primary/, 'Aircraft Details displays multi-node and multi-channel support');
  // Switch to single channel local::ch-a (the initially cached default channel)
  select.value = 'local::ch-a';
  select.dispatchEvent(new dom.window.Event('change'));
  await new Promise(resolve => setTimeout(resolve, 40));
  assert.equal(layer._radarTrackPaths.size, 1, 'switching from Fusion / All to cached default ch-a updates ellipses');
  assert.deepEqual([...layer._radarTrackPaths.keys()], ['T1']);
  // Switch back to Fusion / All
  select.value = '__all__';
  select.dispatchEvent(new dom.window.Event('change'));
  await new Promise(resolve => setTimeout(resolve, 40));
  assert.equal(layer._radarTrackPaths.size, 3, 'switching back to Fusion / All restores all federated ellipses');
  assert.equal(layer._siteMarkers.size, 5, 'switching back to Fusion / All restores all federated sites');
  console.log('Map fusion: canonical ADS-B preservation, one identity/marker, radar-only geometry, bounded opt-in regions, tightened bounds, explicit operational fixes, and federated Fusion / All aggregation pass.');
})().catch(error => { console.error(error); process.exitCode = 1; });
