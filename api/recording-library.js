'use strict';

const fs = require('fs');
const fsp = fs.promises;
const path = require('path');
const {RecordingTimeline, summarizeTimeline, unavailableRadarSummary,
  RADAR_SUMMARY_SCHEMA} = require('./recording-timeline.js');

const RECORDING_EXTENSIONS = new Set(['.blah2iq', '.mchq']);
const SIDECAR_SUFFIXES = ['.acquisition.json', '.admission.json', '.timeline.json', '.timeline.jsonl.gz',
  '.radar-summary.json', '.provenance.json', '.replay.json', '.json'];
const RADAR_SORTS = new Set(['strongest_tracks', 'measured_points', 'matched_detections',
  'continuity', 'clutter_separation']);
const MAX_DERIVED_TIMELINE_JSON_BYTES = 32 * 1024 * 1024;
const MAX_DERIVED_TIMELINE_GZ_BYTES = 16 * 1024 * 1024;
const DEFAULT_LIMIT = 100;
const MAX_LIMIT = 500;
const METADATA_BATCH = 32;
const MINIMUM_DELETE_AGE_MS = 10 * 60 * 1000;

const finite = value => typeof value === 'number' && Number.isFinite(value);
const readJson = async filename => {
  try {
    const stat = await fsp.stat(filename);
    if (!stat.isFile() || stat.size > 4 * 1024 * 1024) return null;
    return JSON.parse(await fsp.readFile(filename, 'utf8'));
  } catch (_) { return null; }
};
const readBinaryHeader = async filename => {
  let handle;
  try {
    handle = await fsp.open(filename, 'r');
    const head = Buffer.alloc(128);
    const {bytesRead} = await handle.read(head, 0, head.length, 0);
    if (bytesRead >= 64 && head.subarray(0, 8).equals(Buffer.from('BLAH2IQ\0'))) {
      const version = head.readUInt32LE(8), headerSize = head.readUInt32LE(12), sampleFormat = head.readUInt32LE(28);
      if (sampleFormat === 1 && ((version === 1 && headerSize === 64) || (version === 2 && headerSize === 128))) {
        const channels = head.readUInt32LE(16);
        const sampleRate = head.readUInt32LE(20);
        const frequency = head.readUInt32LE(24);
        const samples = Number(head.readBigUInt64LE(40));
        const complete = head.readBigUInt64LE(48) === 1n;
        if (channels >= 2 && channels <= 8 && sampleRate > 0)
          return {format: 'blah2', channels, sampleRate, frequency: frequency || null,
            samplesPerChannel: Number.isSafeInteger(samples) ? samples : null, complete};
      }
    }
    if (bytesRead >= 40) {
      const magic = head.readUInt32BE(0);
      if (magic === 0x4d434851 || magic === 0x4d434854) {
        const channels = head.readUInt32BE(4);
        const samplesPerChannel = head.readUInt32BE(8);
        if (channels >= 2 && channels <= 8 && samplesPerChannel > 0 && bytesRead >= 32 + channels * 8) {
          const frequency = Math.round(head.readFloatLE(32));
          return {format: 'mchq', receiver: 'Kraken', channels, sampleRate: 2400000,
            frequency: Number.isFinite(frequency) && frequency > 0 ? frequency : null, complete: true};
        }
      }
    }
  } catch (_) { /* Unrecognized or unreadable binary falls back to sidecars. */ }
  finally { if (handle) await handle.close().catch(() => {}); }
  return null;
};
const encodeId = relative => Buffer.from(relative, 'utf8').toString('base64url');
const decodeId = id => {
  if (typeof id !== 'string' || !/^[A-Za-z0-9_-]+$/.test(id)) return null;
  try {
    const value = Buffer.from(id, 'base64url').toString('utf8');
    return value && value === path.basename(value) && encodeId(value) === id ? value : null;
  } catch (_) { return null; }
};
const recordingDirectory = config => path.resolve(config?.save?.path || '/var/lib/vectorwarp/recordings');
const options = config => {
  const value = config?.save?.retention || {};
  return {automaticCleanup: value.automatic_cleanup === true,
    lowSpacePolicy: value.low_space_policy === 'delete_oldest' ? 'delete_oldest' : 'stop_recording',
    maximumAgeDays: finite(value.maximum_age_days) ? value.maximum_age_days : 0,
    maximumTotalGb: finite(value.maximum_total_gb) ? value.maximum_total_gb : 0,
    minimumFreeGb: finite(value.minimum_free_gb) ? value.minimum_free_gb : 5,
    maximumManualSeconds: finite(value.maximum_manual_seconds) ?
      value.maximum_manual_seconds : 300};
};
const bytesFromGb = value => Math.round(value * 1024 * 1024 * 1024);
const storage = directory => {
  try {
    const stat = fs.statfsSync(directory);
    return {capacity_bytes: stat.blocks * stat.bsize,
      free_bytes: stat.bavail * stat.bsize};
  } catch (_) { return {capacity_bytes: null, free_bytes: null}; }
};
const sidecarsFor = filename => SIDECAR_SUFFIXES.map(suffix => `${filename}${suffix}`);
const automaticRecordingName = filename => {
  const extension = path.extname(filename).toLowerCase();
  return extension === '.mchq' ||
    (extension === '.blah2iq' && /^aircraft-\d+(?:-\d+)?\.blah2iq$/i.test(filename));
};
const metadataKey = item => `${item.filename}\0${item.modified_at}`;
const cloneSummary = summary => summary ? JSON.parse(JSON.stringify(summary)) : null;
const cloneItems = items => items.map(item => ({...item,
  aircraft: item.aircraft.map(value => ({...value})),
  radar_summary: cloneSummary(item.radar_summary)}));
