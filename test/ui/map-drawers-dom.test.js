'use strict';

const assert = require('node:assert/strict');
const fs = require('fs');
const vm = require('vm');
const {JSDOM} = require('./jsdom');

const source = fs.readFileSync(require.resolve('../../html/js/insights.js'), 'utf8');
const display = fs.readFileSync(require.resolve('../../html/js/common.js'), 'utf8');
assert.match(source, /locationToScreenPoint\(LngLat\.convert\(\[longitude, latitude\]\), null\)/,
  'radar ellipses project on a flat reference plane instead of terrain');
assert.doesNotMatch(source, /location-radar-track-slice|location-radar-track-ribs|sliceAltitudes/,
  'radar tracks use one clean outline instead of a clipping 3D cage');
assert.equal((source.match(/type: 'raster-dem'/g) || []).length, 2,
  'terrain and hillshade use separate DEM state as required by MapLibre');
assert.match(source, /zoom_tiers[\s\S]*stable parent while a denser nested tier is loading/,
  'nested imagery coverage retains matching parent tiles during zoom and rotation');
assert.match(source, /setPaintProperty\('vectorwarp-basemap', 'raster-opacity', aerial \? 0 : 1\)/,
  'aerial mode never exposes mismatched street tiles beyond the local pack');
assert.match(source, /_vectorwarpBackgroundSyncPending[\s\S]*requestAnimationFrame/,
  'rapid background changes coalesce into one paint-only update per animation frame');
assert.match(display, /maxTileCacheZoomLevels: 8[\s\S]*maxTileCacheSize: 192/,
  'map retains a bounded neighboring tile cache while rotating');
assert.match(source, /if \(onScreen\) modelInstances\.push/,
  '3D renderer culls offscreen aircraft during map interaction');
assert.match(display, /NavigationControl[\s\S]*showCompass: true, showZoom: false, visualizePitch: true/,
  'map exposes a lightweight bearing and pitch compass');
assert.match(display, /vectorwarp-map-3d-toggle/,
  'map exposes an explicit 2D/3D view toggle button');
assert.match(source, /Math\.abs\(lat\) > 1e-8 \|\| Math\.abs\(lon\) > 1e-8/,
  'map rejects placeholder (0, 0) coordinates instead of centering over the ocean');

const dom = new JSDOM(`<!doctype html><body data-insight-view="locations">
  <span id="view-state"></span><div id="view-root"></div></body>`,
{url: 'http://radar.example.invalid/display/locations'});
let refresh;
const context = vm.createContext({
  window: dom.window, document: dom.window.document, URL, URLSearchParams, console,
  Date, localStorage: dom.window.localStorage, sessionStorage: dom.window.sessionStorage,
  addFullscreenControl: () => {}, addRecordingControl: () => {},
  liveApiUrl: path => path, radarPresentationUrl: path => path,
  getRadarRuntimeConfig: async () => ({location: {rx: {}, tx: {}}}),
  getIlluminatorContext: async () => ({enabled: false, id: null, illuminators: []}),
  fetchCachedJsonResource: async url => (await context.fetchStatusResource(url)).text().then(JSON.parse),
  startRadarUpdates: callback => { refresh = callback; return {stop() {}}; },
  fetchStatusResource: async url => ({ok: true, status: 200, text: async () =>
    JSON.stringify(url.includes('/tracker') ? {data: []} : {})})
});
require('./display-fixture')(context);
dom.window.matchMedia = () => ({matches: true, addEventListener() {}, removeEventListener() {}});
vm.runInContext(fs.readFileSync(require.resolve('../../html/js/locations-map-layers.js'), 'utf8'),
  context, {filename: 'locations-map-layers.js'});
vm.runInContext(source, context,
  {filename: 'insights.js'});

(async () => {
  await refresh();
  const controls = dom.window.document.querySelector('.location-map-controls');
  const aircraft = dom.window.document.querySelector('.location-aircraft-sidebar');
  assert.ok(controls && aircraft, 'map controls and aircraft details use separate drawers');
  assert.ok(controls.querySelector('.map-sidebar-icon svg'), 'map options use a settings icon');
  assert.ok(aircraft.querySelector('.map-sidebar-icon svg'), 'aircraft details use a plane icon');
  assert.equal(controls.open, false, 'mobile starts with map controls collapsed');
  assert.equal(aircraft.open, false, 'mobile starts with aircraft details collapsed');
  assert.equal(dom.window.document.querySelector('.location-map-notes'), null,
    'map does not render a redundant explanatory details box');
  controls.open = true;
  controls.dispatchEvent(new dom.window.Event('toggle'));
  aircraft.open = true;
  aircraft.dispatchEvent(new dom.window.Event('toggle'));
  assert.equal(controls.open, false, 'opening aircraft details closes map controls');

  const filter = dom.window.document.getElementById('adsb-map-filter-mode');
  assert.deepEqual([...filter.options].map(option => option.value),
    ['all', 'tracked', 'none']);
  assert.equal(filter.value, 'all', 'map shows every ingested aircraft by default');
  assert.equal(dom.window.document.getElementById('adsb-map-range-km'), null,
    'map does not duplicate the configured ADS-B ingestion range');
  assert.equal(dom.window.document.getElementById('radar-map-overlay-mode').value, 'all',
    'confirmed radar ellipses are visible by default');
  assert.match(dom.window.document.getElementById('radar-map-overlay-mode').title, /association continues/,
    'Map-only help remains available as a tooltip');
  assert.doesNotMatch(controls.textContent, /Hiding ellipses does not stop|ingestion and statistics are unchanged/,
    'Map options do not repeat explanatory paragraphs');
  console.log('Map drawers are separate, mobile-safe, and expose all ADS-B filters.');
})().catch(error => { console.error(error); process.exitCode = 1; });
