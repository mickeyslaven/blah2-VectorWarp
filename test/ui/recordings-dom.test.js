'use strict';
const assert = require('assert/strict');
const fs = require('fs');
const path = require('path');
const {JSDOM} = require('./jsdom');

const html = fs.readFileSync(path.join(__dirname, '../../html/display/recordings/index.html'), 'utf8')
  .replace(/<script[\s\S]*?<\/script>/g, '');
const dom = new JSDOM(html, {url: 'http://radar.local/display/recordings/', runScripts: 'outside-only'});
const {window} = dom;
Object.defineProperty(window, 'innerWidth', {value: 390, configurable: true});
window.liveApiUrl = value => value;
window.recordingDuration = milliseconds => `00:00:${String(Math.floor(milliseconds / 1000)).padStart(2, '0')}`;
let scrollOptions;
window.scrollTo = options => { scrollOptions = options; };
window.matchMedia = () => ({matches: true});
window.confirm = () => true;
window.alert = message => { throw new Error(message); };
class FakeUpload {
  constructor() { this.upload = {}; this.headers = {}; FakeUpload.last = this; }
  open(method, url) { this.method = method; this.url = url; }
  setRequestHeader(name, value) { this.headers[name] = value; }
  send(file) {
    this.file = file;
    this.upload.onprogress?.({lengthComputable: true, loaded: file.size, total: file.size});
    this.status = 200; this.responseText = JSON.stringify({filename: file.name, size_bytes: file.size});
    setImmediate(() => this.onload());
  }
  abort() { this.onabort?.(); }
}
window.XMLHttpRequest = FakeUpload;
const calls = [];
let deferredRequests = null;
let deleteFailure = false;
let downloadHref = null;
window.HTMLAnchorElement.prototype.click = function () { downloadHref = this.href; };
const item = index => ({id: `id-${index}`, filename: `recording-${index}.blah2iq`,
  replay_file: `/recordings/recording-${index}.blah2iq`, title: `TEST${index}`,
  created_at: Date.now() - index, duration_seconds: 4, size_bytes: 1024,
  frequency_hz: 509000000, receiver: 'Kraken', channels: 5, kind: 'manual',
  complete: true, aircraft: []});
window.fetchStatusResource = async (url, options = {}) => {
  calls.push({url: String(url), options});
  if (String(url).startsWith('/api/recordings?')) {
    if (deferredRequests) return new Promise(resolve => deferredRequests.push(resolve));
    const query = new URL(String(url), 'http://radar.local').searchParams;
    const offset = Number(query.get('offset'));
    return {ok: true, json: async () => ({total: 15, offset, limit: 10,
      indexing: false, metadata_indexing: false,
      storage: {recording_bytes: 15360, free_bytes: 999999},
      retention: {automaticCleanup: false, lowSpacePolicy: 'stop_recording', minimumFreeGb: 5},
      recordings: Array.from({length: Math.min(10, 15 - offset)}, (_, i) => item(offset + i))})};
  }
  if (String(url).startsWith('/api/recordings/import'))
    return {ok: true, json: async () => ({filename: 'import.blah2iq', size_bytes: 4})};
  if (String(url).endsWith('/share'))
    return {ok: true, json: async () => ({action: 'download', url: '/api/recordings/id-0/package'})};
  if (options.method === 'DELETE') {
    if (deleteFailure) throw new Error('Network disconnected');
    return {ok: true, json: async () => ({removed: true})};
  }
  throw new Error(`Unexpected request ${url}`);
};
window.eval(fs.readFileSync(path.join(__dirname, '../../html/js/recordings.js'), 'utf8'));

