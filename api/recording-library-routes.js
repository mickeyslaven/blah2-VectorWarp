'use strict';

const fs = require('fs');
const path = require('path');
const crypto = require('crypto');
const {pipeline} = require('stream/promises');
const {descriptor: recordingPackageDescriptor, streamPackage: streamRecordingPackage,
  extractPackage: extractRecordingPackage} = require('./recording-package.js');
const {summarizeTimeline, unavailableRadarSummary, isRadarProductFrame,
  RADAR_SUMMARY_SCHEMA} = require('./recording-timeline.js');
const {isLocalDeviceRequest, reveal: revealRecording} = require('./recording-share.js');

// Clean disabled-parent and replay-incompatible dependent settings on archived
// replay profiles so loading a live canonical preset in replay validates cleanly.
function cleanupReplayProfileDependents(profile, {cleanupDisabledFeatureDependents} = {}) {
  if (!profile || typeof profile !== 'object') return profile;
  if (profile.process && typeof profile.process === 'object') {
    if (typeof cleanupDisabledFeatureDependents === 'function') {
      const replayTarget = {
        ...profile,
        capture: {...(profile.capture || {}), replay: {...(profile.capture?.replay || {}), state: true}}
      };
      const cleaned = cleanupDisabledFeatureDependents(replayTarget, {replay: true});
      if (cleaned?.process && typeof cleaned.process === 'object') {
        profile.process = cleaned.process;
      }
    }
    const proc = profile.process;
    const detection = proc.detection && typeof proc.detection === 'object' ? proc.detection : null;
    const tracker = proc.tracker && typeof proc.tracker === 'object' ? proc.tracker : null;
    const tbd = detection?.track_before_detect && typeof detection.track_before_detect === 'object' ?
      detection.track_before_detect : null;
    const initiate = tracker?.initiate && typeof tracker.initiate === 'object' ? tracker.initiate : null;
    const clutter = proc.clutter && typeof proc.clutter === 'object' ? proc.clutter : null;
    const clutterEnabled = clutter?.enable !== false;
    const fusionMode = proc.surveillance_fusion?.mode ?? 'noncoherent';
    const coherentFusion = fusionMode === 'coherent_beam_bank' || fusionMode === 'noise_whitened_beam_bank' || fusionMode === 'lcmv_beam_bank';
    const detectionEnabled = detection?.enable === true;
    if (!detectionEnabled) {
      if (tracker && tracker.enable === true) tracker.enable = false;
      if (tbd && tbd.enable === true) tbd.enable = false;
      if (detection && (detection.integration_cpis ?? 1) > 1) detection.integration_cpis = 1;
    }
    const trackerEnabled = detectionEnabled && tracker?.enable === true;
    const tbdEnabled = detectionEnabled && tbd?.enable === true;
    const tbdMaxCpis = tbd?.max_cpis ?? 8;
    const integrationCpis = detection?.integration_cpis ?? 1;
    if (detection && (!detectionEnabled || integrationCpis !== 2) &&
        (detection.integration_motion_bins ?? 0) > 0) {
      detection.integration_motion_bins = 0;
    }
    if (tbd && !tbdEnabled) {
      if (tbd.fractional_delay !== undefined) tbd.fractional_delay = false;
      if (tbd.phase_coherent !== undefined) tbd.phase_coherent = false;
      if (tbd.dyadic_expiry_observation !== undefined) tbd.dyadic_expiry_observation = false;
    }
    if (tbd && tbd.phase_coherent === true && !tbd.phase_coherent_policy) {
      tbd.phase_coherent = false;
    }
    if (tbd && tbd.dyadic_expiry_observation === true &&
        (!tbdEnabled || tbd.phase_coherent !== true ||
         tbd.phase_coherent_policy !== 'coherent_causal_measured_prior_hybrid_research_v2' ||
         tbdMaxCpis !== 8 || !trackerEnabled)) {
      tbd.dyadic_expiry_observation = false;
    }
    if (initiate) {
      if (initiate.stationary_clutter && typeof initiate.stationary_clutter === 'object' && !trackerEnabled) {
        initiate.stationary_clutter.enable = false;
      }
      // liveCanonicalResident is always false in replay, so doppler_ridge_clutter
      // cannot remain enabled for coherent fusion replay (or when detection/tracking are off).
      if (initiate.doppler_ridge_clutter && typeof initiate.doppler_ridge_clutter === 'object' &&
          (!trackerEnabled || coherentFusion)) {
        initiate.doppler_ridge_clutter.enable = false;
      }
    }
    const residentCapable = ['auto', 'gpu-resident'].includes(proc.performance?.acceleration ?? 'auto');
    if (tracker && tracker.beam_tolerance !== undefined &&
        (!residentCapable || !trackerEnabled || !clutterEnabled || !coherentFusion ||
         (!tbdEnabled && integrationCpis <= 2))) {
      delete tracker.beam_tolerance;
    }
    if (proc.bearing && typeof proc.bearing === 'object') {
      if (proc.bearing.enable === true &&
          (!residentCapable || !trackerEnabled || !clutterEnabled || !coherentFusion ||
           !tbdEnabled || ![4, 8].includes(tbdMaxCpis))) {
        proc.bearing.enable = false;
      }
      if (proc.bearing.reference_anchor === 'fixed_site_projected' &&
          (proc.bearing.enable !== true || clutter?.enable !== true ||
           proc.bearing.method !== 'covariance_mvdr' || fusionMode !== 'coherent_beam_bank')) {
        delete proc.bearing.reference_anchor;
      }
      if (!detectionEnabled && proc.bearing.manifold_recorder &&
          typeof proc.bearing.manifold_recorder === 'object') {
        proc.bearing.manifold_recorder.enabled = false;
      }
    }
    if (proc.evidence?.causal_funnel && typeof proc.evidence.causal_funnel === 'object' &&
        proc.evidence.causal_funnel.enabled === true &&
        (!residentCapable || !trackerEnabled || !clutterEnabled || proc.multi_illuminator?.enabled === true)) {
      proc.evidence.causal_funnel.enabled = false;
    }
    if (proc.reference_synthesis && typeof proc.reference_synthesis === 'object' &&
        proc.reference_synthesis.target_protection_enabled === true) {
      proc.reference_synthesis.target_protection_enabled = false;
    }
  }
  return profile;
}

