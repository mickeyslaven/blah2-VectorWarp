'use strict';

const path = require('path');
const {createEvidenceStatisticsLanes, provisionalTimingFrame, defaultEvidenceStatisticsPath} =
  require('./evidence-statistics');
const {DelayDopplerHistory} = require('./adsb-geometry');
const {forGeographicLane} = require('./replay-geographic-sites');
const {effectiveDelayConfig} = require('../html/js/config_profiles');
const measuredCoverage = require('../html/js/measured_track_coverage');
const radarMetrics = require('../html/js/radar_statistics_metrics');
const {SuspiciousTrackLedger} = require('./suspicious-track-ledger');

const clone = value => value === undefined ? undefined : JSON.parse(JSON.stringify(value));
const safeId = value => String(value).replace(/[^A-Za-z0-9._-]+/g, '_');

function enabledIlluminators(config) {
  if (config.process?.multi_illuminator?.enabled !== true) return [];
  return (config.process.multi_illuminator.illuminators || [])
    .filter(item => item?.enabled === true);
}

function laneConfig(config, illuminator) {
  const value = clone(config);
  value.capture.fc = illuminator.frequency_hz;
  value.capture.fs = illuminator.output_sample_rate_hz;
  value.location ||= {};
  value.location.tx = clone(illuminator.transmitter);
  return forGeographicLane(effectiveDelayConfig(value, illuminator.output_sample_rate_hz,
    {scaleNeighborhoods: true}), illuminator.id);
}

function statisticsFilename(base, id, timing) {
  const parsed = path.parse(base);
  return path.join(parsed.dir, `${parsed.name}-${safeId(id)}-${timing}${parsed.ext || '.json'}`);
}

function suspiciousLedgerFilename(base) {
  const parsed = path.parse(base);
  return path.join(parsed.dir, `${parsed.name}-suspicious-tracks${parsed.ext || '.json'}`);
}

function identity(illuminator, statistics) {
  return {illuminator: illuminator.id, standard: illuminator.standard || null,
    frequency_hz: illuminator.frequency_hz,
    sample_rate_hz: illuminator.output_sample_rate_hz,
    transmitter: clone(illuminator.transmitter) || null,
    site_epoch: statistics.key, config_epoch: statistics.configEpoch,
    receiver_epoch: statistics.receiverEpoch};
}

function associationStatistics(value) {
  const window = value?.current_setup_lifetime || value?.windows?.lifetime || {};
  const eligible = Number(window.association_eligible_passes ?? window.eligible_passes) || 0;
  const detected = Number(window.detected_passes) || 0;
  const tracked = Number(window.tracked_passes) || 0;
  const audited = Number(value?.data_quality?.audited_aircraft_cpis) || 0;
  const exactTimed = Number(value?.data_quality?.exact_timed_aircraft_cpis) || 0;
  return {
    scope: 'current-setup-lifetime',
    evaluation_contract_hash: value?.evaluation_contract_hash || null,
    evaluation_policy_hash: value?.evaluation_policy_hash || null,
    timing_policy: value?.timing_policy || null,
    decision_grade: value?.decision_grade === true,
    warning: value?.warning || null,
    evaluation_contract_started_at: value?.evaluation_contract_started_at ?? null,
    sensitivity_epoch: value?.sensitivity_epoch || null,
    denominator_semantics: window.denominator_semantics ||
      'finalized passes with >=3 detector-searchable, fresh-truth CPIs',
    eligible_adsb_passes: eligible,
    detection: {associated_passes: detected, eligible_adsb_passes: eligible,
      yield: eligible ? detected / eligible : null},
    tracking: {associated_passes: tracked, detected_passes: detected,
      yield: detected ? tracked / detected : null,
      tracked_of_eligible_yield: eligible ? tracked / eligible : null},
    timing: {exact_timed_aircraft_cpis: exactTimed, audited_aircraft_cpis: audited,
      exact_fraction: audited ? exactTimed / audited : null}
  };
}