(async () => {
  window.renderRecordings();
  await new Promise(resolve => setImmediate(resolve));
  assert.match(calls[0].url, /limit=10/, 'Mobile requests a bounded compact page');
  assert.equal(window.document.querySelectorAll('.recording-card').length, 10);
  assert.equal(window.document.querySelector('.recording-card').open, false,
    'Mobile details start collapsed');
  const share = window.document.querySelector('.recording-share');
  assert.equal(share.textContent, 'Share recording');
  share.click(); await new Promise(resolve => setImmediate(resolve));
  assert.match(downloadHref, /\/api\/recordings\/id-0\/package$/,
    'remote viewers download the complete replay package');
  assert.match(window.document.getElementById('recording-operation-status').textContent,
    /replay settings, ADS-B timeline, and metadata/);
  const importInput = window.document.getElementById('recording-import');
  const importButton = window.document.getElementById('recording-import-button');
  let filePickerClicks = 0;
  importInput.addEventListener('click', () => { filePickerClicks++; });
  assert.equal(importButton.tagName, 'BUTTON', 'Import uses native keyboard activation');
  importButton.focus();
  assert.equal(window.document.activeElement, importButton);
  importButton.click();
  assert.equal(filePickerClicks, 1, 'Import activates the file picker');
  Object.defineProperty(importInput, 'files', {configurable: true,
    value: [new window.File(['test'], 'portable.blah2iq')]});
  importInput.dispatchEvent(new window.Event('change', {bubbles: true}));
  assert.equal(window.document.getElementById('recording-import-cancel').hidden, false);
  await new Promise(resolve => setImmediate(resolve));
  assert.match(window.document.getElementById('recording-import-status').textContent,
    /Imported portable\.blah2iq/);
  assert.equal(FakeUpload.last.headers['X-VectorWarp-Intent'], 'recording-import-v1');
  assert.match(importInput.accept, /\.vwr/,
    'the browser accepts complete portable replay packages');
  const replay = window.document.querySelector('.recording-replay');
  assert.equal(replay.tagName, 'A');
  assert.match(replay.href, /\/display\/configuration\?replayFile=%2Frecordings%2Frecording-0\.blah2iq&replayId=id-0$/,
    'Replay carries its package identity through the canonical Settings save/restart flow');
  window.document.getElementById('recording-next').click();
  assert.equal(scrollOptions.behavior, 'auto', 'Pagination respects reduced motion');
  await new Promise(resolve => setImmediate(resolve));
  assert.match(calls.at(-1).url, /offset=10/);
  assert.equal(window.document.querySelectorAll('.recording-card').length, 5);
  assert.equal(window.document.getElementById('recording-next').disabled, true);
  const remove = window.document.querySelector('.recording-delete');
  remove.click(); await new Promise(resolve => setImmediate(resolve));
  assert.ok(calls.some(call => call.options.method === 'DELETE'));
  const response = title => ({ok: true, json: async () => ({total: 1, offset: 0, limit: 10,
    indexing: false, metadata_indexing: false, storage: {}, retention: {},
    recordings: [{...item(0), title}]})});
  deferredRequests = [];
  const refresh = window.document.getElementById('recording-refresh');
  refresh.click(); refresh.click();
  assert.equal(deferredRequests.length, 2);
  assert.equal(window.document.getElementById('recording-list').getAttribute('aria-busy'), 'true');
  assert.match(window.document.getElementById('recording-page-status').textContent, /Loading recordings/);
  deferredRequests[0](response('STALE-A'));
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(window.document.getElementById('recording-list').getAttribute('aria-busy'), 'true',
    'A stale response cannot clear the newest request loading state');
  refresh.click();
  assert.equal(deferredRequests.length, 3);
  deferredRequests[2](response('NEWEST'));
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(window.document.getElementById('recording-list').getAttribute('aria-busy'), 'false');
  deferredRequests[1](response('STALE-B'));
  await new Promise(resolve => setImmediate(resolve));
  assert.match(window.document.querySelector('.recording-card').textContent, /NEWEST/,
    'A late aborted request must not overwrite the newest recording page');
  deferredRequests = null;
  deleteFailure = true;
  const failedDelete = window.document.querySelector('.recording-delete');
  failedDelete.click(); await new Promise(resolve => setImmediate(resolve));
  assert.equal(failedDelete.disabled, false, 'A failed delete restores the action');
  assert.equal(failedDelete.textContent, 'Delete');
  assert.match(window.document.getElementById('recording-operation-status').textContent,
    /Network disconnected.*try again/,
    'A failed delete reports a recoverable in-page error');
  deferredRequests = [];
  refresh.click();
  deferredRequests[0]({ok: true, json: async () => ({total: 0, offset: 0, limit: 10,
    indexing: true, metadata_indexing: true, storage: {}, retention: {}, recordings: []})});
  await new Promise(resolve => setImmediate(resolve));
  assert.match(window.document.getElementById('recording-list').textContent, /Loading recordings/);
  assert.doesNotMatch(window.document.getElementById('recording-list').textContent, /No matching recordings/,
    'An indexing library is loading, not empty');
  deferredRequests = [];
  refresh.click();
  deferredRequests[0]({ok: true, json: async () => ({total: 0, offset: 0, limit: 10,
    indexing: false, metadata_indexing: false, index_error: 'Directory temporarily unavailable',
    storage: {}, retention: {}, recordings: []})});
  await new Promise(resolve => setImmediate(resolve));
  assert.match(window.document.getElementById('recording-library-summary').textContent, /Refresh delayed/);
  assert.doesNotMatch(window.document.getElementById('recording-list').textContent, /No matching recordings/,
    'A failed library scan is an error, not an empty result');

  // Verify radar evidence sort options exist alongside existing sort options and send sort=... on change.
  const sortSelect = window.document.getElementById('recording-sort');
  const sortOptions = Object.fromEntries(Array.from(sortSelect.options).map(option => [option.value, option.textContent]));
  for (const [value, label] of [
    ['newest', 'Newest first'],
    ['oldest', 'Oldest first'],
    ['largest', 'Largest first'],
    ['smallest', 'Smallest first'],
    ['strongest_tracks', 'Strongest radar tracks'],
    ['measured_points', 'Most measured track points'],
    ['matched_detections', 'Most matched detections'],
    ['continuity', 'Best track continuity'],
    ['clutter_separation', 'Best clutter separation']
  ]) {
    assert.equal(sortOptions[value], label, `Sort option ${value} must exist with label "${label}"`);
  }

  deferredRequests = null;
  for (const sortValue of ['strongest_tracks', 'measured_points', 'matched_detections', 'continuity', 'clutter_separation']) {
    sortSelect.value = sortValue;
    sortSelect.dispatchEvent(new window.Event('change', {bubbles: true}));
    await new Promise(resolve => setImmediate(resolve));
    const lastUrl = new URL(calls.at(-1).url, 'http://radar.local');
    assert.equal(lastUrl.searchParams.get('sort'), sortValue, `Changing sort to ${sortValue} requests sort=${sortValue}`);
    assert.equal(lastUrl.searchParams.get('offset'), '0', 'Changing sort resets pagination offset to 0');
  }

  // Verify radar evidence rendering across available, partial, unavailable, and omitted radar_summary clips.
  deferredRequests = [];
  sortSelect.value = 'strongest_tracks';
  sortSelect.dispatchEvent(new window.Event('change', {bubbles: true}));
  deferredRequests[0]({ok: true, json: async () => ({
    total: 4, offset: 0, limit: 10,
    indexing: false, metadata_indexing: true, search_incomplete: true,
    storage: {recording_bytes: 4096, free_bytes: 999999},
    retention: {automaticCleanup: false, lowSpacePolicy: 'stop_recording', minimumFreeGb: 5},
    recordings: [
      {
        ...item(100),
        id: 'clip-available',
        title: 'DAL123',
        kind: 'automatic',
        aircraft: [{flight: 'DAL123', icao: 'A1B2C3', slant_range_km: 18.4, elevation_deg: 9.2}],
        radar_summary: {
          schema: 'vectorwarp-clip-radar-summary-v1',
          status: 'available',
          reason: null,
          adsb_truth_only: true,
          measured_moving_tracks: 3,
          measured_tracks_total: 4,
          measured_tracking_points: 42,
          predicted_tracking_points: 7,
          matched_detections: 58,
          max_detection_snr_db: 21.4,
          median_detection_snr_db: 13.8,
          continuity: {
            longest_measured_run_frames: 18,
            measured_frame_ratio: 0.78,
            coverage_ratio: 0.92,
            score: 0.85
          },
          clutter_separation: {
            available: true,
            median_peak_to_noise_db: 15.1,
            median_moving_doppler_hz: 64.5,
            median_moving_snr_db: 16.0,
            score_db: 14.2
          },
          coverage: {
            frames_total: 40,
            frames_with_detections: 36,
            frames_with_tracks: 32,
            frames_with_map_summary: 40,
            frames_complete: 40,
            frames_partial: 0,
            gap_count: 0
          }
        }
      },
      {
        ...item(101),
        id: 'clip-partial',
        title: 'UAL456',
        kind: 'automatic',
        aircraft: [{flight: 'UAL456', icao: 'D4E5F6'}],
        radar_summary: {
          schema: 'vectorwarp-clip-radar-summary-v1',
          status: 'partial',
          reason: 'missing_map_summary',
          adsb_truth_only: true,
          measured_moving_tracks: 1,
          measured_tracks_total: 1,
          measured_tracking_points: 12,
          predicted_tracking_points: 0,
          matched_detections: 15,
          max_detection_snr_db: null,
          median_detection_snr_db: null,
          continuity: {
            longest_measured_run_frames: 6,
            measured_frame_ratio: 0.5,
            coverage_ratio: 0.75,
            score: null
          },
          clutter_separation: {
            available: false,
            median_peak_to_noise_db: null,
            median_moving_doppler_hz: null,
            median_moving_snr_db: null,
            score_db: 0
          },
          coverage: {
            frames_total: 24,
            frames_with_detections: 15,
            frames_with_tracks: 12,
            frames_with_map_summary: 0,
            frames_complete: 18,
            frames_partial: 4,
            gap_count: 2
          }
        }
      },
      {
        ...item(102),
        id: 'clip-unavailable',
        title: 'LEGACY1',
        radar_summary: {
          schema: 'vectorwarp-clip-radar-summary-v1',
          status: 'unavailable',
          reason: 'no_saved_radar_stream',
          adsb_truth_only: true
        }
      },
      {
        ...item(103),
        id: 'clip-omitted',
        title: 'OLDER-VWR'
      }
    ]
  })});
  await new Promise(resolve => setImmediate(resolve));

  // Page status reflects background radar evidence indexing while sorting by evidence.
  assert.match(window.document.getElementById('recording-page-status').textContent,
    /Indexing saved radar evidence metadata for complete ranking/,
    'Evidence sort surfaces radar metadata indexing status');

  const availableCard = window.document.querySelector('[data-recording-id="clip-available"]');
  const availableEvidence = availableCard.querySelector('.recording-radar-evidence');
  const availableAircraft = availableCard.querySelector('.recording-aircraft-list');
  assert.ok(availableEvidence, 'Available clip renders .recording-radar-evidence strip');
  assert.ok(availableAircraft && !availableEvidence.contains(availableAircraft),
    'ADS-B evaluation truth stays separate from saved radar evidence');
  assert.match(availableCard.querySelector('summary').textContent, /3 moving tracks/,
    'Collapsed summary includes moving tracks indicator');
  assert.match(availableEvidence.textContent, /3 moving tracks/);
  assert.match(availableEvidence.textContent, /42 measured pts/);
  assert.match(availableEvidence.innerHTML, /7 predicted pts excluded/,
    'Measured points tooltip distinguishes measured vs predicted points');
  assert.match(availableEvidence.textContent, /58 detections \(21\.4 dB max\)/);
  assert.match(availableEvidence.textContent, /85% continuity/);
  assert.match(availableEvidence.textContent, /14\.2 dB clutter sep/);
  assert.doesNotMatch(availableEvidence.textContent, /Partial coverage|Clutter sep unavailable/);

  const partialCard = window.document.querySelector('[data-recording-id="clip-partial"]');
  const partialEvidence = partialCard.querySelector('.recording-radar-evidence');
  assert.match(partialCard.querySelector('summary').textContent, /1 moving track/);
  assert.match(partialEvidence.textContent, /1 moving track/);
  assert.match(partialEvidence.textContent, /12 measured pts/);
  assert.match(partialEvidence.textContent, /15 detections/);
  assert.match(partialEvidence.textContent, /6-frame run/);
  assert.match(partialEvidence.textContent, /Clutter sep unavailable/,
    'Unavailable clutter separation never fakes 0 dB');
  assert.doesNotMatch(partialEvidence.textContent, /0\.0 dB clutter sep/);
  assert.match(partialEvidence.textContent, /Partial coverage \(2 gaps\)/,
    'Partial coverage and gap count surface clearly');

  for (const id of ['clip-unavailable', 'clip-omitted']) {
    const legacyCard = window.document.querySelector(`[data-recording-id="${id}"]`);
    const legacyEvidence = legacyCard.querySelector('.recording-radar-evidence');
    assert.ok(legacyEvidence, `${id} renders .recording-radar-evidence strip`);
    assert.match(legacyCard.querySelector('summary').textContent, /Radar evidence unavailable/,
      `${id} summary reports radar evidence unavailable`);
    assert.match(legacyEvidence.textContent, /Saved radar evidence unavailable/,
      `${id} explicitly reports unavailable saved radar evidence`);
    assert.doesNotMatch(legacyCard.textContent, /0 moving tracks|0 tracks|0 measured pts/,
      `${id} must never display fake zero tracks for legacy/unavailable clips`);
  }

  console.log('Recording browser mobile pagination, compact layout, radar evidence and deletion passed.');
})().catch(error => { console.error(error); process.exitCode = 1; });