const hasSavedRadarEvidence = summary => Boolean(summary &&
  (summary.status === 'available' || summary.status === 'partial'));
const compareDescFinite = (left, right) => {
  const lf = finite(left), rf = finite(right);
  if (lf && rf) return left === right ? 0 : right - left;
  if (lf !== rf) return lf ? -1 : 1;
  return 0;
};
function compareRadarSort(sort, left, right, leftSummary, rightSummary) {
  const la = hasSavedRadarEvidence(leftSummary) ? 1 : 0;
  const ra = hasSavedRadarEvidence(rightSummary) ? 1 : 0;
  if (la !== ra) return ra - la;
  if (la === 0) {
    return (right.created_at - left.created_at) || left.filename.localeCompare(right.filename);
  }
  const L = leftSummary, R = rightSummary;
  let delta = 0;
  if (sort === 'strongest_tracks') {
    delta = compareDescFinite(L.measured_moving_tracks, R.measured_moving_tracks) ||
      compareDescFinite(L.measured_tracks_total, R.measured_tracks_total) ||
      compareDescFinite(L.measured_tracking_points, R.measured_tracking_points) ||
      compareDescFinite(L.continuity?.score, R.continuity?.score) ||
      compareDescFinite(L.matched_detections, R.matched_detections);
  } else if (sort === 'measured_points') {
    delta = compareDescFinite(L.measured_tracking_points, R.measured_tracking_points) ||
      compareDescFinite(L.measured_moving_tracks, R.measured_moving_tracks) ||
      compareDescFinite(L.continuity?.score, R.continuity?.score);
  } else if (sort === 'matched_detections') {
    delta = compareDescFinite(L.matched_detections, R.matched_detections) ||
      compareDescFinite(L.max_detection_snr_db, R.max_detection_snr_db) ||
      compareDescFinite(L.median_detection_snr_db, R.median_detection_snr_db);
  } else if (sort === 'continuity') {
    delta = compareDescFinite(L.continuity?.score, R.continuity?.score) ||
      compareDescFinite(L.continuity?.longest_measured_run_frames, R.continuity?.longest_measured_run_frames) ||
      compareDescFinite(L.continuity?.measured_frame_ratio, R.continuity?.measured_frame_ratio) ||
      compareDescFinite(L.measured_tracking_points, R.measured_tracking_points);
  } else if (sort === 'clutter_separation') {
    const lClutter = L.clutter_separation?.available === true ? 1 : 0;
    const rClutter = R.clutter_separation?.available === true ? 1 : 0;
    delta = (rClutter - lClutter) ||
      compareDescFinite(L.clutter_separation?.score_db, R.clutter_separation?.score_db) ||
      compareDescFinite(L.clutter_separation?.median_moving_snr_db, R.clutter_separation?.median_moving_snr_db) ||
      compareDescFinite(L.clutter_separation?.median_peak_to_noise_db, R.clutter_separation?.median_peak_to_noise_db) ||
      compareDescFinite(L.measured_moving_tracks, R.measured_moving_tracks);
  }
  return delta || (right.created_at - left.created_at) || left.filename.localeCompare(right.filename);
}
const METADATA_SIDECARS = ['.admission.json', '.radar-summary.json', '.timeline.json', '.timeline.jsonl.gz'];
async function sidecarSignature(filename) {
  const parts = await Promise.all(METADATA_SIDECARS.map(async suffix => {
    try {
      const stat = await fsp.stat(`${filename}${suffix}`);
      return stat.isFile() ? `${stat.mtimeMs}:${stat.size}` : '';
    } catch (_) { return ''; }
  }));
  return parts.join('|');
}
async function deriveRadarSummary(timelineReader, filename, receiver) {
  for (const [suffix, maxBytes] of [['.timeline.json', MAX_DERIVED_TIMELINE_JSON_BYTES],
      ['.timeline.jsonl.gz', MAX_DERIVED_TIMELINE_GZ_BYTES]]) {
    const candidate = `${filename}${suffix}`;
    let stat;
    try { stat = await fsp.stat(candidate); } catch (_) { continue; }
    if (!stat.isFile()) continue;
    if (stat.size > maxBytes) {
      return unavailableRadarSummary('no_saved_radar_products', {receiver: receiver || null});
    }
    const timeline = timelineReader.loadFile(candidate, maxBytes);
    return timeline
      ? summarizeTimeline(timeline, {receiver: receiver || null})
      : unavailableRadarSummary('no_saved_radar_products', {receiver: receiver || null});
  }
  return unavailableRadarSummary('no_saved_radar_products', {receiver: receiver || null});
}
const timestamp = (value, fallback) => {
  const parsed = typeof value === 'string' ? Date.parse(value) : Number(value);
  return Number.isFinite(parsed) ? parsed : fallback;
};