function deduplicatedAssociationStatistics(passSets = [], directionalPassSets = passSets,
    channelIds = []) {
  const passes = new Map();
  for (const [index, channelPasses] of passSets.entries()) {
    const channel = channelIds[index] || `channel-${index + 1}`;
    for (const pass of channelPasses || []) {
      if (!pass?.hex || !Number.isFinite(pass.started_at)) continue;
      const key = `${String(pass.hex).toLowerCase()}:${pass.started_at}`;
      const prior = passes.get(key) || {detected: false, tracked: false, channels: {},
        azimuth_bands: {}, azimuth_elevation_bands: {}};
      prior.channels[channel] = {eligible: true, detected: pass.detected === true,
        tracked: pass.tracked === true};
      prior.detected ||= pass.detected === true;
      prior.tracked ||= pass.tracked === true;
      for (const field of ['azimuth_bands', 'azimuth_elevation_bands'])
        for (const [id, band] of Object.entries(pass[field] || {})) {
          const merged = prior[field][id] ||= {...band, eligible: false,
            detected: false, tracked: false};
          merged.eligible ||= band.eligible === true;
          merged.detected ||= band.detected === true;
          merged.tracked ||= band.tracked === true;
        }
      passes.set(key, prior);
    }
  }
  const eligible = passes.size;
  const detected = [...passes.values()].filter(pass => pass.detected).length;
  const tracked = [...passes.values()].filter(pass => pass.tracked).length;
  const contribution = metric => {
    const onlyByChannel = Object.fromEntries(channelIds.map(id => [id, 0]));
    let shared = 0, uncaught = 0;
    for (const pass of passes.values()) {
      const caught = Object.entries(pass.channels || {}).filter(([, value]) =>
        value[metric] === true).map(([id]) => id);
      if (!caught.length) uncaught += 1;
      else if (caught.length > 1) shared += 1;
      else onlyByChannel[caught[0]] = (onlyByChannel[caught[0]] || 0) + 1;
    }
    return {shared_by_multiple_channels: shared, only_by_channel: onlyByChannel,
      not_caught: uncaught};
  };
  const channelContribution = channelIds.map(id => ({
    channel: id, eligible_passes: 0, eligible_only_on_channel: 0,
    detected_passes: 0, tracked_passes: 0,
    unique_detection_contribution: 0, unique_tracking_contribution: 0,
    leave_one_out_detection_loss: 0, leave_one_out_tracking_loss: 0
  }));
  const contribByChannel = new Map();
  for (const row of channelContribution) {
    const list = contribByChannel.get(row.channel);
    if (list) list.push(row); else contribByChannel.set(row.channel, [row]);
  }
  for (const pass of passes.values()) {
    const entries = Object.entries(pass.channels || {});
    let detCount = 0, trkCount = 0, singleDetId = null, singleTrkId = null;
    for (let i = 0; i < entries.length; ++i) {
      const [id, value] = entries[i];
      if (!value) continue;
      if (value.detected === true) { detCount += 1; singleDetId = id; }
      if (value.tracked === true) { trkCount += 1; singleTrkId = id; }
    }
    const singleEligible = entries.length === 1;
    for (let i = 0; i < entries.length; ++i) {
      const [id, value] = entries[i];
      if (!value) continue;
      const rows = contribByChannel.get(id);
      if (!rows) continue;
      for (let r = 0; r < rows.length; ++r) {
        const row = rows[r];
        row.eligible_passes += 1;
        if (singleEligible) row.eligible_only_on_channel += 1;
        if (value.detected === true) {
          row.detected_passes += 1;
          if (detCount === 1 && singleDetId === id) {
            row.unique_detection_contribution += 1;
            row.leave_one_out_detection_loss += 1;
          }
        }
        if (value.tracked === true) {
          row.tracked_passes += 1;
          if (trkCount === 1 && singleTrkId === id) {
            row.unique_tracking_contribution += 1;
            row.leave_one_out_tracking_loss += 1;
          }
        }
      }
    }
  }
  const directionalPasses = directionalPassSets === passSets ? passes : new Map();
  if (directionalPassSets !== passSets)
    for (const channelPasses of directionalPassSets) for (const pass of channelPasses || []) {
      if (!pass?.hex || !Number.isFinite(pass.started_at)) continue;
      const key = `${String(pass.hex).toLowerCase()}:${pass.started_at}`;
      const prior = directionalPasses.get(key) || {azimuth_bands: {},
        azimuth_elevation_bands: {}};
      for (const field of ['azimuth_bands', 'azimuth_elevation_bands'])
        for (const [id, band] of Object.entries(pass[field] || {})) {
          const merged = prior[field][id] ||= {...band, eligible: false,
            detected: false, tracked: false};
          merged.eligible ||= band.eligible === true;
          merged.detected ||= band.detected === true;
          merged.tracked ||= band.tracked === true;
        }
      directionalPasses.set(key, prior);
    }
  const summarizeBands = field => {
    const bands = {};
    for (const pass of directionalPasses.values())
      for (const [id, band] of Object.entries(pass[field] || {})) {
        const value = bands[id] ||= {...band, eligible_passes: 0,
          detected_passes: 0, tracked_passes: 0};
        if (!band.eligible) continue;
        value.eligible_passes += 1;
        if (band.detected) value.detected_passes += 1;
        if (band.tracked) value.tracked_passes += 1;
      }
    for (const value of Object.values(bands)) {
      value.detection_yield = value.eligible_passes ?
        value.detected_passes / value.eligible_passes : null;
      value.tracking_yield = value.eligible_passes ?
        value.tracked_passes / value.eligible_passes : null;
      delete value.eligible; delete value.detected; delete value.tracked;
    }
    return bands;
  };
  return {scope: 'unique-aircraft-passes-caught-by-any-channel',
    aggregation: 'deduplicated-aircraft-pass-union',
    cross_channel_aircraft_deduplicated: true,
    denominator_semantics: 'A finalized eligible ADS-B pass is counted once across all channels; detection or tracking succeeds when any channel succeeds.',
    eligible_adsb_passes: eligible,
    detection: {associated_passes: detected, eligible_adsb_passes: eligible,
      yield: eligible ? detected / eligible : null},
    tracking: {associated_passes: tracked, detected_passes: detected,
      yield: detected ? tracked / detected : null,
      tracked_of_eligible_yield: eligible ? tracked / eligible : null},
    channel_contribution: {scope: 'retained-finalized-aircraft-pass-identities',
      denominator_semantics: 'Every retained finalized aircraft pass is counted once. Shared means two or more channels succeeded; unique contribution is the union loss if that channel is removed.',
      eligible_aircraft_passes: eligible, detection: contribution('detected'),
      tracking: contribution('tracked'), channels: channelContribution},
    directional_coverage: {
      scope: 'deduplicated-aircraft-pass-union-by-receiver-direction',
      window: 'past-24-hours-finalized-passes',
      includes_active_passes: false,
      denominator_semantics: 'Within each direction cell over the finalized past 24 hours, an eligible aircraft pass is counted once across all channels and succeeds when any channel succeeds.',
      azimuth_strata: {definition: 'receiver_true_azimuth_deg',
        bands: summarizeBands('azimuth_bands')},
      azimuth_elevation_strata: {
        definition: 'receiver_true_azimuth_x_geometric_elevation',
        bands: summarizeBands('azimuth_elevation_bands')}}};
}

