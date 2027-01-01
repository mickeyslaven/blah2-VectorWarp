'use strict';
const assert = require('assert');
const fs = require('fs');
const vm = require('vm');

function page(origin, apiOrigin = origin) {
  const calls = [];
  const storage = new Map();
  const session = new Map();
  const label = extra => ({innerHTML: '', ...extra,
    replaceChildren(...children) {
      this.innerHTML = children.map(child => child.textContent || '').join('');
    }});
  const labels = {'live-status': label(), 'adsb-status': label({hidden: true}),
    'processor-alert': {textContent: '', hidden: true},
    'receiver-device-alert': {textContent: '', hidden: true}};
  const state = {radar: 'receiving', adsbEnabled: false, errors: [], restart: {state: 'idle'},
    adsb: {online: true}, receivers: {setupRequired: false, receivers: []},
    failWrite: false, failStatus: false, stallBody: false};
  const context = vm.createContext({
    URL, URLSearchParams, AbortController,
    document: {hidden: false, getElementById: id => labels[id] || null, querySelectorAll: () => [],
      createElement: () => ({className: '', textContent: ''}),
      createTextNode: textContent => ({textContent})},
    window: {location: new URL(origin), innerWidth: 1280, setTimeout, clearTimeout,
      localStorage: {getItem: key => storage.get(key), setItem: (key, value) => storage.set(key, value)},
      sessionStorage: {getItem: key => session.get(key), setItem: (key, value) => session.set(key, value)}},
    fetch: async (url, options = {}) => {
      const target = new URL(url, origin);
      calls.push({url: target.href, method: options.method || 'GET', headers: options.headers || {}});
      if (target.origin !== apiOrigin) return {ok: true, status: 200, text: async () => '<html>Static web server</html>'};
      if (options.method === 'PUT' && state.failWrite) throw new Error('Response lost');
      if (target.pathname === '/api/system/status' && state.failStatus) throw new Error('Status delayed');
      if (target.pathname === '/capture/status' && state.failCapture) throw new Error('Recorder status unavailable');
      const status = {serverId: 'test-api', ...state};
      const data = target.pathname === '/api/system/status' ? status :
        target.pathname === '/api/adsb/status' ? state.adsb :
        target.pathname === '/capture/status' ? state.capture || {} :
        target.pathname === '/api/receivers' ? state.receivers : {};
      return {ok: true, status: 200, text: async () =>
        state.stallBody && target.pathname !== '/api/system/status' ? new Promise(() => {}) : JSON.stringify(data)};
    }
  });
  vm.runInContext(fs.readFileSync(require.resolve('../../html/js/common.js'), 'utf8'), context);
  return {context, state, calls, labels};
}