function aircraft(admission, passes = new Map()) {
  const captures = Object.values(admission?.captures || {});
  const result = new Map();
  const add = capture => {
    const truth = Array.isArray(capture.truth_samples) ? capture.truth_samples.find(Boolean) : null;
    const passId = capture.pass_id || null;
    const known = passId ? passes.get(passId) : null;
    const icao = String(capture.icao || capture.hex || known?.hex || truth?.icao ||
      truth?.hex || '').trim().toUpperCase();
    const flight = String(capture.flight || known?.flight || truth?.flight ||
      truth?.callsign || '').trim().toUpperCase();
    const key = icao || flight || passId;
    if (!key) return;
    const prior = result.get(key) || {};
    result.set(key, {icao: icao || prior.icao || null, flight: flight || prior.flight || null,
      pass_id: passId || prior.pass_id || null,
      slant_range_km: finite(truth?.slant_range_km) ? truth.slant_range_km : null,
      elevation_deg: finite(truth?.elevation_deg) ? truth.elevation_deg : null,
      bearing_deg_true: finite(truth?.bearing_deg_true) ? truth.bearing_deg_true : null});
  };
  for (const event of admission?.events || []) add(event);
  for (const capture of captures) add(capture);
  return [...result.values()];
}

function titleFor(item) {
  const names = item.aircraft.map(value => value.flight || value.icao).filter(Boolean);
  const subject = names.length ? names.join(', ') : item.kind === 'automatic' ? 'Aircraft clip' : 'Manual recording';
  return `${subject} · ${new Date(item.created_at).toLocaleString('en-US', {timeZone: 'UTC',
    year: 'numeric', month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit', timeZoneName: 'short'})}`;
}