function aggregateTrackPopulations(channels) {
  const populations = channels.map(channel => ({channel:
    channel.identity?.illuminator || channel.selected_channel,
  ...(channel.track_population || {})}));
  const sum = field => populations.reduce((total, item) =>
    total + (Number(item[field]) || 0), 0);
  const bands = {'high-similarity': 0, 'moderate-similarity': 0,
    'low-similarity': 0, 'insufficient-reference': 0, 'insufficient-evidence': 0};
  for (const population of populations)
    for (const name of Object.keys(bands))
      bands[name] += Number(population.similarity_bands?.[name]) || 0;
  const candidates = populations.flatMap(population =>
    (population.aircraft_like_candidates || []).map(track =>
      ({...track, channel: population.channel})))
    .sort((left, right) => (right.similarity?.score || 0) -
      (left.similarity?.score || 0) || right.last_at - left.last_at).slice(0, 50);
  return {schema: 'vectorwarp-track-population-aggregate-v1',
    scope: 'sum-of-channel-track-cohorts', retained_tracks: sum('retained_tracks'),
    adsb_associated_tracks: sum('adsb_associated_tracks'),
    unassociated_tracks: sum('unassociated_tracks'),
    empirical_reference_tracks: sum('empirical_reference_tracks'),
    similarity_bands: bands, aircraft_like_candidates: candidates,
    channels: populations.map(population => ({channel: population.channel,
      retained_tracks: population.retained_tracks || 0,
      adsb_associated_tracks: population.adsb_associated_tracks || 0,
      unassociated_tracks: population.unassociated_tracks || 0,
      similarity_bands: population.similarity_bands || {}}))};
}