(async () => {
  for (const [origin, apiOrigin] of [
    ['http://192.168.1.20:49152', 'http://192.168.1.20:3000'],
    ['http://radar.local:49152', 'http://radar.local:3000'],
    ['http://[::1]:49152', 'http://[::1]:3000'],
    ['http://radar.local:9123', 'http://radar.local:9123'],
    ['https://radar.example', 'https://radar.example'],
    ['http://radar.local:3000', 'http://radar.local:3000']
  ]) {
    const {context, calls} = page(origin, apiOrigin);
    await context.fetchStatusResource(context.liveApiUrl('/api/config'));
    assert.equal(calls.at(-1).url, apiOrigin + '/api/config');
    await context.fetchStatusResource(context.liveApiUrl('/capture/status?summary=1'));
    assert.equal(calls.at(-1).url, apiOrigin + '/capture/status?summary=1');
    assert.ok(calls.every(call => !call.url.includes('/adsb2dd/')));
  }
  const explicit = page('http://radar.local:49152', 'http://radar.local:3456');
  explicit.context.window.location.search = '?apiPort=3456';
  await explicit.context.fetchStatusResource('/api/config');
  assert.equal(explicit.calls[0].url, 'http://radar.local:3456/api/system/status');
  await explicit.context.toggleRecording();
  const toggle = explicit.calls.find(call => call.url === 'http://radar.local:3456/capture/toggle');
  assert.equal(toggle.method, 'POST');
  assert.equal(toggle.headers['X-VectorWarp-Intent'], 'recording-toggle-v1');

  const recording = page('http://radar.local:9876');
  const recordingLabels = Object.fromEntries(['status', 'copy', 'toggle', 'pause']
    .map(name => ['.recording-' + name, {innerHTML: '', textContent: ''}]));
  recording.labels['recording-control'] = {classList: {toggle() {}},
    querySelector: selector => recordingLabels[selector]};
  recording.state.capture = {requested: false, recording: true, pendingStop: true,
    processorFresh: true, acknowledged: false, available: true, recordingFile: '/tmp/closing.blah2'};
  await recording.context.readRecordingState();
  assert.match(recordingLabels['.recording-status'].innerHTML, /Finalizing recording/);
  assert.equal(recordingLabels['.recording-toggle'].disabled, true);
  assert.equal(recordingLabels['.recording-pause'].hidden, true);
  recording.state.failCapture = true;
  await recording.context.readRecordingState();
  assert.match(recordingLabels['.recording-status'].innerHTML, /Recording status unavailable/,
    'A failed status request cannot keep finalization looking healthy');
  recording.state.failCapture = false;
  recording.state.capture.processorFresh = false;
  await recording.context.readRecordingState();
  assert.match(recordingLabels['.recording-status'].innerHTML, /Recording status unavailable/);
  assert.match(recordingLabels['.recording-copy'].textContent, /stale.*stop confirmation/);
  const recordingCalls = recording.calls.length;
  await recording.context.toggleRecording();
  await recording.context.pauseRecording();
  assert.equal(recording.calls.length, recordingCalls,
    'Keyboard and button actions wait for the pending stop to be acknowledged');
  recording.state.capture = {...recording.state.capture, pendingStop: false,
    processorFresh: true, recording: false, acknowledged: true};
  await recording.context.readRecordingState();
  assert.match(recordingLabels['.recording-status'].innerHTML, /Not recording/);
  assert.equal(recordingLabels['.recording-toggle'].disabled, false);
  recording.state.capture = {...recording.state.capture, requested: true, recording: true};
  await recording.context.readRecordingState();
  recording.state.capture = {...recording.state.capture, paused: true, pendingStop: true,
    requested: false, recording: true, acknowledged: false};
  await recording.context.pauseRecording();
  assert.match(recordingLabels['.recording-status'].innerHTML, /Finalizing recording/);
  assert.doesNotMatch(recordingLabels['.recording-copy'].textContent, /safely finalized/);
  recording.state.capture = {...recording.state.capture, pendingStop: false,
    recording: false, acknowledged: true};
  await recording.context.readRecordingState();
  assert.match(recordingLabels['.recording-status'].innerHTML, /PAUSED/);
  assert.match(recordingLabels['.recording-copy'].textContent, /safely finalized/);

  const test = page('http://radar.local:9876');
  const stableStatus = {writes: 0, innerHTML: '', replaceChildren(...children) {
    this.writes++; this.innerHTML = children.map(child => child.textContent || '').join('');
  }};
  test.context.updateLiveStatusLabel(stableStatus, 'RADAR', 'ONLINE', true);
  test.context.updateLiveStatusLabel(stableStatus, 'RADAR', 'ONLINE', true);
  assert.equal(stableStatus.writes, 1,
    'An unchanged status poll must preserve the existing header DOM');
  test.context.updateLiveStatusLabel(stableStatus, 'RADAR', 'STALE', false);
  assert.equal(stableStatus.writes, 2, 'A real status transition updates the label once');
  const commonSource = fs.readFileSync(require.resolve('../../html/js/common.js'), 'utf8');
  assert.doesNotMatch(commonSource, /setInterval\(refreshReceiverDevices/,
    'Shared radar/display headers must never schedule receiver host probes');
  assert.doesNotMatch(commonSource, /\n\s*refreshReceiverDevices\(\);\n/,
    'Shared radar/display headers must never launch receiver host probes on page load');
  for (const [radar, expected] of [['receiving', 'ONLINE'], ['stale', 'STALE'], ['no-data', 'OFFLINE']]) {
    test.state.radar = radar;
    await test.context.refreshLiveStatus();
    assert.ok(test.labels['live-status'].innerHTML.endsWith('RADAR ' + expected));
  }
  test.state.radar = 'degraded';
  test.state.rfInputQuality = {safe: true, channels: [{channel: 0, sampledComponents: '100000'}]};
  test.state.trackingPerformance = {status: 'degraded',
    reasons: ['primary sustained 34 candidates for 0 operational tracks.']};
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['live-status'].innerHTML.endsWith('RADAR DEGRADED'),
    'Non-RF tracking degradation must label as DEGRADED rather than RF DEGRADED');
  assert.match(test.labels['live-status'].title, /primary sustained 34 candidates/);
  test.state.rfInputQuality = {safe: false, channels: [{channel: 0, sampledComponents: '100000'}, {channel: 1, sampledComponents: '100'}]};
  test.state.trackingPerformance = {status: 'degraded',
    reasons: ['primary sustained 34 candidates for 0 operational tracks.']};
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['live-status'].innerHTML.endsWith('RADAR DEGRADED'),
    'Incomplete inputQuality channels must not falsely claim RF DEGRADED');
  test.state.rfInputQuality = {safe: false, channels: [{channel: 0, sampledComponents: '100000'}, {channel: 1, sampledComponents: '100000'}]};
  test.state.trackingPerformance = {status: 'healthy', reasons: []};
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['live-status'].innerHTML.endsWith('RADAR RF DEGRADED'),
    'Actual RF input overload keeps the RF DEGRADED header pill');
  assert.match(test.labels['live-status'].title, /RF input overloaded/);
  test.state.rfInputQuality = null;
  test.state.trackingPerformance = null;
  test.state.radar = 'receiving';
  await test.context.refreshLiveStatus();
  test.state.failStatus = true;
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['live-status'].innerHTML.endsWith('RADAR ONLINE'),
    'A delayed status request preserves the last confirmed state instead of flashing offline');
  test.state.failStatus = false;
  test.state.errors = ['Map port unavailable'];
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['live-status'].innerHTML.endsWith('RADAR ERROR'));
  assert.equal(test.labels['live-status'].title, 'Map port unavailable');
  test.state.errors = [];
  test.state.restart.state = 'running';
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['live-status'].innerHTML.endsWith('RADAR RESTARTING'));
  test.state.restart.state = 'idle';
  test.state.processorFresh = true;
  test.state.processor = {input: 'replay', state: 'playing', positionSamples: 25,
    totalSamples: 100, error: ''};
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['live-status'].innerHTML.endsWith('RADAR REPLAY PLAYING 25%'));
  test.state.processor = {...test.state.processor, state: 'complete'};
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['live-status'].innerHTML.endsWith('RADAR REPLAY COMPLETE'));
  test.state.processor = {...test.state.processor, state: 'error', error: 'Input is truncated'};
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['live-status'].innerHTML.endsWith('RADAR REPLAY ERROR'));
  assert.equal(test.labels['live-status'].title, 'Input is truncated');
  assert.equal(test.labels['processor-alert'].textContent, 'Input is truncated');
  assert.equal(test.labels['processor-alert'].hidden, false);
  test.state.processor = {input: 'live', state: 'error', error: 'Receiver stopped'};
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['live-status'].innerHTML.endsWith('RADAR INPUT ERROR'));
  assert.equal(test.labels['live-status'].title, 'Receiver stopped');
  test.state.processor = {input: 'replay', state: 'playing', positionSamples: 1, totalSamples: 2, error: ''};
  test.state.adsbEnabled = true;
  const adsbCallsBeforeReplay = test.calls.filter(call => call.url.endsWith('/api/adsb/status')).length;
  await test.context.refreshLiveStatus();
  assert.equal(test.labels['adsb-status'].hidden, true);
  assert.equal(test.calls.filter(call => call.url.endsWith('/api/adsb/status')).length, adsbCallsBeforeReplay,
    'Replay must not request a live ADS-B status');
  test.state.processor = {input: 'live', state: 'live', error: ''};
  test.context.window.blah2AdsbStatusAt = 0;
  await test.context.refreshLiveStatus();
  assert.equal(test.labels['adsb-status'].hidden, false);
  test.state.processorFresh = false;
  test.state.processor = null;
  assert.equal(test.labels['adsb-status'].hidden, false);
  test.state.adsbEnabled = true;
  test.state.adsb = {online: false, aircraft: {available: true}, delayDoppler: {available: false, message: 'Converter unavailable'}};
  test.context.window.blah2AdsbStatusAt = 0;
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['adsb-status'].innerHTML.endsWith('ADS-B PARTIAL'));
  assert.equal(test.labels['adsb-status'].title, 'Converter unavailable');
  test.state.adsb = {online: false};
  test.context.window.blah2AdsbStatusAt = 0;
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['adsb-status'].innerHTML.endsWith('ADS-B OFFLINE'));
  test.state.adsb = {online: true};
  test.context.window.blah2AdsbStatusAt = 0;
  await test.context.refreshLiveStatus();
  assert.ok(test.labels['adsb-status'].innerHTML.endsWith('ADS-B ONLINE'));
  assert.ok(!test.calls.some(call => call.url.endsWith('/api/timestamp')), 'Status must not treat an old timestamp as online');

  test.state.receivers = {setupRequired: true, receivers: [{type: 'Usrp', label: 'Ettus USRP',
    capabilities: {configured: false, detected: true}}]};
  await test.context.refreshReceiverDevices();
  assert.equal(test.labels['receiver-device-alert'].hidden, false);
  assert.match(test.labels['receiver-device-alert'].textContent, /Ettus USRP detected.*finish receiver setup/);
  test.state.receivers = {setupRequired: false, receivers: [
    {type: 'RspDuo', label: 'SDRplay RSPduo', capabilities: {configured: true, detected: true}},
    {type: 'Usrp', label: 'Ettus USRP', capabilities: {configured: false, detected: true}}]};
  await test.context.refreshReceiverDevices();
  assert.match(test.labels['receiver-device-alert'].textContent, /active receiver was not changed/);
  test.state.receivers.receivers.pop();
  await test.context.refreshReceiverDevices();
  assert.equal(test.labels['receiver-device-alert'].hidden, true);

  test.state.failWrite = true;
  await assert.rejects(test.context.fetchStatusResource('/api/config', {method: 'PUT'}), /Response lost/);
  assert.equal(test.calls.filter(call => call.method === 'PUT').length, 1, 'Never automatically retry a write');
  await test.context.fetchStatusResource('/api/config');
  test.state.stallBody = true;
  const discoveryCallsBeforeTimeout = test.calls.filter(call =>
    call.url.includes('/api/system/status')).length;
  await assert.rejects(test.context.fetchStatusResource('/api/config', {}, 20), /timed out/);
  test.state.stallBody = false;
  await test.context.fetchStatusResource('/api/config');
  assert.equal(test.calls.filter(call => call.url.includes('/api/system/status')).length,
    discoveryCallsBeforeTimeout,
    'A transient body timeout must not trigger an API endpoint rediscovery storm');
  assert.equal(test.context.recordingDuration(3723000), '01:02:03');
  const hover = test.context.aircraftHoverText({flight: 'TEST1', r: 'N123', t: 'C172',
    hex: 'abc123', alt_baro: 5200, gs: 101, track: 87, seen_pos: .4},
  {delay: 12.34, doppler: -56.7});
  assert.match(hover, /TEST1/);
  assert.match(hover, /12\.34 km/);
  assert.doesNotMatch(hover, /%\{/,
    'Radar aircraft hover text must contain values, never unresolved Plotly expressions');
  const nestedHover = test.context.aircraftHoverText({flight: 'NESTED', hex: 'abc123', position: {
    altitude_geom_ft: 12000, ground_speed_kt: 210, track_deg_true: 87,
    baro_rate_fpm: 512, category: 'A1', squawk: '1200', rssi_dbfs: -8.5, seen_pos_s: .2}});
  assert.match(nestedHover, /12,000 ft/);
  assert.match(nestedHover, /210 kt/);
  const mlatHover = test.context.aircraftHoverText({flight: 'MLAT1', type: 'mlat',
    position_source: 'MLAT', vectorwarp: {provider: 'api.adsb.lol'}, hex: 'def456',
    alt_baro: 9000, gs: 120, track: 45, seen_pos: .8});
  assert.match(mlatHover, /Position MLAT · api\.adsb\.lol/,
    'MLAT provenance is explicit in radar hover text');
  assert.equal(test.context.aircraftInfo({type: 'mlat'}).positionSource, 'MLAT');
  assert.equal(test.context.aircraftScreenRotation(90, 0), 90,
    'Eastbound aircraft points east on a north-up map');
  assert.equal(test.context.aircraftScreenRotation(90, 45), 45,
    'Aircraft orientation compensates for clockwise map rotation');
  assert.equal(test.context.aircraftScreenRotation(350, 10), 340,
    'Aircraft orientation wraps cleanly around true north');
  assert.equal(test.context.aircraftScreenRotation(null, 10), null,
    'Unknown course remains unknown');
  assert.ok(test.context.aircraftFlightPathAngle(1500, 180) > 0,
    'a climb produces a nose-up flight-path angle');
  assert.ok(test.context.aircraftFlightPathAngle(-1500, 180) < 0,
    'a descent produces a nose-down flight-path angle');
  assert.equal(test.context.aircraftFlightPathAngle(10000, 0), 20,
    'near-vertical movement remains bounded for a legible marker');
  assert.equal(test.context.aircraftFlightPathAngle(null, 180), 0,
    'missing vertical rate keeps the marker level');
  assert.equal(test.context.aircraftInfo({true_heading: 123}).heading, 123,
    'True heading is a fallback when ground track is unavailable');
  const rotorcraftIcon = test.context.aircraftSvgMarkup({category: 'A7'});
  assert.match(rotorcraftIcon, /viewBox="0 0 100 100"/);
  assert.match(rotorcraftIcon, /aircraft-3d-depth/,
    'aircraft icons include a lightweight depth layer');
  assert.match(rotorcraftIcon, /M10 8 90 70M90 8 10 70/,
    'Rotorcraft markers must retain the selected Minimal X rotor silhouette');
  assert.match(rotorcraftIcon, /v35h-6V59/,
    'Rotorcraft markers must retain the selected single straight tail boom');
  assert.equal(test.context.aircraftKind({t: 'GLID'}), 'glider');
  assert.match(test.context.aircraftSvgMarkup({t: 'GLID'}), /viewBox="0 0 100 100"/,
    'Gliders must use the distinct long-wing planform');
  assert.match(test.context.aircraftSvgMarkup({category: 'B6'}), /M29 83h42/,
    'Fixed-wing UAVs must retain the visible rear pusher propeller');
  assert.match(test.context.siteSvgMarkup('receiver'), /site-3d-mast/,
    'the receiver uses a distinct 3D array/mast model');
  assert.match(test.context.siteSvgMarkup('transmitter'), /M32 8 49 62/,
    'the illuminator uses a distinct 3D broadcast-tower model');
  assert.equal(test.context.aircraftAltitudeColor({alt_baro: 'ground'}), '#8f9994');
  assert.equal(test.context.aircraftAltitudeColor({}), '#a7b0ac');
  assert.equal(test.context.aircraftAltitudeColor({altitude: 10000}),
    test.context.aircraftAltitudeColor({alt_baro: 10000}),
    'normalized history altitude uses the same palette as live ADS-B rows');
  assert.notEqual(test.context.aircraftAltitudeColor({alt_baro: 1000}),
    test.context.aircraftAltitudeColor({alt_baro: 30000}));
  const snapshot = test.context.stabilizeAircraftSnapshots([{hex: 'abc123', flight: 'TEST',
    lat: 40, lon: -80, r: 'N123'}], {scope: 'test', now: 1000, graceMs: 10000});
  const held = test.context.stabilizeAircraftSnapshots([], {scope: 'test', now: 2000, graceMs: 10000});
  const refreshed = test.context.stabilizeAircraftSnapshots([{hex: 'abc123', lat: 40.01, lon: -80}],
    {scope: 'test', now: 3000, graceMs: 10000});
  assert.equal(snapshot.length, 1);
  assert.equal(held[0]._snapshot_stale, true);
  assert.equal(refreshed[0].r, 'N123', 'Metadata survives sparse position updates');
  const histories = new Map();
  test.context.updateAircraftTrackHistories(histories, [
    {hex: 'abc123', lat: 40, lon: -80, alt_baro: 10000}
  ], {now: 1000, maxAgeMs: 10000, maxPoints: 3});
  test.context.updateAircraftTrackHistories(histories, [
    {hex: 'abc123', lat: 40, lon: -80, alt_baro: 10000},
    {hex: 'def456', lat: 41, lon: -81, alt_baro: 5000}
  ], {now: 2000, maxAgeMs: 10000, maxPoints: 3});
  test.context.updateAircraftTrackHistories(histories, [
    {hex: 'abc123', lat: 40.01, lon: -80.01, alt_baro: 10500}
  ], {now: 3000, maxAgeMs: 10000, maxPoints: 3});
  assert.equal(histories.get('ABC123').length, 2,
    'Aircraft trails append moved positions without duplicating unchanged CPIs');
  const radarRows = [
    {hex: 'aaa111', radar_track_id: 4, radar_track_state: 'ASSOCIATED', seen_pos: .1},
    {hex: 'bbb222', radar_track_id: 5, radar_track_state: 'ACTIVE', seen_pos: .3}
  ];
  assert.equal(test.context.selectRadarAssociatedAircraft(null, radarRows, true), 'BBB222',
    'Auto-select prefers an active radar association');
  assert.equal(test.context.selectRadarAssociatedAircraft('AAA111', radarRows, true), 'AAA111',
    'Auto-select holds the current associated aircraft instead of jumping every CPI');
  assert.equal(test.context.selectRadarAssociatedAircraft('MANUAL', radarRows, false), 'MANUAL',
    'Disabled auto-select preserves the manual selection');
  // ResizeObserver fires during Mapbox initialization, before the first plot
  // finishes. Relayout at that point throws asynchronously inside Mapbox.
  const mapTest = page('http://radar.local:9876');
  const raf = [], afterPlot = [];
  let styleLoaded = false, observedResize, relayoutCalls = 0, width = 800;
  let finishResize, fullscreenClick, fullscreenButton;
  const panelClasses = new Set(), pageClasses = new Set();
  const classList = set => ({
    add: value => set.add(value), contains: value => set.has(value),
    toggle: (value, active) => active ? set.add(value) : set.delete(value)
  });
  const panel = {classList: classList(panelClasses), appendChild() {}};
  const visual = {closest: () => panel, layout: {},
    _fullLayout: {mapbox: {_subplot: {map: {isStyleLoaded: () => styleLoaded}}}},
    getBoundingClientRect: () => ({width, height: 600}),
    once: (event, callback) => { assert.equal(event, 'plotly_afterplot'); afterPlot.push(callback); }};
  Object.assign(mapTest.context.document, {
    getElementById: id => id === 'data' ? visual : null,
    querySelector: () => null,
    documentElement: {classList: classList(pageClasses)},
    body: {classList: classList(pageClasses)},
    createElement: () => (fullscreenButton = {setAttribute(name, value) { this[name] = value; }, addEventListener(event, callback) {
      if (event === 'click') fullscreenClick = callback;
    }}), addEventListener() {}
  });
  Object.assign(mapTest.context.window, {
    addEventListener() {}, requestAnimationFrame: callback => raf.push(callback),
    ResizeObserver: class { constructor(callback) { observedResize = callback; } observe() { observedResize(); } },
    Plotly: {relayout: async (_element, dimensions) => {
      assert.equal(styleLoaded, true, 'Cannot resize before Mapbox has a style');
      relayoutCalls++; Object.assign(visual.layout, dimensions);
    }}
  });
  mapTest.context.addFullscreenControl();
  await fullscreenClick();
  assert.ok(panelClasses.has('fullscreen-fallback'),
    'Mobile browsers without the Fullscreen API need an in-page fullscreen fallback');
  assert.equal(fullscreenButton.textContent, '×');
  assert.equal(fullscreenButton['aria-label'], 'Exit fullscreen');
  await fullscreenClick();
  assert.ok(!panelClasses.has('fullscreen-fallback'));
  raf.shift()();
  assert.equal(relayoutCalls, 0);
  observedResize(); raf.shift()();
  assert.equal(afterPlot.length, 1, 'Only one resize should wait for the initial plot');
  styleLoaded = true; afterPlot.shift()(); raf.shift()();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(relayoutCalls, 1, 'Deferred resize must run after map initialization');
  observedResize(); raf.shift()();
  assert.equal(relayoutCalls, 1, 'Unchanged dimensions must not cause a relayout loop');
  mapTest.context.window.Plotly.relayout = (_element, dimensions) => {
    relayoutCalls++;
    Object.assign(visual.layout, dimensions);
    return new Promise(resolve => { finishResize = resolve; });
  };
  width = 900; observedResize(); raf.shift()();
  width = 1000; observedResize();
  assert.equal(raf.length, 0, 'Relayouts must not overlap');
  finishResize(); await new Promise(resolve => setImmediate(resolve));
  assert.equal(raf.length, 1, 'A resize during relayout must be measured afterward');
  raf.shift()();
  assert.equal(visual.layout.width, 1000);
  finishResize(); await new Promise(resolve => setImmediate(resolve));
  assert.equal(mapTest.context.window.blah2PlotResizeError, undefined);

  // Unified scope/selector, /api/tracker/fused routing, __fusion__ safety, and stale node protection.
  const {JSDOM} = require('./jsdom');
  const commonExports = require('../../html/js/common.js');
  assert.equal(typeof commonExports.getFederatedChannels, 'function');
  assert.equal(typeof commonExports.federatedChannelUrl, 'function');

  async function selectorFixture(url, {insightView = 'locations', radarView = '', initialNode = 'local'} = {}) {
    const dom = new JSDOM(`<!doctype html><body ${insightView ? `data-insight-view="${insightView}"` : ''} ${radarView ? `data-radar-view="${radarView}"` : ''}><div class="${radarView ? 'radar-toolbar' : 'insight-topbar'}"><span class="view-state"></span></div></body>`, {url});
    const session = new Map(initialNode ? [['vectorwarp-node', initialNode]] : []);
    const localStore = new Map();
    const assigned = [];
    let reloaded = 0;
    const events = [];
    const loc = new URL(url);
    const locationProxy = {
      get href() { return loc.href; },
      set href(v) { loc.href = v; },
      get pathname() { return loc.pathname; },
      get search() { return loc.search; },
      get origin() { return loc.origin; },
      get protocol() { return loc.protocol; },
      get hostname() { return loc.hostname; },
      get port() { return loc.port; },
      assign(v) { assigned.push(v); },
      replace(v) { assigned.push(v); },
      reload() { reloaded++; }
    };
    const fakeWindow = {
      location: locationProxy, innerWidth: 1280, setTimeout, clearTimeout,
      history: {
        pushState(_s, _t, next) { loc.href = new URL(next, loc.href).href; },
        replaceState(_s, _t, next) { loc.href = new URL(next, loc.href).href; }
      },
      localStorage: {getItem: k => localStore.get(k) ?? null, setItem: (k, v) => localStore.set(k, String(v))},
      sessionStorage: {getItem: k => session.get(k) ?? null, setItem: (k, v) => session.set(k, String(v))},
      addEventListener: (type, fn) => dom.window.addEventListener(type, fn),
      dispatchEvent: event => { events.push(event.type); return dom.window.dispatchEvent(event); }
    };
    const ctx = vm.createContext({
      URL, URLSearchParams, AbortController, CustomEvent: dom.window.CustomEvent, Event: dom.window.Event,
      document: dom.window.document, window: fakeWindow,
      fetch: async target => {
        const parsed = new URL(target, loc.origin);
        const respond = payload => ({ok: true, status: 200, text: async () => JSON.stringify(payload)});
        if (parsed.pathname === '/api/system/status') return respond({serverId: 'test', radar: 'receiving'});
        if (parsed.pathname === '/api/federation/nodes') return respond({nodes: [
          {id: 'local', label: 'Local', local: true},
          {id: 'peer-b', label: 'Peer B', local: false}
        ]});
        if (parsed.pathname === '/api/illuminators/live') return respond({enabled: true, primary: 'ch0', illuminators: [
          {id: 'ch0', frequency_hz: 509e6, output_sample_rate_hz: 2400000},
          {id: 'ch1', frequency_hz: 515e6, output_sample_rate_hz: 2400000}
        ]});
        if (parsed.pathname === '/api/federation/nodes/peer-b/api/illuminators/live') return respond({enabled: false, illuminators: []});
        if (parsed.pathname.endsWith('/api/runtime/config')) return respond({capture: {fc: 527e6, fs: 2400000}});
        return respond({});
      }
    });
    vm.runInContext(fs.readFileSync(require.resolve('../../html/js/common.js'), 'utf8'), ctx);
    await ctx.initializeIlluminatorDisplay();
    return {ctx, dom, loc, session, assigned, events, getReloads: () => reloaded};
  }

  // 1. Stale remote sessionStorage never hijacks scope=all or radar_view=fusion; ?federationNode syncs.
  const staleMap = await selectorFixture('http://radar.local/display/locations?scope=all', {initialNode: 'peer-b'});
  assert.equal(staleMap.ctx.selectedNode(), 'local', 'scope=all forces local coordinator over stale remote sessionStorage');
  assert.equal(staleMap.session.get('vectorwarp-node'), 'local');
  const staleFusion = await selectorFixture('http://radar.local/?radar_view=fusion', {insightView: '', radarView: 'live', initialNode: 'peer-b'});
  assert.equal(staleFusion.ctx.selectedNode(), 'local', 'radar_view=fusion forces local coordinator');
  assert.equal(staleFusion.session.get('vectorwarp-node'), 'local');
  const explicitRemote = await selectorFixture('http://radar.local/display/locations?federationNode=peer-b', {initialNode: 'local'});
  assert.equal(explicitRemote.ctx.selectedNode(), 'peer-b', '?federationNode syncs selectedNode');
  assert.equal(explicitRemote.session.get('vectorwarp-node'), 'peer-b');

  // 2. /api/tracker/fused is NEVER tagged with ?illuminator= and NEVER proxied to a remote node.
  const fusedUrl = explicitRemote.ctx.radarDisplayUrl('geographic', '/api/tracker/fused',
    {enabled: true, id: 'ch0', item: {id: 'ch0', api_illuminator: true}});
  assert.equal(fusedUrl, '/api/tracker/fused', '/api/tracker/fused stays on coordinator without ?illuminator=');
  const trackerUrl = explicitRemote.ctx.radarDisplayUrl('geographic', '/api/tracker',
    {enabled: true, id: 'ch0', item: {id: 'ch0', api_illuminator: true}});
  assert.match(trackerUrl, /^\/api\/federation\/nodes\/peer-b\/api\/tracker\?.*illuminator=ch0/,
    'channel /api/tracker retains node proxy and illuminator tag');

  // 3. /display/locations defaults to Fusion / All (__all__), switches to cached default ch0 without stalling, and resets remote node on return.
  const mapSel = await selectorFixture('http://radar.local/display/locations', {initialNode: 'local'});
  const select = mapSel.dom.window.document.getElementById('shared-illuminator-select');
  assert.equal(select.getAttribute('aria-label'), 'Map scope');
  assert.equal(select.options[0].value, '__all__');
  assert.equal(select.options[0].textContent, 'Fusion / All');
  assert.equal(select.value, '__all__', 'Map defaults to Fusion / All on multi-node/multi-channel fleet');
  mapSel.events.length = 0;
  select.value = 'local::ch0';
  select.dispatchEvent(new mapSel.dom.window.Event('change'));
  assert.equal(mapSel.loc.searchParams.get('illuminator'), 'ch0');
  assert.equal(mapSel.loc.searchParams.has('scope'), false);
  assert.ok(mapSel.events.includes('vectorwarp:illuminator-change'),
    'transitioning from Fusion / All to initially cached default channel MUST dispatch illuminator-change');
  assert.ok(mapSel.events.includes('vectorwarp:map-scope-change'),
    'transitioning from Fusion / All to channel dispatches map-scope-change');
  mapSel.events.length = 0;
  select.value = '__all__';
  select.dispatchEvent(new mapSel.dom.window.Event('change'));
  assert.equal(mapSel.loc.searchParams.get('scope'), 'all');
  assert.equal(mapSel.loc.searchParams.has('illuminator'), false);
  assert.ok(mapSel.events.includes('vectorwarp:map-scope-change'));
  // popstate back to single channel ch0 still dispatches illuminator-change
  mapSel.events.length = 0;
  mapSel.loc.href = 'http://radar.local/display/locations?illuminator=ch0';
  mapSel.dom.window.dispatchEvent(new mapSel.dom.window.Event('popstate'));
  assert.ok(mapSel.events.includes('vectorwarp:illuminator-change'));
  // Returning to __all__ while on a remote node resets sessionStorage to local and navigates cleanly.
  const remoteSelect = explicitRemote.dom.window.document.getElementById('shared-illuminator-select');
  remoteSelect.value = '__all__';
  remoteSelect.dispatchEvent(new explicitRemote.dom.window.Event('change'));
  assert.equal(explicitRemote.session.get('vectorwarp-node'), 'local');
  assert.equal(explicitRemote.assigned.length, 1);
  assert.equal(explicitRemote.assigned[0], 'http://radar.local/display/locations?scope=all');

  // 4. Selecting __fusion__ on live radar never splits into illuminator=undefined and resets remote node cleanly.
  const liveSel = await selectorFixture('http://radar.local/?federationNode=peer-b',
    {insightView: '', radarView: 'live', initialNode: 'peer-b'});
  const liveSelect = liveSel.dom.window.document.getElementById('shared-illuminator-select');
  const fusionOpt = liveSel.dom.window.document.createElement('option');
  fusionOpt.value = '__fusion__'; fusionOpt.textContent = 'VectorWarp Fusion View';
  liveSelect.prepend(fusionOpt);
  liveSelect.value = '__fusion__';
  liveSelect.dispatchEvent(new liveSel.dom.window.Event('change'));
  assert.equal(liveSel.session.get('vectorwarp-node'), 'local');
  assert.equal(liveSel.assigned[0], 'http://radar.local/?radar_view=fusion');
  const localLive = await selectorFixture('http://radar.local/?illuminator=ch0',
    {insightView: '', radarView: 'live', initialNode: 'local'});
  const localLiveSelect = localLive.dom.window.document.getElementById('shared-illuminator-select');
  const fusionOpt2 = localLive.dom.window.document.createElement('option');
  fusionOpt2.value = '__fusion__'; fusionOpt2.textContent = 'VectorWarp Fusion View';
  localLiveSelect.prepend(fusionOpt2);
  localLiveSelect.value = '__fusion__';
  localLiveSelect.dispatchEvent(new localLive.dom.window.Event('change'));
  assert.equal(localLive.loc.searchParams.get('radar_view'), 'fusion');
  assert.equal(localLive.loc.searchParams.has('illuminator'), false, '__fusion__ must never set illuminator=undefined');
  localLive.events.length = 0;
  localLiveSelect.value = 'local::ch0';
  localLiveSelect.dispatchEvent(new localLive.dom.window.Event('change'));
  assert.ok(localLive.events.includes('vectorwarp:illuminator-change'),
    'switching from __fusion__ to cached default channel must dispatch illuminator-change');

  // 5. FDIR cockpit status surfaces lane isolation, recovery timestamp, GPU fallback, and RSPduo ackFailures.
  const fdir = page('http://radar.local:9876');
  fdir.state.radar = 'degraded';
  fdir.state.flightLaw = 'alternate';
  fdir.state.laneHealth = [
    {id: 'ch-fault', healthState: 'isolated', consecutiveFaults: 3, hasLastCpi: true, lastAccepted: false,
     lastReason: 'non-finite IQ', recoveryCount: 0, lastFaultTimestampMs: 1700000000000, lastRecoveryTimestampMs: 0},
    {id: 'ch-ok', healthState: 'nominal', consecutiveFaults: 0, hasLastCpi: true, lastAccepted: true,
     lastReason: '', recoveryCount: 0, lastFaultTimestampMs: 0, lastRecoveryTimestampMs: 0}
  ];
  await fdir.context.refreshLiveStatus();
  assert.match(fdir.labels['live-status'].innerHTML, /RADAR LANE ISOLATED/);
  assert.match(fdir.labels['live-status'].title, /ch-fault isolated/);
  assert.equal(fdir.labels['processor-alert'].hidden, false);
  assert.match(fdir.labels['processor-alert'].textContent, /ch-fault isolated.*non-finite IQ/);

  // Recovery clears processor-alert, returns status pill to ONLINE, and records recovery time in tooltip.
  fdir.state.radar = 'receiving';
  fdir.state.flightLaw = 'normal';
  fdir.state.laneHealth = [
    {id: 'ch-fault', healthState: 'nominal', consecutiveFaults: 0, hasLastCpi: true, lastAccepted: true,
     lastReason: '', recoveryCount: 1, lastFaultTimestampMs: 1700000000000,
     lastRecoveryTimestampMs: 1700000005000, lastRecoveredReason: 'non-finite IQ'},
    {id: 'ch-ok', healthState: 'nominal', consecutiveFaults: 0, hasLastCpi: true, lastAccepted: true,
     lastReason: '', recoveryCount: 0, lastFaultTimestampMs: 0, lastRecoveryTimestampMs: 0}
  ];
  await fdir.context.refreshLiveStatus();
  assert.match(fdir.labels['live-status'].innerHTML, /RADAR ONLINE/);
  assert.equal(fdir.labels['processor-alert'].hidden, true);
  assert.match(fdir.labels['live-status'].title, /ch-fault recovered at .* after non-finite IQ/);

  // RSPduo ackFailures triggers RF DEGRADED label and reason.
  fdir.state.radar = 'degraded';
  fdir.state.flightLaw = 'alternate';
  fdir.state.laneHealth = [];
  fdir.state.processorFresh = true;
  fdir.state.processor = {state: 'live', receiver: 'RspDuo', receiverHealth: {
    monitoring: true, ackFailures: 2,
    overload: {A: {active: false, detectedCount: 0, correctedCount: 0}, B: {active: false, detectedCount: 0, correctedCount: 0}}
  }};
  await fdir.context.refreshLiveStatus();
  assert.match(fdir.labels['live-status'].innerHTML, /RADAR RF DEGRADED/);
  assert.match(fdir.labels['live-status'].title, /acknowledgement failures: 2/);

  // flightLaw === 'direct' renders RADAR CPU FALLBACK with GPU/CPU degradation reason.
  fdir.state.radar = 'degraded';
  fdir.state.flightLaw = 'direct';
  fdir.state.degradationReasons = ['Vulkan pipeline failed; falling back to CPU processor.'];
  fdir.state.processor = {state: 'live', receiver: 'Usrp'};
  fdir.state.rfInputQuality = null;
  fdir.state.evidenceHealth = null;
  await fdir.context.refreshLiveStatus();
  assert.match(fdir.labels['live-status'].innerHTML, /RADAR CPU FALLBACK/);
  assert.match(fdir.labels['live-status'].title, /falling back to CPU processor/);

  // evidenceHealth degradation renders RADAR DEGRADED and surfaces channel errors.
  fdir.state.flightLaw = 'normal';
  fdir.state.degradationReasons = [];
  fdir.state.evidenceHealth = {status: 'degraded', channels: [{errors: ['Covariance matrix non-finite']}]};
  await fdir.context.refreshLiveStatus();
  assert.match(fdir.labels['live-status'].innerHTML, /RADAR DEGRADED/);
  assert.match(fdir.labels['live-status'].title, /Evidence statistics: Covariance matrix non-finite/);

  // USRP inputQuality renders receiver health warning and triggers RADAR RF DEGRADED when >= 65536 samples analyzed.
  fdir.state.evidenceHealth = null;
  fdir.state.processorFresh = true;
  const usrpHealthTarget = {dataset: {}, hidden: true, _children: [],
    replaceChildren(...children) { this._children = children; },
    appendChild(child) { this._children.push(child); },
    get textContent() { return this._children.map(c => c.textContent || '').join(' '); }};
  fdir.labels['receiver-health-status'] = usrpHealthTarget;
  fdir.state.processor = {state: 'live', receiver: 'Usrp', receiverHealth: {
    inputQuality: {safe: false, channels: [
      {channel: 0, sampledComponents: 131072, gainDb: 70, railFraction: 0.002, p999Fraction: 0.92},
      {channel: 1, sampledComponents: 131072, gainDb: 50, railFraction: 0.0, p999Fraction: 0.3}
    ]}
  }};
  await fdir.context.refreshLiveStatus();
  assert.match(fdir.labels['live-status'].innerHTML, /RADAR RF DEGRADED/);
  assert.match(fdir.labels['live-status'].title, /RF input overloaded or clipping/);
  assert.equal(usrpHealthTarget.hidden, false);
  assert.match(usrpHealthTarget.textContent, /Usrp RF input degraded · input 0: gain 70 dB, p99\.9 92\.0%, clipped 0\.2000%/);

  // invalidateRadarRuntimeConfig forces immediate refresh within the 2-second runtime config cache window.
  let runtimeDecay = 1;
  let runtimeReads = 0;
  const rtPage = page('http://radar.local:9876');
  const prevFetch = rtPage.context.fetch;
  rtPage.context.fetch = async (url, options = {}) => {
    const target = new URL(url, 'http://radar.local:9876');
    if (target.pathname === '/api/runtime/config') {
      runtimeReads++;
      return {ok: true, status: 200, text: async () => JSON.stringify({display: {max_hold_decay_db_per_second: runtimeDecay}})};
    }
    return prevFetch(url, options);
  };
  assert.equal((await rtPage.context.getRadarRuntimeConfig()).display.max_hold_decay_db_per_second, 1);
  runtimeDecay = 0;
  assert.equal((await rtPage.context.getRadarRuntimeConfig()).display.max_hold_decay_db_per_second, 1,
    'Cached runtime config returns prior value within 2s window');
  assert.equal(runtimeReads, 1);
  rtPage.context.invalidateRadarRuntimeConfig();
  assert.equal((await rtPage.context.getRadarRuntimeConfig()).display.max_hold_decay_db_per_second, 0,
    'Invalidating runtime cache fetches updated display setting immediately');
  assert.equal(runtimeReads, 2);

  // FM/HD live reference badge renders GPU-resident unverified stage, CPU subband counts, and updates on refreshLiveStatus.
  const fmDom = new JSDOM('<!doctype html><body data-radar-view="live"><div id="live-status"></div><div class="radar-toolbar"></div></body>', {url: 'http://radar.local/'});
  Object.defineProperty(fmDom.window.document, 'hidden', {value: false, configurable: true});
  const fmLoc = new URL('http://radar.local/');
  const fmSession = new Map([['vectorwarp-node', 'local']]);
  const fmLocal = new Map();
  let liveFmStatus = {configured: true, applied: null, status: 'gpu_resident_unverified', metrics_available: false,
    requested_mode: 'fm_hd', mode: 'fm_hd_gpu_resident', hd_rate_eligible: true, remodulate_eca: false, backend: 'gpu-resident'};
  const fmWindow = {
    location: {get href() { return fmLoc.href; }, get pathname() { return fmLoc.pathname; }, get search() { return fmLoc.search; },
      get origin() { return fmLoc.origin; }, get protocol() { return fmLoc.protocol; }, get hostname() { return fmLoc.hostname; }, get port() { return fmLoc.port; }},
    innerWidth: 1280, setTimeout, clearTimeout,
    history: {pushState() {}, replaceState() {}},
    localStorage: {getItem: k => fmLocal.get(k) ?? null, setItem: (k, v) => fmLocal.set(k, String(v))},
    sessionStorage: {getItem: k => fmSession.get(k) ?? null, setItem: (k, v) => fmSession.set(k, String(v))},
    addEventListener: (type, fn) => fmDom.window.addEventListener(type, fn),
    dispatchEvent: event => fmDom.window.dispatchEvent(event)
  };
  const fmCtx = vm.createContext({
    console, URL, URLSearchParams, AbortController, setTimeout, clearTimeout,
    CustomEvent: fmDom.window.CustomEvent, Event: fmDom.window.Event,
    document: fmDom.window.document, window: fmWindow,
    fetch: async target => {
      const parsed = new URL(target, 'http://radar.local');
      const ok = payload => ({ok: true, status: 200, json: async () => payload, text: async () => JSON.stringify(payload)});
      if (parsed.pathname === '/api/illuminators/live') return ok({enabled: true, primary: 'KDKA-93.7', illuminators: [
        {id: 'KDKA-93.7', standard: 'FM', frequency_hz: 93700000, output_sample_rate_hz: 500000, fm_hd_reference: liveFmStatus}
      ]});
      if (parsed.pathname === '/api/federation/nodes') return ok({nodes: [{id: 'local', label: 'Local', local: true}]});
      if (parsed.pathname === '/api/system/status') return ok({serverId: 'test', radar: 'receiving', laneHealth: [
        {id: 'KDKA-93.7', fm_hd_reference: liveFmStatus}
      ]});
      return ok({});
    }
  });
  vm.runInContext(fs.readFileSync(require.resolve('../../html/js/common.js'), 'utf8'), fmCtx);
  await fmCtx.initializeIlluminatorDisplay();
  const badge = fmDom.window.document.querySelector('.atsc-reference-status');
  assert.ok(badge && !badge.hidden, 'FM/HD status badge renders');
  assert.equal(badge.textContent, 'FM + NRSC-5 HD Radio stage (GPU-resident) · raw clutter cancellation');

  liveFmStatus = {configured: true, applied: true, status: 'applied', metrics_available: true,
    requested_mode: 'fm_hd', mode: 'fm_hd', hd_rate_eligible: true, hd_active_subbands: 6, remodulate_eca: false, backend: 'gpu-resident'};
  await fmCtx.refreshLiveStatus();
  assert.equal(badge.textContent, 'FM + NRSC-5 HD Radio active (6/6 HD subbands) · raw clutter cancellation');

  liveFmStatus = {configured: true, applied: true, status: 'applied', metrics_available: true,
    requested_mode: 'fm_hd', mode: 'fm_analog', hd_rate_eligible: true, hd_active_subbands: 0, remodulate_eca: false, backend: 'gpu-resident'};
  await fmCtx.refreshLiveStatus();
  assert.equal(badge.textContent, 'Analog FM active (0/6 HD subbands detected) · raw clutter cancellation');

  liveFmStatus = {configured: true, applied: false, status: 'passthrough', metrics_available: true,
    requested_mode: 'fm_hd', mode: 'raw_passthrough', hd_rate_eligible: true, hd_active_subbands: 0, remodulate_eca: false, backend: 'cpu'};
  await fmCtx.refreshLiveStatus();
  assert.equal(badge.textContent, 'FM/HD reference passthrough · raw reference');
  fmDom.window.close();

  // ATSC live reference badge recognizes live pilot_aided, atsc_remodulation (with clutter guard), and ATSC 3.0 raw reason.
  const atscDom = new JSDOM('<!doctype html><body data-radar-view="live"><div id="live-status"></div><div class="radar-toolbar"></div></body>', {url: 'http://radar.local/'});
  Object.defineProperty(atscDom.window.document, 'hidden', {value: false, configurable: true});
  const atscLoc = new URL('http://radar.local/');
  const atscSession = new Map([['vectorwarp-node', 'local']]);
  const atscLocal = new Map();
  let liveAtscRef = {requested_mode: 'automatic', effective_mode: 'pilot_aided', reason: 'qualified_pilot_projection'};
  const atscWindow = {
    location: {get href() { return atscLoc.href; }, get pathname() { return atscLoc.pathname; }, get search() { return atscLoc.search; },
      get origin() { return atscLoc.origin; }, get protocol() { return atscLoc.protocol; }, get hostname() { return atscLoc.hostname; }, get port() { return atscLoc.port; }},
    innerWidth: 1280, setTimeout, clearTimeout,
    history: {pushState() {}, replaceState() {}},
    localStorage: {getItem: k => atscLocal.get(k) ?? null, setItem: (k, v) => atscLocal.set(k, String(v))},
    sessionStorage: {getItem: k => atscSession.get(k) ?? null, setItem: (k, v) => atscSession.set(k, String(v))},
    addEventListener: (type, fn) => atscDom.window.addEventListener(type, fn),
    dispatchEvent: event => atscDom.window.dispatchEvent(event)
  };
  const atscCtx = vm.createContext({
    console, URL, URLSearchParams, AbortController, setTimeout, clearTimeout,
    CustomEvent: atscDom.window.CustomEvent, Event: atscDom.window.Event,
    document: atscDom.window.document, window: atscWindow,
    fetch: async target => {
      const parsed = new URL(target, 'http://radar.local');
      const ok = payload => ({ok: true, status: 200, json: async () => payload, text: async () => JSON.stringify(payload)});
      if (parsed.pathname === '/api/illuminators/live') return ok({enabled: true, primary: 'ATSC-527', illuminators: [
        {id: 'ATSC-527', standard: 'ATSC-1.0', atsc_reference_mode: 'automatic', frequency_hz: 527000000, output_sample_rate_hz: 6144000, atsc_reference: liveAtscRef}
      ]});
      if (parsed.pathname === '/api/federation/nodes') return ok({nodes: [{id: 'local', label: 'Local', local: true}]});
      if (parsed.pathname === '/api/system/status') return ok({serverId: 'test', radar: 'receiving', laneHealth: [
        {id: 'ATSC-527', atsc_reference: liveAtscRef}
      ]});
      return ok({});
    }
  });
  vm.runInContext(fs.readFileSync(require.resolve('../../html/js/common.js'), 'utf8'), atscCtx);
  await atscCtx.initializeIlluminatorDisplay();
  const atscBadge = atscDom.window.document.querySelector('.atsc-reference-status');
  assert.equal(atscBadge.textContent, 'ATSC pilot projected · raw clutter cancellation');

  liveAtscRef = {requested_mode: 'atsc_remodulation', effective_mode: 'atsc_remodulation', reason: 'qualified_atsc_full_remodulation', clutter_guard_used_raw: true};
  await atscCtx.refreshLiveStatus();
  assert.equal(atscBadge.textContent, 'ATSC 8-VSB remodulation active · raw clutter guard');

  liveAtscRef = {requested_mode: 'atsc_remodulation', effective_mode: 'atsc_remodulation', reason: 'qualified_atsc_full_remodulation', clutter_guard_used_raw: false};
  await atscCtx.refreshLiveStatus();
  assert.equal(atscBadge.textContent, 'ATSC 8-VSB remodulation active · remodulated reference');

  liveAtscRef = {requested_mode: 'automatic', effective_mode: 'raw', reason: 'atsc3_reconstruction_not_qualified'};
  await atscCtx.refreshLiveStatus();
  assert.equal(atscBadge.textContent, 'Automatic reference: raw reference (ATSC 3.0)');
  atscDom.window.close();

  console.log('API discovery, proxy/hostname/IPv6 routing, body timeout, unified scope selector, FDIR status and service freshness tests passed.');
})().catch(error => { console.error(error); process.exitCode = 1; });