class RecordingLibrary {
  constructor(getConfig, {now = Date.now, environment = process.env} = {}) {
    this.getConfig = getConfig; this.now = now; this.cache = null;
    this.environment = environment;
    this.scanPromise = null; this.scanError = null; this.metadataCache = new Map();
    this.metadataSignatures = new Map();
    this.metadataIndexPromise = null; this.metadataIndexKey = null;
    this.timelineReader = new RecordingTimeline();
  }
  directory() { return recordingDirectory(this.getConfig()); }
  root() {
    if (this.environment.VECTORWARP_RECORDING_ROOT)
      return path.resolve(this.environment.VECTORWARP_RECORDING_ROOT);
    if (this.environment.VECTORWARP_LINUX_SERVICE === '1')
      return '/var/lib/vectorwarp/recordings';
    if (this.environment.VECTORWARP_MACOS_STATE)
      return path.resolve(this.environment.VECTORWARP_MACOS_STATE, 'recordings');
    return this.directory();
  }
  retention() { return options(this.getConfig()); }
  async scan({activeFile = '', passes = []} = {}) {
    const directory = this.directory();
    let directoryMtime = 0;
    try { directoryMtime = (await fsp.stat(directory)).mtimeMs; } catch (_) {}
    const cacheKey = `${directory}:${directoryMtime}`;
    if (this.cache?.key === cacheKey) return this.cache.items;
    let names = [];
    try { names = await fsp.readdir(directory); } catch (_) { return []; }
    const recordingNames = names.filter(name => RECORDING_EXTENSIONS.has(path.extname(name).toLowerCase()));
    const items = [];
    // Yield between bounded batches: a large archive must never block live API polling.
    for (let start = 0; start < recordingNames.length; start += 64) {
      const batch = await Promise.all(recordingNames.slice(start, start + 64).map(async name => {
        const filename = path.join(directory, name);
        let stat;
        try { stat = await fsp.stat(filename); } catch (_) { return null; }
        if (!stat.isFile()) return null;
        const item = {id: encodeId(name), filename: name, path: filename,
          // Linux birthtime is filesystem-dependent and can be the indexer's
          // copy time rather than the recording time. File mtime is portable,
          // stable for completed clips, and is later replaced by provenance.
          size_bytes: stat.size, created_at: stat.mtimeMs,
          modified_at: stat.mtimeMs, format: path.extname(name).slice(1),
          receiver: null, channels: null, sample_rate_hz: null, frequency_hz: null,
          duration_seconds: null, complete: true,
          active: false,
          admission: null, kind: automaticRecordingName(name) ? 'automatic' : 'manual',
          aircraft: []};
        item.title = titleFor(item);
        return item;
      }));
      items.push(...batch.filter(Boolean));
      await new Promise(resolve => setImmediate(resolve));
    }
    items.sort((left, right) => right.created_at - left.created_at);
    this.cache = {key: cacheKey, at: this.now(), items};
    this.pruneMetadata(recordingNames);
    return items;
  }
  invalidate(filename = '') {
    this.cache = null;
    this.metadataIndexKey = null;
    if (!filename) {
      this.metadataCache.clear();
      this.metadataSignatures.clear();
      return;
    }
    const prefix = `${path.basename(filename)}\0`;
    for (const key of this.metadataCache.keys()) {
      if (key.startsWith(prefix)) {
        this.metadataCache.delete(key);
        this.metadataSignatures.delete(key);
      }
    }
  }
  pruneMetadata(recordingNames) {
    const names = new Set(recordingNames);
    for (const key of this.metadataCache.keys()) {
      if (!names.has(key.split('\0', 1)[0])) {
        this.metadataCache.delete(key);
        this.metadataSignatures.delete(key);
      }
    }
  }
  async metadata(item) {
    const key = metadataKey(item);
    const sig = await sidecarSignature(item.path);
    if (this.metadataCache.has(key) && this.metadataSignatures.get(key) === sig)
      return this.metadataCache.get(key);
    const [metadataValue, provenanceValue, acquisitionValue, admissionValue, radarSummaryValue] = await Promise.all([
      readJson(`${item.path}.json`), readJson(`${item.path}.provenance.json`),
      readJson(`${item.path}.acquisition.json`), readJson(`${item.path}.admission.json`),
      readJson(`${item.path}.radar-summary.json`)]);
    const provenance = provenanceValue || {};
    const acq = acquisitionValue?.acquisition || acquisitionValue || {};
    let header = null;
    const hasSidecarCore = (metadataValue?.channels ?? provenance.channels ?? acq.channels) != null &&
      (metadataValue?.sampleRate ?? provenance.sampleRateHz ?? acq.sampleRateHz) != null;
    if (!hasSidecarCore) header = await readBinaryHeader(item.path);
    const metadata = metadataValue || {
      receiver: provenance.receiver ?? acq.receiver ?? header?.receiver,
      format: provenance.format ?? header?.format,
      channels: provenance.channels ?? acq.channels ?? header?.channels,
      sampleRate: provenance.sampleRateHz ?? acq.sampleRateHz ?? header?.sampleRate,
      frequency: provenance.frequencyHz ?? acq.frequencyHz ?? header?.frequency,
      samplesPerChannel: Number.isFinite(Number(provenance.recording?.samples)) ?
        Number(provenance.recording?.samples) : (header?.samplesPerChannel ?? null),
      complete: provenance.recording?.complete ?? header?.complete
    };
    const admission = admissionValue || {};
    const samples = metadata.samplesPerChannel ?? metadata.samples ?? null;
    const rate = metadata.sampleRate ?? null;
    const receiverName = metadata.receiver || null;
    const radar_summary = radarSummaryValue?.schema === RADAR_SUMMARY_SCHEMA
      ? radarSummaryValue
      : await deriveRadarSummary(this.timelineReader, item.path, receiverName);
    const enriched = {...item,
      created_at: timestamp(metadata.createdAt, item.created_at),
      format: metadata.format || item.format, receiver: receiverName,
      channels: metadata.channels ?? null, sample_rate_hz: rate,
      frequency_hz: metadata.frequency ?? null,
      duration_seconds: finite(samples) && finite(rate) && rate > 0 ? samples / rate : null,
      complete: metadata.complete !== false, admission: admission.state || null,
      kind: Array.isArray(metadata.eventIds) && metadata.eventIds.length ? 'automatic' : item.kind,
      aircraft: aircraft(admission),
      radar_summary};
    enriched.title = titleFor(enriched);
    this.metadataCache.set(key, enriched);
    this.metadataSignatures.set(key, sig);
    return enriched;
  }
  async enrich(item, passMap, activeFile = '') {
    const base = await this.metadata(item);
    const enriched = {...base, active: path.resolve(activeFile || '') === base.path,
      aircraft: base.aircraft.map(value => {
      const known = value.pass_id ? passMap.get(value.pass_id) : null;
      return {...value, icao: value.icao || known?.hex || null,
        flight: value.flight || known?.flight || null};
    })};
    enriched.title = titleFor(enriched);
    return cloneItems([enriched])[0];
  }
  startMetadataIndex(items) {
    const key = this.cache?.key || '';
    if (this.metadataIndexKey === key && !this.metadataIndexPromise) return null;
    if (this.metadataIndexPromise) return this.metadataIndexPromise;
    this.metadataIndexPromise = (async () => {
      for (let start = 0; start < items.length; start += METADATA_BATCH) {
        await Promise.all(items.slice(start, start + METADATA_BATCH).map(item => this.metadata(item)));
        await new Promise(resolve => setImmediate(resolve));
      }
      this.metadataIndexKey = key;
    })().catch(error => { this.scanError = error.message; }).finally(() => {
      this.metadataIndexPromise = null;
    });
    return this.metadataIndexPromise;
  }
  startScan(options) {
    if (!this.scanPromise) {
      this.scanError = null;
      this.scanPromise = this.scan(options).catch(error => {
        this.scanError = error.message;
        return [];
      }).finally(() => { this.scanPromise = null; });
    }
    return this.scanPromise;
  }
  async list({activeFile = '', passes = [], search = '', kind = '', receiver = '',
      frequency = '', since = '', sort = 'newest', offset = 0, limit = DEFAULT_LIMIT,
      waitForIndex = true} = {}) {
    const normalized = String(search || '').trim().toLowerCase();
    const boundedOffset = Number.isInteger(offset) && offset >= 0 ? offset : 0;
    const boundedLimit = Number.isInteger(limit) ? Math.max(1, Math.min(MAX_LIMIT, limit)) : DEFAULT_LIMIT;
    const stale = !this.cache || this.now() - this.cache.at >= 5000;
    if (stale) this.startScan({activeFile, passes});
    let items = waitForIndex ? await this.startScan({activeFile, passes}) :
      (this.cache?.items || []);
    const passMap = new Map([...passes].map(item => [item.pass_id, item]));
    // Opening the library must not turn into an archive-wide I/O job. Only an
    // explicit metadata-dependent query indexes every recording; a normal page
    // enriches just the visible rows below.
    const needsMetadataIndex = Boolean(normalized || kind || receiver || frequency || RADAR_SORTS.has(sort));
    // Metadata for a large archive can take minutes to read.  Start that work,
    // but never make an interactive search wait for the whole archive.  Each
    // refresh searches everything indexed so far and converges as the
    // background index advances.
    if (needsMetadataIndex) {
      const indexPromise = this.startMetadataIndex(items);
      if (waitForIndex && indexPromise) await indexPromise;
    }
    const facets = {receivers: [...new Set(items.map(item =>
      this.metadataCache.get(metadataKey(item))?.receiver).filter(Boolean))].sort(),
    frequencies: [...new Set(items.map(item =>
      this.metadataCache.get(metadataKey(item))?.frequency_hz)
      .filter(value => Number.isFinite(value)))].sort((a, b) => a - b)};
    if (normalized) items = items.filter(item => {
      const cached = this.metadataCache.get(metadataKey(item)) || item;
      return [cached.title, cached.filename, cached.receiver,
      ...cached.aircraft.flatMap(value => [value.flight, value.icao])]
      .some(value => String(value || '').toLowerCase().includes(normalized));
    });
    if (['manual', 'automatic'].includes(kind)) items = items.filter(item => {
      const cached = this.metadataCache.get(metadataKey(item)) || item;
      return cached.kind === kind;
    });
    if (receiver) items = items.filter(item => {
      const cached = this.metadataCache.get(metadataKey(item)) || item;
      return String(cached.receiver || '').toLowerCase() === String(receiver).toLowerCase();
    });
    if (frequency) items = items.filter(item => {
      const cached = this.metadataCache.get(metadataKey(item)) || item;
      return Number(cached.frequency_hz) === Number(frequency);
    });
    if (Number.isFinite(Number(since)) && Number(since) > 0)
      items = items.filter(item => item.created_at >= Number(since));
    if (sort !== 'newest') items = items.slice();
    if (sort === 'oldest') items.sort((left, right) => left.created_at - right.created_at);
    else if (sort === 'largest') items.sort((left, right) => right.size_bytes - left.size_bytes);
    else if (sort === 'smallest') items.sort((left, right) => left.size_bytes - right.size_bytes);
    else if (RADAR_SORTS.has(sort)) {
      items.sort((left, right) => {
        const leftMeta = this.metadataCache.get(metadataKey(left)) || left;
        const rightMeta = this.metadataCache.get(metadataKey(right)) || right;
        return compareRadarSort(sort, leftMeta, rightMeta,
          leftMeta.radar_summary, rightMeta.radar_summary);
      });
    }
    const total = items.length;
    const page = await Promise.all(items.slice(boundedOffset, boundedOffset + boundedLimit)
      .map(item => this.enrich(item, passMap, activeFile)));
    return {schema: 'vectorwarp-recording-library-v1', directory: this.directory(),
      storage: {...storage(this.directory()), recording_bytes:
        (this.cache?.items || items).reduce((sum, item) => sum + item.size_bytes, 0)},
      retention: this.retention(), total, offset: boundedOffset, limit: boundedLimit,
      facets,
      indexing: this.scanPromise !== null, metadata_indexing: this.metadataIndexPromise !== null,
      search_incomplete: needsMetadataIndex && this.metadataIndexPromise !== null,
      index_error: this.scanError,
      recordings: page};
  }
  resolve(id) {
    const name = decodeId(id);
    if (!name || !RECORDING_EXTENSIONS.has(path.extname(name).toLowerCase())) return null;
    const filename = path.resolve(this.directory(), name);
    if (path.dirname(filename) !== this.directory()) return null;
    try { return fs.statSync(filename).isFile() ? filename : null; } catch (_) { return null; }
  }
  async directories() {
    const root = this.root();
    const result = [];
    const visit = async (directory, depth) => {
      let entries;
      try {
        await fsp.access(directory, fs.constants.R_OK | fs.constants.W_OK);
        result.push({path: `${directory.replace(/\/$/, '')}/`, selected:
          path.resolve(directory) === this.directory()});
        if (depth >= 3) return;
        entries = await fsp.readdir(directory, {withFileTypes: true});
      } catch (_) { return; }
      for (const entry of entries) {
        if (!entry.isDirectory() || entry.isSymbolicLink() || entry.name.startsWith('.')) continue;
        await visit(path.join(directory, entry.name), depth + 1);
      }
    };
    await visit(root, 0);
    return {root: `${root.replace(/\/$/, '')}/`, directories: result};
  }
  async createDirectory(name) {
    const relative = String(name || '').trim();
    if (!relative || relative.length > 160 || relative.includes('..') ||
        path.isAbsolute(relative) || !/^[A-Za-z0-9][A-Za-z0-9._ /-]*$/.test(relative))
      throw Object.assign(new Error('Choose a simple folder name inside the VectorWarp recordings directory.'), {status: 400});
    const root = this.root();
    const directory = path.resolve(root, relative);
    if (!directory.startsWith(`${path.resolve(root)}${path.sep}`))
      throw Object.assign(new Error('Recording folders must remain inside the VectorWarp recordings directory.'), {status: 400});
    await fsp.mkdir(directory, {recursive: true, mode: 0o770});
    const [realRoot, realDirectory] = await Promise.all([fsp.realpath(root), fsp.realpath(directory)]);
    if (realDirectory !== realRoot && !realDirectory.startsWith(`${realRoot}${path.sep}`))
      throw Object.assign(new Error('The selected folder resolves outside VectorWarp storage.'), {status: 400});
    await fsp.access(directory, fs.constants.R_OK | fs.constants.W_OK);
    return {path: `${directory.replace(/\/$/, '')}/`};
  }
  async remove(id, {activeFile = ''} = {}) {
    const filename = this.resolve(id);
    if (!filename) return {removed: false, reason: 'not-found'};
    if (path.resolve(activeFile || '') === filename)
      return {removed: false, reason: 'active'};
    const stat = await fsp.stat(filename);
    for (const candidate of [filename, ...sidecarsFor(filename)])
      await fsp.rm(candidate, {force: true});
    this.invalidate(filename);
    return {removed: true, filename: path.basename(filename), size_bytes: stat.size};
  }
  canRecord({writeBytesPerSecond = 0, safetySeconds = 0} = {}) {
    const retention = this.retention();
    const current = storage(this.directory());
    const reserve = bytesFromGb(retention.minimumFreeGb);
    const projected = Math.max(0, Number(writeBytesPerSecond) || 0) *
      Math.max(0, Number(safetySeconds) || 0);
    const required = reserve + projected;
    // An unreadable/missing filesystem observation cannot establish the
    // configured reserve. Do not admit capture when statfs fails.
    return {allowed: current.free_bytes !== null && current.free_bytes > required,
      reason: current.free_bytes === null ? 'storage-unavailable' :
        current.free_bytes > required ? null : 'disk-reserve',
      free_bytes: current.free_bytes, required_free_bytes: required,
      configured_reserve_bytes: reserve, projected_write_bytes: projected,
      estimated_write_bytes_per_second: Math.max(0, Number(writeBytesPerSecond) || 0),
      estimated_seconds_until_reserve: current.free_bytes === null || !writeBytesPerSecond ? null :
        Math.max(0, (current.free_bytes - reserve) / writeBytesPerSecond)};
  }
  async cleanup({activeFile = '', force = false} = {}) {
    const retention = this.retention();
    const initial = this.canRecord();
    const lowSpaceDeletion = !initial.allowed && retention.lowSpacePolicy === 'delete_oldest';
    if (!retention.automaticCleanup && !force && !lowSpaceDeletion)
      return {enabled: false, deleted: [], ...initial};
    const now = this.now();
    const active = path.resolve(activeFile || '');
    const scanned = await this.scan({activeFile});
    const items = scanned.filter(item => !item.active && item.complete &&
      now - item.modified_at >= MINIMUM_DELETE_AGE_MS).sort((a, b) => a.created_at - b.created_at);
    let total = scanned.reduce((sum, item) => sum + item.size_bytes, 0);
    let current = storage(this.directory());
    const maxBytes = retention.maximumTotalGb > 0 ? bytesFromGb(retention.maximumTotalGb) : 0;
    const minFree = bytesFromGb(retention.minimumFreeGb);
    const maxAge = retention.maximumAgeDays > 0 ? retention.maximumAgeDays * 86400000 : 0;
    const deleted = [];
    for (const item of items) {
      const expired = maxAge > 0 && now - Math.min(item.created_at, item.modified_at) > maxAge;
      const oversized = maxBytes > 0 && total > maxBytes;
      const lowSpace = current.free_bytes !== null && current.free_bytes < minFree;
      if (!expired && !oversized && !lowSpace) continue;
      // The low-space opt-in removes automatic aircraft clips, never manual recordings.
      // Age/size retention remains separately controlled by automatic_cleanup.
      if (lowSpace && !expired && !oversized && item.kind !== 'automatic') continue;
      if (path.resolve(item.path) === active) continue;
      const files = [item.path, ...sidecarsFor(item.path)];
      for (const filename of files) await fsp.rm(filename, {force: true});
      this.cache = null;
      total = Math.max(0, total - item.size_bytes);
      deleted.push({id: item.id, filename: item.filename, size_bytes: item.size_bytes,
        reason: expired ? 'age' : oversized ? 'storage-limit' : 'free-space-floor'});
      current = storage(this.directory());
      if (lowSpace && current.free_bytes !== null && current.free_bytes >= minFree &&
          !expired && !oversized) break;
    }
    return {enabled: true, deleted, capacity_bytes: current.capacity_bytes,
      free_bytes: current.free_bytes, recording_bytes: total};
  }
  async prepareForRecording({activeFile = '', writeBytesPerSecond = 0,
    safetySeconds = 0} = {}) {
    const projection = {writeBytesPerSecond, safetySeconds};
    let status = this.canRecord(projection);
    if (!status.allowed && this.retention().lowSpacePolicy === 'delete_oldest') {
      const cleanup = await this.cleanup({activeFile});
      status = this.canRecord(projection);
      return {...status, deleted: cleanup.deleted || []};
    }
    return status;
  }
}

module.exports = {RecordingLibrary, recordingDirectory, options, encodeId, decodeId, readBinaryHeader};