function aggregateAssociationStatistics(channels, passSets = [], directionalPassSets = passSets) {
  const sum = (path, fallback = 0) => channels.reduce((total, channel) => {
    let value = channel.association_statistics;
    for (const key of path) value = value?.[key];
    return total + (Number(value) || fallback);
  }, 0);
  const eligible = sum(['eligible_adsb_passes']);
  const detected = sum(['detection', 'associated_passes']);
  const tracked = sum(['tracking', 'associated_passes']);
  const audited = sum(['timing', 'audited_aircraft_cpis']);
  const exactTimed = sum(['timing', 'exact_timed_aircraft_cpis']);
  return {scope: 'all-illuminator-channel-opportunities',
    aggregation: 'sum-of-independent-channel-opportunities',
    cross_channel_aircraft_deduplicated: false,
    denominator_semantics: 'Sum of each channel\'s eligible ADS-B pass denominator; one aircraft pass can contribute once per channel.',
    eligible_adsb_passes: eligible,
    detection: {associated_passes: detected, eligible_adsb_passes: eligible,
      yield: eligible ? detected / eligible : null},
    tracking: {associated_passes: tracked, detected_passes: detected,
      yield: detected ? tracked / detected : null,
      tracked_of_eligible_yield: eligible ? tracked / eligible : null},
    timing: {exact_timed_aircraft_cpis: exactTimed, audited_aircraft_cpis: audited,
      exact_fraction: audited ? exactTimed / audited : null},
    track_population: aggregateTrackPopulations(channels),
    false_rates: radarMetrics.aggregateFalseRates(channels.map(channel => channel.false_rates)),
    accuracy: radarMetrics.aggregateAccuracy(channels.map(channel => channel.accuracy)),
    track_fragmentation_latency: radarMetrics.aggregateFragmentationAndLatency(
      channels.map(channel => channel.track_fragmentation_latency)),
    rf_health: radarMetrics.aggregateRfHealth(channels.map(channel => channel.rf_health)),
    range_leaderboard: radarMetrics.aggregateRangeLeaderboard(channels.map(channel => ({
      channel: channel.identity?.illuminator || channel.selected_channel,
      range_leaderboard: channel.range_leaderboard
    }))),
    measured_track_coverage: measuredCoverage.aggregate(channels.map(channel => channel.measured_track_basis)),
    unique_aircraft_passes: deduplicatedAssociationStatistics(passSets, directionalPassSets,
      channels.map(channel => channel.identity?.illuminator || channel.selected_channel))};
}

function laneAdsbSource(config, source) {
  const geometry = new DelayDopplerHistory(config);
  const aircraft = async (method, timestamp) => {
    if (method === 'getAt' && typeof source.getAt === 'function')
      return source.getAt('aircraft', timestamp);
    return source.get('aircraft');
  };
  return {
    get: async kind => kind === 'delayDoppler' ?
      geometry.update(await aircraft('get')).data : source.get(kind),
    ...(typeof source.getAt === 'function' ? {getAt: async (kind, timestamp) =>
      kind === 'delayDoppler' ? geometry.update(await aircraft('getAt', timestamp)).data :
        source.getAt(kind, timestamp)} : {}),
    status: (...args) => source.status(...args)
  };
}

// The legacy map/detection/tracker sockets mirror the first enabled lane.
// Their consumers need its radar units and truth geometry; raw recording and
// receiver operations must continue to use the full-passband capture config.
function primaryRadarContext(config, source) {
  const illuminator = enabledIlluminators(config)[0];
  if (!illuminator) return {config, source, illuminator: null};
  const primary = laneConfig(config, illuminator);
  return {config: primary, source: laneAdsbSource(primary, source), illuminator};
}

function captureDependencies(illuminator, dependencies) {
  const normalize = event => {
    const aircraft = String(event?.hex || event?.flight || event?.pass_id || 'unknown');
    const observed = Number.isFinite(event?.observed_at) ? event.observed_at : 0;
    // Keep a distinct queue parent for each lane. The queue already coalesces
    // overlapping requests into one physical full-passband clip; reusing one
    // parent ID here instead makes every lane after the first look like a
    // duplicate and leaves its evidence ledger permanently not_integrated.
    // The bounded pass bucket still gives the physical requests stable IDs and
    // permits a genuinely later pass by the same aircraft to record again.
    const passBucket = Math.floor(observed / (15 * 60 * 1000));
    const id = `eligibility:multi:${aircraft}:${passBucket}:${safeId(illuminator.id)}`;
    return {...event, id, pass_id: id, illuminator: illuminator.id,
      lane_event_id: event?.id || null, lane_pass_id: event?.pass_id || null};
  };
  const invoke = (callback, event, timestamp) => {
    if (typeof callback !== 'function') return undefined;
    const normalized = normalize(event);
    const result = timestamp === undefined ? callback(normalized) : callback(normalized, timestamp);
    const captureId = result?.clip?.captureIds?.[normalized.id];
    if (captureId && event?.id && result.clip.captureIds[event.id] === undefined)
      result.clip.captureIds[event.id] = captureId;
    return result;
  };
  return {
    onEligibilityEvent: event => invoke(dependencies.onEligibilityEvent, event),
    onPeriodicCapture: (event, timestamp) =>
      invoke(dependencies.onPeriodicCapture, event, timestamp),
    onTrackCapture: (event, timestamp) =>
      invoke(dependencies.onTrackCapture, event, timestamp),
    onUnmatchedMotionCapture: (event, timestamp) => {
      if (typeof dependencies.onUnmatchedMotionCapture !== 'function') return undefined;
      const id = `unmatched-motion:multi:${safeId(illuminator.id)}:${safeId(event.track_id)}`;
      return dependencies.onUnmatchedMotionCapture({...event, id, pass_id: id,
        illuminator: illuminator.id, lane_event_id: event.id}, timestamp);
    }
  };
}