function installRecordingLibraryRoutes(app, {
  recordingLibrary, recordingTimeline, recordingPasses, activeRecordingFile,
  currentProcessor, configWriteOriginAllowed, cleanupReplayProfile,
  cleanupDisabledFeatureDependents
}) {
  const cleanReplayProfile = typeof cleanupReplayProfile === 'function' ?
    cleanupReplayProfile :
    doc => cleanupReplayProfileDependents(doc, {cleanupDisabledFeatureDependents});
  const publicRecording = item => {
    const {path: replay_file, ...value} = item;
    return {...value, replay_file};
  };
  const recordingNotFound = res => res.status(404).json({error: 'Recording not found.'});

  app.get('/api/recordings', async (req, res, next) => {
    try {
      const processor = currentProcessor();
      const offset = Number.parseInt(req.query.offset, 10);
      const limit = Number.parseInt(req.query.limit, 10);
      const result = await recordingLibrary.list({activeFile: activeRecordingFile(processor),
        passes: recordingPasses(), search: req.query.search, kind: req.query.kind,
        receiver: req.query.receiver, frequency: req.query.frequency, sort: req.query.sort,
        offset: Number.isInteger(offset) ? offset : 0,
        limit: Number.isInteger(limit) ? limit : undefined, waitForIndex: false});
      res.json({...result, recordings: result.recordings.map(publicRecording)});
    } catch (error) { next(error); }
  });
  app.get('/api/recordings/directories', async (req, res, next) => {
    try { res.json(await recordingLibrary.directories()); }
    catch (error) { next(error); }
  });
  app.get('/api/recordings/:id/radar-evidence', async (req, res, next) => {
    try {
      const filename = recordingLibrary.resolve(req.params.id);
      if (!filename) return recordingNotFound(res);
      const timeline = recordingTimeline.load(filename);
      let sidecarSummary = typeof recordingTimeline.loadRadarSummary === 'function'
        ? recordingTimeline.loadRadarSummary(filename)
        : null;
      if (!sidecarSummary) {
        try {
          const parsed = JSON.parse(await fs.promises.readFile(`${filename}.radar-summary.json`, 'utf8'));
          if (parsed?.schema === RADAR_SUMMARY_SCHEMA) sidecarSummary = parsed;
        } catch (_) {}
      }
      const frames = Array.isArray(timeline?.frames)
        ? timeline.frames.filter(isRadarProductFrame)
        : [];
      const radar_summary = timeline
        ? summarizeTimeline(timeline)
        : (sidecarSummary || unavailableRadarSummary('no_saved_radar_products'));
      res.json({
        file: filename,
        radar_summary,
        timeline_available: Boolean(timeline),
        schema: timeline?.schema ?? null,
        receiver: radar_summary.coverage?.receiver ?? timeline?.receiver ?? null,
        lanes: radar_summary.coverage?.lanes ?? [],
        frames_count: frames.length,
        frames
      });
    } catch (error) { next(error); }
  });
  app.get('/api/recordings/:id/replay-profile', async (req, res) => {
    const filename = recordingLibrary.resolve(req.params.id);
    if (!filename) return recordingNotFound(res);
    const timeline = recordingTimeline.load(filename);
    const packaged = recordingTimeline.loadReplayProfile(filename);
    let metadata = {};
    try { metadata = JSON.parse(await fs.promises.readFile(`${filename}.json`, 'utf8')); }
    catch (_) { /* Portable recordings may only have a provenance sidecar. */ }
    if (!metadata.channels) try {
      const provenance = JSON.parse(await fs.promises.readFile(`${filename}.provenance.json`, 'utf8'));
      metadata = {...metadata, channels: provenance.channels,
        sampleRate: provenance.sampleRateHz, frequency: provenance.frequencyHz,
        receiver: provenance.receiver};
    } catch (_) { /* Header validation remains the final replay authority. */ }
    if (!metadata.channels) try {
      const rawAcq = JSON.parse(await fs.promises.readFile(`${filename}.acquisition.json`, 'utf8'));
      const acq = rawAcq?.acquisition || rawAcq || {};
      if (acq.channels) metadata = {...metadata, channels: acq.channels,
        sampleRate: metadata.sampleRate ?? acq.sampleRateHz,
        frequency: metadata.frequency ?? acq.frequencyHz,
        receiver: metadata.receiver ?? acq.receiver};
    } catch (_) { /* Optional acquisition manifest. */ }
    if (!metadata.channels || !metadata.sampleRate) {
      const header = await require('./recording-library').readBinaryHeader(filename);
      if (header) metadata = {...metadata,
        channels: metadata.channels ?? header.channels,
        sampleRate: metadata.sampleRate ?? header.sampleRate,
        frequency: metadata.frequency ?? header.frequency,
        receiver: metadata.receiver ?? header.receiver};
    }
    const channels = timeline?.channels ?? metadata.channels ?? null;
    const legacy = timeline?.replay_profile || null;
    const rawProfile = packaged || legacy;
    const profile = rawProfile ?
      cleanReplayProfile(
        require('./config-store').stripLegacyNoOps(JSON.parse(JSON.stringify(rawProfile)))) :
      null;
    const source = profile?.capture || {};
    const referenceMode = profile?.process?.reference_synthesis?.mode ||
      (channels > 2 ? 'array_eigenbeam' : 'dedicated');
    const referenceChannel = Number.isInteger(source.reference_channel) ? source.reference_channel : 0;
    const all = Number.isInteger(channels) && channels >= 2 ? Array.from({length: channels}, (_, index) => index) : [];
    const surveillanceChannels = Array.isArray(source.surveillance_channels) && source.surveillance_channels.length ?
      source.surveillance_channels :
      (all.length ? (referenceMode === 'array_eigenbeam' ? all : all.filter(index => index !== referenceChannel)) : null);
    const referenceChannels = Array.isArray(profile?.process?.reference_synthesis?.channels) &&
      profile.process.reference_synthesis.channels.length ?
      profile.process.reference_synthesis.channels :
      (all.length ? (referenceMode === 'array_eigenbeam' ? all : [referenceChannel]) : null);
    res.json({file: filename, profile: profile || null,
      configuration_complete: packaged?.configuration_complete === true,
      limitations: packaged ? [] : ['This legacy recording does not contain a complete configuration snapshot.'],
      sample_rate_hz: timeline?.sample_rate_hz ?? metadata.sampleRate ?? null,
      frequency_hz: timeline?.frequency_hz ?? metadata.frequency ?? null,
      channel_count: channels,
      reference_channel: all.length ? referenceChannel : null,
      surveillance_channels: surveillanceChannels,
      reference_mode: all.length ? referenceMode : null,
      reference_channels: referenceChannels});
  });
  app.post('/api/recordings/directories', async (req, res, next) => {
    if (!configWriteOriginAllowed(req) || req.get('X-VectorWarp-Intent') !== 'recording-directory-v1')
      return res.status(403).json({error: 'Recording-folder changes require a trusted VectorWarp origin and intent.'});
    try { res.json(await recordingLibrary.createDirectory(req.body?.name)); }
    catch (error) { next(error); }
  });
  app.get('/api/recordings/:id/file', (req, res) => {
    const filename = recordingLibrary.resolve(req.params.id);
    if (!filename) return recordingNotFound(res);
    res.type('application/octet-stream');
    res.set('Content-Disposition', `attachment; filename="${path.basename(filename).replace(/["\\]/g, '_')}"`);
    res.sendFile(filename);
  });
  app.get('/api/recordings/:id/package', async (req, res, next) => {
    const filename = recordingLibrary.resolve(req.params.id);
    if (!filename) return recordingNotFound(res);
    const processor = currentProcessor();
    if (processor?.recording === true && path.resolve(processor.recordingFile || '') === filename)
      return res.status(409).json({error: 'Finish this recording before sharing it.'});
    try {
      const value = await recordingPackageDescriptor(filename);
      res.type('application/vnd.vectorwarp.recording');
      res.set('Content-Length', String(value.size));
      res.set('Content-Disposition', `attachment; filename="${value.downloadName.replace(/[^A-Za-z0-9._-]/g, '_')}"`);
      await streamRecordingPackage(value, res);
    } catch (error) {
      if (!res.headersSent) next(error);
      else res.destroy(error);
    }
  });
  app.post('/api/recordings/:id/share', async (req, res, next) => {
    if (!configWriteOriginAllowed(req) || req.get('X-VectorWarp-Intent') !== 'recording-share-v1')
      return res.status(403).json({error: 'Sharing a recording requires a trusted VectorWarp origin and intent.'});
    const filename = recordingLibrary.resolve(req.params.id);
    if (!filename) return recordingNotFound(res);
    const processor = currentProcessor();
    if (processor?.recording === true && path.resolve(processor.recordingFile || '') === filename)
      return res.status(409).json({error: 'Finish this recording before sharing it.'});
    if (!isLocalDeviceRequest(req))
      return res.json({action: 'download', url: `/api/recordings/${encodeURIComponent(req.params.id)}/package`});
    try {
      const result = await revealRecording(filename);
      res.json({action: 'revealed', filename: path.basename(filename), selected: result.selected});
    } catch (error) { next(Object.assign(new Error(`Could not open the recording folder: ${error.message}`), {status: 500})); }
  });
  app.delete('/api/recordings/:id', async (req, res, next) => {
    if (!configWriteOriginAllowed(req) || req.get('X-VectorWarp-Intent') !== 'recording-delete-v1')
      return res.status(403).json({error: 'Deleting a recording requires a trusted VectorWarp origin and intent.'});
    const processor = currentProcessor();
    try {
      const result = await recordingLibrary.remove(req.params.id,
        {activeFile: activeRecordingFile(processor)});
      if (!result.removed) return res.status(result.reason === 'active' ? 409 : 404).json(result);
      res.json(result);
    } catch (error) { next(error); }
  });
  app.post('/api/recordings/import', async (req, res, next) => {
    if (!configWriteOriginAllowed(req) || req.get('X-VectorWarp-Intent') !== 'recording-import-v1')
      return res.status(403).json({error: 'Importing a recording requires a trusted VectorWarp origin and intent.'});
    const original = path.basename(String(req.query.filename || ''));
    const extension = path.extname(original).toLowerCase();
    if (!original || !['.blah2iq', '.mchq', '.vwr'].includes(extension))
      return res.status(400).json({error: 'Choose a .vwr package, .blah2iq recording, or .mchq clip.'});
    let temporary = null;
    try {
      const disk = await recordingLibrary.prepareForRecording({});
      const length = Number(req.get('Content-Length'));
      const requiredBytes = Number.isFinite(length) ? length * (extension === '.vwr' ? 2 : 1) : 0;
      if (!disk.allowed || (requiredBytes && disk.free_bytes !== null &&
          disk.free_bytes - requiredBytes <= disk.required_free_bytes))
        return res.status(507).json({error: 'The import would cross the configured free-disk reserve.'});
      const directory = recordingLibrary.directory();
      await fs.promises.mkdir(directory, {recursive: true, mode: 0o770});
      temporary = path.join(directory, `.import-${crypto.randomUUID()}.partial`);
      await pipeline(req, fs.createWriteStream(temporary, {flags: 'wx', mode: 0o660}));
      const stat = await fs.promises.stat(temporary);
      if (!stat.size) throw Object.assign(new Error('The selected recording was empty.'), {status: 400});
      let imported;
      if (extension === '.vwr') {
        imported = await extractRecordingPackage(temporary, directory);
        await fs.promises.rm(temporary, {force: true}); temporary = null;
      } else {
        const stem = path.basename(original, extension).replace(/[^A-Za-z0-9._-]+/g, '-').slice(0, 120) || 'recording';
        let filename = path.join(directory, `${stem}${extension}`);
        if (fs.existsSync(filename)) filename = path.join(directory, `${stem}-${Date.now()}${extension}`);
        await fs.promises.rename(temporary, filename); temporary = null;
        imported = {filename: path.basename(filename), size_bytes: stat.size, files: [path.basename(filename)]};
      }
      recordingLibrary.cache = null;
      res.status(201).json({imported: true, packaged: extension === '.vwr', ...imported});
    } catch (error) {
      if (temporary) await fs.promises.rm(temporary, {force: true}).catch(() => {});
      next(error);
    }
  });
  app.post('/api/recordings/cleanup', async (req, res, next) => {
    if (!configWriteOriginAllowed(req) || req.get('X-VectorWarp-Intent') !== 'recording-cleanup-v1')
      return res.status(403).json({error: 'Recording cleanup requires a trusted VectorWarp origin and intent.'});
    const processor = currentProcessor();
    try { res.json(await recordingLibrary.cleanup({activeFile: activeRecordingFile(processor), force: true})); }
    catch (error) { next(error); }
  });
}

module.exports = {installRecordingLibraryRoutes, cleanupReplayProfileDependents};