class MultiIlluminatorEvidence {
  constructor(config, adsbSource, {baseFilename = defaultEvidenceStatisticsPath(config),
    createLanes = createEvidenceStatisticsLanes,
    dependencies = {}, createSuspiciousLedger = (definitions, options) =>
      new SuspiciousTrackLedger(definitions, options), suspiciousFilename =
      suspiciousLedgerFilename(baseFilename)} = {}) {
    this.captureSampleRateHz = Number(config.capture?.fs);
    this.lanes = new Map();
    for (const illuminator of enabledIlluminators(config)) {
      const lane = laneConfig(config, illuminator);
      const capture = captureDependencies(illuminator, dependencies);
      const created = createLanes(lane, laneAdsbSource(lane, adsbSource), {
        exact: {...dependencies,
          filename: statisticsFilename(baseFilename, illuminator.id, 'exact')},
        operational: {...dependencies,
          filename: statisticsFilename(baseFilename, illuminator.id, 'provisional'),
          ...capture}});
      this.lanes.set(illuminator.id, {illuminator: clone(illuminator), ...created});
    }
    this.suspiciousLedger = createSuspiciousLedger(enabledIlluminators(config),
      {filename: suspiciousFilename});
  }

  get enabled() { return this.lanes.size > 0; }

  lane(id) { return this.lanes.get(String(id)); }

  health() {
    const channels = [...this.lanes.values()].map(lane => {
      const errors = [lane.exact?.state?.error, lane.operational?.state?.error]
        .filter(value => typeof value === 'string' && value);
      return {id: lane.illuminator.id, status: errors.length ? 'degraded' : 'healthy', errors};
    });
    return {status: channels.some(channel => channel.status !== 'healthy') ?
      'degraded' : 'healthy', channels};
  }

  get configEpoch() {
    return this.lanes.values().next().value?.operational?.configEpoch ?? null;
  }

  get receiverEpoch() {
    return this.lanes.values().next().value?.operational?.receiverEpoch ?? null;
  }

  captureOwner(record) {
    const lane = record?.illuminator ? this.lane(record.illuminator) : null;
    if (!lane || typeof record?.laneEventId !== 'string') return null;
    return {statistics: lane.operational, record: {...record, eventId: record.laneEventId}};
  }

  prepareCaptureAdmissions(records, revision = null) {
    const admissions = {};
    for (const record of records || []) {
      const owner = this.captureOwner(record);
      if (!owner) continue;
      Object.assign(admissions,
        owner.statistics.prepareCaptureAdmissions([owner.record], revision));
    }
    return admissions;
  }

  recordCaptureAdmissions(admissions, records = []) {
    for (const record of records) {
      const owner = this.captureOwner(record);
      if (!owner) continue;
      const selected = {};
      for (const window of record.captureWindows || [])
        if (admissions?.[window.captureId]) selected[window.captureId] = admissions[window.captureId];
      if (Object.keys(selected).length) owner.statistics.recordCaptureAdmissions(selected);
    }
  }

  acceptCaptureEvents(records) {
    for (const record of records || []) {
      const owner = this.captureOwner(record);
      if (owner) owner.statistics.acceptCaptureEvents([owner.record]);
    }
  }

  descriptor(id, timing = 'exact') {
    const lane = this.lane(id);
    if (!lane) return null;
    const statistics = timing === 'provisional' ? lane.operational : lane.exact;
    return identity(lane.illuminator, statistics);
  }

  accept(frame) {
    const lane = this.lane(frame?.id);
    if (!lane) return false;
    this.suspiciousLedger.accept(frame);
    const mapObj = frame.map && typeof frame.map === 'object' ? frame.map : null;
    const mapTs = mapObj?.timestamp;
    const bothSeen = mapTs !== undefined &&
      lane.exact?.state?.rfHealthLedger?.lastMapTs === mapTs &&
      lane.operational?.state?.rfHealthLedger?.lastMapTs === mapTs;
    const sharedMapRfSample = mapObj && !bothSeen && lane.exact?.limits ?
      radarMetrics.extractMapRfSample(mapObj, lane.exact.limits) : undefined;
    if (lane._sameLimits === undefined && lane.exact?.limits && lane.operational?.limits) {
      const a = lane.exact.limits, b = lane.operational.limits;
      const ak = Object.keys(a), bk = Object.keys(b);
      lane._sameLimits = ak.length === bk.length && ak.every(k => Object.is(a[k], b[k]));
    }
    const sameLimits = sharedMapRfSample !== undefined && lane._sameLimits === true;
    for (const statistics of [lane.exact, lane.operational]) {
      if (frame.map || frame.clutter_metrics || frame.atsc_reference) {
        statistics.acceptMap?.(frame.map || {timestamp: frame.timestamp}, {
          clutterMetrics: frame.clutter_metrics || null,
          atscReference: frame.atsc_reference || null,
          clutterAcceleration: frame.clutterAcceleration || null,
          precomputedRfSample: statistics === lane.exact || sameLimits ? sharedMapRfSample : undefined
        });
      }
      statistics.acceptDetection(frame.detections);
      statistics.acceptTracker(frame.tracks);
      if (frame.bearing) statistics.acceptBearing?.(frame.bearing);
    }
    const eventTime = frame.detections?.eventTime || frame.tracks?.eventTime || null;
    const laneRate = Number(lane.illuminator.output_sample_rate_hz);
    const captureStride = Number.isFinite(this.captureSampleRateHz) &&
      Number.isFinite(laneRate) && laneRate > 0 ?
      Math.max(1, Math.round(this.captureSampleRateHz / laneRate)) : 1;
    const timing = {timestamp: frame.timestamp, captureSamplePositionAvailable: true,
      // New native frames carry the recorder's authoritative raw-capture
      // epoch and half-open CPI bounds. Legacy frames fall back to lane sample
      // positions; event-time epochs are not recorder epochs.
      captureEpoch: frame.capture_sample_position_available === true ?
        frame.capture_epoch : 0,
      captureFirstEpochSample: frame.capture_sample_position_available === true ?
        frame.capture_first_input_sample : frame.first_input_sample,
      captureEndEpochSample: frame.capture_sample_position_available === true ?
        frame.capture_end_input_sample : frame.end_input_sample + captureStride};
    const observed = {...timing, eventTime: eventTime ||
      {source: 'multi_illuminator_frame_timestamp', exact: false,
        estimateAvailable: false, uncertaintyBounded: false}};
    lane.exact.acceptTiming(observed);
    lane.operational.acceptTiming(provisionalTimingFrame(observed,
      'multi_illuminator_host_arrival_estimate'));
    return true;
  }

  acceptGeolocation(frame) {
    for (const lane of this.lanes.values()) {
      lane.exact.acceptGeolocation?.(frame);
      lane.operational.acceptGeolocation?.(frame);
    }
  }

  suspiciousTracks(options = {}) { return this.suspiciousLedger.snapshot(options); }

  attachSuspiciousTruthAssessment(eventId, assessment) {
    return this.suspiciousLedger.attachTruthAssessment(eventId, assessment);
  }

  associationPasses({timing = 'provisional', durationMs = 24 * 60 * 60 * 1000,
    federation = false} = {}) {
    const lanes = [...this.lanes.values()];
    const hasVersions = federation && lanes.length > 0 && lanes.every(lane =>
      Number.isInteger((timing === 'exact' ? lane.exact : lane.operational)?._finalizedVersion));
    if (hasVersions) {
      this.federationPassesCache ||= new Map();
      const verKey = `${timing}:${durationMs}:${lanes.map(lane =>
        (timing === 'exact' ? lane.exact : lane.operational)._finalizedVersion).join(',')}`;
      const cached = this.federationPassesCache.get(verKey);
      if (cached && Date.now() - cached.timestamp < 5000) return cached.value;
      const value = lanes.flatMap(lane => {
        const statistics = timing === 'exact' ? lane.exact : lane.operational;
        const channel = lane.illuminator.id;
        return (typeof statistics.associationPasses === 'function' ?
          statistics.associationPasses({durationMs, federation}) : [])
          .map(pass => ({...pass, channel}));
      });
      this.federationPassesCache.clear();
      this.federationPassesCache.set(verKey, {timestamp: Date.now(), value});
      return value;
    }
    return lanes.flatMap(lane => {
      const statistics = timing === 'exact' ? lane.exact : lane.operational;
      const channel = lane.illuminator.id;
      return (typeof statistics.associationPasses === 'function' ?
        statistics.associationPasses({durationMs, federation}) : [])
        .map(pass => ({...pass, channel}));
    });
  }

  associationWindow({timing = 'provisional', durationMs = 24 * 60 * 60 * 1000} = {}) {
    const channels = [...this.lanes.values()].map(lane => ({channel: lane.illuminator.id,
      ...(timing === 'exact' ? lane.exact : lane.operational).associationWindow(durationMs)}));
    return {duration_ms: durationMs, complete: channels.length > 0 && channels.every(row => row.complete),
      retained_since: channels.length ? Math.max(...channels.map(row => row.retained_since)) : null,
      channels};
  }

  response(kind, {illuminator, timing = 'exact', options = {}} = {}) {
    const selected = illuminator === undefined ? null : this.lane(illuminator);
    if (illuminator !== undefined && !selected) return null;
    const render = lane => {
      const statistics = timing === 'provisional' ? lane.operational : lane.exact;
      const value = kind === 'scorecard' ? statistics.liveStatus() :
        kind === 'coverage' ? statistics.radarCoverage(options) : statistics.status(options);
      return {...value, identity: identity(lane.illuminator, statistics),
        measured_track_basis: statistics.measuredTrackBasis(),
        selected_channel: lane.illuminator.id, timing_policy: timing,
        association_statistics: associationStatistics(value),
        scope: 'single-illuminator'};
    };
    const present = value => {
      const {measured_track_basis, ...summary} = value;
      return summary;
    };
    if (selected) return present(render(selected));
    const lanes = [...this.lanes.values()];
    const channels = lanes.map(render);
    const passSets = lanes.map(lane => {
      const statistics = timing === 'provisional' ? lane.operational : lane.exact;
      return typeof statistics.associationPasses === 'function' ? statistics.associationPasses() : [];
    });
    const directionalPassSets = lanes.map((lane, index) => {
      const statistics = timing === 'provisional' ? lane.operational : lane.exact;
      const cutoff = (statistics.now?.() ?? Date.now()) - 24 * 60 * 60 * 1000;
      return passSets[index].filter(pass => pass.finalized_at >= cutoff);
    });
    return {schema: `vectorwarp-${kind}-aggregate-v1`, scope: 'all-illuminators-non-merged',
      aggregate: true, selected_channel: null, timing_policy: timing,
      definition: 'Channel results remain independent. The explicit overall association rollup sums channel opportunities and does not deduplicate an aircraft observed by multiple channels.',
      overall_association_statistics: aggregateAssociationStatistics(channels, passSets,
        directionalPassSets),
      illuminators: channels.map(present)};
  }

  associationBasis({timing = 'exact', compact = false, kiosk = false, dashboard = false} = {}) {
    this.kioskAssociationBasisCache ||= new Map();
    const lanes = [...this.lanes.values()];
    const hasVersions = lanes.length > 0 && lanes.every(lane =>
      Number.isInteger((timing === 'provisional' ? lane.operational : lane.exact)?._finalizedVersion));
    const versionTag = hasVersions ? lanes.map(lane =>
      (timing === 'provisional' ? lane.operational : lane.exact)._finalizedVersion).join(',') : null;
    const cacheKey = kiosk ? `kiosk:${timing}` : dashboard ? `dashboard:${timing}` :
      (compact && hasVersions) ? `compact:${timing}:${versionTag}` : null;
    const ttlMs = (compact && !kiosk && !dashboard) ? 3000 : 10000;
    const cached = cacheKey ? this.kioskAssociationBasisCache.get(cacheKey) : null;
    if (cached && Date.now() - cached.timestamp < ttlMs) return cached.value;
    const bases = [];
    const cutoff24h = Date.now() - 24 * 60 * 60 * 1000;
    const channels = lanes.map(lane => {
      const statistics = timing === 'provisional' ? lane.operational : lane.exact;
      const status = (compact || kiosk) && typeof statistics.associationStatus === 'function' ?
        statistics.associationStatus() : statistics.liveStatus();
      if (compact) bases.push(statistics.measuredTrackBasis());
      if (compact || kiosk) return {...measuredCoverage.kioskAssociationChannel({
        identity: identity(lane.illuminator, statistics),
        selected_channel: lane.illuminator.id, updated_at: status.updated_at,
        association_statistics: associationStatistics(status),
        measured_track_coverage: status.current_setup_lifetime?.measured_track_coverage,
        cpi_exposure: status.current_setup_lifetime?.cpi_exposure}),
        ...(compact ? {operational_track_window: status.operational_track_window} : {})};
      const population = status.track_population || {};
      const rawPasses = typeof statistics.associationPasses === 'function' ?
        statistics.associationPasses() : [];
      const dashboardPasses = dashboard ? rawPasses.map(pass => ({
        hex: pass.hex, started_at: pass.started_at, finalized_at: pass.finalized_at,
        detected: pass.detected === true, tracked: pass.tracked === true,
        ...((Number(pass.finalized_at) || Number(pass.started_at) || 0) >= cutoff24h ? {
          azimuth_bands: pass.azimuth_bands,
          azimuth_elevation_bands: pass.azimuth_elevation_bands,
          receiver_slant_range_bands: pass.receiver_slant_range_bands
        } : {})
      })) : rawPasses;
      const channel = {identity: identity(lane.illuminator, statistics),
        ...(dashboard && timing === 'provisional' ? {} : {
          measured_track_basis: dashboard ?
            measuredCoverage.compactBasis(measuredCoverage.unionBasis([statistics.measuredTrackBasis()])) :
            statistics.measuredTrackBasis()}),
        ...(dashboard ? {
          measured_track_coverage: status.current_setup_lifetime?.measured_track_coverage,
          cpi_exposure: status.current_setup_lifetime?.cpi_exposure} : {}),
        selected_channel: lane.illuminator.id, updated_at: status.updated_at,
        association_statistics: associationStatistics(status),
        false_rates: status.false_rates || null,
        accuracy: status.accuracy || null,
        track_fragmentation_latency: status.track_fragmentation_latency || null,
        rf_health: status.rf_health || null,
        range_leaderboard: status.range_leaderboard || null,
        range_pd_curve: status.range_pd_curve || null,
        track_population: {...population,
          aircraft_like_candidates: (population.aircraft_like_candidates || []).slice(0, 10)},
        passes: dashboardPasses};
      return channel;
    });
    const value = {schema: 'vectorwarp-association-basis-v1', timing_policy: timing, channels,
      ...(compact ? {measured_track_basis: measuredCoverage.compactBasis(measuredCoverage.unionBasis(bases))} : {})};
    if (cacheKey) {
      if (cacheKey.startsWith('compact:'))
        for (const k of this.kioskAssociationBasisCache.keys())
          if (k.startsWith(`compact:${timing}:`)) this.kioskAssociationBasisCache.delete(k);
      this.kioskAssociationBasisCache.set(cacheKey, {timestamp: Date.now(), value});
    }
    return value;
  }

  activeAssociations({timing = 'provisional'} = {}) {
    return [...this.lanes.values()].map(lane => {
      const statistics = timing === 'provisional' ? lane.operational : lane.exact;
      return {selected_channel: lane.illuminator.id,
        active_passes: statistics.activeAssociations()};
    });
  }

  recordingPasses() {
    const subjects = [];
    for (const lane of this.lanes.values()) {
      const stats = lane.operational;
      if (!stats) continue;
      if (typeof stats.recordingSubjects === 'function')
        subjects.push(...stats.recordingSubjects());
      for (const pass of Object.values(stats.state?.active || {}))
        if (pass?.id) subjects.push({pass_id: pass.id, hex: pass.hex || null, flight: pass.flight || null});
      const finalized = stats.state?.passes || [];
      for (let i = Math.max(0, finalized.length - 50); i < finalized.length; ++i) {
        const pass = finalized[i];
        if (pass?.id) subjects.push({pass_id: pass.id, hex: pass.hex || null, flight: pass.flight || null});
      }
    }
    return [...new Map(subjects.filter(item => item?.pass_id)
      .map(item => [item.pass_id, item])).values()];
  }

  close() {
    for (const lane of this.lanes.values()) {
      lane.exact.close(); lane.operational.close();
    }
    this.suspiciousLedger.close();
  }
}

module.exports = {enabledIlluminators, laneConfig, laneAdsbSource, primaryRadarContext, statisticsFilename,
  suspiciousLedgerFilename,
  captureDependencies, associationStatistics, aggregateAssociationStatistics,
  deduplicatedAssociationStatistics,
  aggregateTrackPopulations,
  MultiIlluminatorEvidence};
