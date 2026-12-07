(function () {
  'use strict';

  const root = document.getElementById('view-root');
  const state = document.getElementById('view-state');
  const view = document.body.dataset.insightView;
  const currentNode = selectedNode;
  const getLaneContext = getIlluminatorContext;
  const laneScope = illuminatorDisplayScope;
  const laneUrl = selectedIlluminatorUrl;
  const getConfig = () => readRadarDisplayConfig('geographic');
  const fetchJson = fetchCachedJsonResource;
  const apiJson = (path, options) => readRadarDisplay('geographic', path, options);
  const allChannelJson = path => readRadarDisplay('network', path);
  const federatedNodeJson = readFederatedRadar;
  const localJson = (path, overrides = {}) => typeof fetchLocalJson === 'function' ?
    fetchLocalJson(path, overrides) : fetchJson(path, {}, overrides);
  const nodeJson = (node, path, overrides = {}) => typeof fetchNodeJson === 'function' ?
    fetchNodeJson(node, path, overrides) :
    fetchJson(`${!node || node.local ? '' : `/api/federation/nodes/${encodeURIComponent(node.id)}`}${path}`, {}, overrides);

  async function mapWithConcurrency(items, limit, worker) {
    const results = new Array(items.length);
    let cursor = 0;
    const count = Math.min(Math.max(1, limit), items.length);
    await Promise.all(Array.from({length: count}, async () => {
      while (cursor < items.length) {
        const index = cursor++;
        results[index] = await worker(items[index], index);
      }
    }));
    return results;
  }

  async function readInsightFleet() {
    if (typeof getFederatedChannels === 'function') {
      const fleet = await getFederatedChannels().catch(() => null);
      if (fleet?.nodes?.length || fleet?.channels?.length) {
        const radarNodes = array(fleet.nodes).filter(node => node.role !== 'coordinator');
        return {nodes: radarNodes, channels: array(fleet.channels)};
      }
    }
    const context = await getLaneContext();
    const node = {id: currentNode(), label: 'Local', local: currentNode() === 'local'};
    return {
      nodes: [node],
      channels: array(context?.illuminators).map(item => ({
        nodeId: node.id, nodeLabel: node.label, local: node.local, item
      }))
    };
  }

  function isChannelAllActive(fleet) {
    const scope = typeof getSharedScope === 'function' ? getSharedScope() : null;
    if (scope && scope.mode === 'channel-all' && scope.value) return scope.isAll === true;
    if (typeof resolveChannelAllScope === 'function') return resolveChannelAllScope(fleet, 'channel-all');
    return false;
  }

  function isNodeAllActive(fleet) {
    const scope = typeof getSharedScope === 'function' ? getSharedScope() : null;
    if (scope && scope.mode === 'node-all' && scope.value) return scope.isAllNodes === true;
    if (typeof resolveNodeAllScope === 'function') return resolveNodeAllScope(fleet, 'node-all');
    return array(fleet?.nodes).length > 1;
  }

  async function readChannelProducts(channels, path) {
    // Group by node so remote nodes stay strictly under the 4-concurrent-request limit.
    const byNode = new Map();
    for (const channel of channels) {
      const key = channel.nodeId || 'local';
      if (!byNode.has(key)) byNode.set(key, []);
      byNode.get(key).push(channel);
    }
    const perNode = await Promise.all([...byNode.values()].map(nodeChannels =>
      mapWithConcurrency(nodeChannels, 3, async channel => {
        const url = typeof federatedChannelUrl === 'function' ?
          federatedChannelUrl(radarPresentationUrl(path), channel) :
          liveApiUrl(radarPresentationUrl(laneUrl(path,
            {enabled: channel.item?.api_illuminator !== false, id: channel.item?.id, item: channel.item})));
        try {
          const value = await fetchJson(url, {direct: true}, {freshMs: 0, awaitFresh: true});
          return {channel, value};
        } catch (_) {
          return null;
        }
      })
    ));
    return perNode.flat().filter(Boolean);
  }

  function channelDisplayName(channel, multipleNodes = false) {
    const id = channel?.item?.id || channel?.id || 'primary';
    const label = id === 'primary' ? 'Primary' : id;
    const node = channel?.nodeLabel || channel?.nodeId || '';
    return multipleNodes && node ? `${node} · ${label}` : label;
  }

  function unionCoverageObject(raw) {
    if (!raw || typeof raw !== 'object') return null;
    if (Array.isArray(raw.points) && raw.points.length) return raw;
    const illuminators = array(raw.illuminators);
    if (!illuminators.length) return Array.isArray(raw.points) ? raw : null;
    const byBin = new Map();
    let supportingPasses = 0;
    let bins = finite(raw.bins) ?? 72;
    for (const channel of illuminators) {
      if (finite(channel?.bins) > 0) bins = finite(channel.bins);
      supportingPasses += finite(channel?.supporting_passes) ?? 0;
      for (const point of array(channel?.points)) {
        const bin = Number(point?.bin);
        if (!Number.isInteger(bin)) continue;
        const range = Number(point.ground_range_km);
        const prior = byBin.get(bin);
        const priorRange = Number(prior?.ground_range_km);
        if (!prior || (Number.isFinite(range) && (!Number.isFinite(priorRange) || range > priorRange)))
          byBin.set(bin, {...point, bin});
      }
    }
    return {...raw, bins, supporting_passes: supportingPasses,
      supported_bins: byBin.size,
      points: [...byBin.values()].sort((left, right) => left.bin - right.bin)};
  }
  const associationGates = window.VectorWarpConfigProfiles?.associationGates;
  const assignRadarPoints = window.VectorWarpConfigProfiles?.assignments;
  const colors = ['#ff8754', '#4dd4b0', '#70a7ff', '#f7c75f', '#d995ff', '#ff8298'];
  const plotConfig = {responsive: true, displayModeBar: false, scrollZoom: true};
  const plotBase = {
    autosize: true,
    paper_bgcolor: 'rgba(0,0,0,0)',
    plot_bgcolor: 'rgba(0,0,0,0)',
    font: {color: '#f3eee9', family: 'Inter, system-ui, sans-serif',
      size: document.body?.classList?.contains?.('distance-view') ? 18 :
        typeof window !== 'undefined' && window.innerWidth <= 600 ? 13 : 14},
    margin: {l: 72, r: 38, t: 24, b: 58},
    hoverlabel: {namelength: 24},
    legend: {orientation: 'h', x: 0, y: 1.08, bgcolor: 'rgba(0,0,0,0)'},
    // Plotly.react is used for the live insight charts. A stable revision keeps
    // an operator's zoom/pan while fresh traces arrive.
    uirevision: view
  };
  let refreshing = false;
  let nextRefreshAt = 0;
  let consecutiveRefreshFailures = 0;
  let statisticsDirectionSelection = {azimuth: '0-45', elevation: '0-2'};
  // The statistics page is a long-lived kiosk dashboard, not a CPI display.
  // Rebuilding its rich network-wide cards every five seconds needlessly
  // churned Chromium's renderer and could eventually leave the kiosk on an
  // "Aw, Snap!" page. Thirty seconds keeps operational totals current while
  // cutting the sustained render workload by 83%.
  const minimumRefreshIntervalMs = view === 'statistics' ? 30000 : 2000;
  const kioskRefreshIntervalMs = 4 * 60 * 60 * 1000;

  // A dashboard may remain open for weeks. Give Chromium a clean renderer at
  // a quiet, bounded interval instead of allowing long-lived graphics and font
  // allocations to accumulate indefinitely. Interactive/mobile statistics
  // pages are deliberately left alone.
  if (view === 'statistics' && document.body.classList?.contains('distance-view'))
    window.setTimeout?.(() => window.location.reload(), kioskRefreshIntervalMs);

  function finite(value) {
    if (value === null || value === undefined || value === '' || typeof value === 'boolean') return null;
    const number = Number(value);
    return Number.isFinite(number) ? number : null;
  }

  function array(value) {
    return Array.isArray(value) ? value : [];
  }

  function confirmedTracks(value) {
    return array(value).filter(track => ['ACTIVE', 'CONFIRMED', 'COASTING']
      .includes(String(track?.state || '').toUpperCase()));
  }

  function escapeHtml(value) {
    return String(value ?? '').replace(/[&<>'"]/g, character => ({
      '&': '&amp;', '<': '&lt;', '>': '&gt;', "'": '&#39;', '"': '&quot;'
    })[character]);
  }

  function humanize(value) {
    return String(value ?? 'Unavailable').replace(/[_-]+/g, ' ')
      .replace(/\b\w/g, character => character.toUpperCase());
  }

  function number(value, digits = 1, fallback = '—') {
    const parsed = finite(value);
    return parsed === null ? fallback : parsed.toLocaleString(undefined, {
      minimumFractionDigits: digits, maximumFractionDigits: digits
    });
  }

  function integer(value, fallback = '—') {
    const parsed = finite(value);
    return parsed === null ? fallback : Math.round(parsed).toLocaleString();
  }

  function percent(value, digits = 0) {
    const parsed = finite(value);
    if (parsed === null) return '—';
    const normalized = Math.abs(parsed) <= 1 ? parsed * 100 : parsed;
    return `${number(normalized, digits)}%`;
  }

  function timeLabel(timestamp) {
    const parsed = finite(timestamp);
    return parsed === null ? 'No timestamp' : new Date(parsed).toLocaleTimeString();
  }

  function sourceAgeSeconds(timestamp) {
    const parsed = finite(timestamp);
    if (parsed === null) return null;
    return Math.max(0, parsed > 1e12 ? (Date.now() - parsed) / 1000 : Date.now() / 1000 - parsed);
  }

  function setState(label, tone = '') {
    if (!state) return;
    state.textContent = label;
    state.className = `view-state ${tone}`.trim();
  }

  function networkAssociationAggregate(rows, fleet, networkSummary = null) {
    if (rows.statisticsUnavailableNodes?.length) return {unavailable_reason:
      'One or more radar nodes cannot persist evaluation evidence. Repair node storage before interpreting statistics.',
    availability_failure: true};
    if (!rows.length) {
      if (rows.unavailableNodes?.length) return {unavailable_reason:
        'No radar nodes are publishing fresh observations.', availability_failure: true};
      throw new Error('No radar node statistics could be refreshed');
    }
    const policies = rows.flatMap(({value}) => array(value?.channels)
      .map(source => source.association_statistics?.evaluation_policy_hash));
    if (policies.some(hash => typeof hash !== 'string' ||
        !/^[0-9a-f]{64}$/.test(hash)) || new Set(policies).size !== 1)
      return {unavailable_reason: 'Connected channels use different or unidentified scoring policies. View channels separately until their scoring policies match.'};
    const exposureFractions = counts => {
      const denominator = counts.associationEligible;
      return {...counts, association_eligible_cpis: denominator,
        association_eligible_seconds: counts.associationSeconds,
        detection_fraction: denominator ? counts.detected / denominator : null,
        missed_detection_fraction: denominator ? (denominator - counts.detected) / denominator : null,
        operational_track_fraction: denominator ? counts.tracked / denominator : null,
        operationally_untracked_fraction: denominator ? (denominator - counts.tracked) / denominator : null};
    };
    const channels = [];
    for (const {node, value} of rows) for (const source of array(value?.channels)) {
      const id = source.identity?.illuminator || source.selected_channel || 'primary';
      const catalog = array(fleet?.channels).find(channel => channel.nodeId === node.id &&
        channel.item?.id === id);
      const channelName = (catalog?.item?.id || id) === 'primary' ? 'Primary' :
        (catalog?.item?.id || id);
      const display = `${channelName} (${node.label})`;
      const exposureCounts = array(source.passes).reduce((totals, pass) => {
        totals.eligible += Number(pass.cpi_exposure?.eligible_cpis) || 0;
        totals.associationEligible += Number(pass.cpi_exposure?.association_eligible_cpis ??
          pass.cpi_exposure?.eligible_cpis) || 0;
        totals.detected += Number(pass.cpi_exposure?.detected_cpis) || 0;
        totals.tracked += Number(pass.cpi_exposure?.operationally_tracked_cpis) || 0;
        totals.seconds += Number(pass.cpi_exposure?.eligible_seconds) || 0;
        totals.associationSeconds += Number(pass.cpi_exposure?.association_eligible_seconds ??
          pass.cpi_exposure?.eligible_seconds) || 0;
        return totals;
      }, {eligible: 0, associationEligible: 0, detected: 0, tracked: 0,
        seconds: 0, associationSeconds: 0});
      if (source.cpi_exposure) Object.assign(exposureCounts, {
        eligible: Number(source.cpi_exposure.eligible_cpis) || 0,
        associationEligible: Number(source.cpi_exposure.association_eligible_cpis) || 0,
        detected: Number(source.cpi_exposure.detected_cpis) || 0,
        tracked: Number(source.cpi_exposure.operationally_tracked_cpis) || 0,
        seconds: Number(source.cpi_exposure.eligible_seconds) || 0,
        associationSeconds: Number(source.cpi_exposure.association_eligible_seconds) || 0});
      channels.push({...source, cpi_exposure: exposureFractions(exposureCounts),
        measured_track_coverage: source.measured_track_coverage ||
          window.VectorWarpMeasuredCoverage?.aggregate([source.measured_track_basis]),
        node_id: node.id, node_label: node.label,
        channel_key: `${node.id}:${channelName}`, display_channel: display,
        identity: {...(source.identity || {}), illuminator: display}});
    }
    const coverageSources = channels.map(channel => channel.measured_track_basis);
    if (array(fleet?.nodes).some(node => node.role !== 'coordinator' && !channels.some(channel => channel.node_id === node.id)) ||
        array(fleet?.channels).some(expected => !channels.some(channel => channel.channel_key ===
          `${expected.nodeId}:${expected.item?.id === 'primary' ? 'Primary' : expected.item?.id}`))) coverageSources.push(null);
    const sum = getter => channels.reduce((total, channel) =>
      total + (Number(getter(channel)) || 0), 0);
    const eligible = sum(channel => channel.association_statistics?.eligible_adsb_passes);
    const detected = sum(channel => channel.association_statistics?.detection?.associated_passes);
    const tracked = sum(channel => channel.association_statistics?.tracking?.associated_passes);
    const audited = sum(channel => channel.association_statistics?.timing?.audited_aircraft_cpis);
    const exact = sum(channel => channel.association_statistics?.timing?.exact_timed_aircraft_cpis);
    const exposure = exposureFractions({eligible: sum(channel => channel.cpi_exposure?.eligible),
      associationEligible: sum(channel => channel.cpi_exposure?.associationEligible),
      detected: sum(channel => channel.cpi_exposure?.detected),
      tracked: sum(channel => channel.cpi_exposure?.tracked),
      seconds: sum(channel => channel.cpi_exposure?.seconds),
      associationSeconds: sum(channel => channel.cpi_exposure?.associationSeconds)});
    const groups = [];
    const mergeBands = (target, source) => {
      for (const [name, band] of Object.entries(source || {})) {
        const merged = target[name] ||= {...band, eligible: false, detected: false,
          tracked: false};
        merged.eligible ||= band.eligible === true;
        merged.detected ||= band.detected === true;
        merged.tracked ||= band.tracked === true;
      }
    };
    // Process a single chronological stream per aircraft. A later channel's
    // interval can bridge two earlier channel intervals; first-match merging
    // otherwise leaves duplicate groups and makes the denominator order-dependent.
    const passRows = channels.flatMap(channel => array(channel.passes)
      .filter(pass => pass?.hex && Number.isFinite(Number(pass.started_at)))
      .map(pass => ({channel, pass}))).sort((left, right) =>
      String(left.pass.hex).toLowerCase().localeCompare(String(right.pass.hex).toLowerCase()) ||
        Number(left.pass.started_at) - Number(right.pass.started_at));
    for (const {channel, pass} of passRows) {
      const start = Number(pass.started_at);
      const end = Number(pass.finalized_at) || start;
      let group = groups.at(-1);
      if (group?.hex !== String(pass.hex).toLowerCase() || start > group.end || end < group.start)
        group = null;
      if (!group) {
        group = {hex: String(pass.hex).toLowerCase(), start, end, detected: false,
          tracked: false, channels: {}, azimuth_bands: {},
          azimuth_elevation_bands: {}, receiver_slant_range_bands: {}};
        groups.push(group);
      }
      group.start = Math.min(group.start, start); group.end = Math.max(group.end, end);
      const channelResult = group.channels[channel.channel_key] ||= {eligible: true,
        detected: false, tracked: false, label: channel.display_channel};
      channelResult.detected ||= pass.detected === true;
      channelResult.tracked ||= pass.tracked === true;
      group.detected ||= pass.detected === true; group.tracked ||= pass.tracked === true;
      mergeBands(group.azimuth_bands, pass.azimuth_bands);
      mergeBands(group.azimuth_elevation_bands, pass.azimuth_elevation_bands);
      mergeBands(group.receiver_slant_range_bands, pass.receiver_slant_range_bands);
    }
    const labelByKey = Object.fromEntries(channels.map(channel =>
      [channel.channel_key, channel.display_channel]));
    const contribution = metric => {
      const only = Object.fromEntries(channels.map(channel => [channel.display_channel, 0]));
      let shared = 0, uncaught = 0;
      for (const pass of groups) {
        const caught = Object.entries(pass.channels).filter(([, value]) => value[metric])
          .map(([key]) => key);
        if (!caught.length) uncaught++;
        else if (caught.length > 1) shared++;
        else only[labelByKey[caught[0]]]++;
      }
      return {shared_by_multiple_channels: shared, only_by_channel: only,
        not_caught: uncaught};
    };
    const channelContribution = channels.map(channel => {
      const rowsForChannel = groups.map(pass => pass.channels[channel.channel_key]).filter(Boolean);
      const unique = metric => groups.filter(pass => pass.channels[channel.channel_key]?.[metric] &&
        Object.entries(pass.channels).every(([key, value]) =>
          key === channel.channel_key || !value[metric])).length;
      return {channel: channel.display_channel, eligible_passes: rowsForChannel.length,
        eligible_only_on_channel: groups.filter(pass => pass.channels[channel.channel_key] &&
          Object.keys(pass.channels).length === 1).length,
        detected_passes: rowsForChannel.filter(item => item.detected).length,
        tracked_passes: rowsForChannel.filter(item => item.tracked).length,
        unique_detection_contribution: unique('detected'),
        unique_tracking_contribution: unique('tracked'),
        leave_one_out_detection_loss: unique('detected'),
        leave_one_out_tracking_loss: unique('tracked')};
    });
    const summarizeBands = field => {
      const result = {};
      const cutoff = Date.now() - 24 * 60 * 60 * 1000;
      for (const pass of groups.filter(item => item.end >= cutoff))
        for (const [name, band] of Object.entries(pass[field] || {})) {
          if (!band.eligible) continue;
          const value = result[name] ||= {...band, eligible_passes: 0,
            detected_passes: 0, tracked_passes: 0};
          value.eligible_passes++;
          if (band.detected) value.detected_passes++;
          if (band.tracked) value.tracked_passes++;
        }
      for (const value of Object.values(result)) {
        value.detection_yield = value.eligible_passes ?
          value.detected_passes / value.eligible_passes : null;
        value.tracking_yield = value.eligible_passes ?
          value.tracked_passes / value.eligible_passes : null;
        delete value.eligible; delete value.detected; delete value.tracked;
      }
      return result;
    };
    const populations = channels.map(channel => channel.track_population || {});
    const populationBands = {};
    for (const population of populations)
      for (const [name, count] of Object.entries(population.similarity_bands || {}))
        populationBands[name] = (populationBands[name] || 0) + (Number(count) || 0);
    const population = {schema: 'vectorwarp-track-population-network-v1',
      scope: 'sum-of-node-channel-track-cohorts',
      retained_tracks: sum(channel => channel.track_population?.retained_tracks),
      adsb_associated_tracks: sum(channel => channel.track_population?.adsb_associated_tracks),
      unassociated_tracks: sum(channel => channel.track_population?.unassociated_tracks),
      empirical_reference_tracks: sum(channel => channel.track_population?.empirical_reference_tracks),
      similarity_bands: populationBands,
      aircraft_like_candidates: channels.flatMap(channel =>
        array(channel.track_population?.aircraft_like_candidates).map(candidate =>
          ({...candidate, channel: channel.display_channel, node: channel.node_label})))
        .sort((left, right) => (right.similarity?.score || 0) -
          (left.similarity?.score || 0)).slice(0, 50),
      channels: channels.map(channel => ({channel: channel.display_channel,
        node: channel.node_label, ...(channel.track_population || {})}))};
    const networkUnique = networkSummary?.system_wide_unique_passes;
    const uniqueEligible = Number.isFinite(Number(networkUnique?.eligible_adsb_passes)) ?
      Number(networkUnique.eligible_adsb_passes) : groups.length;
    const uniqueDetected = Number.isFinite(Number(networkUnique?.detection?.associated_passes)) ?
      Number(networkUnique.detection.associated_passes) : groups.filter(pass => pass.detected).length;
    const uniqueTracked = Number.isFinite(Number(networkUnique?.tracking?.associated_passes)) ?
      Number(networkUnique.tracking.associated_passes) : groups.filter(pass => pass.tracked).length;
    const unique = {scope: 'unique-aircraft-passes-caught-by-any-node-or-channel',
      aggregation: 'deduplicated-aircraft-pass-union',
      cross_channel_aircraft_deduplicated: true,
      eligible_adsb_passes: uniqueEligible,
      detection: {associated_passes: uniqueDetected,
        eligible_adsb_passes: uniqueEligible,
        yield: uniqueEligible ? uniqueDetected / uniqueEligible : null},
      tracking: {associated_passes: uniqueTracked,
        detected_passes: uniqueDetected,
        yield: uniqueDetected ? uniqueTracked / uniqueDetected : null,
        tracked_of_eligible_yield: uniqueEligible ? uniqueTracked / uniqueEligible : null},
      channel_contribution: {eligible_aircraft_passes: uniqueEligible,
        detection: contribution('detected'), tracking: contribution('tracked'),
        channels: channelContribution},
      directional_coverage: {azimuth_strata: {definition: 'receiver_true_azimuth_deg',
        bands: summarizeBands('azimuth_bands')}, azimuth_elevation_strata: {
        definition: 'receiver_true_azimuth_x_geometric_elevation',
        bands: summarizeBands('azimuth_elevation_bands')},
        receiver_slant_range_strata: {definition: 'receiver_to_aircraft_3d_slant_range_km',
          bands: summarizeBands('receiver_slant_range_bands')}}};
    const rm = window.VectorWarpRadarMetrics;
    const slantBandsUnion = unique.directional_coverage.receiver_slant_range_strata.bands;
    const rangeCurve = rm ? rm.computeRangeCurve(slantBandsUnion) : null;
    const aggregatedFalseRates = rm && channels.some(c => c.false_rates) ?
      rm.aggregateFalseRates(channels.map(c => c.false_rates)) : null;
    const aggregatedAccuracy = rm && channels.some(c => c.accuracy) ?
      rm.aggregateAccuracy(channels.map(c => c.accuracy)) : null;
    const aggregatedFrag = rm && channels.some(c => c.track_fragmentation_latency) ?
      rm.aggregateFragmentationAndLatency(channels.map(c => c.track_fragmentation_latency)) : null;
    const aggregatedRf = rm && channels.some(c => c.rf_health) ?
      rm.aggregateRfHealth(channels.map(c => c.rf_health)) : null;
    const aggregatedLeaderboard = rm && channels.some(c => c.range_leaderboard) ?
      rm.aggregateRangeLeaderboard(channels.map(c => ({channel: c.display_channel, range_leaderboard: c.range_leaderboard}))) : null;
    return {schema: 'vectorwarp-network-scorecard-v1', aggregate: true,
      stale_nodes: rows.filter(row => row.stale).map(row => row.node.label || row.node.id),
      missing_nodes: array(fleet?.nodes).filter(node => node.role !== 'coordinator' &&
        !rows.some(row => row.node.id === node.id)).map(node => node.label || node.id),
      network_node_count: new Set(channels.map(channel => channel.node_id)).size,
      updated_at: Math.max(0, ...channels.map(channel => Number(channel.updated_at) || 0)),
      timing_policy: rows[0].value?.timing_policy || 'provisional', illuminators: channels,
      false_rates: aggregatedFalseRates,
      accuracy: aggregatedAccuracy,
      track_fragmentation_latency: aggregatedFrag,
      rf_health: aggregatedRf,
      range_leaderboard: aggregatedLeaderboard,
      range_pd_curve: rangeCurve?.points?.length ? rangeCurve :
        (channels.find(c => c.range_pd_curve?.points?.length)?.range_pd_curve || rangeCurve),
      overall_association_statistics: {scope: 'all-node-channel-opportunities',
        eligible_adsb_passes: eligible,
        detection: {associated_passes: detected, eligible_adsb_passes: eligible,
          yield: eligible ? detected / eligible : null},
        tracking: {associated_passes: tracked, detected_passes: detected,
          yield: detected ? tracked / detected : null,
          tracked_of_eligible_yield: eligible ? tracked / eligible : null},
        timing: {exact_timed_aircraft_cpis: exact, audited_aircraft_cpis: audited,
          exact_fraction: audited ? exact / audited : null},
        cpi_exposure: exposure,
        measured_track_coverage: networkSummary?.measured_track_coverage ||
          window.VectorWarpMeasuredCoverage?.aggregate(coverageSources),
        track_population: population, unique_aircraft_passes: unique}};
  }

  function selectedLaneLabel() {
    if (window.vectorwarpIlluminatorContext?.enabled) {
      return typeof illuminatorDisplayScope === 'function' && illuminatorDisplayScope() !== 'selected' ?
        'primary' : (window.vectorwarpIlluminatorContext.id || 'primary');
    }
    return 'radar';
  }

  async function getAdsb() {
    return apiJson('/api/adsb/delay-doppler');
  }

  async function adsbHealth(config) {
    if (config?.truth?.adsb?.enabled !== true) return {enabled: false, online: null};
    try {
      return await apiJson('/api/adsb/status');
    } catch (_) {
      return {enabled: true, online: false};
    }
  }

  function channelCount(config) {
    const device = config?.capture?.device || {};
    const explicit = finite(device.channel_count);
    if (explicit !== null) return explicit;
    if (array(device.gain).length) return array(device.gain).length;
    const surveillance = array(device.surveillance_channels);
    if (surveillance.length) return new Set([
      finite(device.reference_channel) ?? 0, ...surveillance.map(Number)]).size;
    return null;
  }

  function rangeResolutionKm(config) {
    const sampleRate = finite(config?.capture?.fs);
    return sampleRate && sampleRate > 0 ? 299792458 / sampleRate / 1000 : null;
  }

  function card(value, label, tone = '') {
    return `<article class="metric-card ${tone}"><strong>${escapeHtml(value)}</strong><span>${escapeHtml(label)}</span></article>`;
  }

  function empty(title, detail, action = '') {
    return `<div class="view-empty"><strong>${escapeHtml(title)}</strong>${detail ? `<span>${escapeHtml(detail)}</span>` : ''}${action}</div>`;
  }

  // Polling views used to assign root.innerHTML on every frame. Besides making
  // mobile browsers visibly flash, that discards the focused table/scroll node
  // and any browser-managed state inside it. Reconcile the small HTML views in
  // place instead; plot views already keep a stable scaffold and use Plotly.react.
  function renderHtml(target, markup) {
    if (!target || target.innerHTML === markup) return;
    // Keep the lightweight non-DOM smoke-test fixture compatible.
    if (!document.createElement || !target.childNodes) {
      target.innerHTML = markup;
      return;
    }
    const template = document.createElement('template');
    template.innerHTML = markup;
    const patchChildren = (current, next) => {
      const oldChildren = Array.from(current.childNodes);
      const newChildren = Array.from(next.childNodes);
      for (let index = 0; index < newChildren.length; index++) {
        const oldChild = oldChildren[index];
        if (!oldChild) current.appendChild(newChildren[index].cloneNode(true));
        else {
          const patched = patchNode(oldChild, newChildren[index]);
          if (patched !== oldChild) current.replaceChild(patched, oldChild);
        }
      }
      while (current.childNodes.length > newChildren.length)
        current.removeChild(current.lastChild);
    };
    const patchNode = (current, next) => {
      if (current.nodeType !== next.nodeType ||
          (current.nodeType === 1 && current.tagName !== next.tagName))
        return next.cloneNode(true);
      if (current.nodeType === 3) {
        if (current.nodeValue !== next.nodeValue) current.nodeValue = next.nodeValue;
        return current;
      }
      if (current.nodeType !== 1) return current;
      // Expanded/collapsed details are user interface state, not server data.
      // Reapplying the markup's `open` attribute on every poll closed menus the
      // operator had opened (or reopened menus they had deliberately closed).
      const preserveDetailsOpen = current.tagName === 'DETAILS';
      for (const attribute of Array.from(current.attributes)) {
        if (preserveDetailsOpen && attribute.name === 'open') continue;
        if (!next.hasAttribute(attribute.name)) current.removeAttribute(attribute.name);
      }
      for (const attribute of Array.from(next.attributes)) {
        if (preserveDetailsOpen && attribute.name === 'open') continue;
        if (current.getAttribute(attribute.name) !== attribute.value)
          current.setAttribute(attribute.name, attribute.value);
      }
      patchChildren(current, next);
      return current;
    };
    patchChildren(target, template.content);
  }

  function renderDetail(markup) {
    renderHtml(document.getElementById('view-detail'), markup);
  }

  function table(headers, rows) {
    return `<div class="data-table-wrap" tabindex="0" role="region" aria-label="Data table"><table class="data-table"><thead><tr>${headers.map(item => `<th>${escapeHtml(item)}</th>`).join('')}</tr></thead><tbody>${rows.length ? rows.join('') : `<tr><td colspan="${headers.length}" class="table-empty">No current rows</td></tr>`}</tbody></table></div>`;
  }

  function detectionRows(data) {
    const delays = array(data?.delay);
    return delays.map((delay, index) => ({
      index,
      delay: finite(delay),
      doppler: finite(data?.doppler?.[index]),
      snr: finite(data?.snr?.[index]),
    }));
  }

  function trackRangeKm(value, config) {
    const bins = finite(value);
    const resolution = rangeResolutionKm(config);
    return bins === null || resolution === null ? null : bins * resolution;
  }

  function setupPlotScaffold(extraClass = '') {
    if (root.dataset.ready) return;
    root.innerHTML = `<div class="insight-stats" id="view-summary"></div><section class="insight-content ${extraClass}"><div class="panel insight-plot-card"><div class="visualization insight-plot" id="data"></div></div><div id="view-detail"></div></section>`;
    root.dataset.ready = 'true';
    addRecordingControl();
    addFullscreenControl();
  }

  function setupLocationMapScaffold() {
    if (root.dataset.ready) return;
    root.innerHTML = `<section class="insight-content insight-content-wide location-map-layout"><div class="panel insight-plot-card location-map-panel"><div class="visualization insight-plot" id="data"></div><div class="location-map-drawers"><details class="location-map-sidebar location-map-controls"><summary aria-label="Map controls"><span class="map-sidebar-icon" aria-hidden="true"><svg viewBox="0 0 24 24"><circle cx="12" cy="12" r="3"></circle><path d="M19.4 15a1.7 1.7 0 0 0 .34 1.88l.06.06-2.83 2.83-.06-.06A1.7 1.7 0 0 0 15 19.4a1.7 1.7 0 0 0-1 .6 1.7 1.7 0 0 0-.4 1.1V21h-4v-.1A1.7 1.7 0 0 0 8.6 19.4a1.7 1.7 0 0 0-1.88.34l-.06.06-2.83-2.83.06-.06A1.7 1.7 0 0 0 4.6 15a1.7 1.7 0 0 0-.6-1 1.7 1.7 0 0 0-1.1-.4H3v-4h.1A1.7 1.7 0 0 0 4.6 8.6a1.7 1.7 0 0 0-.34-1.88l-.06-.06 2.83-2.83.06.06A1.7 1.7 0 0 0 9 4.6a1.7 1.7 0 0 0 1-.6 1.7 1.7 0 0 0 .4-1.1V3h4v.1A1.7 1.7 0 0 0 15.4 4.6a1.7 1.7 0 0 0 1.88-.34l.06-.06 2.83 2.83-.06.06A1.7 1.7 0 0 0 19.4 9c.13.38.35.72.64 1 .3.27.68.41 1.08.4H21v4h-.1a1.7 1.7 0 0 0-1.5.6Z"></path></svg></span><span class="map-sidebar-title">Options</span><span class="map-sidebar-selected">Map layers</span></summary><div class="location-map-sidebar-body"><div class="map-controls-body"><label class="map-coverage-filter"><span>Background</span><select id="map-background-mode" title="Local aerial imagery uses installed offline packs."><option value="aerial">Aerial imagery + roads</option><option value="street">Street map + terrain</option></select></label><label class="map-coverage-filter"><span>Radar ellipses</span><select id="radar-map-overlay-mode" title="Display only; radar association continues when ellipses are hidden."><option value="off">Hidden</option><option value="all">Show confirmed tracks</option></select></label><label class="map-coverage-filter"><span>ADS-B aircraft</span><select id="adsb-map-filter-mode" title="Map display filter; ingestion and statistics are unchanged."><option value="all">All aircraft</option><option value="tracked">Radar tracked</option><option value="none">None</option></select></label><label class="map-auto-select"><input type="checkbox" id="show-radar-coverage-on-map" title="Confirmed track sectors; gaps mean no evidence."><span><strong>24 h observed radar reach</strong></span></label><label class="map-coverage-filter"><span>Coverage altitude</span><select id="radar-coverage-altitude"><option value="all">All altitudes</option><option value="low">0–10,000 ft</option><option value="medium">10–20,000 ft</option><option value="high">20–30,000 ft</option><option value="very_high">30–40,000 ft</option><option value="extreme">40,000+ ft</option></select></label><label class="map-auto-select"><input type="checkbox" id="auto-select-radar-aircraft" title="Keep the current radar-associated aircraft selected."><span><strong>Auto-select radar matches</strong></span></label><label class="map-auto-select"><input type="checkbox" id="show-fusion-envelopes"><span><strong>Diagnostic position envelopes</strong></span></label><div class="aircraft-altitude-legend" aria-label="Aircraft altitude colors"><strong>Altitude</strong><span class="aircraft-altitude-gradient"></span><span>Ground</span><span>0</span><span>10k</span><span>20k</span><span>30k</span><span>40k+ ft</span></div></div><div class="insight-stats" id="view-summary"></div><div id="view-detail"></div></div></details><details class="location-map-sidebar location-aircraft-sidebar"><summary aria-label="Aircraft details"><span class="map-sidebar-icon" aria-hidden="true"><svg viewBox="0 0 24 24"><path d="M2 14v-2l8-3V3c0-1.1.9-2 2-2s2 .9 2 2v6l8 3v2l-8-1v5l3 2v2l-5-1-5 1v-2l3-2v-5l-8 1Z"></path></svg></span><span class="map-sidebar-title">Aircraft</span><span class="map-sidebar-selected" id="map-sidebar-selected">Select a plane</span></summary><div class="location-map-sidebar-body"><div id="selected-aircraft-detail" aria-live="polite"></div></div></details></div></div></section>`;
    root.dataset.ready = 'true';
    const controlsDrawer = root.querySelector?.('.location-map-controls');
    const aircraftDrawer = root.querySelector?.('.location-aircraft-sidebar');
    if (controlsDrawer) controlsDrawer.open = !window.matchMedia?.('(max-width:760px)')?.matches;
    if (aircraftDrawer) aircraftDrawer.open = false;
    [controlsDrawer, aircraftDrawer].forEach(drawer => drawer?.addEventListener?.('toggle', () => {
      if (!drawer.open) return;
      const other = drawer === controlsDrawer ? aircraftDrawer : controlsDrawer;
      if (other) other.open = false;
    }));
    const radarOverlayMode = document.getElementById('radar-map-overlay-mode');
    const adsbFilterMode = document.getElementById('adsb-map-filter-mode');
    const backgroundMode = document.getElementById('map-background-mode');
    const showCoverage = document.getElementById('show-radar-coverage-on-map');
    const showEnvelopes = document.getElementById('show-fusion-envelopes');
    if (showEnvelopes) showEnvelopes.checked = showFusionEnvelopes;
    showEnvelopes?.addEventListener?.('change', () => {
      showFusionEnvelopes = showEnvelopes.checked;
      renderLocations().catch(error => { window.blah2ViewLastError = error?.message || String(error); });
    });
    const coverageAltitude = document.getElementById('radar-coverage-altitude');
    const autoSelect = document.getElementById('auto-select-radar-aircraft');
    const syncTrackControls = () => {
      if (radarOverlayMode) radarOverlayMode.value = showRadarTracksOnMap ? 'all' : 'off';
      if (adsbFilterMode) adsbFilterMode.value = adsbMapFilterMode;
      if (showCoverage) showCoverage.checked = showRadarCoverageOnMap;
      if (coverageAltitude) {
        coverageAltitude.value = radarCoverageAltitudeBand;
        coverageAltitude.disabled = !showRadarCoverageOnMap;
      }
      if (autoSelect) {
        autoSelect.checked = autoSelectRadarAircraft;
        autoSelect.disabled = false;
        autoSelect.closest?.('label')?.classList?.remove('disabled');
      }
    };
    syncTrackControls();
    if (backgroundMode) backgroundMode.value = mapBackgroundMode;
    backgroundMode?.addEventListener?.('change', () => {
      mapBackgroundMode = backgroundMode.value === 'street' ? 'street' : 'aerial';
      try { localStorage.setItem('vectorwarp-map-background-mode', mapBackgroundMode); }
      catch (_) { /* Persistence is optional. */ }
      syncMapBackground(document.getElementById('data')?._vectorwarpMap);
    });
    radarOverlayMode?.addEventListener?.('change', () => {
      showRadarTracksOnMap = radarOverlayMode.value === 'all';
      try {
        localStorage.setItem('vectorwarp-show-radar-tracks-on-map', String(showRadarTracksOnMap));
      }
      catch (_) { /* Persistence is optional. */ }
      syncTrackControls();
      renderLocations().catch(error => { window.blah2ViewLastError = error?.message || String(error); });
    });
    adsbFilterMode?.addEventListener?.('change', () => {
      adsbMapFilterMode = ['all', 'tracked', 'none'].includes(adsbFilterMode.value) ?
        adsbFilterMode.value : 'all';
      try { localStorage.setItem('vectorwarp-adsb-map-filter-mode', adsbMapFilterMode); }
      catch (_) { /* Persistence is optional. */ }
      syncTrackControls();
      renderLocations().catch(error => { window.blah2ViewLastError = error?.message || String(error); });
    });
    showCoverage?.addEventListener?.('change', () => {
      showRadarCoverageOnMap = showCoverage.checked;
      try { localStorage.setItem('vectorwarp-show-radar-coverage-on-map', String(showRadarCoverageOnMap)); }
      catch (_) { /* Persistence is optional. */ }
      syncTrackControls();
      renderLocations().catch(error => { window.blah2ViewLastError = error?.message || String(error); });
    });
    coverageAltitude?.addEventListener?.('change', () => {
      radarCoverageAltitudeBand = coverageAltitude.value || 'all';
      try { localStorage.setItem('vectorwarp-radar-coverage-altitude', radarCoverageAltitudeBand); }
      catch (_) { /* Persistence is optional. */ }
      renderLocations().catch(error => { window.blah2ViewLastError = error?.message || String(error); });
    });
    if (autoSelect) {
      autoSelect.addEventListener?.('change', () => {
        autoSelectRadarAircraft = autoSelect.checked;
        try { localStorage.setItem('vectorwarp-auto-select-radar-aircraft', String(autoSelectRadarAircraft)); }
        catch (_) { /* Persistence is optional. */ }
        const layer = document.querySelector?.('.location-aircraft-layer');
        const rows = layer?._aircraftSnapshot || [];
        selectedAircraftId = selectRadarAssociatedAircraft(selectedAircraftId, rows, autoSelectRadarAircraft);
        selectedAircraftSnapshot = rows.find(row => aircraftIdentity(row) === selectedAircraftId) || selectedAircraftSnapshot;
        renderSelectedAircraftCard(rows);
        layer?._updatePositions?.(true);
      });
    }
    addRecordingControl();
    addFullscreenControl();
  }

  async function emptyPlot(message, layout = {}) {
    await Plotly.react('data', [], {...plotBase, ...layout, annotations: [{
      text: message, showarrow: false, font: {color: '#ac9e94', size: 16}
    }]}, plotConfig);
  }

  async function renderOverview() {
    const context = await getLaneContext();
    const fleet = await readInsightFleet();
    const allNodes = fleet.nodes.length > 1 && isNodeAllActive(fleet);
    const activeNodeId = currentNode();
    const targetNodes = allNodes ? fleet.nodes :
      fleet.nodes.filter(node => node.id === activeNodeId || (activeNodeId === 'local' && node.local));
    const effectiveNodes = targetNodes.length ? targetNodes : fleet.nodes.slice(0, 1);
    const channels = allNodes ? fleet.channels :
      fleet.channels.filter(channel => effectiveNodes.some(node => node.id === channel.nodeId));
    const aggregate = (allNodes || laneScope() === 'aggregate') && channels.length > 0;
    const statusRows = await Promise.all(fleet.nodes.map(async node => {
      try {
        return {node, status: await nodeJson(node, '/api/system/status?summary=1',
          {freshMs: 0, awaitFresh: true})};
      } catch (_) { return {node, status: null}; }
    }));
    const [config, timing, detectionsByLane] = await Promise.all([
      getConfig(), apiJson('/api/timing'),
      aggregate && channels.length > 1 ?
        readChannelProducts(channels, '/api/detection').then(rows => rows.map(row => row.value)) :
        apiJson('/api/detection').then(value => [value])]);
    const trackersByLane = aggregate && channels.length > 1 ?
      await readChannelProducts(channels, '/api/tracker').then(rows => rows.map(row => row.value)) :
      await apiJson('/api/tracker').then(value => [value]);
    const detection = detectionsByLane[0] || {};
    const tracker = trackersByLane[0] || {};
    const adsb = await adsbHealth(config);
    const detections = detectionsByLane.flatMap(detectionRows);
    const tracks = trackersByLane.flatMap(value => confirmedTracks(value?.data));
    const strongest = [...detections].sort((left, right) => (right.snr ?? -Infinity) - (left.snr ?? -Infinity))[0];
    const hop = finite(config?.process?.data?.cpi) === null ? null : config.process.data.cpi * 1000;
    const load = hop && finite(timing?.cpi) !== null ? timing.cpi / hop * 100 : null;
    const health = healthSnapshot(config, timing, tracker, adsb, detection);
    const nodeCards = statusRows.map(({node, status}) => {
      const nodeChannels = fleet.channels.filter(channel => channel.nodeId === node.id).length;
      const processor = status?.processor?.state || status?.processor?.input || 'unknown';
      return `<article class="health-row"><span class="health-indicator ${status?.radar === 'receiving' ? 'good' : status ? 'warning' : 'bad'}"></span><div><strong>${escapeHtml(node.label)}</strong><small>${nodeChannels} channel${nodeChannels === 1 ? '' : 's'} · ${escapeHtml(processor)}</small></div><b>${escapeHtml(status?.radar || 'Unavailable')}</b></article>`;
    }).join('');
    const scopeLabel = !allNodes && effectiveNodes[0] && fleet.nodes.length > 1 ?
      `${effectiveNodes[0].label} pipeline health` : 'All-lane pipeline health';
    renderHtml(root, `<div class="insight-stats insight-stats-four">
      ${card(detections.length, aggregate && channels.length > 1 ? `Detections across ${channels.length} channels` : `${selectedLaneLabel()} detections in latest CPI`)}
      ${card(tracks.length, aggregate && allNodes ? `Radar tracks across ${effectiveNodes.length} nodes` : `${selectedLaneLabel()} radar tracks`)}
      ${card(strongest ? `${number(strongest.snr, 1)} dB` : 'None', 'Strongest detection')}
      ${card(load === null ? '—' : `${number(load, 0)}%`, 'Load', load > 100 ? 'bad' : load > 80 ? 'warning' : 'good')}
    </div><div class="overview-grid controller-overview-grid">
      <section class="overview-health"><header><div><h2>${escapeHtml(scopeLabel)}</h2></div><span class="state-pill ${health.overallTone === 'good' ? 'active' : health.overallTone === 'warning' ? 'coasting' : ''}">${escapeHtml(health.overall)}</span></header><div class="health-list">${health.rows}</div><a class="button-link" href="/display/diagnostics?view=health">Open diagnostics</a></section>
      <section class="overview-health"><header><div><h2>Local node fleet</h2></div><span class="state-pill active">${statusRows.filter(row => row.status).length}/${statusRows.length} online</span></header><div class="health-list">${nodeCards}</div></section>
    </div>`);
    setState(`Updated ${timeLabel(timing?.timestamp)}`, health.overallTone);
  }

  async function renderDetections() {
    const fleet = await readInsightFleet();
    const allMode = (fleet.channels.length > 1 || fleet.nodes.length > 1) && isChannelAllActive(fleet);
    if (allMode) {
      const results = await readChannelProducts(fleet.channels, '/api/detection');
      const multipleNodes = fleet.nodes.length > 1;
      const rows = results.flatMap(({channel, value}) => {
        const label = channelDisplayName(channel, multipleNodes);
        return detectionRows(value).map(item => ({...item, channelLabel: label, timestamp: value?.timestamp}));
      }).sort((left, right) => (right.snr ?? -Infinity) - (left.snr ?? -Infinity));
      const latestStamp = results.reduce((best, item) => Math.max(best, finite(item.value?.timestamp) ?? 0), 0) || null;
      const strongest = rows[0];
      const body = rows.map((item, idx) => `<tr><td>${idx + 1}</td><td>${escapeHtml(item.channelLabel)}</td><td>${number(item.delay, 2)}</td><td>${number(item.doppler, 1)}</td><td>${number(item.snr, 1)}</td></tr>`);
      renderHtml(root, `<div class="insight-stats">${card(rows.length, `Latest CPI (${results.length} channels)`)}${card(strongest ? `${number(strongest.snr, 1)} dB` : 'None', 'Strongest return')}</div>${rows.length ? table(['#', 'Node / Channel', 'Bistatic range (km)', 'Doppler (Hz)', 'SNR (dB)'], body) : empty('No detections', '')}`);
      setState(`All channels · Frame ${timeLabel(latestStamp)}`, 'good');
      return;
    }
    const detection = await apiJson('/api/detection');
    const rows = detectionRows(detection).sort((left, right) => (right.snr ?? -Infinity) - (left.snr ?? -Infinity));
    const strongest = rows[0];
    const body = rows.map(item => `<tr><td>${item.index + 1}</td><td>${number(item.delay, 2)}</td><td>${number(item.doppler, 1)}</td><td>${number(item.snr, 1)}</td></tr>`);
    renderHtml(root, `<div class="insight-stats">${card(rows.length, 'Latest CPI')}${card(strongest ? `${number(strongest.snr, 1)} dB` : 'None', 'Strongest return')}</div>${rows.length ? table(['#', 'Bistatic range (km)', 'Doppler (Hz)', 'SNR (dB)'], body) : empty('No detections', '')}`);
    setState(`Frame ${timeLabel(detection?.timestamp)}`, 'good');
  }

  function healthRow(name, value, detail, tone) {
    return `<article class="health-row"><span class="health-indicator ${tone}"></span><div><strong>${escapeHtml(name)}</strong>${detail ? `<small>${escapeHtml(detail)}</small>` : ''}</div><b>${escapeHtml(value)}</b></article>`;
  }

  function healthSnapshot(config, timing, tracker, adsb, detection = null) {
    const configuredCpi = finite(config?.process?.data?.cpi);
    const hop = configuredCpi === null ? null : configuredCpi * 1000;
    const processMs = finite(timing?.cpi);
    const load = processMs !== null && hop > 0 ? processMs / hop * 100 : null;
    const backlog = finite(timing?.capture_backlog_ms);
    const frameAge = finite(timing?.frame_age_ms);
    const presentationDelay = finite(timing?.presentation_delay_ms) ?? 0;
    const ageMs = finite(timing?.frame_excess_age_ms) ?? (frameAge !== null ?
      Math.max(0, frameAge - presentationDelay) :
      (finite(timing?.timestamp) === null ? null :
        Math.max(0, Date.now() - timing.timestamp - presentationDelay)));
    const freshLimit = Math.max(2500, (hop ?? 0) * 3);
    const freshnessTone = ageMs === null || ageMs > 10000 ? 'bad' : ageMs > freshLimit ? 'warning' : 'good';
    // Finishing inside the configured CPI is healthy. Backlog growth is the
    // stronger signal of sustained overload; do not alarm on normal 420–455 ms
    // GPU processing within a 500 ms cadence.
    const loadTone = load === null ? 'neutral' : load > 120 ? 'bad' : load > 100 ? 'warning' : 'good';
    const backlogTone = backlog === null || hop === null ? 'neutral' :
      backlog > hop * 2 ? 'bad' : backlog > hop * 1.25 ? 'warning' : 'good';
    const trackerEnabled = config?.process?.tracker?.enable === true;
    const trackerTone = trackerEnabled ? (tracker ? 'good' : 'bad') : 'neutral';
    const adsbTone = !adsb.enabled ? 'neutral' : adsb.online ? 'good' : 'bad';
    const tones = [freshnessTone, loadTone, backlogTone, trackerTone];
    if (adsb.enabled) tones.push(adsbTone);
    const overall = tones.includes('bad') ? 'Attention needed' : tones.includes('warning') ? 'Monitor' : 'Healthy';
    const overallTone = tones.includes('bad') ? 'bad' : tones.includes('warning') ? 'warning' : 'good';
    const frameDetail = [hop === null ? '' : `${number(hop, 0)} ms cadence`,
      presentationDelay > 0 ? `${number(presentationDelay / 1000, 1)} s aligned hold` : '']
      .filter(Boolean).join(' · ');
    const backlogDetail = backlog === null || !(hop > 0) ? '' : `${number(backlog / hop, 2)} CPI queued`;
    const tbd = config?.process?.detection?.track_before_detect || {};
    const fp = detection?.fixed_publication;
    let plan = null;
    try { plan = JSON.parse(tracker?.resolved_product_plan || detection?.resolved_product_plan || 'null'); } catch (_) {}
    const coherentActive = Boolean(fp) || plan?.['coherentIntegration.enabled'] === true ||
      tracker?.detector_integration?.coherent_qualification?.available === true ||
      (tbd.enable === true && tbd.phase_coherent === true);
    const depth = tbd.enable === true ? (tbd.max_cpis ?? 8) : (config?.process?.detection?.integration_cpis ?? 1);
    const accumulationValue = coherentActive ? 'Phase-coherent' :
      tbd.enable === true ? `${depth}-CPI power TBD` : depth > 1 ? `${depth}-CPI power` : 'Single CPI';
    const accumulationDetail = coherentActive ? (fp ?
      `${depth}-CPI TBD · ${fp.available_cpis ?? 0} CPIs ready · ${fp.exclusion_reason === 'none' ? 'active' : fp.exclusion_reason}` :
      `${depth}-CPI track-before-detect`) : '';
    const rows = healthRow('Radar frames', ageMs === null ? 'Unavailable' : ageMs < 1000 ? 'Live' : `${number(ageMs / 1000, 1)} s late`, frameDetail, freshnessTone) +
      healthRow('Processing load', load === null ? 'Unavailable' : `${number(load, 0)}%`, processMs === null ? '' : `${number(processMs, 1)} / ${number(hop, 1)} ms`, loadTone) +
      healthRow('Capture backlog', backlog === null ? 'Unavailable' : `${number(backlog, 1)} ms`, backlogDetail, backlogTone) +
      healthRow('Tracking', trackerEnabled ? 'Enabled' : 'Disabled', trackerEnabled ? `${integer(tracker?.n ?? 0)} track candidates` : 'Optional processing is off', trackerTone) +
      healthRow('Accumulation', accumulationValue, accumulationDetail, coherentActive ? 'good' : 'neutral') +
      healthRow('ADS-B', adsb.disabledForReplay ? 'Not replayed' : !adsb.enabled ? 'Disabled' : adsb.online ? 'Online' : 'Offline', adsb.enabled ? 'Comparison only' : '', adsbTone);
    return {hop, processMs, load, backlog, overall, overallTone, rows};
  }

  async function renderHealth() {
    const fleet = await readInsightFleet();
    const allNodes = fleet.nodes.length > 1 && isNodeAllActive(fleet);
    if (allNodes) {
      const nodeRows = await Promise.all(fleet.nodes.map(async node => {
        try {
          const [config, timing, tracker] = await Promise.all([
            nodeJson(node, '/api/runtime/config'),
            nodeJson(node, '/api/timing?presentation=aligned', {freshMs: 0, awaitFresh: true}),
            nodeJson(node, '/api/tracker?presentation=aligned', {freshMs: 0, awaitFresh: true}).catch(() => null)
          ]);
          const adsb = {enabled: config?.truth?.adsb?.enabled === true, online: true};
          const health = healthSnapshot(config, timing, tracker, adsb, null);
          return {node, config, timing, tracker, health, error: null};
        } catch (error) {
          return {node, config: null, timing: null, tracker: null,
            health: {overall: 'Unavailable', overallTone: 'bad', load: null, rows: ''},
            error: error?.message || 'Unavailable'};
        }
      }));
      const tones = nodeRows.map(row => row.health.overallTone);
      const overallTone = tones.includes('bad') ? 'bad' : tones.includes('warning') ? 'warning' : 'good';
      const overall = overallTone === 'bad' ? 'Attention needed' : overallTone === 'warning' ? 'Monitor' : 'Healthy';
      const online = nodeRows.filter(row => !row.error).length;
      const peakLoad = nodeRows.reduce((best, row) => Math.max(best, finite(row.health.load) ?? -Infinity), -Infinity);
      const totalChannels = fleet.channels.length || nodeRows.reduce((sum, row) => sum + (channelCount(row.config) || 0), 0);
      const cardsHtml = nodeRows.map(({node, config, timing, health, error}) => error ?
        `<section class="info-card"><div class="multi-node-card-header"><h2>${escapeHtml(node.label)}</h2><span class="state-pill">Unavailable</span></div><p>${escapeHtml(error)}</p></section>` :
        `<section class="info-card"><div class="multi-node-card-header"><h2>${escapeHtml(node.label)}</h2><span class="state-pill ${health.overallTone === 'good' ? 'active' : health.overallTone === 'warning' ? 'coasting' : ''}">${escapeHtml(health.overall)}</span></div><div class="health-list">${health.rows}${healthRow('Uptime', timing?.uptime_s === undefined ? '—' : `${number(timing.uptime_s / 3600, 1)} h`, `${channelCount(config) ?? '—'} inputs`, 'neutral')}</div></section>`
      ).join('');
      const latestStamp = nodeRows.reduce((best, row) => Math.max(best, finite(row.timing?.timestamp) ?? 0), 0) || null;
      renderHtml(root, `<div class="insight-stats" aria-label="All-node pipeline health">${card(overall, 'Fleet state', overallTone)}${card(`${online}/${nodeRows.length}`, 'Nodes online', online === nodeRows.length ? 'good' : 'warning')}${card(Number.isFinite(peakLoad) ? `${number(peakLoad, 0)}%` : '—', 'Peak load', peakLoad > 120 ? 'bad' : peakLoad > 100 ? 'warning' : 'good')}${card(totalChannels, 'Channels')}</div><div class="multi-node-card-grid">${cardsHtml}</div>`);
      setState(`All nodes · Updated ${timeLabel(latestStamp)}`, overallTone);
      return;
    }
    const [config, timing, tracker, detection] = await Promise.all([
      getConfig(), apiJson('/api/timing'), apiJson('/api/tracker'),
      apiJson('/api/detection').catch(() => null)]);
    const adsb = await adsbHealth(config);
    const health = healthSnapshot(config, timing, tracker, adsb, detection);
    const stages = Object.entries(timing || {}).filter(([key, value]) => typeof value === 'number' && finite(value) !== null && !['timestamp', 'nCpi', 'uptime_s', 'uptime_days', 'cpi_data_ms', 'cpi_hop_ms', 'cpi_overlap_fraction', 'capture_backlog_ms', 'cpi'].includes(key)).sort((left, right) => Number(right[1]) - Number(left[1]));
    renderHtml(root, `<div class="insight-stats" aria-label="All-channel pipeline health" title="Health, timing, backlog, and load cover all channels.">${card(health.overall, 'Overall state', health.overallTone)}${card(health.load === null ? '—' : `${number(health.load, 0)}%`, 'Load', health.load > 120 ? 'bad' : health.load > 100 ? 'warning' : 'good')}${card(`${channelCount(config) ?? '—'}`, 'Channels')}${card(timing?.uptime_s === undefined ? '—' : `${number(timing.uptime_s / 3600, 1)} h`, 'Uptime')}</div><div class="health-grid"><section class="health-list">${health.rows}${healthRow('Detection', config?.process?.detection?.enable === false ? 'Disabled' : 'Enabled', '', config?.process?.detection?.enable === false ? 'neutral' : 'good')}</section><section class="info-card"><h2>Stage times</h2>${table(['Stage', 'Latest time (ms)'], stages.map(([name, value]) => `<tr><td>${escapeHtml(humanize(name))}</td><td>${number(value, 2)}</td></tr>`))}</section></div>`);
    setState(`Updated ${timeLabel(timing?.timestamp)}`, health.overallTone);
  }

  let activityHistory = [];
  let activityChannel = null;
  function loadActivityHistory(id) {
    activityChannel = id;
    try { activityHistory = JSON.parse(sessionStorage.getItem(
      `vectorwarp-confirmed-activity-history:${currentNode()}:${id}`) || '[]')
      .filter(item => Date.now() - item.time < 3600000); } catch (_) { activityHistory = []; }
  }

  async function renderActivity() {
    setupPlotScaffold();
    const fleet = await readInsightFleet();
    const allMode = (fleet.channels.length > 1 || fleet.nodes.length > 1) && isChannelAllActive(fleet);
    let rows = [];
    let confirmedTrackCount = 0;
    let timestamp = Date.now();
    let load = null;
    let channel = selectedLaneLabel();
    let noteText = `Channel · ${selectedLaneLabel()}`;
    if (allMode) {
      const [detResults, obsResults, localCfg, localTiming] = await Promise.all([
        readChannelProducts(fleet.channels, '/api/detection'),
        Promise.all(fleet.nodes.map(node => nodeJson(node, '/api/radar/observations',
          {freshMs: 0, staleMs: 0, awaitFresh: true, storage: null}).catch(() => null))),
        localJson('/api/runtime/config').catch(() => null),
        localJson('/api/timing?presentation=aligned', {freshMs: 0, awaitFresh: true}).catch(() => null)
      ]);
      rows = detResults.flatMap(entry => detectionRows(entry.value));
      confirmedTrackCount = obsResults.flatMap(bundle => array(bundle?.channels))
        .flatMap(ch => confirmedTracks(ch?.tracks?.data)).length;
      const latestDet = detResults.reduce((best, entry) => Math.max(best, finite(entry.value?.timestamp) ?? 0), 0);
      timestamp = latestDet || Date.now();
      const hop = finite(localCfg?.process?.data?.cpi) === null ? null : localCfg.process.data.cpi * 1000;
      load = hop && finite(localTiming?.cpi) !== null ? localTiming.cpi / hop * 100 : null;
      channel = '__all__';
      noteText = `Fusion / All · ${fleet.channels.length} channels across ${fleet.nodes.length} node${fleet.nodes.length === 1 ? '' : 's'}`;
    } else {
      const [config, detection, tracker, timing] = await Promise.all([getConfig(), apiJson('/api/detection'), apiJson('/api/tracker'), apiJson('/api/timing')]);
      rows = detectionRows(detection);
      confirmedTrackCount = confirmedTracks(tracker?.data).length;
      timestamp = finite(detection?.timestamp) ?? Date.now();
      const hop = finite(config?.process?.data?.cpi) === null ? null : config.process.data.cpi * 1000;
      load = hop && finite(timing?.cpi) !== null ? timing.cpi / hop * 100 : null;
    }
    if (activityChannel !== channel) loadActivityHistory(channel);
    if (!activityHistory.length || activityHistory[activityHistory.length - 1].time !== timestamp) {
      activityHistory.push({time: timestamp, detections: rows.length, tracks: confirmedTrackCount, snr: rows.reduce((best, item) => Math.max(best, item.snr ?? -Infinity), -Infinity), load});
      activityHistory = activityHistory.slice(-300);
      try { sessionStorage.setItem(`vectorwarp-confirmed-activity-history:${currentNode()}:${channel}`,
        JSON.stringify(activityHistory)); } catch (_) { /* Storage is optional. */ }
    }
    const latest = activityHistory[activityHistory.length - 1] || {};
    renderHtml(document.getElementById('view-summary'), `${card(latest.detections ?? 0, 'Latest detections')}${card(latest.tracks ?? 0, 'Radar tracks')}${card(Number.isFinite(latest.snr) ? `${number(latest.snr, 1)} dB` : 'None', 'Strongest return')}${card(activityHistory.length, 'Samples this browser session')}`);
    renderDetail(`<div class="view-note" title="Detection and track history is collected in this browser tab. Processing load covers all channels.">${escapeHtml(noteText)}</div>`);
    const x = activityHistory.map(item => new Date(item.time));
    const traces = [
      {x, y: activityHistory.map(item => item.detections), name: 'Detections', type: 'scatter', mode: 'lines', line: {color: radarVisualSemantics.colors.detection, width: 2}, yaxis: 'y'},
      {x, y: activityHistory.map(item => item.tracks), name: 'Radar tracks', type: 'scatter', mode: 'lines', line: {color: radarVisualSemantics.colors.track, width: 2}, yaxis: 'y'},
      {x, y: activityHistory.map(item => Number.isFinite(item.snr) ? item.snr : null), name: 'Strongest SNR', type: 'scatter', mode: 'lines', line: {color: colors[2], width: 2}, yaxis: 'y2'},
      {x, y: activityHistory.map(item => item.load), name: 'Processing load', type: 'scatter', mode: 'lines', line: {color: colors[3], width: 2}, yaxis: 'y3'}
    ];
    const compact = typeof window !== 'undefined' && window.innerWidth <= 600;
    await Plotly.react('data', traces, {...plotBase,
      margin: compact ? {l: 55, r: 18, t: 42, b: 46} : {l: 72, r: 45, t: 34, b: 55},
      legend: {...plotBase.legend, font: {size: compact ? 10 : 14}},
      xaxis: {gridcolor: '#47362e', tickformat: compact ? '%H:%M:%S' : undefined,
        nticks: compact ? 4 : undefined, tickangle: 0, automargin: true},
      yaxis: {title: 'Count', domain: [.7, 1], rangemode: 'tozero', gridcolor: '#47362e'},
      yaxis2: {title: 'SNR (dB)', domain: [.35, .62], gridcolor: '#47362e'},
      yaxis3: {title: 'Load (%)', domain: [0, .27], rangemode: 'tozero', gridcolor: '#47362e'}}, plotConfig);
    setState(`Collecting · ${timeLabel(timestamp)}`, 'good');
  }

  function siteOffset(origin, point) {
    const latitude = (finite(origin?.latitude) + finite(point?.latitude)) / 2 * Math.PI / 180;
    return {x: (point.longitude - origin.longitude) * 111.32 * Math.cos(latitude), y: (point.latitude - origin.latitude) * 110.574};
  }

  function ellipse(centerX, centerY, focusDistance, excess, heading) {
    const a = (focusDistance + excess) / 2;
    const c = focusDistance / 2;
    const b = Math.sqrt(Math.max(0, a * a - c * c));
    const x = [], y = [];
    for (let index = 0; index <= 180; index++) {
      const angle = index * Math.PI * 2 / 180;
      const along = a * Math.cos(angle);
      const across = b * Math.sin(angle);
      x.push(centerX + along * Math.cos(heading) - across * Math.sin(heading));
      y.push(centerY + along * Math.sin(heading) + across * Math.cos(heading));
    }
    return {x, y};
  }

  function localPathToCoordinates(origin, path) {
    const latitudeScale = 110.574;
    const longitudeScale = 111.32 * Math.cos(finite(origin.latitude) * Math.PI / 180);
    return {
      latitude: path.y.map(value => origin.latitude + value / latitudeScale),
      longitude: path.x.map(value => origin.longitude + value / longitudeScale)
    };
  }

  let locationMapViewport = null;
  let selectedAircraftId = null;
  let selectedAircraftSnapshot = null;
  let autoSelectRadarAircraft = false;
  let showRadarTracksOnMap = true;
  let adsbMapFilterMode = 'all';
  let showRadarCoverageOnMap = true;
  let showFusionEnvelopes = new URLSearchParams(window.location.search).get('fusion_diagnostics') === '1';
  let radarCoverageAltitudeBand = 'all';
  let mapBackgroundMode = 'aerial';
  try { autoSelectRadarAircraft = localStorage.getItem('vectorwarp-auto-select-radar-aircraft') === 'true'; }
  catch (_) { /* Persistence is optional. */ }
  try {
    const defaultsVersion = localStorage.getItem('vectorwarp-map-display-defaults');
    if (defaultsVersion === 'show-all-v1') {
      showRadarTracksOnMap = localStorage.getItem('vectorwarp-show-radar-tracks-on-map') !== 'false';
      const savedAircraftFilter = localStorage.getItem('vectorwarp-adsb-map-filter-mode');
      adsbMapFilterMode = ['all', 'tracked', 'none'].includes(savedAircraftFilter) ?
        savedAircraftFilter : 'all';
    } else {
      // Replace the earlier opt-in defaults once. Subsequent choices remain
      // personal browser preferences.
      showRadarTracksOnMap = true;
      adsbMapFilterMode = 'all';
      localStorage.setItem('vectorwarp-show-radar-tracks-on-map', 'true');
      localStorage.setItem('vectorwarp-adsb-map-filter-mode', 'all');
      localStorage.removeItem('vectorwarp-adsb-map-range-km');
      localStorage.setItem('vectorwarp-map-display-defaults', 'show-all-v1');
    }
  } catch (_) { /* Persistence is optional. */ }
  try { mapBackgroundMode = localStorage.getItem('vectorwarp-map-background-mode') || 'aerial'; }
  catch (_) { /* Persistence is optional. */ }
  try {
    const stored = localStorage.getItem('vectorwarp-show-radar-coverage-on-map');
    showRadarCoverageOnMap = stored === null ? true : stored === 'true';
    radarCoverageAltitudeBand = localStorage.getItem('vectorwarp-radar-coverage-altitude') || 'all';
  } catch (_) { /* Persistence is optional. */ }
  const aircraftTrackHistories = new Map();
  const radarAircraftTrackHistories = new Map();
  const aircraftTrailStorageKey = `vectorwarp-aircraft-trails-v1:${currentNode()}`;
  try {
    const saved = JSON.parse(localStorage.getItem(aircraftTrailStorageKey) || '{}');
    const cutoff = Date.now() - 15 * 60 * 1000;
    for (const [id, points] of Object.entries(saved)) {
      const recent = Array.isArray(points) ? points.filter(point => Number(point.at) >= cutoff &&
        Number.isFinite(Number(point.lat)) && Number.isFinite(Number(point.lon))).slice(-180) : [];
      if (recent.length) aircraftTrackHistories.set(id, recent);
    }
  } catch (_) { /* Trail continuity is an optional browser cache. */ }
  let aircraftTrailPersistAt = 0;
  const aircraftPhotoCache = new Map();
  try {
    const saved = JSON.parse(localStorage.getItem('vectorwarp-aircraft-photos-v1') || '{}');
    const cutoff = Date.now() - 30 * 86400000;
    Object.entries(saved).forEach(([hex, entry]) => {
      if (/^[0-9a-f]{6}$/.test(hex) && Number(entry?.at) >= cutoff && entry?.value)
        aircraftPhotoCache.set(hex, entry.value);
    });
  } catch (_) { /* Photo continuity is an optional browser cache. */ }
  const aircraftPhotoInFlight = new Map();
  const aircraftPhotoQueue = [];
  const queuedAircraftPhotos = new Set();
  let aircraftPhotoPumpActive = false;

  function aircraftValue(value, suffix = '') {
    return value === null || value === undefined || value === '' ? '—' : `${escapeHtml(value)}${suffix}`;
  }

  function filterMapAircraft(aircraft, coverage) {
    if (adsbMapFilterMode === 'tracked')
      return aircraft.filter(item => item.radar_track_id !== undefined &&
        item.radar_track_id !== null && item.radar_track_id !== '');
    if (adsbMapFilterMode === 'none') return [];
    return aircraft;
  }

  function selectedAircraftMarkup(item, photo = null) {
    if (!item) return `<section class="info-card aircraft-detail-card aircraft-detail-empty"><h2>Aircraft details</h2><div class="aircraft-detail-prompt">${aircraftSvgMarkup({})}<p>Select an aircraft</p></div></section>`;
    const info = aircraftInfo(item);
    const independentPosition = item._radar_position;
    const positionLabel = independentPosition ? radarVisualSemantics.labels.independent : info.positionSource;
    const fusionStatusMarkup = independentPosition ? `<div class="aircraft-fusion-status"><strong>${radarVisualSemantics.labels.independent}</strong> · ${window.vectorwarpFusionAircraft.stateLabel(independentPosition.state)}<small>${independentPosition.channels.length > 1 ? radarVisualSemantics.labels.multiChannel : 'Channel support'}: ${independentPosition.channels.map(escapeHtml).join(', ') || 'Not reported'}</small></div>` : '';
    const remoteId = item.remote_id && typeof item.remote_id === 'object' ? item.remote_id : null;
    const photoMarkup = independentPosition && !independentPosition.identityMatched ? '' : !remoteId && photo?.available ?
      `<figure class="aircraft-photo"><img src="${escapeHtml(photo.thumbnail)}" alt="${escapeHtml(info.label)} aircraft" loading="lazy" referrerpolicy="no-referrer"><figcaption>Photo by ${escapeHtml(photo.photographer || 'contributor')} · <a href="${escapeHtml(photo.link)}" target="_blank" rel="noopener noreferrer">Planespotters.net</a></figcaption></figure>` :
      `<div class="aircraft-photo aircraft-photo-fallback">${aircraftSvgMarkup(item)}<span>${remoteId ? 'Broadcast Remote ID' : photo?.loading ? 'Looking for a photo…' : photo?.enabled === false ? 'Aircraft photos are off in ADS-B settings' : 'No photo available'}</span></div>`;
    const remoteIdMarkup = remoteId ? `<details class="aircraft-detail-section" open><summary>Remote ID</summary><dl>
      <div><dt>UAS identity</dt><dd>${aircraftValue(remoteId.id)} · ${aircraftValue(humanize(remoteId.id_type))}</dd></div><div><dt>Drone type</dt><dd>${aircraftValue(remoteId.ua_type)}</dd></div>
      <div><dt>Broadcast transport</dt><dd>${array(remoteId.sources).length ? array(remoteId.sources).map(humanize).join(', ') : aircraftValue(humanize(remoteId.source))}</dd></div><div><dt>Purpose</dt><dd>${aircraftValue(remoteId.self_id)}</dd></div>
      <div><dt>${remoteId.operator?.location_type === 'takeoff' ? 'Take-off location' : 'Operator location'}</dt><dd>${Number.isFinite(remoteId.operator?.latitude) && Number.isFinite(remoteId.operator?.longitude) ? `${number(remoteId.operator.latitude, 5)}, ${number(remoteId.operator.longitude, 5)}` : 'Not broadcast yet'}</dd></div>
    </dl></details>` : '';
    return `<section class="info-card aircraft-detail-card"><header><div><span class="aircraft-detail-kind">${escapeHtml(humanize(aircraftKind(item)))}</span><h2>${escapeHtml(info.label)}</h2><span class="aircraft-detail-subtitle">${aircraftValue(info.registration)} · ${aircraftValue(info.type)}</span></div><button type="button" class="button-secondary aircraft-detail-close" aria-label="Close aircraft details">Close</button></header><div class="aircraft-primary-metrics">
      <div><strong>${info.altitude === null ? '—' : integer(info.altitude)}</strong><span>ft altitude</span></div><div><strong>${info.speed === null ? '—' : integer(info.speed)}</strong><span>kt speed</span></div><div><strong>${info.heading === null ? '—' : `${integer(info.heading)}°`}</strong><span>heading</span></div><div><strong>${info.verticalRate === null ? '—' : integer(info.verticalRate)}</strong><span>ft/min</span></div>
    </div>${fusionStatusMarkup}${photoMarkup}${remoteIdMarkup}<details class="aircraft-detail-section"><summary>Aircraft and source</summary><dl>
      <div><dt>Description</dt><dd>${aircraftValue(info.description)}</dd></div><div><dt>ICAO / category</dt><dd>${aircraftValue(info.hex)} · ${aircraftValue(info.category)}</dd></div>
      <div><dt>Squawk / signal</dt><dd>${aircraftValue(info.squawk)} · ${info.signal === null ? '—' : `${number(info.signal, 1)} dBFS`}</dd></div><div><dt>Position</dt><dd>${aircraftValue(positionLabel)}${info.provider ? ` · ${escapeHtml(info.provider)}` : ''} · ${info.age === null ? '—' : `${number(info.age, 1)} s old`}</dd></div>
      <div><dt>Position sources</dt><dd>${info.corroboratedProviders.length ? info.corroboratedProviders.map(escapeHtml).join(', ') : 'Single source'}</dd></div>
    </dl></details><details class="aircraft-detail-section"><summary>Radar geometry</summary><dl>
      <div><dt>Coordinates</dt><dd>${number(item.lat, 4)}, ${number(item.lon, 4)}</dd></div><div><dt>Bistatic range / Doppler</dt><dd>${info.delay === null ? '—' : `${number(info.delay, 2)} km`} · ${info.doppler === null ? '—' : `${number(info.doppler, 1)} Hz`}</dd></div>
      <div><dt>Radar association</dt><dd>${item.radar_track_id ? `Radar tracked · ${escapeHtml(item.radar_track_id)} · ${escapeHtml(humanize(item.radar_track_state))}${array(item.radar_channels).length ? ` (${escapeHtml(item.radar_channels.join(', '))})` : ''}` : item.radar_detected && array(item.radar_channels).length ? `Radar detected (${escapeHtml(item.radar_channels.join(', '))})` : remoteId ? 'Remote ID only' : 'ADS-B only'}</dd></div>
    </dl></details></section>`;
  }

  function loadAircraftPhoto(hex) {
    if (!hex) return Promise.resolve(null);
    if (aircraftPhotoCache.has(hex) && !aircraftPhotoCache.get(hex)?.loading)
      return Promise.resolve(aircraftPhotoCache.get(hex));
    if (aircraftPhotoInFlight.has(hex)) return aircraftPhotoInFlight.get(hex);
    aircraftPhotoCache.set(hex, {loading: true});
    const request = fetchJson(liveApiUrl(`/api/adsb/aircraft-photo/${encodeURIComponent(hex)}`))
      .then(value => value || {available: false}, () => ({available: false}))
      .then(value => {
        aircraftPhotoCache.set(hex, value);
        try {
          const entries = [...aircraftPhotoCache.entries()].slice(-200);
          localStorage.setItem('vectorwarp-aircraft-photos-v1', JSON.stringify(Object.fromEntries(
            entries.map(([id, photo]) => [id, {at: Date.now(), value: photo}]))));
        } catch (_) { /* A full/private browser cache must not affect photos. */ }
        return value;
      })
      .finally(() => aircraftPhotoInFlight.delete(hex));
    aircraftPhotoInFlight.set(hex, request);
    return request;
  }

  function prefetchAircraftPhotos(aircraft = []) {
    aircraft.map(item => aircraftInfo(item).hex.toLowerCase())
      .filter(hex => /^[0-9a-f]{6}$/.test(hex) && !aircraftPhotoCache.has(hex) &&
        !queuedAircraftPhotos.has(hex)).slice(0, 24).forEach(hex => {
        queuedAircraftPhotos.add(hex); aircraftPhotoQueue.push(hex);
      });
    if (aircraftPhotoPumpActive || !aircraftPhotoQueue.length) return;
    const pump = async () => {
      const hex = aircraftPhotoQueue.shift();
      if (!hex) { aircraftPhotoPumpActive = false; return; }
      aircraftPhotoPumpActive = true;
      await loadAircraftPhoto(hex);
      queuedAircraftPhotos.delete(hex);
      setTimeout(pump, 250);
    };
    const run = () => pump().catch(() => { aircraftPhotoPumpActive = false; });
    if (window.requestIdleCallback) window.requestIdleCallback(run, {timeout: 1500});
    else setTimeout(run, 0);
  }

  function renderSelectedAircraftCard(aircraft = []) {
    const target = document.getElementById('selected-aircraft-detail');
    if (!target) return;
    const current = aircraft.find(item => {
      const info = aircraftInfo(item);
      return (info.hex || info.label) === selectedAircraftId;
    });
    if (current) selectedAircraftSnapshot = current;
    const item = current || (selectedAircraftId ? selectedAircraftSnapshot : null);
    target.closest?.('.location-aircraft-sidebar')?.classList.toggle('has-aircraft-selection', Boolean(item));
    const sidebarLabel = document.getElementById('map-sidebar-selected');
    if (sidebarLabel) sidebarLabel.textContent = item ? aircraftInfo(item).label : 'Select a plane';
    const hex = item && (!item._radar_position || item._radar_position.identityMatched) ? aircraftInfo(item).hex.toLowerCase() : '';
    renderHtml(target, selectedAircraftMarkup(item, hex ? aircraftPhotoCache.get(hex) || {loading: true} : null));
    const close = target.querySelector?.('.aircraft-detail-close');
    if (close) close.onclick = () => {
      const selectedIcon = document.querySelector?.('.location-aircraft-marker.selected .location-aircraft-icon');
      selectedAircraftId = null; selectedAircraftSnapshot = null;
      renderSelectedAircraftCard(aircraft);
      const aircraftDrawer = document.querySelector?.('.location-aircraft-sidebar');
      if (aircraftDrawer) aircraftDrawer.open = false;
      document.querySelectorAll?.('.location-aircraft-marker.selected').forEach(marker =>
        marker.classList.remove('selected'));
      document.querySelector?.('.location-aircraft-layer')?._updatePositions?.(true);
      selectedIcon?.focus();
      if (document.activeElement !== selectedIcon) aircraftDrawer?.querySelector('summary')?.focus();
    };
    if (!hex || (aircraftPhotoCache.has(hex) && !aircraftPhotoCache.get(hex)?.loading)) return;
    loadAircraftPhoto(hex).finally(() => {
        if (selectedAircraftId === (aircraftInfo(item).hex || aircraftInfo(item).label))
          renderSelectedAircraftCard(aircraft);
    });
  }


  function locationMapStyle(imageryManifest = {}) {
    const sources = {
      'vectorwarp-basemap': {
        type: 'raster', tileSize: 256,
        tiles: ['https://a.tile.openstreetmap.org/{z}/{x}/{y}.png',
          'https://b.tile.openstreetmap.org/{z}/{x}/{y}.png'],
        attribution: '&copy; OpenStreetMap contributors'
      },
      'vectorwarp-terrain': {
        type: 'raster-dem', url: 'https://tiles.mapterhorn.com/tilejson.json',
        // Mapterhorn's TileJSON declares 512 px Terrarium tiles. A 256 px
        // override builds the wrong terrain mesh and exposes seams/clipped
        // wedges while pitching or rotating the camera.
        tileSize: 512, attribution: 'Terrain &copy; Mapterhorn'
      },
      // MapLibre warns against sharing a DEM source between terrain and
      // hillshade because the two render paths need independent tile state.
      'vectorwarp-hillshade-dem': {
        type: 'raster-dem', url: 'https://tiles.mapterhorn.com/tilejson.json',
        tileSize: 512, attribution: 'Terrain &copy; Mapterhorn'
      }
    };
    const validBounds = bounds => Array.isArray(bounds) && bounds.length === 4 &&
      bounds.map(Number).every(Number.isFinite);
    const advertisedTiers = Array.isArray(imageryManifest.zoom_tiers) ?
      imageryManifest.zoom_tiers : [];
    const tiers = advertisedTiers.length ? advertisedTiers : (imageryManifest.available ? [{
      id: 'local', bounds: imageryManifest.bounds,
      minzoom: imageryManifest.minzoom, maxzoom: imageryManifest.maxzoom
    }] : []);
    // "Aerial imagery + roads" must still show roads when this installation
    // has no local aerial pack. Previously the basemap was made transparent
    // even though there was no replacement raster layer, yielding a black map.
    const aerial = mapBackgroundMode === 'aerial' && tiers.length > 0;
    const layers = [
      {id: 'vectorwarp-background', type: 'background', paint: {'background-color': '#15110f'}},
      {id: 'vectorwarp-basemap', type: 'raster', source: 'vectorwarp-basemap',
        paint: {'raster-opacity': aerial ? 0 : 1,
          'raster-opacity-transition': {duration: 120, delay: 0}}}
    ];
    tiers.sort((left, right) => Number(left.minzoom) - Number(right.minzoom));
    tiers.forEach((tier, index) => {
      if (!validBounds(tier.bounds)) return;
      const slug = String(tier.id || `tier-${index + 1}`).replace(/[^a-z0-9-]/gi, '-').toLowerCase();
      const id = `vectorwarp-local-imagery-${slug}-${index}`;
      sources[id] = {
        type: 'raster', tileSize: 256, bounds: tier.bounds.map(Number),
        minzoom: Number(tier.minzoom), maxzoom: Number(tier.maxzoom),
        tiles: ['/api/map/imagery/local/{z}/{x}/{y}'],
        attribution: imageryManifest.attribution || 'Aerial imagery &copy; USGS, USDA, The National Map'
      };
      // Do not set a layer maxzoom: MapLibre then keeps overzooming the last
      // real tile as a stable parent while a denser nested tier is loading.
      layers.push({id, type: 'raster', source: id, minzoom: Number(tier.minzoom),
        paint: {'raster-opacity': aerial ? 1 : 0,
          'raster-opacity-transition': {duration: 120, delay: 0}}});
    });
    layers.push({
      id: 'vectorwarp-hillshade', type: 'hillshade', source: 'vectorwarp-hillshade-dem',
      paint: {'hillshade-exaggeration': aerial ? 0 : .34,
        'hillshade-exaggeration-transition': {duration: 120, delay: 0},
        'hillshade-shadow-color': '#30251f',
        'hillshade-highlight-color': '#f4d4ad', 'hillshade-accent-color': '#7d614f'}
    });
    return {
      version: 8,
      sources,
      terrain: {source: 'vectorwarp-terrain', exaggeration: 1.12},
      layers
    };
  }

  function syncMapBackground(map) {
    if (!map?.getLayer || !map?.setPaintProperty || map._vectorwarpBackgroundSyncPending) return;
    map._vectorwarpBackgroundSyncPending = true;
    const schedule = window.requestAnimationFrame || (callback => callback());
    schedule(() => {
      map._vectorwarpBackgroundSyncPending = false;
      const imageryLayers = (map.getStyle?.()?.layers || []).map(layer => layer.id)
        .filter(id => id.startsWith('vectorwarp-local-imagery-'));
      const aerial = mapBackgroundMode === 'aerial' && imageryLayers.length > 0;
      if (map.getLayer('vectorwarp-basemap'))
        map.setPaintProperty('vectorwarp-basemap', 'raster-opacity', aerial ? 0 : 1);
      for (const id of imageryLayers)
        map.setPaintProperty(id, 'raster-opacity', aerial ? 1 : 0);
      if (map.getLayer('vectorwarp-hillshade'))
        map.setPaintProperty('vectorwarp-hillshade', 'hillshade-exaggeration', aerial ? 0 : .34);
    });
  }

  const ensureLocationMap = viewport => ensureRadarDisplayMap(
    'geographic', document.getElementById('data'), viewport, locationMapStyle, syncMapBackground);

  const locationMapLayers = view === 'locations' ? (() => {
    const factory = window.VectorWarpLocationMapLayers?.createMapLayers;
    if (typeof factory !== 'function') throw new Error('Location map layers could not load');
    return factory({finite, array});
  })() : null;

  function renderAircraftOverlays(aircraft, sites = [], radarTracks = [], coverage = null) {
    const schedule = window.requestAnimationFrame || (callback => callback());
    schedule(() => {
      const graph = document.getElementById('data');
      const map = graph?._vectorwarpMap || graph?._fullLayout?.mapbox?._subplot?.map;
      const container = map?.getContainer?.();
      if (!container || !document.createElement) return;
      let layer = container.querySelector?.('.location-aircraft-layer');
      if (!layer) {
        layer = document.createElement('div');
        layer.className = 'location-aircraft-layer';
        Object.assign(layer.style, {position: 'absolute', inset: '0', zIndex: '8',
          pointerEvents: 'none', overflow: 'hidden'});
        container.appendChild(layer);
        if (document.createElementNS) {
          const svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
          svg.setAttribute('class', 'location-aircraft-trails');
          svg.setAttribute('aria-hidden', 'true');
          const path = className => {
            const value = document.createElementNS('http://www.w3.org/2000/svg', 'path');
            value.setAttribute('class', className);
            svg.appendChild(value);
            return value;
          };
          layer._radarTrackGroup = document.createElementNS('http://www.w3.org/2000/svg', 'g');
          layer._radarTrackGroup.setAttribute('class', 'location-radar-tracks');
          layer._coveragePath = document.createElementNS('http://www.w3.org/2000/svg', 'path');
          layer._coveragePath.setAttribute('class', 'location-radar-coverage-path');
          svg.appendChild(layer._coveragePath);
          svg.appendChild(layer._radarTrackGroup);
          layer._groundTrail = path('location-aircraft-ground-trail');
          layer._flightTrail = document.createElementNS('http://www.w3.org/2000/svg', 'g');
          layer._flightTrail.setAttribute('class', 'location-aircraft-flight-trail');
          svg.appendChild(layer._flightTrail);
          layer._aircraftStems = path('location-aircraft-stems');
          layer._altitudeConnector = path('location-aircraft-altitude-connector');
          layer.appendChild(svg);
        }
        const modelCanvas = document.createElement('canvas');
        modelCanvas.className = 'location-3d-model-layer';
        modelCanvas.setAttribute('aria-hidden', 'true');
        layer.appendChild(modelCanvas);
        layer._modelCanvas = modelCanvas;
        layer._modelRenderer = window.VectorWarp3D?.createRenderer?.(modelCanvas) || null;
        // Mobile Safari can dispatch many map transform events inside one
        // display frame during pinch zoom.  Mutating dozens of SVG trail legs
        // for each event leaves stale compositor tiles behind.  Coalesce all
        // transforms into the map's next animation frame instead.
        layer._schedulePositionUpdate = (settled = false) => {
          layer._settledUpdatePending = layer._settledUpdatePending || settled;
          if (layer._positionFrame) return;
          layer._positionFrame = schedule(() => {
            layer._positionFrame = 0;
            const finalPass = layer._settledUpdatePending;
            layer._settledUpdatePending = false;
            layer._updatePositions?.(finalPass);
          });
        };
        map.on('move', () => layer._schedulePositionUpdate(false));
        map.on('resize', () => layer._schedulePositionUpdate(true));
        const endMapTransform = () => layer._schedulePositionUpdate(true);
        ['moveend', 'zoomend', 'rotateend', 'pitchend', 'idle'].forEach(name =>
          map.on(name, endMapTransform));
      }
      layer._aircraftMarkers ||= new Map();
      layer._siteMarkers ||= new Map();
      layer._radarTrackPaths ||= new Map();
      layer._aircraftSnapshot = aircraft;
      layer._radarCoverage = coverage;
      // Keep the 24-hour boundary in geographic coordinates. Mapbox can then
      // transform one stable GPU layer during pan, pitch and pinch zoom rather
      // than making Mobile Safari repeatedly composite a changing SVG path.
      layer._coverageUsesMapLayer = locationMapLayers.syncRadarCoverageLayer(map, coverage, sites[0]);
      const seenRadarTracks = new Set();
      for (const track of radarTracks) {
        const id = String(track.id);
        seenRadarTracks.add(id);
        let record = layer._radarTrackPaths.get(id);
        if (!record) {
          const group = document.createElementNS('http://www.w3.org/2000/svg', 'g');
          group.setAttribute('class', 'location-radar-track-cage');
          if (track.channelId) group.setAttribute('data-channel', String(track.channelId));
          if (track.nodeLabel) group.setAttribute('data-node', String(track.nodeLabel));
          const title = track.label ? document.createElementNS('http://www.w3.org/2000/svg', 'title') : null;
          if (title) { title.textContent = track.label; group.appendChild(title); }
          const makePath = className => {
            const value = document.createElementNS('http://www.w3.org/2000/svg', 'path');
            value.setAttribute('class', className); group.appendChild(value); return value;
          };
          // A delay-only track is one bistatic uncertainty ellipse, not a
          // measured 3D volume. Keep one mathematically honest outline. The
          // previous five-slice cage was visually noisy and clipped badly as
          // a pitched map rotated through the viewport.
          const path = makePath('location-radar-track-path');
          const associated = makePath('location-radar-track-associated');
          layer._radarTrackGroup?.appendChild(group);
          record = {group, path, associated, title, item: track};
          layer._radarTrackPaths.set(id, record);
        }
        if (record.title && track.label) record.title.textContent = track.label;
        record.item = track;
      }
      for (const [id, record] of layer._radarTrackPaths)
        if (!seenRadarTracks.has(id)) { record.group.remove(); layer._radarTrackPaths.delete(id); }
      const seenAircraft = new Set();
      for (const item of aircraft) {
        const info = aircraftInfo(item);
        const heading = info.heading;
        const aircraftId = aircraftIdentity(item) || `${info.label}:${item.lat}:${item.lon}`;
        seenAircraft.add(aircraftId);
        let record = layer._aircraftMarkers.get(aircraftId);
        if (!record) {
          const marker = document.createElement('div');
          marker.className = 'location-aircraft-marker';
          Object.assign(marker.style, {position: 'absolute', width: '38px', height: '38px',
            transform: 'translate(-50%, -50%)', pointerEvents: 'none'});
          marker.tabIndex = -1;
          marker.innerHTML = '<span class="location-aircraft-icon"></span><span class="location-aircraft-label"></span>';
          record = {marker, icon: marker.children[0], label: marker.children[1],
            item, heading: finite(heading), signature: '', isAircraft: true};
          record.icon.tabIndex = 0;
          record.icon.setAttribute('role', 'button');
          const selectAircraft = event => {
            if (event.target?.closest?.('a')) return;
            event.stopPropagation?.();
            const currentInfo = aircraftInfo(record.item);
            const currentId = aircraftIdentity(record.item) || `${currentInfo.label}:${record.item.lat}:${record.item.lon}`;
            selectedAircraftId = selectedAircraftId === currentId ? null : currentId;
            if (selectedAircraftId) selectedAircraftSnapshot = record.item;
            layer.querySelectorAll?.('.location-aircraft-marker').forEach(candidate =>
              candidate.classList?.toggle('selected', candidate === marker && selectedAircraftId === currentId));
            const controlsDrawer = document.querySelector?.('.location-map-controls');
            const aircraftDrawer = document.querySelector?.('.location-aircraft-sidebar');
            if (selectedAircraftId && aircraftDrawer) aircraftDrawer.open = true;
            if (selectedAircraftId && controlsDrawer) controlsDrawer.open = false;
            renderSelectedAircraftCard(layer._aircraftSnapshot || []);
            layer._updatePositions?.(true);
          };
          record.icon.addEventListener?.('click', selectAircraft);
          record.icon.addEventListener?.('keydown', event => {
            if (event.key === 'Enter' || event.key === ' ') { event.preventDefault(); selectAircraft(event); }
          });
          layer.appendChild(marker);
          layer._aircraftMarkers.set(aircraftId, record);
        }
        record.item = item;
        // Public feeds occasionally omit course for one snapshot while
        // retaining the position. Do not make a moving aircraft snap to
        // north until the next snapshot restores the same course.
        const nextHeading = finite(heading);
        if (nextHeading !== null) record.heading = ((nextHeading % 360) + 360) % 360;
        record.flightPathAngle = aircraftFlightPathAngle(info.verticalRate, info.speed);
        const marker = record.marker;
        const color = item._radar_position ? radarVisualSemantics.colors.independent : aircraftAltitudeColor(item);
        const radarTracked = Boolean(item.radar_track_id);
        marker.classList?.toggle('selected', selectedAircraftId === aircraftId);
        marker.classList?.toggle('snapshot-stale', item._snapshot_stale === true);
        marker.classList?.toggle('mlat-position', info.positionSource === 'MLAT');
        marker.classList?.toggle('radar-tracked', radarTracked);
        marker.classList?.toggle('independent-radar-position', Boolean(item._radar_position));
        marker.dataset.positionSource = item._radar_position ? 'radar' : 'adsb';
        marker.classList?.toggle('radar-active', radarTracked &&
          ['ACTIVE', 'CONFIRMED'].includes(String(item.radar_track_state).toUpperCase()));
        const signature = [aircraftKind(item), color, heading, info.label,
          info.positionSource, radarTracked].join('|');
        if (signature !== record.signature) {
          record.icon.replaceChildren();
          record.label.textContent = info.label;
          record.label.style.borderColor = color;
          record.icon.setAttribute('aria-label', `${info.label}. ${item._radar_position ? radarVisualSemantics.labels.independent + '. ' : ''}Select for aircraft details.`);
          record.signature = signature;
        }
      }
      for (const [id, record] of layer._aircraftMarkers)
        if (!seenAircraft.has(id)) { record.marker.remove(); layer._aircraftMarkers.delete(id); }
      // The raster base map has no glyph source. Keep site labels in
      // the existing HTML overlay instead of requesting unsupported symbols.
      const seenSites = new Set();
      for (const site of sites) {
        const id = `${site.name}:${site.latitude}:${site.longitude}`;
        seenSites.add(id);
        let record = layer._siteMarkers.get(id);
        if (!record) {
          const marker = document.createElement('div');
          marker.className = 'location-site-label';
          marker.innerHTML = '<span class="location-site-icon"></span><span class="location-site-name"></span>';
          layer.appendChild(marker);
          record = {marker, item: null, isAircraft: false};
          layer._siteMarkers.set(id, record);
        }
        record.marker.querySelector('.location-site-icon').replaceChildren();
        record.marker.querySelector('.location-site-name').textContent = site.name;
        record.marker.classList.toggle('receiver-site', site.kind !== 'transmitter');
        record.marker.classList.toggle('transmitter-site', site.kind === 'transmitter');
        record.item = {lat: site.latitude, lon: site.longitude, kind: site.kind};
      }
      for (const [id, record] of layer._siteMarkers)
        if (!seenSites.has(id)) { record.marker.remove(); layer._siteMarkers.delete(id); }
      const altitudeLiftFor = (item, pitch = finite(map.getPitch?.()) ?? 0,
        zoom = finite(map.getZoom?.()) ?? 0) => {
        if (pitch <= 0) return 0;
        const altitudeFeet = Number.isFinite(item.altitude) ? item.altitude : aircraftInfo(item).altitude;
        const localTerrain = finite(map.queryTerrainElevation?.([Number(item.lon), Number(item.lat)]));
        const groundMeters = localTerrain !== null ? localTerrain : (finite(sites[0]?.altitude) ?? 0);
        const heightMeters = altitudeFeet === null ? 0 : Math.max(0, altitudeFeet * .3048 - groundMeters);
        const metersPerPixel = Math.cos(Number(item.lat) * Math.PI / 180) * 2 * Math.PI * 6378137 /
          (512 * Math.pow(2, zoom));
        return Math.min(Math.max(360, (container.clientHeight || 600) * .6),
          heightMeters / Math.max(.01, metersPerPixel) * Math.sin(pitch * Math.PI / 180));
      };
      layer._updatePositions = (settled = false) => {
        const updateNow = window.performance?.now?.() ?? Date.now();
        const refreshGeometry = settled || !layer._lastGeometryUpdate ||
          updateNow - layer._lastGeometryUpdate >= 90;
        const refreshLabels = settled || !layer._lastLabelUpdate ||
          updateNow - layer._lastLabelUpdate >= 120;
        const modelInterval = window.innerWidth <= 760 ? 40 : 28;
        const refreshModels = settled || !layer._lastModelUpdate ||
          updateNow - layer._lastModelUpdate >= modelInterval;
        const mapBearing = finite(map.getBearing?.()) ?? 0;
        const mapPitch = finite(map.getPitch?.()) ?? 0;
        const mapZoom = finite(map.getZoom?.()) ?? 0;
        const mapWidth = container.clientWidth || 0;
        const mapHeight = container.clientHeight || 0;
        const maxSvgCoord = Math.max(mapWidth, mapHeight, 1000) * 3.5;
        const validScreenPoint = point => Number.isFinite(point?.x) && Number.isFinite(point?.y) &&
          Math.abs(point.x) <= maxSvgCoord && Math.abs(point.y) <= maxSvgCoord;
        const mercatorMatrix = map?._camera?.transform?.mercatorMatrix || map?.transform?.mercatorMatrix;
        const MercatorCoord = window.maplibregl?.MercatorCoordinate;
        const clipSpace = (lon, lat, altMeters = 0) => {
          if (!mercatorMatrix || !MercatorCoord?.fromLngLat || !mapWidth || !mapHeight) return null;
          const mc = MercatorCoord.fromLngLat([lon, lat], altMeters);
          const x = mercatorMatrix[0] * mc.x + mercatorMatrix[4] * mc.y + mercatorMatrix[8] * mc.z + mercatorMatrix[12];
          const y = mercatorMatrix[1] * mc.x + mercatorMatrix[5] * mc.y + mercatorMatrix[9] * mc.z + mercatorMatrix[13];
          const w = mercatorMatrix[3] * mc.x + mercatorMatrix[7] * mc.y + mercatorMatrix[11] * mc.z + mercatorMatrix[15];
          if (!Number.isFinite(w)) return null;
          return {x, y, w};
        };
        const project3dPoint = (lon, lat, altitudeFeet, fallbackGround) => {
          const ground = fallbackGround || map.project([lon, lat]);
          const csGround = clipSpace(lon, lat, 0);
          if (csGround && csGround.w <= 1e-4) return {behind: true, ground, flight: ground};
          if (mapPitch <= 0 || altitudeFeet === null || !Number.isFinite(altitudeFeet))
            return {behind: false, ground, flight: ground};
          const localTerrain = finite(map.queryTerrainElevation?.([lon, lat]));
          const altMeters = Math.max((localTerrain ?? 0) * 1.12, altitudeFeet * .3048);
          const cs = clipSpace(lon, lat, altMeters);
          if (cs) {
            if (cs.w <= 1e-4) return {behind: true, ground, flight: ground};
            const sx = (cs.x / cs.w + 1) * .5 * mapWidth;
            const sy = (1 - cs.y / cs.w) * .5 * mapHeight;
            if (Number.isFinite(sx) && Number.isFinite(sy))
              return {behind: false, ground, flight: {x: sx, y: sy}};
          }
          const lift = altitudeLiftFor({lon, lat, altitude: altitudeFeet}, mapPitch, mapZoom);
          return {behind: false, ground, flight: {x: ground.x, y: ground.y - lift}};
        };
        const clippedPolyline = points => {
          let d = '', open = false, prev = null;
          const maxJump = Math.max(mapWidth, mapHeight, 1000) * 1.6;
          for (const point of points) {
            if (!validScreenPoint(point)) { open = false; prev = null; continue; }
            if (prev && Math.hypot(point.x - prev.x, point.y - prev.y) > maxJump) open = false;
            d += `${open ? 'L' : 'M'}${point.x.toFixed(1)} ${point.y.toFixed(1)} `;
            open = true; prev = point;
          }
          return d.trim();
        };
        // MapLibre's public project() samples terrain elevation. That is right
        // for aircraft and site markers, but it makes mathematical bistatic
        // ellipses visibly ripple over hills. Project radar cages against the
        // zero-elevation map plane so their geometry stays smooth and exact.
        const projectFlatRadarPoint = (longitude, latitude) => {
          const cs = clipSpace(longitude, latitude, 0);
          if (cs && cs.w <= 1e-4) return null;
          const transform = map?._camera?.transform;
          const LngLat = window.maplibregl?.LngLat;
          if (transform?.locationToScreenPoint && LngLat?.convert) {
            try { return transform.locationToScreenPoint(LngLat.convert([longitude, latitude]), null); }
            catch (_) { /* Fall back for older MapLibre builds. */ }
          }
          return map.project([longitude, latitude]);
        };
        if (refreshGeometry) {
        layer._lastGeometryUpdate = updateNow;
        const coverageRuns = locationMapLayers.contiguousCoverageRuns(layer._radarCoverage,
          point => map.project([point.longitude, point.latitude]),
          () => true);
        const receiverPoint = sites[0] ? map.project([sites[0].longitude, sites[0].latitude]) : null;
        // Never close or smooth across unsupported bearings. Each contiguous
        // run becomes its own observed sector; an isolated bin is an honest
        // radial observation rather than a fictional omnidirectional limit.
        const coveragePath = receiverPoint ? coverageRuns.map(run => {
          const radial = `M${receiverPoint.x.toFixed(1)} ${receiverPoint.y.toFixed(1)}` +
            run.map(row => `L${row.point.x.toFixed(1)} ${row.point.y.toFixed(1)}`).join('');
          return run.length > 1 ? `${radial}Z` : radial;
        }).join('') : '';
        layer._coveragePath?.setAttribute('d', layer._coverageUsesMapLayer ? '' : coveragePath);
        for (const {item, path: radarPath, associated} of layer._radarTrackPaths.values()) {
          const points = item.latitude.map((latitude, index) =>
            projectFlatRadarPoint(item.longitude[index], latitude));
          const outline = clippedPolyline(points);
          radarPath.setAttribute('d', outline);
          const hasAssociation = finite(item.associatedAltitude) !== null;
          associated.setAttribute('d', hasAssociation ? outline : '');
          if (hasAssociation) associated.setAttribute('stroke', item.associatedColor || '#5be7ff');
        }
        }
        const modelInstances = [];
        const aircraftLabelCandidates = [];
        const stemSegments = [];
        [...layer._aircraftMarkers.values(), ...layer._siteMarkers.values()].forEach(
          ({item, marker, icon, heading, flightPathAngle, isAircraft}) => {
        const lon = Number(item.lon), lat = Number(item.lat);
        const groundPoint = map.project([lon, lat]);
        const altitudeFeet = isAircraft ? (Number.isFinite(item.altitude) ? item.altitude : aircraftInfo(item).altitude) : null;
        const projected = isAircraft ? project3dPoint(lon, lat, altitudeFeet, groundPoint) : {behind: false, ground: groundPoint, flight: groundPoint};
        const point = projected.flight;
        marker.style.left = `${point.x}px`;
        marker.style.top = `${point.y}px`;
        const onScreen = !projected.behind && Number.isFinite(point.x) && Number.isFinite(point.y) &&
          point.x >= -80 && point.x <= mapWidth + 80 &&
          point.y >= -80 && point.y <= mapHeight + 80;
        marker.style.visibility = onScreen ? 'visible' : 'hidden';
        if (isAircraft && icon) {
          const aircraftId = aircraftIdentity(item);
          const selected = selectedAircraftId === aircraftId;
          marker.classList?.toggle('selected', selected);
          icon.setAttribute('aria-pressed', String(selected));
          if (onScreen && mapPitch >= 8 && validScreenPoint(projected.ground) &&
              Math.hypot(projected.ground.x - point.x, projected.ground.y - point.y) > 4)
            stemSegments.push(`M${projected.ground.x.toFixed(1)} ${projected.ground.y.toFixed(1)}L${point.x.toFixed(1)} ${point.y.toFixed(1)}`);
          if (onScreen) aircraftLabelCandidates.push({marker, item, x: point.x,
            y: point.y, selected,
            radarTracked: Boolean(item.radar_track_id)});
          const rotation = aircraftScreenRotation(heading, mapBearing);
          const yaw = rotation === null ? 0 : rotation;
          const pitch = Number.isFinite(flightPathAngle) ? flightPathAngle : 0;
          icon.dataset.flightPath = pitch > .5 ? 'climbing' : pitch < -.5 ? 'descending' : 'level';
          const modelSize = mapZoom < 6 ? 8 : mapZoom < 7.5 ? 9.5 : 11;
          if (onScreen) modelInstances.push({model: aircraftKind(item), x: point.x,
            y: point.y, yaw, pitch, cameraPitch: mapPitch, size: modelSize,
            color: item._radar_position ? radarVisualSemantics.colors.independent : aircraftAltitudeColor(item)});
        } else if (onScreen) {
          modelInstances.push({model: item.kind === 'transmitter' ? 'transmitter' : 'receiver',
            x: point.x, y: point.y - 6, yaw: -mapBearing, pitch: 0, cameraPitch: mapPitch,
            size: item.kind === 'transmitter' ? 15 : 14, color: item.kind === 'transmitter' ? '#ff8754' : '#8fe7df'});
        }
        });
        layer._aircraftStems?.setAttribute('d', stemSegments.join(' '));
        // Aircraft labels are HTML overlays rather than native map symbols, so
        // the map cannot perform collision avoidance for them. Apply a stable
        // screen-space declutter pass on every camera update.  Selected and
        // radar-associated aircraft win, then fresh positions nearest the map
        // centre.  Icons remain visible; only overlapping labels are hidden.
        if (refreshLabels) {
        layer._lastLabelUpdate = updateNow;
        const occupied = [];
        for (const {item} of layer._siteMarkers.values()) {
          const point = map.project([Number(item.lon), Number(item.lat)]);
          occupied.push(item.kind === 'transmitter' ?
            {left: point.x + 18, right: point.x + 164, top: point.y - 54, bottom: point.y - 18} :
            {left: point.x - 164, right: point.x - 16, top: point.y - 10, bottom: point.y + 20});
        }
        const mobile = mapWidth <= 760;
        const labelLimit = mapZoom < 6 ? (mobile ? 3 : 4) :
          mapZoom < 7.5 ? (mobile ? 4 : 6) : (mobile ? 5 : 8);
        const overlaps = box => occupied.some(other => !(box.right + 4 <= other.left ||
          box.left >= other.right + 4 || box.bottom + 3 <= other.top || box.top >= other.bottom + 3));
        aircraftLabelCandidates.sort((left, right) =>
          Number(right.selected) - Number(left.selected) ||
          Number(right.radarTracked) - Number(left.radarTracked) ||
          Number(left.item?._snapshot_stale === true) - Number(right.item?._snapshot_stale === true) ||
          Math.hypot(left.x - mapWidth / 2, left.y - mapHeight / 2) -
            Math.hypot(right.x - mapWidth / 2, right.y - mapHeight / 2));
        let visibleLabels = 0;
        for (const candidate of aircraftLabelCandidates) {
          const text = candidate.marker.querySelector?.('.location-aircraft-label')?.textContent || '';
          const provenanceWidth = candidate.marker.classList.contains('mlat-position') ? 34 : 0;
          const width = Math.min(112, Math.max(38, text.length * 7 + 12 + provenanceWidth));
          const box = {left: candidate.x - width / 2, right: candidate.x + width / 2,
            top: candidate.y + 8, bottom: candidate.y + 24};
          const onScreen = box.right >= 0 && box.left <= mapWidth && box.bottom >= 0 && box.top <= mapHeight;
          const visible = onScreen && visibleLabels < labelLimit && !overlaps(box);
          candidate.marker.classList.toggle('label-hidden', !visible);
          if (visible) { occupied.push(box); visibleLabels++; }
        }
        }
        if (refreshModels) {
          layer._lastModelUpdate = updateNow;
          layer._modelRenderer?.render(modelInstances, {fast: !settled});
        }
        if (refreshGeometry) {
        const selectedIsRadar = layer._aircraftSnapshot.some(item => aircraftIdentity(item) === selectedAircraftId && item._radar_position);
        const history = selectedAircraftId ? (selectedIsRadar ? radarAircraftTrackHistories : aircraftTrackHistories).get(selectedAircraftId) || [] : [];
        const points = history.map(point => {
          const proj = project3dPoint(point.lon, point.lat, point.altitude);
          if (proj.behind || !validScreenPoint(proj.ground) || !validScreenPoint(proj.flight)) return null;
          return {groundX: proj.ground.x, groundY: proj.ground.y,
            flightX: proj.flight.x, flightY: proj.flight.y, altitude: point.altitude};
        });
        layer._groundTrail?.setAttribute('d', clippedPolyline(points.map(p => p ? {x: p.groundX, y: p.groundY} : null)));
        if (layer._flightTrail) {
          // A path cannot vary its stroke color along an arbitrary rise and
          // descent. Reuse one short path per recorded leg instead. Frequent
          // position samples plus the continuous palette make climbs and
          // descents read as a smooth altitude gradient without canvas work or
          // extra data transfer. Reusing nodes keeps CPI-paced mobile updates
          // cheap even at the full 180-point history limit.
          const legs = Math.max(0, points.length - 1);
          while (layer._flightTrail.children.length < legs) {
            const segment = document.createElementNS('http://www.w3.org/2000/svg', 'path');
            layer._flightTrail.appendChild(segment);
          }
          while (layer._flightTrail.children.length > legs)
            layer._flightTrail.lastElementChild.remove();
          const maxLegJump = Math.max(mapWidth, mapHeight, 1000) * 1.6;
          for (let index = 0; index < legs; index++) {
            const from = points[index], to = points[index + 1];
            const segment = layer._flightTrail.children[index];
            if (!from || !to || Math.hypot(to.flightX - from.flightX, to.flightY - from.flightY) > maxLegJump) {
              segment.setAttribute('d', '');
              continue;
            }
            const altitudeValues = [from.altitude, to.altitude].filter(Number.isFinite);
            const altitude = altitudeValues.length ?
              altitudeValues.reduce((sum, value) => sum + value, 0) / altitudeValues.length : null;
            segment.setAttribute('d', `M${from.flightX.toFixed(1)} ${from.flightY.toFixed(1)}L${to.flightX.toFixed(1)} ${to.flightY.toFixed(1)}`);
            segment.setAttribute('stroke', selectedIsRadar ? radarVisualSemantics.colors.independent : aircraftAltitudeColor({altitude}));
          }
        }
        const last = [...points].reverse().find(Boolean);
        layer._altitudeConnector?.setAttribute('stroke', selectedIsRadar ? radarVisualSemantics.colors.independent : aircraftAltitudeColor({altitude: last?.altitude}));
        layer._altitudeConnector?.setAttribute('d', last && Math.hypot(last.groundX - last.flightX, last.groundY - last.flightY) > 1 ?
          `M${last.groundX.toFixed(1)} ${last.groundY.toFixed(1)}L${last.flightX.toFixed(1)} ${last.flightY.toFixed(1)}` : '');
        }
      };
      layer._schedulePositionUpdate?.(true);
    });
  }

  async function renderLocations() {
    setupLocationMapScaffold();
    const fleet = await readInsightFleet();
    const multiAvailable = fleet.channels.length > 1 || fleet.nodes.length > 1;
    const mapAllMode = multiAvailable && isChannelAllActive(fleet);
    const showStationary = new URLSearchParams(window.location.search).get('showStationary') === '1';

    if (mapAllMode) {
      const localConfig = await localJson('/api/runtime/config');
      const adsbEnabled = localConfig?.truth?.adsb?.enabled === true;
      const remoteIdEnabled = localConfig?.truth?.remote_id?.enabled === true;
      const coveragePath = `/api/radar/coverage?hours=24&bins=72&altitude=${encodeURIComponent(radarCoverageAltitudeBand)}`;
      const [fused, adsbFeed, remoteIdFeed, associationsData, nodeBundles] = await Promise.all([
        localJson('/api/tracker/fused', {freshMs: 0, staleMs: 0, awaitFresh: true, storage: null}).catch(() => null),
        adsbEnabled ? localJson('/api/adsb?presentation=latest', {freshMs: 0, staleMs: 0, awaitFresh: true, storage: null}).catch(() => null) : Promise.resolve(null),
        remoteIdEnabled ? localJson('/api/remote-id', {freshMs: 0, awaitFresh: true}).catch(() => null) : Promise.resolve(null),
        localJson('/api/federation/live-aircraft-associations', {freshMs: 0, staleMs: 0, awaitFresh: true, storage: null}).catch(() => null),
        Promise.all(fleet.nodes.map(async node => {
          // Bounded fan-out (max 3 concurrent requests per node < 4-request cap).
          const [observations, locations, nodeCoverage] = await Promise.all([
            nodeJson(node, '/api/radar/observations', {freshMs: 0, staleMs: 0, awaitFresh: true, storage: null}).catch(() => null),
            nodeJson(node, '/api/locations?presentation=aligned', {freshMs: 0, awaitFresh: true}).catch(() => null),
            showRadarCoverageOnMap ? nodeJson(node, coveragePath).catch(() => null) : Promise.resolve(null)
          ]);
          return {node, observations, locations, coverage: nodeCoverage};
        }))
      ]);

      const primaryReceiver = localConfig?.location?.rx ||
        nodeBundles.find(bundle => bundle.observations?.channels?.[0]?.receiver)?.observations?.channels?.[0]?.receiver || {};
      const siteList = [];
      const seenRx = new Set();
      const seenTx = new Set();
      const addRxSite = (rx, fallbackName) => {
        const lat = finite(rx?.latitude), lon = finite(rx?.longitude);
        if (lat === null || lon === null) return;
        const key = `${lat.toFixed(4)}:${lon.toFixed(4)}`;
        if (seenRx.has(key)) return;
        seenRx.add(key);
        siteList.push({...rx, latitude: lat, longitude: lon, kind: 'receiver', name: rx.name || fallbackName || 'Receiver'});
      };
      const addTxSite = (tx, fallbackName) => {
        const lat = finite(tx?.latitude), lon = finite(tx?.longitude);
        if (lat === null || lon === null) return;
        const key = `${lat.toFixed(4)}:${lon.toFixed(4)}`;
        if (seenTx.has(key)) return;
        seenTx.add(key);
        siteList.push({...tx, latitude: lat, longitude: lon, kind: 'transmitter', name: tx.name || fallbackName || 'Illuminator'});
      };
      const localNodeEntry = fleet.nodes.find(node => node.local);
      addRxSite(primaryReceiver, localNodeEntry?.label || 'Receiver');
      for (const bundle of nodeBundles) {
        for (const channel of array(bundle.observations?.channels)) {
          const rxName = channel.receiver?.name && fleet.nodes.length > 1 &&
            !String(channel.receiver.name).toLowerCase().includes(String(bundle.node.label || '').toLowerCase()) ?
            `${bundle.node.label} · ${channel.receiver.name}` : (channel.receiver?.name || bundle.node.label);
          addRxSite(channel.receiver, rxName);
          addTxSite(channel.transmitter, channel.id);
        }
      }
      addTxSite(localConfig?.location?.tx, 'Illuminator');
      for (const channel of fleet.channels)
        if (channel?.item?.enabled !== false && channel?.item?.transmitter)
          addTxSite(channel.item.transmitter, channel.item.id);

      if (!siteList.length || finite(primaryReceiver.latitude) === null || finite(primaryReceiver.longitude) === null) {
        renderHtml(document.getElementById('view-summary'), card('Unavailable', 'Site coordinates'));
        renderDetail(empty('Map is unavailable', 'Configure receiver and illuminator coordinates in Settings.'));
        renderHtml(document.getElementById('data'), empty('Map is unavailable',
          'Receiver and illuminator coordinates are required.'));
        setState('Configuration incomplete', 'warning');
        return;
      }

      const stationaryIds = new Set();
      const bearingRows = [];
      for (const bundle of nodeBundles) {
        const rows = array(bundle.locations?.data);
        for (const item of rows) {
          if (item?.stationary_clutter) stationaryIds.add(`${bundle.node.id}:${item.id}`);
          if (item && (item.location || item.estimate || array(item.candidates).length) &&
              (showStationary || item.publishable !== false)) {
            bearingRows.push({...item,
              id: fleet.nodes.length > 1 ? `${bundle.node.label || bundle.node.id}:${item.id}` : item.id,
              nodeId: bundle.node.id, nodeLabel: bundle.node.label});
          }
        }
      }

      const currentTrackStates = new Set(['ACTIVE', 'CONFIRMED']);
      const allChannelTracks = [];
      const radarTrackOverlays = [];
      let maxBaselineKm = 0;
      for (const site of siteList) {
        const off = siteOffset(primaryReceiver, site);
        const dist = Math.hypot(off.x, off.y);
        if (Number.isFinite(dist) && dist > maxBaselineKm) maxBaselineKm = dist;
      }
      for (const bundle of nodeBundles) {
        for (const channel of array(bundle.observations?.channels)) {
          const rx = channel.receiver;
          const tx = channel.transmitter;
          const sampleRate = finite(channel.delay_reference_sample_rate_hz);
          const kmPerBin = sampleRate && sampleRate > 0 ? 299792.458 / sampleRate : null;
          if (!rx || !tx || finite(rx.latitude) === null || finite(rx.longitude) === null ||
              finite(tx.latitude) === null || finite(tx.longitude) === null || !kmPerBin) continue;
          const txOff = siteOffset(rx, tx);
          const chBaseline = Math.hypot(txOff.x, txOff.y);
          const chHeading = Math.atan2(txOff.y, txOff.x);
          if (chBaseline > maxBaselineKm) maxBaselineKm = chBaseline;
          for (const track of array(channel.tracks?.data)) {
            const state = String(track?.state || '').toUpperCase();
            if (!currentTrackStates.has(state)) continue;
            const delayBins = finite(track.delay);
            const delayKm = delayBins !== null ? delayBins * kmPerBin : null;
            if (delayKm === null || delayKm <= 0) continue;
            if (!showStationary && stationaryIds.has(`${bundle.node.id}:${track.id}`)) continue;
            allChannelTracks.push({id: track.id, state, delay: delayKm,
              doppler: finite(track.doppler), nodeId: bundle.node.id, channelId: channel.id});
            if (showRadarTracksOnMap) {
              const path = ellipse(txOff.x / 2, txOff.y / 2, chBaseline, delayKm, chHeading);
              const geographic = localPathToCoordinates(rx, path);
              const nodePrefix = fleet.nodes.length > 1 ? `${bundle.node.label || bundle.node.id} · ` : '';
              radarTrackOverlays.push({
                id: `${bundle.node.id}:${channel.id}:${track.id}`,
                state: track.state, delay: delayKm,
                latitude: geographic.latitude, longitude: geographic.longitude,
                nodeId: bundle.node.id, nodeLabel: bundle.node.label || bundle.node.id,
                channelId: channel.id,
                label: `${nodePrefix}${channel.id === 'primary' ? 'Primary' : channel.id} · Track ${track.id}`,
                associatedAltitude: null, associatedColor: null
              });
            }
          }
        }
      }

      let coverage = null;
      if (showRadarCoverageOnMap) {
        const nodeCoverages = [];
        const unionedPoints = [];
        let supportingPasses = 0;
        for (const bundle of nodeBundles) {
          const normalized = unionCoverageObject(bundle.coverage);
          const rx = bundle.observations?.channels?.[0]?.receiver ||
            (bundle.node.local ? primaryReceiver : null);
          if (!normalized || !rx || finite(rx.latitude) === null || finite(rx.longitude) === null) continue;
          nodeCoverages.push({nodeId: bundle.node.id, receiver: rx, coverage: normalized});
          unionedPoints.push(...array(normalized.points));
          supportingPasses += finite(normalized.supporting_passes) ?? 0;
        }
        coverage = {bins: 72, supporting_passes: supportingPasses,
          points: unionedPoints, nodeCoverages};
      }

      let aircraft = [];
      let aircraftError = null;
      if (adsbEnabled || remoteIdEnabled) {
        const associationsByHex = new Map(array(associationsData?.associations)
          .filter(item => item?.hex)
          .map(item => [String(item.hex).trim().toLowerCase(), item]));
        const rawAdsb = adsbEnabled && adsbFeed && !adsbFeed.disabledForReplay ?
          array(adsbFeed.aircraft) : [];
        const rawRemoteId = remoteIdEnabled && remoteIdFeed && !remoteIdFeed.disabledForReplay ?
          array(remoteIdFeed.aircraft) : [];
        if (adsbEnabled && adsbFeed === null && (!remoteIdEnabled || remoteIdFeed === null))
          aircraftError = 'Aircraft positions temporarily unavailable';
        const combinedRaw = [...rawAdsb, ...rawRemoteId]
          .filter(item => finite(item?.lat) !== null && finite(item?.lon) !== null &&
            (finite(item?.seen_pos) ?? 0) < 120);
        aircraft = stabilizeAircraftSnapshots(combinedRaw, {scope: 'all:map', graceMs: 10000})
          .map(item => {
            const hex = String(item.hex || '').trim().toLowerCase();
            const assoc = hex ? associationsByHex.get(hex) : null;
            const channels = array(assoc?.channels);
            return {
              ...item,
              delay: null, doppler: null,
              radar_track_id: assoc?.tracked === true ?
                (assoc.track_id || channels.join(', ') || 'federated') : undefined,
              radar_track_state: assoc?.tracked === true ? 'ACTIVE' : undefined,
              radar_detected: assoc?.detected === true,
              radar_channels: channels
            };
          });
        updateAircraftTrackHistories(aircraftTrackHistories, aircraft);
        if (Date.now() - aircraftTrailPersistAt > 5000) {
          aircraftTrailPersistAt = Date.now();
          try {
            localStorage.setItem(aircraftTrailStorageKey, JSON.stringify(
              Object.fromEntries([...aircraftTrackHistories].slice(-200))));
          } catch (_) { /* A full/private browser cache must not affect the map. */ }
        }
        prefetchAircraftPhotos(aircraft.filter(item => !item.remote_id));
        selectedAircraftId = selectRadarAssociatedAircraft(selectedAircraftId, aircraft,
          autoSelectRadarAircraft);
        selectedAircraftSnapshot = aircraft.find(item => aircraftIdentity(item) === selectedAircraftId) ||
          selectedAircraftSnapshot;
      }

      const geographicAircraft = window.vectorwarpFusionAircraft?.mapAircraft(aircraft, fused, primaryReceiver) || aircraft;
      const mapAircraft = geographicAircraft.filter(item => item._radar_position || filterMapAircraft([item], coverage).length);
      updateAircraftTrackHistories(radarAircraftTrackHistories, mapAircraft.filter(item => item._radar_position));
      if (selectedAircraftId && !mapAircraft.some(item => aircraftIdentity(item) === selectedAircraftId)) {
        selectedAircraftId = null;
        selectedAircraftSnapshot = null;
      }
      const independentPositions = mapAircraft.filter(item => item._radar_position);
      const fusionEnvelopes = window.vectorwarpFusionAircraft?.envelopeGeoJson(fused, primaryReceiver, showFusionEnvelopes) || {type: 'FeatureCollection', features: []};
      const resolution = rangeResolutionKm(localConfig) ?? .1;
      const configuredExcessKm = Math.max(0, finite(localConfig?.process?.ambiguity?.delayMax) ?? 0) * resolution;
      const lats = siteList.map(site => site.latitude);
      const lons = siteList.map(site => site.longitude);
      const centerLat = (Math.min(...lats) + Math.max(...lats)) / 2;
      const centerLon = (Math.min(...lons) + Math.max(...lons)) / 2;
      const viewportKey = ['map-topdown-all-v1', primaryReceiver.latitude, primaryReceiver.longitude,
        fleet.nodes.length, configuredExcessKm].join(':');
      if (!locationMapViewport || locationMapViewport.key !== viewportKey) {
        const coverageRadii = array(coverage?.points).map(point => finite(point?.ground_range_km))
          .filter(value => value !== null && value >= 0).sort((left, right) => left - right);
        const coverageRadiusKm = coverageRadii.length ?
          coverageRadii[Math.floor((coverageRadii.length - 1) * .9)] : 0;
        const spanKm = Math.min(120, Math.max(30, maxBaselineKm + configuredExcessKm, coverageRadiusKm * 2));
        locationMapViewport = {
          key: viewportKey,
          center: {lat: centerLat, lon: centerLon},
          zoom: Math.max(8, Math.min(12, 15.25 - Math.log2(spanKm)))
        };
      }
      const remoteIdCount = mapAircraft.filter(item => item.remote_id).length;
      renderHtml(document.getElementById('view-summary'), `${card(showRadarTracksOnMap ? radarTrackOverlays.length : 'Off', 'Radar ellipses')}${card(independentPositions.length, 'Independent radar positions')}${showFusionEnvelopes ? card(fusionEnvelopes.features.length, 'Diagnostic envelopes') : ''}${card(mapAircraft.length, 'Aircraft shown')}${remoteIdEnabled ? card(remoteIdCount, 'Remote ID drones') : ''}${card(fleet.channels.length, fleet.nodes.length > 1 ? `Channels (${fleet.nodes.length} nodes)` : 'Channels')}${showRadarCoverageOnMap ? card(coverage?.supporting_passes ?? 0, 'Unioned coverage passes') : card(bearingRows.length, 'Bearing estimates')}`);
      renderDetail('');
      const map = await ensureLocationMap(locationMapViewport);
      locationMapLayers.syncBearingOverlayLayers(map, bearingRows);
      locationMapLayers.syncFusionEnvelopeLayers(map, fusionEnvelopes);
      renderSelectedAircraftCard(mapAircraft);
      renderAircraftOverlays(mapAircraft, siteList, radarTrackOverlays, showRadarCoverageOnMap ? coverage : null);
      const trackStateLabel = allChannelTracks.length || independentPositions.length || bearingRows.length ?
        `Fusion / All · ${allChannelTracks.length} channel tracks · ${independentPositions.length} independent radar positions · ${mapAircraft.length} aircraft shown${showRadarTracksOnMap ? ' · ellipses shown' : ''}` :
        `Fusion / All · ${fleet.channels.length} channels · no current radar tracks`;
      setState(aircraftError || trackStateLabel,
        aircraftError ? 'warning' : independentPositions.length || (allChannelTracks.length && showRadarTracksOnMap) || bearingRows.length ? 'good' : 'warning');
      return;
    }

    const {config, tracker, coverage, laneContext, fused, frameTimestamp, detection} =
      await readRadarDisplayBundle('geographic', {
        coverage: showRadarCoverageOnMap, altitude: radarCoverageAltitudeBand
      });
    const receiver = config?.location?.rx || {};
    const transmitter = config?.location?.tx || {};
    if ([receiver.latitude, receiver.longitude, transmitter.latitude, transmitter.longitude]
      .some(value => finite(value) === null)) {
      renderHtml(document.getElementById('view-summary'), card('Unavailable', 'Site coordinates'));
      renderDetail(empty('Map is unavailable', 'Configure receiver and illuminator coordinates in Settings.'));
      renderHtml(document.getElementById('data'), empty('Map is unavailable',
        'Receiver and illuminator coordinates are required.'));
      setState('Configuration incomplete', 'warning');
      return;
    }

    const resolution = rangeResolutionKm(config) ?? .1;
    const rawDetections = detectionRows(detection).filter(item => item.delay !== null && item.delay > 0);
    // Operational map overlays must not present pre-confirmation ASSOCIATED
    // candidates as aircraft tracks. They remain visible on Tracks.
    const currentTrackStates = new Set(['ACTIVE', 'CONFIRMED']);
    const trackerRows = array(tracker?.data);
    const tracks = trackerRows.map(track => ({
      id: track.id,
      state: track.state,
      delay: trackRangeKm(track.delay, config),
      doppler: finite(track.doppler)
    })).filter(track => track.delay !== null && track.delay > 0 &&
      currentTrackStates.has(String(track.state || '').toUpperCase()));
    let bearingLocations = null;
    if (config?.process?.bearing?.enable === true) {
      try { bearingLocations = await apiJson('/api/locations'); }
      catch (_) { bearingLocations = {enabled: true, available: false, data: []}; }
    }

    let aircraft = [];
    let aircraftError = null;
    const adsbEnabled = config?.truth?.adsb?.enabled === true;
    const remoteIdEnabled = config?.truth?.remote_id?.enabled === true;
    if (adsbEnabled || remoteIdEnabled) {
      try {
        ({aircraft, aircraftError} = await readRadarDisplayTruth(config, frameTimestamp));
        aircraft = stabilizeAircraftSnapshots(aircraft, {
          scope: `${currentNode()}:map:${laneContext.enabled ? laneContext.id : 'single'}`, graceMs: 10000
        }).map(item => {
          // A fresh position may legitimately lack geometry. Never inherit a
          // prior channel's delay/Doppler or a prior frame's association.
          const currentGeometry = item._lane_geometry_current === true &&
            item._snapshot_stale !== true;
          const clean = {...item, radar_track_id: undefined, radar_track_state: undefined};
          if (!currentGeometry) { clean.delay = null; clean.doppler = null; }
          return clean;
        });
        // Association is radar evidence, not a presentation preference. Use
        // the same motion/uncertainty-expanded gates and ambiguity rejection
        // as the server scorecard instead of a second, tighter UI-only rule.
        const cpiSeconds = finite(config?.process?.data?.cpi) ?? .5;
        const span = {kmPerBin: resolution, cpiSeconds,
          dopplerResolutionHz: 1 / cpiSeconds,
          matchDelayKm: finite(config?.process?.bearing?.manifold_recorder?.max_delay_error_km) ?? .25,
          matchDopplerHz: finite(config?.process?.bearing?.manifold_recorder?.max_doppler_error_hz) ?? 5,
          maxTruthAgeS: finite(config?.process?.bearing?.manifold_recorder?.max_truth_age_s) ?? 3};
        const truthRows = aircraft.map((item, aircraftIndex) => [aircraftIndex, item])
          .filter(([, item]) => {
            if (item._lane_geometry_current !== true) return false;
            return item._snapshot_stale !== true && finite(item.delay) !== null &&
              finite(item.doppler) !== null;
          });
        // Association evidence must remain independent of whether the operator
        // has hidden the track cages on the geographic map.
        const associationTracks = tracks;
        const trackPoints = associationTracks.map((track, index) => ({index, rawDelay: track.delay,
          delay: track.delay, doppler: track.doppler,
          tracker: {id: track.id, state: track.state}}));
        const matched = associationGates && assignRadarPoints ? assignRadarPoints(
          trackPoints, truthRows, item => associationGates(span, item,
            frameTimestamp ?? Date.now(), 'tracker',
            finite(config?.truth?.adsb?.provisional_event_time_uncertainty_s) ?? 0),
          'tracker', tracker?.timestamp) : new Map();
        for (const [aircraftIndex, match] of matched) aircraft[aircraftIndex] = {
          ...aircraft[aircraftIndex], radar_track_id: match.tracker?.id,
          radar_track_state: match.tracker?.state
        };
        updateAircraftTrackHistories(aircraftTrackHistories, aircraft);
        if (Date.now() - aircraftTrailPersistAt > 5000) {
          aircraftTrailPersistAt = Date.now();
          try {
            localStorage.setItem(aircraftTrailStorageKey, JSON.stringify(
              Object.fromEntries([...aircraftTrackHistories].slice(-200))));
          } catch (_) { /* A full/private browser cache must not affect the map. */ }
        }
        prefetchAircraftPhotos(aircraft.filter(item => !item.remote_id));
        selectedAircraftId = selectRadarAssociatedAircraft(selectedAircraftId, aircraft,
          autoSelectRadarAircraft);
        selectedAircraftSnapshot = aircraft.find(item => aircraftIdentity(item) === selectedAircraftId) ||
          selectedAircraftSnapshot;
      } catch (_) {
        aircraft = stabilizeAircraftSnapshots([], {
          scope: `${currentNode()}:map:${laneContext.enabled ? laneContext.id : 'single'}`,
          graceMs: 10000
        });
        aircraftError = 'Aircraft positions temporarily unavailable';
      }
    }

    const tx = siteOffset(receiver, transmitter);
    const baseline = Math.hypot(tx.x, tx.y);
    const heading = Math.atan2(tx.y, tx.x);
    const radarTrackOverlay = item => {
      const path = ellipse(tx.x / 2, tx.y / 2, baseline, item.delay, heading);
      const geographic = localPathToCoordinates(receiver, path);
      const associatedAircraft = aircraft.find(candidate =>
        String(candidate.radar_track_id ?? '') === String(item.id));
      const associatedAltitude = associatedAircraft ? aircraftInfo(associatedAircraft).altitude : null;
      return {id: item.id, state: item.state, delay: item.delay,
        latitude: geographic.latitude, longitude: geographic.longitude,
        associatedAltitude, associatedColor: associatedAircraft ?
          aircraftAltitudeColor(associatedAircraft) : null};
    };
    const showStationarySingle = showStationary;
    const stationaryIds = new Set(array(bearingLocations?.data).filter(item => item?.stationary_clutter).map(item => item.id));
    const eligibleMapTracks = showStationarySingle ? tracks : tracks.filter(item => !stationaryIds.has(item.id));
    const visibleTracks = showRadarTracksOnMap ? eligibleMapTracks : [];
    const geographicAircraft = window.vectorwarpFusionAircraft?.mapAircraft(aircraft, fused, receiver) || aircraft;
    const mapAircraft = geographicAircraft.filter(item => item._radar_position || filterMapAircraft([item], coverage).length);
    updateAircraftTrackHistories(radarAircraftTrackHistories, mapAircraft.filter(item => item._radar_position));
    if (selectedAircraftId && !mapAircraft.some(item => aircraftIdentity(item) === selectedAircraftId)) {
      selectedAircraftId = null;
      selectedAircraftSnapshot = null;
    }
    const radarTrackOverlays = visibleTracks.map(item => radarTrackOverlay(item));
    // The map is also a bearing diagnostic: show every tracker state and every
    // finite estimate. Resolution remains a separate strict signal used by
    // downstream consumers. MapLibre receives these as one stable GeoJSON
    // source below rather than rebuilding a Plotly scene every CPI.
    const allBearingRows = array(bearingLocations?.data).filter(item => item &&
      (item.location || item.estimate || array(item.candidates).length));
    const bearingRows = showStationary ? allBearingRows : allBearingRows.filter(item => item.publishable !== false);
    const independentPositions = mapAircraft.filter(item => item._radar_position);
    const fusionEnvelopes = window.vectorwarpFusionAircraft?.envelopeGeoJson(fused, receiver, showFusionEnvelopes) || {type:'FeatureCollection',features:[]};
    const configuredDelayBins = Math.max(0, finite(config?.process?.ambiguity?.delayMax) ?? 0);
    const configuredExcessKm = configuredDelayBins * resolution;
    const viewportKey = ['map-topdown-local-v3', receiver.latitude, receiver.longitude, transmitter.latitude,
      transmitter.longitude, configuredExcessKm].join(':');
    if (!locationMapViewport || locationMapViewport.key !== viewportKey) {
      // Online ADS-B radius describes feed acquisition, not radar reach. Frame
      // a fresh map from the durable 24-hour radar-confirmed envelope instead.
      // Do this only at initialization/config change so new tracks never yank
      // an operator's active pan or zoom.
      const coverageRadii = array(coverage?.points).map(point => finite(point?.ground_range_km))
        .filter(value => value !== null && value >= 0).sort((left, right) => left - right);
      // A single stale or extreme reach sample must not zoom the operating map
      // out to a regional/continental view. Frame the durable 90th percentile,
      // but cap the initial view at the useful local operating area. Operators
      // can still pan and zoom without restriction.
      const coverageRadiusKm = coverageRadii.length ?
        coverageRadii[Math.floor((coverageRadii.length - 1) * .9)] : 0;
      const spanKm = Math.min(120, Math.max(30, baseline + configuredExcessKm, coverageRadiusKm * 2));
      locationMapViewport = {
        key: viewportKey,
        center: {lat: (receiver.latitude + transmitter.latitude) / 2,
          lon: (receiver.longitude + transmitter.longitude) / 2},
        zoom: Math.max(8, Math.min(12, 15.25 - Math.log2(spanKm)))
      };
    }
    const remoteIdCount = mapAircraft.filter(item => item.remote_id).length;
    renderHtml(document.getElementById('view-summary'), `${card(showRadarTracksOnMap ? visibleTracks.length : 'Off', 'Radar ellipses')}${card(independentPositions.length, 'Independent radar positions')}${showFusionEnvelopes ? card(fusionEnvelopes.features.length, 'Diagnostic envelopes') : ''}${card(mapAircraft.length, 'Aircraft shown')}${remoteIdEnabled ? card(remoteIdCount, 'Remote ID drones') : ''}${card(rawDetections.length, 'Detections')}${showRadarCoverageOnMap ? card(coverage?.supporting_passes ?? 0, laneContext.enabled ? `${laneContext.id} coverage passes` : 'Coverage passes') : card(bearingRows.length, 'Bearing estimates')}`);
    renderDetail('');
    const map = await ensureLocationMap(locationMapViewport);
    locationMapLayers.syncBearingOverlayLayers(map, bearingRows);
    locationMapLayers.syncFusionEnvelopeLayers(map, fusionEnvelopes);
    renderSelectedAircraftCard(mapAircraft);
    const siteList = [{...receiver, kind: 'receiver', name: receiver.name || 'Receiver'}];
    const seenTx = new Set();
    const addTxSite = (tx, fallbackName) => {
      const lat = finite(tx?.latitude), lon = finite(tx?.longitude);
      if (lat === null || lon === null) return;
      const key = `${lat.toFixed(4)}:${lon.toFixed(4)}`;
      if (seenTx.has(key)) return;
      seenTx.add(key);
      siteList.push({...tx, latitude: lat, longitude: lon, kind: 'transmitter', name: tx.name || fallbackName || 'Illuminator'});
    };
    addTxSite(transmitter, 'Illuminator');
    for (const lane of array(laneContext?.illuminators))
      if (lane?.enabled !== false && lane?.transmitter) addTxSite(lane.transmitter, lane.id);
    renderAircraftOverlays(mapAircraft, siteList, radarTrackOverlays, showRadarCoverageOnMap ? coverage : null);
    const trackStateLabel = tracks.length || independentPositions.length ?
      `${tracks.length} channel tracks · ${independentPositions.length} independent radar positions · ${mapAircraft.length} aircraft shown${showRadarTracksOnMap ? ' · ellipses shown' : ''}` :
      'No current radar tracks';
    setState(aircraftError || trackStateLabel,
      aircraftError ? 'warning' : independentPositions.length || tracks.length && showRadarTracksOnMap ? 'good' : 'warning');
  }

  async function renderEvaluation() {
    setupPlotScaffold();
    const [config, detection] = await Promise.all([getConfig(), apiJson('/api/detection')]);
    const enabled = config?.truth?.adsb?.enabled === true;
    let feed = null;
    let feedError = null;
    if (enabled) {
      try { feed = await getAdsb(); } catch (error) { feedError = error; }
    }
    const replayTruthDisabled = feed?.disabledForReplay === true;
    let aircraft = feed && typeof feed === 'object' && !replayTruthDisabled ?
      Object.entries(feed).map(([id, item]) => ({id, ...item})) : [];
    aircraft = stabilizeAircraftSnapshots(aircraft,
      {scope: 'evaluation', graceMs: enabled && !replayTruthDisabled ? 10000 : 0});
    const radar = detectionRows(detection);
    const truth = config?.truth?.adsb || {};
    renderHtml(document.getElementById('view-summary'), `${card(replayTruthDisabled ? 'Not replayed' : enabled ? (feedError ? 'Offline' : 'Online') : 'Disabled', 'ADS-B', feedError ? 'bad' : enabled && !replayTruthDisabled ? 'good' : '')}${card(aircraft.length, 'Aircraft')}${card(radar.length, 'Radar detections')}${card(finite(truth.display_range_km) === null ? 'Source range' : `${number(truth.display_range_km, 0)} km`, 'Range')}`);
    const detail = document.getElementById('view-detail');
    if (!enabled) {
      renderHtml(detail, empty('ADS-B is disabled', 'Enable ADS-B in Settings to use this page.', '<a class="button-link" href="/display/configuration">Open Settings</a>'));
      await emptyPlot('ADS-B is disabled.');
      setState('Disabled', 'warning');
      return;
    }
    if (replayTruthDisabled) {
      renderHtml(detail, empty('ADS-B is not replayed', 'Live ADS-B overlays are hidden during replay.'));
      await emptyPlot('Live ADS-B is hidden during replay.');
      setState('Not replayed', 'warning');
      return;
    }
    if (feedError) {
      renderHtml(detail, empty('ADS-B is unavailable', 'Radar continues without it.'));
      await emptyPlot('ADS-B feed unavailable; radar detections are not affected.');
      setState('ADS-B offline', 'bad');
      return;
    }
    const aircraftRows = aircraft.map(item => {
      const age = sourceAgeSeconds(item.timestamp);
      return `<tr><td>${escapeHtml(item.flight || item.callsign || item.hex || item.id)}</td><td>${number(item.delay, 2)}</td><td>${number(item.doppler, 1)}</td><td>${age === null ? '—' : `${number(age, 1)} s`}</td></tr>`;
    });
    renderHtml(detail, aircraft.length ? table(['Aircraft', 'Bistatic range (km)', 'Doppler (Hz)', 'Position age'], aircraftRows) : empty('No aircraft in the feed', 'ADS-B is connected.'));
    const traces = [
      {x: radar.map(item => item.delay), y: radar.map(item => item.doppler), type: 'scatter', mode: 'markers', name: radarVisualSemantics.labels.detection, legendrank: radarVisualSemantics.legendRank.detection, marker: {size: 8, color: radarVisualSemantics.colors.detection}, customdata: radar.map(item => item.snr), hovertemplate: 'Radar<br>Range %{x:.2f} km<br>Doppler %{y:.1f} Hz<br>SNR %{customdata:.1f} dB<extra></extra>'},
      {x: aircraft.map(item => finite(item.delay)), y: aircraft.map(item => finite(item.doppler)), type: 'scatter', mode: 'markers+text', name: radarVisualSemantics.labels.adsb, legendrank: radarVisualSemantics.legendRank.adsb, text: aircraft.map(aircraftLabel), hovertext: aircraft.map(item => aircraftHoverText(item, {delay: finite(item.delay), doppler: finite(item.doppler)})), textposition: 'top center', marker: {size: 10, color: aircraft.map(aircraftAltitudeColor), symbol: 'circle', line: {color: '#10251f', width: 1.2}}, hovertemplate: '%{hovertext}<extra></extra>'}
    ];
    await Plotly.react('data', traces, {...plotBase, xaxis: {title: 'Bistatic range (km)', gridcolor: '#47362e'}, yaxis: {title: 'Bistatic Doppler (Hz)', gridcolor: '#47362e'}}, plotConfig);
    setState(`ADS-B online · ${timeLabel(detection?.timestamp)}`, 'good');
  }

  async function renderTracks() {
    setupPlotScaffold();
    const fleet = await readInsightFleet();
    const allMode = (fleet.channels.length > 1 || fleet.nodes.length > 1) && isChannelAllActive(fleet);
    if (allMode) {
      const [fused, obsResults] = await Promise.all([
        localJson('/api/tracker/fused', {freshMs: 0, staleMs: 0, awaitFresh: true, storage: null}).catch(() => null),
        Promise.all(fleet.nodes.map(async node => ({
          node,
          observations: await nodeJson(node, '/api/radar/observations',
            {freshMs: 0, staleMs: 0, awaitFresh: true, storage: null}).catch(() => null)
        })))
      ]);
      const multipleNodes = fleet.nodes.length > 1;
      const fusedTracks = fused?.available === true ? array(fused.tracks) : [];
      const channelTracks = [];
      let latestStamp = finite(fused?.timestamp) ?? 0;
      for (const {node, observations} of obsResults) {
        for (const channel of array(observations?.channels)) {
          const sampleRate = finite(channel.delay_reference_sample_rate_hz);
          const kmPerBin = sampleRate && sampleRate > 0 ? 299792.458 / sampleRate : null;
          const label = channelDisplayName({nodeLabel: node.label, nodeId: node.id, id: channel.id}, multipleNodes);
          const stamp = finite(channel.tracks?.timestamp) ?? finite(channel.timestamp) ?? 0;
          if (stamp > latestStamp) latestStamp = stamp;
          for (const track of array(channel.tracks?.data)) {
            const delayKm = kmPerBin && finite(track.delay) !== null ? Number(track.delay) * kmPerBin : null;
            channelTracks.push({...track, channelLabel: label, rangeKm: delayKm});
          }
        }
      }
      const activeCount = channelTracks.filter(t => ['ACTIVE', 'CONFIRMED'].includes(String(t.state || '').toUpperCase())).length;
      const associatedCount = channelTracks.filter(t => String(t.state || '').toUpperCase() === 'ASSOCIATED').length;
      const coastingCount = channelTracks.filter(t => String(t.state || '').toUpperCase() === 'COASTING').length;
      renderHtml(document.getElementById('view-summary'), `${card(fusedTracks.length, 'Fused tracks')}${card(activeCount, 'Confirmed active')}${card(associatedCount, 'Associated candidates')}${card(coastingCount, 'Confirmed coasting')}`);
      const detail = document.getElementById('view-detail');
      const fusedSection = fusedTracks.length ?
        `<section class="info-card"><h2>Fused tracks</h2>${table(['Fused ID', 'State', 'Latitude', 'Longitude', 'Contributors'],
          fusedTracks.map(track => `<tr><td>${escapeHtml(track.id)}</td><td><span class="state-pill active">${escapeHtml(humanize(track.state))}</span></td><td>${number(track.latitude, 4)}</td><td>${number(track.longitude, 4)}</td><td>${escapeHtml(array(track.contributors).map(c => c.illuminator || c.channel || c.source_key).filter(Boolean).join(', ') || '—')}</td></tr>`))}</section>` : '';
      const rows = channelTracks.map(track => `<tr><td>${escapeHtml(track.channelLabel)}</td><td>${escapeHtml(track.id)}</td><td><span class="state-pill ${escapeHtml(String(track.state || '').toLowerCase())}">${escapeHtml(humanize(track.state))}</span></td><td>${number(track.rangeKm, 2)}</td><td>${number(track.doppler, 1)}</td><td>${integer(track.n)}</td></tr>`);
      const stateGuide = '<details class="statistics-table-details"><summary>Track states</summary><p>Tentative/Associated are candidates. Active is confirmed. Coasting is a confirmed track with missed detections.</p></details>';
      renderHtml(detail, fusedSection + stateGuide + (channelTracks.length ?
        table(['Node / Channel', 'Track', 'State', 'Bistatic range (km)', 'Doppler (Hz)', 'Observations'], rows) :
        empty('No confirmed tracks', 'No detection sequence meets the tracking rules across active channels.')));
      const byChannel = new Map();
      for (const track of channelTracks) {
        if (track.rangeKm === null || finite(track.doppler) === null) continue;
        if (!byChannel.has(track.channelLabel)) byChannel.set(track.channelLabel, []);
        byChannel.get(track.channelLabel).push(track);
      }
      const traces = [...byChannel.entries()].map(([label, items], index) => ({
        x: items.map(item => item.rangeKm),
        y: items.map(item => finite(item.doppler)),
        text: items.map(item => `${label}<br>Track ${item.id} (${item.state})`),
        type: 'scatter', mode: 'markers', name: label,
        marker: {size: 11, color: colors[index % colors.length]},
        hovertemplate: '%{text}<br>Range %{x:.2f} km<br>Doppler %{y:.1f} Hz<extra></extra>'
      }));
      if (traces.length) await Plotly.react('data', traces, {...plotBase, xaxis: {title: 'Bistatic range (km)', gridcolor: '#47362e'}, yaxis: {title: 'Bistatic Doppler (Hz)', gridcolor: '#47362e'}}, plotConfig);
      else await emptyPlot('No persistent tracks are currently available.', {xaxis: {title: 'Bistatic range (km)', gridcolor: '#47362e'}, yaxis: {title: 'Bistatic Doppler (Hz)', gridcolor: '#47362e'}});
      setState(`All channels · Frame ${timeLabel(latestStamp || null)}`, 'good');
      return;
    }
    const [config, tracker] = await Promise.all([getConfig(), apiJson('/api/tracker')]);
    const enabled = config?.process?.tracker?.enable === true;
    const tracks = array(tracker?.data);
    renderHtml(document.getElementById('view-summary'), `${card(tracker?.nActive ?? 0, 'Confirmed active')}${card(tracker?.nAssociated ?? 0, 'Associated candidates')}${card(tracker?.nCoasting ?? 0, 'Confirmed coasting')}${card(tracker?.nTentative ?? 0, 'Tentative candidates')}`);
    const detail = document.getElementById('view-detail');
    if (!enabled) {
      renderHtml(detail, empty('Tracking is disabled', 'Enable the tracker in Settings and restart radar processing.', '<a class="button-link" href="/display/configuration">Open Settings</a>'));
      await emptyPlot('Tracking is disabled.');
      setState('Disabled', 'warning');
      return;
    }
    const rows = tracks.map(track => `<tr><td>${escapeHtml(track.id)}</td><td><span class="state-pill ${escapeHtml(String(track.state || '').toLowerCase())}">${escapeHtml(humanize(track.state))}</span></td><td>${number(trackRangeKm(track.delay, config), 2)}</td><td>${number(track.doppler, 1)}</td><td>${integer(track.n)}</td></tr>`);
    const stateGuide = '<details class="statistics-table-details"><summary>Track states</summary><p>Tentative/Associated are candidates. Active is confirmed. Coasting is a confirmed track with missed detections.</p></details>';
    renderHtml(detail, stateGuide + (tracks.length ? table(['Track', 'State', 'Bistatic range (km)', 'Doppler (Hz)', 'Observations'], rows) : empty(tracker?.nTentative ? 'Waiting for track confirmation' : 'No confirmed tracks', tracker?.nTentative ? `${tracker.nTentative} tentative track${tracker.nTentative === 1 ? ' needs' : 's need'} more detections.` : 'No detection sequence meets the tracking rules.')));
    const traces = [];
    tracks.forEach((track, index) => {
      const ranges = array(track.associated_delay).map(value => trackRangeKm(value, config));
      const dopplers = array(track.associated_doppler).map(value => finite(value));
      const color = colors[index % colors.length];
      traces.push({x: ranges, y: dopplers, type: 'scatter', mode: 'lines+markers', name: `Track ${track.id}`, line: {color, width: 2}, marker: {size: ranges.map((_, point) => point === ranges.length - 1 ? 11 : 5), color}, customdata: array(track.associated_state), hovertemplate: `Track ${escapeHtml(track.id)}<br>Range %{x:.2f} km<br>Doppler %{y:.1f} Hz<br>%{customdata}<extra></extra>`});
    });
    if (traces.length) await Plotly.react('data', traces, {...plotBase, xaxis: {title: 'Bistatic range (km)', gridcolor: '#47362e'}, yaxis: {title: 'Bistatic Doppler (Hz)', gridcolor: '#47362e'}}, plotConfig);
    else await emptyPlot(tracker?.nTentative ? 'Tentative tracks are forming.' : 'No persistent tracks are currently available.', {xaxis: {title: 'Bistatic range (km)', gridcolor: '#47362e'}, yaxis: {title: 'Bistatic Doppler (Hz)', gridcolor: '#47362e'}});
    setState(`Frame ${timeLabel(tracker?.timestamp)}`, 'good');
  }

  async function renderStatistics() {
    const context = await getLaneContext();
    const parameters = new URL(window.location.href).searchParams;
    const timing = parameters.get('timing') === 'exact' ? 'exact' : 'provisional';
    const timingLabel = timing === 'exact' ? 'Exact receiver-event alignment' :
      'Operational receiver-event alignment';
    const localMultiChannel = context.enabled && context.illuminators.length > 1;
    const fleet = typeof getFederatedChannels === 'function' ?
      await getFederatedChannels({fresh: true}).catch(error => {
        if (parameters.get('scope') === 'all' ||
            !parameters.has('scope') && !parameters.has('illuminator')) throw error;
        return null;
      }) : null;
    const networkCombinedAvailable = (fleet?.channels?.length ||
      context.illuminators.length) > 1 || (fleet?.nodes?.length || 1) > 1;
    const effectiveFleet = fleet || {
      nodes: [{id: currentNode(), label: 'Local', local: currentNode() === 'local'}],
      channels: context.illuminators.map(item => ({nodeId: currentNode(), item}))
    };
    const combinedScope = networkCombinedAvailable && (
      typeof resolveChannelAllScope === 'function' ?
        resolveChannelAllScope(effectiveFleet, 'channel-all') :
        (parameters.get('scope') === 'all' || (!parameters.has('scope') && !parameters.has('illuminator')))
    );
    let statistics, aggregate;
    if (combinedScope) {
      const kiosk = timing === 'provisional' && document.body.classList?.contains('distance-view');
      const rows = await federatedNodeJson(
        `/api/live-scorecard/association-basis?timing=${timing}` +
          (kiosk ? '&display=kiosk' : ''), fleet);
      // Read node availability first so an all-node outage keeps the established
      // cache/error semantics instead of being hidden by a secondary aggregate
      // request failure. The coordinator summary is already cached server-side.
      const networkSummary = kiosk ?
        await allChannelJson('/api/federation/statistics-summary').catch(() => {
          throw new Error('No radar node statistics could be refreshed');
        }) : null;
      aggregate = networkAssociationAggregate(rows, fleet, networkSummary);
      if (aggregate.unavailable_reason) {
        renderHtml(root, empty('Combined statistics unavailable', aggregate.unavailable_reason));
        setState(aggregate.availability_failure ? 'Radar observations unavailable' :
          'Scoring policies do not match', 'warning');
        return;
      }
      statistics = aggregate;
    } else {
      const endpoint = timing === 'exact' ? '/api/live-scorecard?timing=exact' : '/api/live-scorecard/provisional';
      [statistics, aggregate] = await Promise.all([
        apiJson(endpoint), localMultiChannel ? allChannelJson(endpoint) : null]);
      aggregate ||= statistics;
    }
    const multiChannel = combinedScope || localMultiChannel;
    const aggregateAssociation = aggregate?.overall_association_statistics || {};
    const channelAssociationRows = array(aggregate?.illuminators).map(channel => {
      const value = channel.association_statistics || {};
      const exposure = channel.cpi_exposure || {};
      return `<tr><td>${escapeHtml(channel.identity?.illuminator || channel.selected_channel)}</td><td>${integer(value.detection?.associated_passes)} / ${integer(value.detection?.eligible_adsb_passes)}</td><td>${percent(value.detection?.yield, 1)}</td><td>${integer(value.tracking?.associated_passes)} / ${integer(value.tracking?.detected_passes)}</td><td>${percent(value.tracking?.yield, 1)}</td><td>${number(exposure.seconds, 1)} s</td><td>${percent(exposure.detection_fraction, 1)}</td><td>${percent(exposure.operational_track_fraction, 1)}</td></tr>`;
    });
    const windows = {...(statistics?.windows || {})};
    if (statistics?.current_setup_lifetime)
      windows.lifetime = statistics.current_setup_lifetime;
    const periods = [['Past 24 hours', windows.day], ['All time', windows.lifetime]];
    const lifetime = windows.lifetime || {};
    const day = windows.day || {};
    const coverage = day;
    const limits = statistics?.limits || {};
    const scoreRows = periods.map(([label, item = {}]) => `<tr><td>${label}</td><td>${integer(item.eligible_passes)}</td><td>${percent(item.detection_yield, 1)}</td><td>${percent(item.tracking_yield, 1)}</td></tr>`);
    const cpiExposureRows = periods.map(([label, item = {}]) => {
      const exposure = item.cpi_exposure || {};
      const completeness = exposure.complete === false ?
        `Partial · ${integer(exposure.excluded_archived_passes)} archived passes excluded` :
        'Complete';
      return `<tr><td>${label}</td><td>${number(exposure.eligible_seconds, 1)} s</td><td>${percent(exposure.detection_fraction, 1)}</td><td>${percent(exposure.missed_detection_fraction, 1)}</td><td>${percent(exposure.operational_track_fraction, 1)}</td><td>${percent(exposure.operationally_untracked_fraction, 1)}</td><td>${escapeHtml(completeness)}</td></tr>`;
    });
    const outcomeRows = periods.map(([label, item = {}]) => `<tr><td>${label}</td><td>${integer(item.out_of_config_passes)}</td><td>${integer(item.eligible_no_radar_return)}</td><td>${integer(item.detected_not_tracked)}</td><td>${integer(item.tracked_passes)}</td></tr>`);
    const exclusionRows = periods.map(([label, item = {}]) => `<tr><td>${label}</td><td>${integer(item.out_of_span?.below_detection_floor)}</td><td>${integer(item.out_of_span?.above_delay_ceiling)}</td><td>${integer(item.out_of_span?.outside_doppler_span)}</td><td>${integer(item.out_of_span?.stale_truth)}</td><td>${integer(item.out_of_span?.missing_exact_timing)}</td><td>${integer(item.out_of_span?.beyond_clutter_cancellation)}</td></tr>`);
    const activePasses = array(statistics.active_passes);
    const activeEligible = activePasses.filter(item => (finite(item.eligible_cpis) ?? 0) >= 3)
      .sort((left, right) => (finite(right.tracked_cpis) ?? 0) - (finite(left.tracked_cpis) ?? 0) ||
        (finite(right.detected_cpis) ?? 0) - (finite(left.detected_cpis) ?? 0) ||
        (finite(right.eligible_cpis) ?? 0) - (finite(left.eligible_cpis) ?? 0));
    const activeRows = activeEligible.map(item => `<tr><td>${escapeHtml(item.flight || item.hex)}</td><td>${escapeHtml(humanize(item.status))}</td><td>${number(item.cpi_exposure?.eligible_seconds, 1)} s</td><td>${percent(item.cpi_exposure?.detection_fraction, 1)}</td><td>${percent(item.cpi_exposure?.operational_track_fraction, 1)}</td><td>${number(item.last_truth?.delay_km, 2)}</td><td>${number(item.last_truth?.doppler_hz, 1)}</td></tr>`);
    const scoredFinalized = (array(statistics.recent_scored_passes).length ?
      array(statistics.recent_scored_passes) : array(statistics.recent_finalized_passes)
        .filter(item => (finite(item.eligible_cpis) ?? 0) >= 3))
      .sort((left, right) => (finite(right.finalized_at) ?? 0) -
        (finite(left.finalized_at) ?? 0));
    const finalizedRows = scoredFinalized.slice(0, 25).map(item => `<tr><td>${escapeHtml(item.flight || item.hex)}</td><td>${escapeHtml(humanize(item.outcome))}</td><td>${number(item.cpi_exposure?.eligible_seconds, 1)} s</td><td>${percent(item.cpi_exposure?.detection_fraction, 1)}</td><td>${percent(item.cpi_exposure?.operational_track_fraction, 1)}</td><td>${timeLabel(item.finalized_at)}</td></tr>`);
    const quality = statistics.data_quality || {};
    const yieldFraction = value => Math.max(0, Math.min(1, finite(value) ?? 0));
    const yieldChart = (rows, label) => rows.length ? `<div class="statistics-yield-chart" role="img" aria-label="${escapeHtml(label)}">
      ${rows.map(([name, item = {}]) => `<div class="statistics-yield-row"><span>${escapeHtml(name)}</span><div class="statistics-yield-bars" title="Detection ${percent(item.detection_yield, 1)}; tracking ${percent(item.tracking_yield, 1)}"><i class="detected" style="width:${(yieldFraction(item.detection_yield) * 100).toFixed(1)}%"></i><i class="tracked" style="width:${(yieldFraction(item.tracking_yield) * 100).toFixed(1)}%"></i></div><b>${percent(item.detection_yield, 0)} / ${percent(item.tracking_yield, 0)}</b><small>n=${integer(item.eligible_passes)}</small></div>`).join('')}
      <div class="statistics-yield-legend"><span class="detected">Detected</span><span class="tracked">Tracked</span><small>Percentages · eligible sample count</small></div></div>` : '';
    const directionBand = value => {
      const numbers = String(value || '').match(/\d+(?:\.\d+)?/g)?.map(Number) || [];
      return {minimum: numbers[0], maximum: numbers[1]};
    };
    const polarPoint = (angleDeg, radius) => {
      const radians = (angleDeg - 90) * Math.PI / 180;
      return [180 + radius * Math.cos(radians), 180 + radius * Math.sin(radians)];
    };
    const annularSector = (minimum, maximum, inner, outer) => {
      const [a, b] = polarPoint(minimum, outer);
      const [c, d] = polarPoint(maximum, outer);
      const [e, f] = polarPoint(maximum, inner);
      const [g, h] = polarPoint(minimum, inner);
      const large = maximum - minimum > 180 ? 1 : 0;
      if (inner <= .1)
        return `M 180 180 L ${a.toFixed(2)} ${b.toFixed(2)} A ${outer} ${outer} 0 ${large} 1 ${c.toFixed(2)} ${d.toFixed(2)} Z`;
      return `M ${a.toFixed(2)} ${b.toFixed(2)} A ${outer} ${outer} 0 ${large} 1 ${c.toFixed(2)} ${d.toFixed(2)} L ${e.toFixed(2)} ${f.toFixed(2)} A ${inner} ${inner} 0 ${large} 0 ${g.toFixed(2)} ${h.toFixed(2)} Z`;
    };
    const directionColor = value => {
      const strength = yieldFraction(value);
      return `hsl(${(8 + strength * 158).toFixed(0)} 58% ${(34 + strength * 9).toFixed(0)}%)`;
    };
    const directionSky = (jointBands, metric, title, id) => {
      const observed = Object.entries(jointBands || {}).map(([name, item]) => {
        const [azimuthName, elevationName] = name.split('|');
        return {item, azimuthName: item.azimuth_band || azimuthName,
          elevationName: item.elevation_band || elevationName,
          azimuth: directionBand(item.azimuth_band || azimuthName),
          elevation: directionBand(item.elevation_band || elevationName)};
      }).filter(entry => Number.isFinite(entry.azimuth.minimum) &&
        Number.isFinite(entry.azimuth.maximum) && Number.isFinite(entry.elevation.minimum) &&
        Number.isFinite(entry.elevation.maximum));
      const azimuths = [[0, 45], [45, 90], [90, 135], [135, 180], [180, 225],
        [225, 270], [270, 315], [315, 360]];
      const elevations = [[0, 2], [2, 5], [5, 10], [10, 15], [15, 30], [30, 90]]
        .map(([minimum, maximum]) => [`${minimum}-${maximum}`, {minimum, maximum}]);
      const entries = azimuths.flatMap(([azimuthMinimum, azimuthMaximum]) =>
        elevations.map(([elevationName, elevation]) => {
          const match = observed.find(entry => entry.azimuth.minimum === azimuthMinimum &&
            entry.azimuth.maximum === azimuthMaximum &&
            entry.elevation.minimum === elevation.minimum &&
            entry.elevation.maximum === elevation.maximum);
          return match || {item: {}, azimuthName: `${azimuthMinimum}-${azimuthMaximum}`,
            elevationName, azimuth: {minimum: azimuthMinimum, maximum: azimuthMaximum},
            elevation};
        }));
      const elevationIndex = new Map(elevations.map(([name], index) => [name, index]));
      const radius = 137, ring = radius / elevations.length;
      const cells = entries.map(entry => {
        const index = elevationIndex.get(entry.elevationName);
        const outer = radius - index * ring;
        const inner = Math.max(0, radius - (index + 1) * ring);
        const eligible = finite(entry.item.eligible_passes) ?? 0;
        const countName = metric === 'tracking_yield' ? 'tracked_passes' : 'detected_passes';
        const successes = finite(entry.item[countName]) ?? 0;
        const value = finite(entry.item[metric]);
        const fill = eligible > 0 && value !== null ? directionColor(value) : '#292321';
        const path = annularSector(entry.azimuth.minimum, entry.azimuth.maximum, inner, outer);
        const label = eligible > 0 ? `${entry.azimuthName}° azimuth, ${entry.elevationName}° elevation: ${metric === 'tracking_yield' ? 'tracking' : 'detection'} ${successes}/${eligible} (${percent(value, 1)})` : `${entry.azimuthName}° azimuth, ${entry.elevationName}° elevation: no qualifying passes`;
        const selected = entry.azimuthName === statisticsDirectionSelection.azimuth &&
          entry.elevationName === statisticsDirectionSelection.elevation;
        return `<path class="direction-sky-cell${selected ? ' selected' : ''}" d="${path}" fill="${fill}" stroke="#120f0e" stroke-width="1.5" tabindex="-1" role="button" aria-label="${escapeHtml(label)}" data-direction-map="${id}" data-azimuth="${escapeHtml(entry.azimuthName)}" data-elevation="${escapeHtml(entry.elevationName)}" data-detail="${escapeHtml(label)}"><title>${escapeHtml(label)}</title></path>${eligible > 0 && eligible < 5 ? `<path d="${path}" fill="url(#${id}-hatch)" stroke="none" pointer-events="none"></path>` : ''}`;
      }).join('');
      const rings = elevations.map(([label], index) => {
        const value = radius - index * ring;
        return `<circle cx="180" cy="180" r="${value.toFixed(2)}"></circle><text x="${(184 + value * .72).toFixed(2)}" y="${(176 - value * .72).toFixed(2)}">${escapeHtml(label)}°</text>`;
      }).join('');
      const azimuthOptions = azimuths.map(([minimum, maximum]) => {
        const label = `${minimum}-${maximum}`;
        return `<option value="${label}"${label === statisticsDirectionSelection.azimuth ? ' selected' : ''}>${label}°</option>`;
      }).join('');
      const elevationOptions = elevations.map(([label]) => `<option value="${label}"${label === statisticsDirectionSelection.elevation ? ' selected' : ''}>${label}°</option>`).join('');
      const selectedDetail = entries.find(entry => entry.azimuthName === statisticsDirectionSelection.azimuth && entry.elevationName === statisticsDirectionSelection.elevation);
      const selectedEligible = finite(selectedDetail?.item?.eligible_passes) ?? 0;
      const selectedCount = finite(selectedDetail?.item?.[metric === 'tracking_yield' ? 'tracked_passes' : 'detected_passes']) ?? 0;
      const detail = selectedEligible > 0 ? `${statisticsDirectionSelection.azimuth}° azimuth, ${statisticsDirectionSelection.elevation}° elevation: ${metric === 'tracking_yield' ? 'tracking' : 'detection'} ${selectedCount}/${selectedEligible} (${percent(selectedDetail?.item?.[metric], 1)})` : `${statisticsDirectionSelection.azimuth}° azimuth, ${statisticsDirectionSelection.elevation}° elevation: no qualifying passes`;
      return `<div class="direction-sky"><strong>${escapeHtml(title)}</strong><svg viewBox="0 0 360 360" role="img" aria-label="${escapeHtml(title)}; north is up, horizon is outside, higher elevation is toward the center"><defs><pattern id="${id}-hatch" width="7" height="7" patternUnits="userSpaceOnUse" patternTransform="rotate(35)"><line x1="0" y1="0" x2="0" y2="7" stroke="rgb(255 255 255 / .34)" stroke-width="2"></line></pattern></defs><g class="direction-sky-cells">${cells}</g><g class="direction-sky-grid">${rings}<line x1="180" y1="43" x2="180" y2="317"></line><line x1="43" y1="180" x2="317" y2="180"></line></g><g class="direction-sky-cardinals"><text x="180" y="20">N</text><text x="340" y="185">E</text><text x="180" y="353">S</text><text x="20" y="185">W</text></g><text class="direction-sky-zenith" x="180" y="184">90°</text></svg><div class="direction-sky-controls" data-direction-map="${id}"><label>Sector<select data-direction-azimuth>${azimuthOptions}</select></label><label>Elevation<select data-direction-elevation>${elevationOptions}</select></label><output aria-live="polite">${escapeHtml(detail)}</output></div></div>`;
    };
    const directionalCoverage = (direction, scopeLabel, id) => {
      const joint = direction?.azimuth_elevation_strata?.bands || {};
      const evidenced = Object.entries(joint).filter(([, item]) =>
        (finite(item.eligible_passes) ?? 0) >= 5).sort((left, right) =>
        (finite(left[1].tracking_yield) ?? 0) - (finite(right[1].tracking_yield) ?? 0) ||
        (finite(right[1].eligible_passes) ?? 0) - (finite(left[1].eligible_passes) ?? 0));
      const selectedItem = Object.entries(joint).find(([name, item]) => {
        const [azimuth, elevation] = name.split('|');
        return (item.azimuth_band || azimuth) === statisticsDirectionSelection.azimuth &&
          (item.elevation_band || elevation) === statisticsDirectionSelection.elevation &&
          (finite(item.eligible_passes) ?? 0) > 0;
      });
      if (!selectedItem && evidenced.length) {
        const [azimuth, elevation] = evidenced[0][0].split('|');
        statisticsDirectionSelection = {
          azimuth: evidenced[0][1].azimuth_band || azimuth,
          elevation: evidenced[0][1].elevation_band || elevation};
      }
      let weakestText = 'No direction cell has five eligible passes yet; gaps are evidence gaps, not proven blind spots.';
      if (evidenced.length) {
        const [name, item] = evidenced[0];
        const [azimuth, elevation] = name.split('|');
        weakestText = `<strong>Lowest observed tracking rate (n ≥ 5):</strong> ${escapeHtml(item.azimuth_band || azimuth)}° azimuth, ${escapeHtml(item.elevation_band || elevation)}° elevation · tracked ${integer(item.tracked_passes)}/${integer(item.eligible_passes)} (${percent(item.tracking_yield, 1)}), detected ${integer(item.detected_passes)}/${integer(item.eligible_passes)} (${percent(item.detection_yield, 1)}).`;
      }
      return `<section class="info-card statistics-wide direction-coverage-card"><header><div><h2>Directional coverage</h2><p>${escapeHtml(scopeLabel)}</p></div></header><div class="direction-sky-pair">${directionSky(joint, 'tracking_yield', 'Tracking coverage', `${id}-tracking`)}${directionSky(joint, 'detection_yield', 'Detection coverage', `${id}-detection`)}</div><div class="direction-sky-legend"><span><i class="direction-gradient"></i>0% <b>yield</b> 100%</span><span class="direction-hatch-key">Striped: fewer than 5 qualifying passes</span><span class="direction-empty-key">Gray: no qualifying passes</span></div><p class="view-note direction-weakest">${weakestText}</p></section>`;
    };
    const bindDirectionCells = () => {
      if (typeof root?.querySelectorAll !== 'function') return;
      const select = (azimuth, elevation) => {
        statisticsDirectionSelection = {azimuth, elevation};
        for (const controls of root.querySelectorAll('.direction-sky-controls')) {
          controls.querySelector('[data-direction-azimuth]').value = azimuth;
          controls.querySelector('[data-direction-elevation]').value = elevation;
          const map = controls.dataset.directionMap;
          const cell = root.querySelector(`.direction-sky-cell[data-direction-map="${map}"][data-azimuth="${azimuth}"][data-elevation="${elevation}"]`);
          controls.querySelector('output').textContent = cell?.dataset.detail || `${azimuth}° azimuth, ${elevation}° elevation: no qualifying passes`;
        }
        for (const cell of root.querySelectorAll('.direction-sky-cell'))
          cell.classList.toggle('selected', cell.dataset.azimuth === azimuth &&
            cell.dataset.elevation === elevation);
      };
      for (const controls of root.querySelectorAll('.direction-sky-controls')) {
        if (controls.dataset.bound === 'true') continue;
        controls.dataset.bound = 'true';
        for (const input of controls.querySelectorAll('select')) input.addEventListener('change', () =>
          select(controls.querySelector('[data-direction-azimuth]').value,
            controls.querySelector('[data-direction-elevation]').value));
      }
      for (const cell of root.querySelectorAll('.direction-sky-cell')) {
        if (cell.dataset.bound === 'true') continue;
        cell.dataset.bound = 'true';
        const activate = () => select(cell.dataset.azimuth, cell.dataset.elevation);
        cell.addEventListener('click', activate); cell.addEventListener('focus', activate);
        cell.addEventListener('keydown', event => {
          if (event.key === 'Enter' || event.key === ' ') { event.preventDefault(); activate(); }
        });
      }
    };
    const associationFlow = (label, eligible, detection, tracking) => {
      const detected = finite(detection?.associated_passes) ?? 0;
      const tracked = finite(tracking?.associated_passes) ?? 0;
      const n = finite(eligible) ?? 0;
      const node = (name, value, denominator, yieldValue, tone) => `<div class="association-flow-node ${tone}"><span class="association-ring" style="--association-yield:${(yieldFraction(yieldValue) * 360).toFixed(1)}deg"><b>${percent(yieldValue, 1)}</b></span><strong>${escapeHtml(name)}</strong><small>${integer(value)} / ${integer(denominator)}</small></div>`;
      const trackingDenominator = finite(tracking?.detected_passes) ?? detected;
      return `<div class="association-flow" role="img" aria-label="${escapeHtml(label)}: ${integer(n)} eligible, ${integer(detected)} detected, ${integer(tracked)} tracked"><div class="association-flow-source"><b>${integer(n)}</b><span>${escapeHtml(label)}</span></div><div class="association-flow-branches" aria-hidden="true"><i></i><i></i></div><div class="association-flow-results">${node('Detected', detected, n, detection?.yield, 'detected')}${node('Tracked after detection', tracked, trackingDenominator, tracking?.yield, 'tracked')}</div></div>`;
    };
    const channelContributionVisual = contribution => {
      const n = finite(contribution?.eligible_aircraft_passes) ?? 0;
      if (!n) return '';
      const channels = array(contribution.channels);
      const metric = (value, label) => {
        const segments = [
          ['Shared', finite(value?.shared_by_multiple_channels) ?? 0, '#4dd4b0'],
          ...channels.map((channel, index) => [channel.channel,
            finite(value?.only_by_channel?.[channel.channel]) ?? 0,
            colors[(index + 2) % colors.length]]),
          ['Not caught', finite(value?.not_caught) ?? 0, '#554842']
        ];
        return `<div class="contribution-row"><strong>${escapeHtml(label)}</strong><div class="contribution-bar">${segments.map(([name, count, color]) => `<span style="width:${(count / n * 100).toFixed(3)}%;--segment-color:${color}" title="${escapeHtml(name)}: ${integer(count)}/${integer(n)}"></span>`).join('')}</div><div class="contribution-legend">${segments.map(([name, count, color]) => `<span style="--segment-color:${color}"><i></i>${escapeHtml(name)} <b>${integer(count)}</b></span>`).join('')}</div></div>`;
      };
      const channelCards = channels.map((channel, index) => `<article class="channel-contribution-card" style="--channel-color:${colors[(index + 2) % colors.length]}"><strong>${escapeHtml(channel.channel)}</strong><span><b>${integer(channel.unique_detection_contribution)}</b>unique detections</span><span><b>${integer(channel.unique_tracking_contribution)}</b>unique tracks</span><small>${integer(channel.eligible_only_on_channel)} passes eligible only here</small></article>`).join('');
      return `<section class="info-card statistics-wide contribution-card"><header><h2>Channel contribution</h2><span>Retained finalized passes · n=${integer(n)}</span></header>${metric(contribution.detection, 'Detection union')}${metric(contribution.tracking, 'Tracking union')}<div class="channel-contribution-grid">${channelCards}</div></section>`;
    };
    const trackPopulationVisual = (population, title = 'Track population') => {
      if (!population || !finite(population.retained_tracks)) return '';
      const total = finite(population.retained_tracks) || 0;
      const associated = finite(population.adsb_associated_tracks) || 0;
      const unassociated = finite(population.unassociated_tracks) || 0;
      const bands = population.similarity_bands || {};
      const high = finite(bands['high-similarity']) || 0;
      const moderate = finite(bands['moderate-similarity']) || 0;
      const low = finite(bands['low-similarity']) || 0;
      const unknown = (finite(bands['insufficient-reference']) || 0) +
        (finite(bands['insufficient-evidence']) || 0);
      const segment = (value, className, label) => value > 0 ?
        `<span class="${className}" style="width:${(value / Math.max(1, total) * 100).toFixed(3)}%" title="${escapeHtml(label)}: ${integer(value)}"></span>` : '';
      const featureLabels = {duration_s: 'Duration', observed_cpis: 'Observed CPIs',
        measured_fraction: 'Measured fraction', mean_absolute_doppler_hz: '|Doppler|',
        delay_motion_km: 'Range motion', doppler_motion_hz: 'Doppler motion',
        delay_step_km: 'Range motion / measured CPI',
        doppler_step_hz: 'Doppler motion / measured CPI'};
      const featureUnits = {duration_s: 's', observed_cpis: '', measured_fraction: '',
        mean_absolute_doppler_hz: 'Hz', delay_motion_km: 'km', doppler_motion_hz: 'Hz',
        delay_step_km: 'km', doppler_step_hz: 'Hz'};
      const comparisons = Object.entries(population.feature_comparison || {}).map(([name, values]) => {
        const matched = values?.associated || {}, unmatched = values?.unassociated || {};
        const maximum = Math.max(matched.p90 || 0, unmatched.p90 || 0,
          matched.median || 0, unmatched.median || 0, 1e-9);
        const left = Math.max(0, (matched.p10 || 0) / maximum * 100);
        const width = Math.max(1, ((matched.p90 || 0) - (matched.p10 || 0)) / maximum * 100);
        const matchedMedian = Math.max(0, Math.min(100, (matched.median || 0) / maximum * 100));
        const unmatchedMedian = Math.max(0, Math.min(100, (unmatched.median || 0) / maximum * 100));
        const unit = featureUnits[name] || '';
        return `<div class="track-feature"><strong>${escapeHtml(featureLabels[name] || humanize(name))}</strong><div class="track-feature-axis"><i class="associated-range" style="left:${left.toFixed(2)}%;width:${width.toFixed(2)}%"></i><i class="associated-median" style="left:${matchedMedian.toFixed(2)}%"></i><i class="unassociated-median" style="left:${unmatchedMedian.toFixed(2)}%"></i></div><small>Associated ${number(matched.median, name === 'measured_fraction' ? 2 : 1)}${unit} · unassociated ${number(unmatched.median, name === 'measured_fraction' ? 2 : 1)}${unit}</small></div>`;
      }).join('');
      const candidates = array(population.aircraft_like_candidates).slice(0, 8).map(track =>
        `<article class="track-candidate"><header><strong>${escapeHtml(track.channel ? `${track.channel} · ${track.track_id}` : `Track ${track.track_id}`)}</strong><b>${percent(track.similarity?.score, 0)}</b></header><span>${number(track.features?.duration_s, 1)} s · ${integer(track.observations)} CPIs · cell seen ${integer(track.similarity?.recurrence_count)}×</span><small>${number(track.delay_km?.minimum, 2)}–${number(track.delay_km?.maximum, 2)} km · ${number(track.doppler_hz?.minimum, 1)} to ${number(track.doppler_hz?.maximum, 1)} Hz</small></article>`).join('');
      const channelRows = array(population.channels).map(channel => `<tr><td>${escapeHtml(channel.channel)}</td><td>${integer(channel.adsb_associated_tracks)}</td><td>${integer(channel.unassociated_tracks)}</td><td>${integer(channel.similarity_bands?.['high-similarity'])}</td><td>${integer(channel.similarity_bands?.['moderate-similarity'])}</td><td>${integer(channel.similarity_bands?.['low-similarity'])}</td></tr>`);
      return `<section class="info-card statistics-wide track-population-card"><header><h2>${escapeHtml(title)}</h2><span>Operational track cohorts</span></header><div class="insight-stats insight-stats-four">${card(integer(total), 'Retained tracks')}${card(integer(associated), 'ADS-B associated')}${card(integer(unassociated), 'Unassociated with eligible ADS-B')}${card(integer(high), 'Aircraft-like motion')}</div><div class="track-population-bar">${segment(associated, 'associated', 'ADS-B associated')}${segment(high, 'high', 'Aircraft-like motion')}${segment(moderate, 'moderate', 'Moderate track-shape similarity')}${segment(low, 'low', 'Low track-shape similarity')}${segment(unknown, 'unknown', 'Insufficient evidence')}</div><div class="track-population-legend"><span class="associated">ADS-B associated ${integer(associated)}</span><span class="high">Aircraft-like ${integer(high)}</span><span class="moderate">Moderate ${integer(moderate)}</span><span class="low">Low ${integer(low)}</span>${unknown ? `<span class="unknown">Unscored ${integer(unknown)}</span>` : ''}</div>${comparisons ? `<div class="track-feature-grid"><div class="track-feature-key"><span class="associated">Associated central 80%</span><span class="unassociated">Unassociated median</span></div>${comparisons}</div>` : ''}${candidates ? `<h3>Most aircraft-like unassociated motion</h3><div class="track-candidate-grid">${candidates}</div>` : ''}${channelRows ? `<details class="statistics-table-details"><summary>Per-channel populations</summary>${table(['Channel', 'Associated', 'Unassociated', 'Aircraft-like', 'Moderate', 'Low'], channelRows)}</details>` : ''}</section>`;
    };
    const rangeSchematic = (bands, kind, title) => {
      const entries = Object.entries(bands || {}).sort((left, right) =>
        (finite(left[1]?.minimum) ?? directionBand(left[0]).minimum ?? 0) -
        (finite(right[1]?.minimum) ?? directionBand(right[0]).minimum ?? 0));
      if (!entries.length) return '';
      const shapes = entries.map(([name, item], index) => {
        const eligible = finite(item.eligible_passes) ?? 0;
        const color = eligible > 0 ? directionColor(item.tracking_yield) : '#292321';
        const support = eligible > 0 && eligible < 5 ? ' stroke-dasharray="5 5"' : '';
        if (kind === 'slant') {
          const radius = 25 + index * Math.min(15, 95 / Math.max(1, entries.length - 1));
          return `<circle cx="160" cy="130" r="${radius.toFixed(1)}" fill="none" stroke="${color}" stroke-width="9"${support}><title>${escapeHtml(name)} km: tracked ${integer(item.tracked_passes)}/${integer(item.eligible_passes)} (${percent(item.tracking_yield, 1)})</title></circle>`;
        }
        const focusOffset = 55;
        const rx = 62 + index * Math.min(13, 65 / Math.max(1, entries.length - 1));
        const ry = Math.sqrt(rx * rx - focusOffset * focusOffset);
        return `<ellipse cx="160" cy="130" rx="${rx.toFixed(1)}" ry="${ry.toFixed(1)}" fill="none" stroke="${color}" stroke-width="8"${support}><title>${escapeHtml(name)} km: tracked ${integer(item.tracked_passes)}/${integer(item.eligible_passes)} (${percent(item.tracking_yield, 1)})</title></ellipse>`;
      }).reverse().join('');
      const focus = kind === 'slant' ? `<circle cx="160" cy="130" r="7"></circle><text x="160" y="248">Receiver</text>` : `<circle cx="105" cy="130" r="7"></circle><circle cx="215" cy="130" r="7"></circle><text x="105" y="264">Receiver</text><text x="215" y="264">Transmitter</text>`;
      const chips = entries.map(([name, item]) => `<span style="--range-color:${directionColor(item.tracking_yield)}"><b>${escapeHtml(name)} km</b><small>T ${percent(item.tracking_yield, 0)} · n=${integer(item.eligible_passes)}</small></span>`).join('');
      return `<div class="range-schematic"><strong>${escapeHtml(title)}</strong><svg viewBox="0 0 320 280" role="img" aria-label="${escapeHtml(title)} tracking coverage schematic">${shapes}<g class="range-focus">${focus}</g></svg><div class="range-schematic-legend">${chips}</div></div>`;
    };
    const passCards = (items, recent = false) => array(items).map(item => {
      const eligible = finite(item.eligible_cpis) ?? 0;
      const detected = finite(item.detected_cpis) ?? 0;
      const tracked = finite(item.tracked_cpis) ?? 0;
      const exposure = item.cpi_exposure || {};
      const tone = tracked >= 3 ? 'tracked' : detected >= 3 ? 'detected' : 'missed';
      const state = recent ? humanize(item.outcome) : (tracked ? 'Tracked so far' : detected ? 'Detected so far' : humanize(item.status));
      return `<article class="pass-visual-card ${tone}"><header><strong>${escapeHtml(item.flight || item.hex)}</strong><span>${escapeHtml(state)}</span></header><div class="pass-visual-tallies"><span><b>${number(exposure.eligible_seconds, 1)} s</b>Eligible</span><span><b>${percent(exposure.detection_fraction, 1)}</b>Detected CPIs</span><span><b>${percent(exposure.operational_track_fraction, 1)}</b>Tracked CPIs</span></div>${recent ? `<small>${timeLabel(item.finalized_at)}</small>` : `<small>${number(item.last_truth?.delay_km, 2)} km · ${number(item.last_truth?.doppler_hz, 1)} Hz</small>`}</article>`;
    }).join('');
    const outcomeVisual = item => `<div class="outcome-visual">${[
      ['Outside search', item?.out_of_config_passes, 'outside'],
      ['No return', item?.eligible_no_radar_return, 'missed'],
      ['Detected only', item?.detected_not_tracked, 'detected'],
      ['Tracked', item?.tracked_passes, 'tracked']
    ].map(([label, value, tone]) => `<span class="${tone}"><b>${integer(value)}</b>${escapeHtml(label)}</span>`).join('')}</div>`;
    const exclusionVisual = item => {
      const excluded = item?.out_of_span || {};
      return `<div class="exclusion-visual">${[
        ['Below range', excluded.below_detection_floor], ['Above range', excluded.above_delay_ceiling],
        ['Outside Doppler', excluded.outside_doppler_span], ['Stale truth', excluded.stale_truth],
        ['Unusable alignment', excluded.missing_exact_timing],
        ['Beyond clutter', excluded.beyond_clutter_cancellation]
      ].map(([label, value]) => `<span><i></i><b>${integer(value)}</b>${escapeHtml(label)}</span>`).join('')}</div>`;
    };
    const limitsVisual = () => {
      const delaySpan = Math.max(.001, (finite(limits.delayMaxKm) ?? 1) -
        (finite(limits.delayMinKm) ?? 0));
      const clutterWidth = Math.max(0, Math.min(100,
        ((finite(limits.clutterMaxKm) ?? 0) - (finite(limits.delayMinKm) ?? 0)) /
        delaySpan * 100));
      return `<div class="limits-visual" role="img" aria-label="Delay Doppler search and strict match limits"><div class="limits-search"><span class="limits-clutter" style="width:${clutterWidth.toFixed(1)}%">Clutter</span><span class="limits-gate">±${number(limits.matchDelayKm, 2)} km<br>±${number(limits.matchDopplerHz, 1)} Hz</span><i class="limits-zero"></i></div><div class="limits-axis"><span>${number(limits.delayMinKm, 2)} km</span><b>Doppler ${number(limits.dopplerMinHz, 0)}…${number(limits.dopplerMaxHz, 0)} Hz</b><span>${number(limits.delayMaxKm, 2)} km</span></div></div>`;
    };
    const scoringPipeline = () => `<div class="scoring-pipeline" role="img" aria-label="Scoring evidence pipeline"><span class="complete"><i>1</i><b>Capture</b><small>${integer(quality.unique_cpi_frames)} CPI frames</small></span><span class="complete"><i>2</i><b>Alignment</b><small>${integer(statistics.association_lag_cpis)} CPI hold</small></span><span class="complete"><i>3</i><b>Truth match</b><small>${escapeHtml(timingLabel)}</small></span><span class="complete"><i>4</i><b>Pass qualification</b><small>≥3 searchable CPIs</small></span></div>`;
    const presenceTime = value => {
      const seconds = finite(value);
      if (seconds === null) return '—';
      if (seconds >= 3600) return `${number(seconds / 3600, 2)} h`;
      if (seconds >= 60) return `${number(seconds / 60, 1)} min`;
      return `${number(seconds, 1)} s`;
    };
    const cpiPresenceHero = (exposure = {}, scope = 'Selected channel') => {
      const seconds = finite(exposure.eligible_seconds) ?? finite(exposure.seconds);
      return `<div class="cpi-presence-block"><header><h2 title="Denominator: searchable CPIs while an eligible ADS-B aircraft was present.">Aircraft-presence CPI coverage</h2><p>${escapeHtml(scope)}</p></header><div class="insight-stats insight-stats-four statistics-distance-hero cpi-presence-hero">
        <article class="metric-card statistics-hero-eligible"><strong>${presenceTime(seconds)}</strong><span>Eligible aircraft-presence time</span><small>${integer(exposure.eligible_cpis ?? exposure.eligible)} CPIs</small></article>
        <article class="metric-card good statistics-hero-detected"><strong>${percent(exposure.detection_fraction, 1)}</strong><span>Detected CPIs</span><small>${integer(exposure.detected_cpis ?? exposure.detected)} CPIs</small></article>
        <article class="metric-card warning"><strong>${percent(exposure.missed_detection_fraction, 1)}</strong><span title="Eligible CPIs without a matched detection">Missed CPIs</span></article>
        <article class="metric-card good statistics-hero-tracked"><strong>${percent(exposure.operational_track_fraction, 1)}</strong><span>Operationally tracked CPIs</span><small>${percent(exposure.operationally_untracked_fraction, 1)} untracked</small></article>
      </div></div>`;
    };
    const measuredCoverageFraction = value => value?.complete === true ? value.fraction : value?.scored_fraction;
    const measuredCoverageDenominator = value => value?.complete === true ?
      value.eligible_seconds : value?.scored_seconds;
    const measuredCoverageSummary = (value = {}) => `<section class="info-card measured-coverage-summary"><h2>Measured track coverage</h2><dl>
      <div><dt>${value.complete ? 'Eligible' : 'Scored'} aircraft time covered</dt><dd>${percent(measuredCoverageFraction(value), 1)}</dd></div>
      <div><dt>Measured / ${value.complete ? 'eligible' : 'scored'} aircraft time</dt><dd>${presenceTime(value.measured_seconds)} / ${presenceTime(measuredCoverageDenominator(value))}</dd></div>
      <div><dt>Unscored aircraft time</dt><dd>${presenceTime(value.unscored_seconds)}</dd></div>
      <div><dt>Internal gaps · p50 / p95 / max</dt><dd>${[value.gap_p50_seconds, value.gap_p95_seconds, value.gap_max_seconds].map(presenceTime).join(' / ')}</dd></div>
      <div><dt>Evidence</dt><dd>${value.complete ? 'Retained aircraft-time union' : 'Incomplete or unavailable'}</dd></div>
    </dl></section>`;
    const kioskCpiVisuals = (coverage = {}, channels = [], singleChannel = false) => {
      const fraction = value => Math.max(0, Math.min(1, finite(value) ?? 0));
      const nodeCount = new Set(channels.map(channel => channel.node_label || channel.node_id)
        .filter(Boolean)).size;
      const freshness = aggregate?.stale_nodes?.length ? 'Cached · refresh delayed' :
        aggregate?.missing_nodes?.length ? 'Partial · node unavailable' : '';
      const bars = channels.map(channel => {
        const item = channel.measured_track_coverage || {};
        const label = channel.identity?.illuminator || channel.selected_channel || 'Channel';
        const node = channel.node_label || '';
        const name = node && label.endsWith(` (${node})`) ? label.slice(0, -node.length - 3) : label;
        const itemFraction = measuredCoverageFraction(item);
        const denominator = item.complete ? item.eligible_seconds : item.scored_seconds;
        return `<article class="cpi-kiosk-channel"><header><div><strong>${escapeHtml(name)}</strong>${node ? `<span>${escapeHtml(node)}</span>` : ''}</div><span>${presenceTime(denominator)} <small>${item.complete ? 'eligible' : 'scored'}</small></span></header>
          <div class="cpi-kiosk-bar tracked"><span class="cpi-kiosk-bar-track" role="img" aria-label="${escapeHtml(label)}: ${percent(itemFraction, 1)} measured track coverage${item.complete ? '' : ' of scored time'}"><i style="width:${fraction(itemFraction) * 100}%"></i></span><b>${percent(itemFraction, 1)}</b></div></article>`;
      }).join('');
      const coverageFraction = measuredCoverageFraction(coverage);
      const denominator = measuredCoverageDenominator(coverage);
      const gapDetails = coverage.continuity_complete ?
        [['p50', coverage.gap_p50_seconds], ['p95', coverage.gap_p95_seconds],
          ['Maximum', coverage.gap_max_seconds]].map(([label, value]) =>
          `<div><dt>${label}</dt><dd>${presenceTime(value)}</dd></div>`).join('') :
        `<div><dt>Observed</dt><dd>${integer(coverage.observed_internal_gap_count)} gaps</dd></div><div><dt>Scored exposure</dt><dd>${percent(coverage.available === false ? null : (finite(coverage.scored_seconds) ?? 0) / Math.max(finite(coverage.eligible_seconds) ?? 0, 1), 1)}</dd></div><div><dt>Unscored</dt><dd>${presenceTime(coverage.unscored_seconds)}</dd></div>`;
      return `<div class="statistics-kiosk-visuals${singleChannel ? ' statistics-single-kiosk-visuals' : ''}"><section class="cpi-kiosk-coverage" aria-labelledby="cpi-kiosk-title"><header><h2 id="cpi-kiosk-title">${freshness || (singleChannel ? 'Selected channel' : 'All channels &amp; nodes')}</h2><div class="cpi-kiosk-exposure"><div><strong>${nodeCount}</strong><span>Radar nodes</span></div><div><strong>${channels.length}</strong><span>Channels</span></div></div></header>
        <div class="cpi-kiosk-gauges"><article class="cpi-kiosk-gauge tracked"><h3>Measured track coverage</h3>
          <div class="cpi-kiosk-ring" role="img" aria-label="Measured track coverage: ${percent(coverageFraction, 1)} of ${coverage.complete ? 'eligible' : 'scored'} aircraft time">
            <svg viewBox="0 0 240 240" aria-hidden="true"><circle class="cpi-ring-track" cx="120" cy="120" r="98"/><circle class="cpi-ring-value" cx="120" cy="120" r="98" pathLength="100" stroke-dasharray="${fraction(coverageFraction) * 100} 100" transform="rotate(-90 120 120)"/></svg>
            <div><strong>${percent(coverageFraction, 1)}</strong><span>${coverage.available === false ? 'Unavailable' : coverage.complete ? coverage.eligible_seconds > 0 ? 'Measured' : 'No exposure' : 'Partial'}</span></div></div>
          <footer><div><strong>${presenceTime(coverage.measured_seconds)}</strong><span>Measured</span></div><div><strong>${presenceTime(denominator)}</strong><span>${coverage.complete ? 'Eligible' : 'Scored'} aircraft time</span></div></footer></article>
          <article class="cpi-kiosk-gauge cpi-kiosk-continuity"><h3>Track gaps</h3><dl>${gapDetails}</dl><footer><span>${coverage.continuity_complete ? `${integer(coverage.gap_count)} internal ${coverage.gap_count === 1 ? 'gap' : 'gaps'}` : 'Partial evidence'}</span><span>${coverage.unscored_seconds > 0 ? `${presenceTime(coverage.unscored_seconds)} unscored` : coverage.complete ? 'Retained evidence' : 'Incomplete evidence'}</span></footer></article></div></section>
        <section class="cpi-kiosk-comparison" aria-labelledby="cpi-kiosk-channel-title"><header><h2 id="cpi-kiosk-channel-title">Measured coverage by channel</h2></header>
          <div class="cpi-kiosk-axis" aria-label="Percent of eligible aircraft time">${[0,25,50,75,100].map(value => `<span>${value}%</span>`).join('')}</div>
          <div class="cpi-kiosk-channels" style="--channel-count:${Math.max(1, channels.length)}">${bars || '<p class="cpi-kiosk-empty">Waiting for channel evidence</p>'}</div></section></div>`;
    };
    const associationYieldRows = multiChannel ? [
      ['Overall', {eligible_passes: aggregateAssociation.eligible_adsb_passes,
        detection_yield: aggregateAssociation.detection?.yield,
        tracking_yield: aggregateAssociation.tracking?.yield}],
      ...array(aggregate?.illuminators).map(channel => {
        const value=channel.association_statistics||{};
        return [channel.identity?.illuminator||channel.selected_channel,
          {eligible_passes:value.detection?.eligible_adsb_passes,
            detection_yield:value.detection?.yield,tracking_yield:value.tracking?.yield}];
      })] : [];
    const formatDistM = value => {
      const m = finite(value);
      if (m === null) return '—';
      return Math.abs(m) >= 1000 ? `${number(m / 1000, 2)} km` : `${integer(m)} m`;
    };
    const formatSignedDistM = value => {
      const m = finite(value);
      if (m === null) return '—';
      const sign = m > 0 ? '+' : m < 0 ? '−' : '';
      const abs = Math.abs(m);
      return `${sign}${abs >= 1000 ? `${number(abs / 1000, 2)} km` : `${integer(abs)} m`}`;
    };
    const formatSignedVal = (value, digits = 1, unit = '') => {
      const v = finite(value);
      if (v === null) return '—';
      const sign = v > 0 ? '+' : v < 0 ? '−' : '';
      return `${sign}${number(Math.abs(v), digits)}${unit}`;
    };
    const formatPfa = value => {
      const v = finite(value);
      if (v === null) return '—';
      if (v === 0) return '0';
      if (v >= 0.01) return number(v, 4);
      const exp = Math.floor(Math.log10(Math.abs(v)));
      const mant = v / (10 ** exp);
      const sup = String(exp).replace(/-/g, '⁻').replace(/[0-9]/g, d => '⁰¹²³⁴⁵⁶⁷⁸⁹'[Number(d)]);
      return `${number(mant, 1)} × 10${sup}`;
    };
    const formatThresholdKm = item => {
      if (!item) return '—';
      if (finite(item.km)) return `${number(item.km, 1)} km`;
      if (item.censored && finite(item.lower_bound_km)) return `> ${number(item.lower_bound_km, 0)} km`;
      if (item.below_threshold) return 'Peak below';
      return '—';
    };
    const falseRatesVisual = (fr, channels = null, combined = false) => {
      if (!fr) return '';
      if (fr.available === false) {
        return `<section class="info-card radar-metrics-card"><header><div><h2>False track &amp; false alarm rates</h2></div><span class="state-pill">Unavailable</span></header>${empty('False rate metrics unavailable', fr.reason || 'Requires ADS-B truth.')}</section>`;
      }
      const ftr = combined && finite(fr.fleet_false_tracks_per_hour) ? fr.fleet_false_tracks_per_hour : fr.false_tracks_per_hour;
      const mtbft = combined && (finite(fr.fleet_mtbft_seconds) || finite(fr.fleet_mtbft_lower_bound_seconds)) ?
        (finite(fr.fleet_mtbft_seconds) ? presenceTime(fr.fleet_mtbft_seconds) : `> ${presenceTime(fr.fleet_mtbft_lower_bound_seconds)}`) :
        (finite(fr.mtbft_seconds) ? presenceTime(fr.mtbft_seconds) :
          finite(fr.mtbft_lower_bound_seconds) ? `> ${presenceTime(fr.mtbft_lower_bound_seconds)}` : '—');
      const ftrTone = !fr.tracker_enabled ? '' : ftr === null ? '' : ftr <= 2 ? 'good' : ftr <= 10 ? 'warning' : 'bad';
      const exposureHours = combined ? fr.fleet_wall_seconds : fr.observed_tracker_seconds;
      const pill = !fr.tracker_enabled ? 'Tracker disabled' :
        finite(exposureHours) && exposureHours > 0 ? `${presenceTime(exposureHours)} active` : 'Collecting';
      const chRows = combined ? array(channels).filter(c => c.false_rates?.available).map(c => {
        const f = c.false_rates;
        const m = finite(f.mtbft_seconds) ? presenceTime(f.mtbft_seconds) :
          finite(f.mtbft_lower_bound_seconds) ? `> ${presenceTime(f.mtbft_lower_bound_seconds)}` : '—';
        return `<tr><td>${escapeHtml(c.display_channel || c.identity?.illuminator || c.selected_channel)}</td><td>${f.false_tracks_per_hour === null ? '—' : `${number(f.false_tracks_per_hour, 1)}/h`}</td><td>${escapeHtml(m)}</td><td>${escapeHtml(formatPfa(f.pfa_per_cell))}</td><td>${number(f.false_detections_per_cpi, 2)}</td></tr>`;
      }) : [];
      return `<section class="info-card radar-metrics-card"><header><div><h2>False track &amp; false alarm rates</h2></div><span class="state-pill ${ftrTone === 'good' ? 'active' : ftrTone === 'warning' ? 'coasting' : ''}">${escapeHtml(pill)}</span></header><div class="radar-stat-tiles">
        <div class="radar-stat-tile ${ftrTone}"><strong>${!fr.tracker_enabled ? 'Off' : ftr === null ? '—' : `${number(ftr, 1)} / hr`}</strong><span>${combined ? 'Fleet false tracks / hr' : 'False tracks / hr'}</span><small>${fr.false_tracks_per_100_cpis === null ? 'No tracker CPIs' : `${number(fr.false_tracks_per_100_cpis, 2)} / 100 CPIs`}</small></div>
        <div class="radar-stat-tile ${ftrTone}"><strong>${!fr.tracker_enabled ? 'Off' : escapeHtml(mtbft)}</strong><span>Mean time between false tracks</span><small>${integer(fr.unassociated_tracks)} unassociated / ${integer(fr.total_operational_tracks)} tracks</small></div>
        <div class="radar-stat-tile"><strong>${escapeHtml(formatPfa(fr.pfa_per_cell))}</strong><span>Empirical Pfa (per cell)</span><small>${integer(fr.unassociated_detections)} unmatched / ${integer(fr.total_detections)} dets</small></div>
        <div class="radar-stat-tile"><strong>${fr.false_detections_per_cpi === null ? '—' : number(fr.false_detections_per_cpi, 2)}</strong><span>False detections / CPI</span><small>${fr.false_detections_per_100_cpis === null ? 'Waiting for CPIs' : `${number(fr.false_detections_per_100_cpis, 1)} / 100 CPIs`}</small></div>
      </div><dl>
        ${combined && finite(fr.false_tracks_per_hour) ? `<div><dt>Per-channel-hour FTR</dt><dd>${number(fr.false_tracks_per_hour, 1)} / ch·hr (${integer(fr.channel_count)} channels)</dd></div>` : ''}
        ${fr.non_aircraft_false_tracks_per_hour !== null && fr.non_aircraft_false_tracks_per_hour !== undefined ? `<div><dt>Clutter/noise FTR (excl. aircraft-like)</dt><dd>${combined && finite(fr.fleet_non_aircraft_false_tracks_per_hour) ? `${number(fr.fleet_non_aircraft_false_tracks_per_hour, 1)} / hr` : `${number(fr.non_aircraft_false_tracks_per_hour, 1)} ${combined ? '/ ch·hr' : '/ hr'}`} (${integer(fr.non_aircraft_false_tracks)} tracks · ${integer(fr.aircraft_like_unassociated_tracks)} aircraft-like excluded)</dd></div>` : ''}
        <div><dt>Searchable cells evaluated</dt><dd>${fr.evaluated_cells > 0 ? integer(fr.evaluated_cells) : '—'} across ${integer(fr.observed_detection_cpis)} CPIs</dd></div>
      </dl>${chRows.length ? `<details class="statistics-table-details"><summary>Per-channel false rates</summary>${table(['Channel', 'FTR', 'MTBFT', 'Pfa', 'False dets/CPI'], chRows)}</details>` : ''}</section>`;
    };
    const accuracyVisual = (acc, channels = null, combined = false) => {
      if (!acc) return '';
      const tr = acc.track?.range_m || {}, td = acc.track?.doppler_hz || {};
      const dr = acc.detection?.range_m || {}, dd = acc.detection?.doppler_hz || {};
      const brg = acc.bearing_deg || {};
      const g2 = acc.geolocation_2d_m || {}, g3 = acc.geolocation_3d_m || {};
      const hasBearing = acc.bearing_enabled === true || (brg.n || 0) > 0;
      const hasGeo = (g2.n || 0) > 0 || (g3.n || 0) > 0;
      const showRange = (tr.n || 0) > 0 ? tr : dr;
      const showDoppler = (td.n || 0) > 0 ? td : dd;
      const rangeSource = (tr.n || 0) > 0 ? 'Track' : 'Detection';
      const badge = hasBearing && hasGeo ? 'Array + Geolocation' : hasBearing ? 'Array bearing' : (g3.n || 0) > 0 ? '3D fusion' :
        (showRange.n || 0) > 0 ? `${rangeSource} n=${integer(showRange.n)}` : 'Collecting';
      const notes = array(acc.diagnostics).map(item =>
        `<p class="radar-calibration-note ${item.severity === 'warning' ? 'warning' : ''}">${escapeHtml(item.message)}</p>`).join('');
      const chRows = combined ? array(channels).filter(c => c.accuracy).map(c => {
        const a = c.accuracy;
        const r = (a.track?.range_m?.n || 0) > 0 ? a.track.range_m : a.detection?.range_m;
        const d = (a.track?.doppler_hz?.n || 0) > 0 ? a.track.doppler_hz : a.detection?.doppler_hz;
        return `<tr><td class="channel-cell">${escapeHtml(c.display_channel || c.identity?.illuminator || c.selected_channel)}</td><td>${r?.rmse === null || r?.rmse === undefined ? '—' : `${formatDistM(r.rmse)} (${formatSignedDistM(r.bias)})`}</td><td>${d?.rmse === null || d?.rmse === undefined ? '—' : `${number(d.rmse, 2)} Hz (${formatSignedVal(d.bias, 2, ' Hz')})`}</td>${hasBearing ? `<td>${a.bearing_deg?.rmse_deg === null || a.bearing_deg?.rmse_deg === undefined ? '—' : `${number(a.bearing_deg.rmse_deg, 1)}° (${formatSignedVal(a.bearing_deg.bias_deg, 1, '°')})`}</td>` : ''}</tr>`;
      }) : [];
      return `<section class="info-card radar-metrics-card"><header><div><h2>Accuracy vs. ADS-B truth</h2></div><span class="state-pill ${(showRange.n || 0) > 0 ? 'active' : ''}">${escapeHtml(badge)}</span></header><div class="radar-stat-tiles${hasBearing || hasGeo ? '' : ' radar-stat-tiles-two'}">
        <div class="radar-stat-tile"><strong>${formatDistM(showRange.rmse)}</strong><span>Bistatic range RMSE</span><small>Bias ${formatSignedDistM(showRange.bias)} · n=${integer(showRange.n)}</small></div>
        <div class="radar-stat-tile"><strong>${showDoppler.rmse === null || showDoppler.rmse === undefined ? '—' : `${number(showDoppler.rmse, 2)} Hz`}</strong><span>Doppler RMSE</span><small>Bias ${formatSignedVal(showDoppler.bias, 2, ' Hz')} · n=${integer(showDoppler.n)}</small></div>
        ${hasBearing ? `<div class="radar-stat-tile ${(brg.n || 0) >= 15 && Math.abs(brg.bias_deg || 0) >= 3 ? 'warning' : (brg.n || 0) > 0 ? 'good' : ''}"><strong>${brg.rmse_deg === null || brg.rmse_deg === undefined ? '—' : `${number(brg.rmse_deg, 1)}°`}</strong><span>Bearing RMSE (array)</span><small>Bias ${formatSignedVal(brg.bias_deg, 1, '°')} · n=${integer(brg.n)}</small></div>` : ''}
        ${hasGeo ? `<div class="radar-stat-tile good"><strong>${formatDistM((g3.n || 0) > 0 ? g3.cep50_m : g2.cep50_m)}</strong><span>${(g3.n || 0) > 0 ? '3D' : '2D'} Geolocation CEP50</span><small>CEP90 ${formatDistM((g3.n || 0) > 0 ? g3.cep90_m : g2.cep90_m)} · n=${integer((g3.n || 0) > 0 ? g3.n : g2.n)}</small></div>` : ''}
      </div>${notes}<dl>
        ${(dr.n || 0) > 0 && (tr.n || 0) > 0 ? `<div><dt>Raw detection RMSE / bias</dt><dd>${formatDistM(dr.rmse)} (${formatSignedDistM(dr.bias)}) · ${number(dd.rmse, 2)} Hz (${formatSignedVal(dd.bias, 2, ' Hz')})</dd></div>` : ''}
        ${(g3.n || 0) > 0 && (g2.n || 0) > 0 ? `<div><dt>2D horizontal CEP50 / CEP90</dt><dd>${formatDistM(g2.cep50_m)} / ${formatDistM(g2.cep90_m)} (n=${integer(g2.n)})</dd></div>` : ''}
        ${!hasBearing ? '<div><dt>Array bearing</dt><dd>Disabled (single-channel / non-array setup)</dd></div>' : ''}
        ${!hasGeo ? '<div><dt>2D / 3D geolocation CEP</dt><dd>Requires bearing array or ≥3 illuminators/nodes</dd></div>' : ''}
      </dl>${chRows.length ? `<details class="statistics-table-details"><summary>Per-channel accuracy</summary>${table(['Channel', 'Range RMSE (bias)', 'Doppler RMSE (bias)', ...(hasBearing ? ['Bearing RMSE (bias)'] : [])], chRows)}</details>` : ''}</section>`;
    };
    const fragmentationLatencyVisual = (frag, channels = null, combined = false) => {
      if (!frag) return '';
      const avgTracks = finite(frag.avg_tracks_per_pass);
      const fragTone = avgTracks === null ? '' : avgTracks <= 1.25 ? 'good' : avgTracks <= 2.0 ? 'warning' : 'bad';
      const tti = frag.time_to_initiate_s || {}, ttiCpi = frag.time_to_initiate_cpis || {};
      const detLat = frag.first_detection_latency_s || {}, d2t = frag.detection_to_track_latency_s || {};
      const chRows = combined ? array(channels).filter(c => c.track_fragmentation_latency).map(c => {
        const f = c.track_fragmentation_latency;
        return `<tr><td>${escapeHtml(c.display_channel || c.identity?.illuminator || c.selected_channel)}</td><td>${f.avg_tracks_per_pass === null ? '—' : number(f.avg_tracks_per_pass, 2)}</td><td>${percent(f.single_track_pass_fraction, 0)}</td><td>${f.time_to_initiate_s?.p50 === null || f.time_to_initiate_s?.p50 === undefined ? '—' : `${number(f.time_to_initiate_s.p50, 1)} s`}</td><td>${integer(f.tracked_passes_measured)}</td></tr>`;
      }) : [];
      return `<section class="info-card radar-metrics-card"><header><div><h2>Track fragmentation &amp; latency</h2></div><span class="state-pill ${fragTone === 'good' ? 'active' : fragTone === 'warning' ? 'coasting' : ''}">${frag.tracked_passes_measured > 0 ? `${integer(frag.tracked_passes_measured)} tracked ${combined ? 'ch-passes' : 'passes'}` : 'Collecting'}</span></header><div class="radar-stat-tiles">
        <div class="radar-stat-tile ${fragTone}"><strong>${avgTracks === null ? '—' : number(avgTracks, 2)}</strong><span>${combined ? 'Tracks / channel-pass' : 'Tracks / aircraft pass'}</span><small>Ideal 1.00 · max ${integer(frag.max_tracks_per_pass)}</small></div>
        <div class="radar-stat-tile ${fragTone}"><strong>${percent(frag.single_track_pass_fraction, 0)}</strong><span>Unbroken 1-track passes</span><small>${integer(frag.single_track_passes)} / ${integer(frag.tracked_passes_measured)} passes</small></div>
        <div class="radar-stat-tile"><strong>${tti.p50 === null || tti.p50 === undefined ? '—' : `${number(tti.p50, 1)} s`}</strong><span>Time-to-initiate (p50)</span><small>${ttiCpi.p50 === null || ttiCpi.p50 === undefined ? 'From first eligible CPI' : `${number(ttiCpi.p50, 1)} CPIs · p90 ${number(tti.p90, 1)} s`}</small></div>
        <div class="radar-stat-tile"><strong>${d2t.p50 === null || d2t.p50 === undefined ? '—' : `${number(d2t.p50, 1)} s`}</strong><span>Detection → track (p50)</span><small>First detection p50: ${detLat.p50 === null || detLat.p50 === undefined ? '—' : `${number(detLat.p50, 1)} s`}</small></div>
      </div><dl>
        <div><dt>Initiation latency mean / p90</dt><dd>${tti.mean === null || tti.mean === undefined ? '—' : `${number(tti.mean, 1)} s (${number(ttiCpi.mean, 1)} CPIs)`} / ${tti.p90 === null || tti.p90 === undefined ? '—' : `${number(tti.p90, 1)} s (${number(ttiCpi.p90, 1)} CPIs)`}</dd></div>
        ${finite(frag.mean_track_reacquisitions) ? `<div><dt>Mean track reacquisitions / pass</dt><dd>${number(frag.mean_track_reacquisitions, 2)}</dd></div>` : ''}
      </dl>${chRows.length ? `<details class="statistics-table-details"><summary>Per-channel fragmentation</summary>${table(['Channel', 'Tracks / pass', '1-track %', 'TTI p50', 'Passes'], chRows)}</details>` : ''}</section>`;
    };
    const formatBackendLabel = value => {
      const text = String(value || '').trim();
      if (!text) return 'Active';
      return text.split(/,\s*/).map(part => {
        const low = part.toLowerCase();
        if (low === 'cpu') return 'CPU';
        if (low === 'gpu') return 'GPU';
        if (low === 'vulkan-resident' || low === 'gpu-resident') return 'Vulkan GPU (resident)';
        if (low === 'vulkan') return 'Vulkan GPU';
        if (low === 'metal') return 'Metal GPU';
        if (low === 'cuda') return 'CUDA GPU';
        return humanize(part);
      }).join(', ');
    };
    const rfSparklineSvg = history => {
      const pts = array(history).filter(p => finite(p?.noise_db) || finite(p?.ccr_db));
      if (pts.length < 2) return '';
      const w = 440, h = 84, pad = 8;
      const plotSeries = (values, color, label) => {
        const clean = values.map((v, idx) => finite(v) ? [idx, v] : null).filter(Boolean);
        if (clean.length < 2) return {path: '', range: ''};
        const ys = clean.map(([, v]) => v);
        const minY = Math.min(...ys), maxY = Math.max(...ys);
        const spanY = Math.max(4.0, maxY - minY);
        const loY = (minY + maxY) / 2 - spanY / 2;
        const d = clean.map(([idx, v], i) => {
          const x = pad + (idx / Math.max(1, pts.length - 1)) * (w - pad * 2);
          const y = h - pad - ((v - loY) / spanY) * (h - pad * 2);
          return `${i === 0 ? 'M' : 'L'}${x.toFixed(1)} ${y.toFixed(1)}`;
        }).join(' ');
        return {
          path: `<path d="${d}" fill="none" stroke="${color}" stroke-width="2" stroke-linejoin="round" stroke-linecap="round"><title>${escapeHtml(label)}: ${number(minY, 1)} to ${number(maxY, 1)} dB</title></path>`,
          range: `${number(minY, 1)}…${number(maxY, 1)} dB`
        };
      };
      const noise = plotSeries(pts.map(p => p.noise_db), '#4dd4b0', 'Noise floor');
      const ccr = plotSeries(pts.map(p => p.ccr_db), '#ff8754', 'Clutter cancellation');
      if (!noise.path && !ccr.path) return '';
      return `<div class="rf-sparkline"><svg viewBox="0 0 ${w} ${h}" role="img" aria-label="Noise floor and clutter cancellation trend">${noise.path}${ccr.path}</svg><div class="rf-sparkline-legend">${noise.path ? `<span class="noise">Noise ${escapeHtml(noise.range)}</span>` : ''}${ccr.path ? `<span class="ccr">CCR ${escapeHtml(ccr.range)}</span>` : ''}<small>${pts.length} pts</small></div></div>`;
    };
    const rfHealthVisual = (rf, channels = null, combined = false) => {
      if (!rf) return '';
      const ccr = rf.ccr_db || {}, iso = rf.direct_path_isolation_db || {};
      const nf = rf.noise_floor_db || {}, zr = rf.zero_doppler_residual_db || {};
      const atsc = rf.atsc_pilot_suppression_db || {}, dr = rf.dynamic_range_db || {};
      const ccrVal = finite(ccr.median) ?? finite(ccr.latest) ?? finite(ccr.mean);
      const isoVal = finite(iso.mean) ?? finite(iso.latest);
      const nfVal = finite(nf.latest) ?? finite(nf.mean);
      const zrVal = finite(zr.mean) ?? finite(zr.latest);
      const stab = rf.noise_floor_stability || 'collecting';
      const stabTone = stab === 'stable' ? 'active' : stab === 'drifting' ? 'coasting' : '';
      const stabTileTone = stab === 'stable' ? 'good' : stab === 'drifting' ? 'warning' : stab === 'unstable' ? 'bad' : '';
      const ccrTone = !rf.clutter_enabled ? '' : ccrVal === null ? '' : ccrVal >= 25 ? 'good' : ccrVal >= 12 ? 'warning' : 'bad';
      const ccrDisplay = !rf.clutter_enabled ? 'Disabled' :
        ccrVal !== null ? `${number(ccrVal, 1)} dB` :
        finite(atsc.mean) ? `${number(atsc.mean, 1)} dB` : '—';
      const ccrSub = !rf.clutter_enabled ? 'Clutter canceller off' :
        ccrVal !== null ? (finite(ccr.min) && finite(ccr.max) ? `Range ${number(ccr.min, 1)}–${number(ccr.max, 1)} dB` : `n=${integer(ccr.n)} CPIs`) :
        finite(atsc.mean) ? 'ATSC pilot suppression' : 'Waiting for clutter frames';
      const isoDisplay = isoVal !== null ? `${formatSignedVal(isoVal, 1, ' dB')}` :
        finite(rf.configured_direct_path_null_db) && rf.configured_direct_path_null_db > 0 ? `${number(rf.configured_direct_path_null_db, 1)} dB` :
        finite(rf.direct_path_peak_db?.latest) ? `${number(rf.direct_path_peak_db.latest, 1)} dB` : '—';
      const isoLabel = isoVal !== null ? 'Direct-path isolation' :
        finite(rf.configured_direct_path_null_db) && rf.configured_direct_path_null_db > 0 ? 'Array direct-path null' :
        'Direct-path peak residual';
      const isoSub = isoVal !== null ? (isoVal >= 6 ? 'Surveillance null helping' : isoVal >= 0 ? 'Modest passive isolation' : 'Surveillance stronger than ref') :
        finite(rf.direct_path_peak_db?.latest) ? 'Above map noise floor' : 'Ref vs surveillance IQ';
      const chRows = combined ? array(channels).filter(c => c.rf_health).map(c => {
        const r = c.rf_health;
        return `<tr><td>${escapeHtml(c.display_channel || c.identity?.illuminator || c.selected_channel)}</td><td>${r.clutter_enabled === false ? 'Off' : finite(r.ccr_db?.median ?? r.ccr_db?.latest) ? `${number(r.ccr_db.median ?? r.ccr_db.latest, 1)} dB` : '—'}</td><td>${finite(r.direct_path_isolation_db?.mean) ? formatSignedVal(r.direct_path_isolation_db.mean, 1, ' dB') : '—'}</td><td>${finite(r.noise_floor_db?.latest) ? `${number(r.noise_floor_db.latest, 1)} dB` : '—'}</td><td>${finite(r.noise_floor_db?.std) ? `±${number(r.noise_floor_db.std, 2)} dB` : '—'}</td><td>${finite(r.zero_doppler_residual_db?.mean) ? `${formatSignedVal(r.zero_doppler_residual_db.mean, 1, ' dB')}` : '—'}</td></tr>`;
      }) : [];
      return `<section class="info-card radar-metrics-card"><header><div><h2>Clutter cancellation &amp; RF health</h2></div><span class="state-pill ${stabTone}">${escapeHtml(!rf.clutter_enabled ? 'Clutter off' : humanize(stab))}</span></header><div class="radar-stat-tiles">
        <div class="radar-stat-tile ${ccrTone}"><strong>${escapeHtml(ccrDisplay)}</strong><span>Clutter cancellation (CCR)</span><small>${escapeHtml(ccrSub)}</small></div>
        <div class="radar-stat-tile ${isoVal !== null && isoVal >= 6 ? 'good' : ''}"><strong>${escapeHtml(isoDisplay)}</strong><span>${escapeHtml(isoLabel)}</span><small>${escapeHtml(isoSub)}</small></div>
        <div class="radar-stat-tile ${stabTileTone}"><strong>${nfVal === null ? '—' : `${number(nfVal, 1)} dB`}</strong><span>Map noise floor</span><small>${finite(nf.std) ? `σ ±${number(nf.std, 2)} dB · span ${number(nf.span, 1)} dB` : 'Collecting stability'}</small></div>
        <div class="radar-stat-tile ${zrVal !== null && zrVal <= 2 ? 'good' : zrVal !== null && zrVal > 10 ? 'bad' : zrVal !== null && zrVal > 4 ? 'warning' : ''}"><strong>${zrVal === null ? '—' : `${formatSignedVal(zrVal, 1, ' dB')}`}</strong><span>Zero-Doppler residual</span><small>Dynamic range ${finite(dr.mean ?? dr.latest) ? `${number(dr.mean ?? dr.latest, 1)} dB` : '—'}</small></div>
      </div>${rfSparklineSvg(rf.history)}<dl>
        <div><dt>Clutter backend</dt><dd>${escapeHtml(formatBackendLabel(rf.clutter_backend || (rf.clutter_enabled ? 'active' : 'disabled')))}</dd></div>
        ${finite(atsc.mean) ? `<div><dt>ATSC pilot suppression</dt><dd>${number(atsc.mean, 1)} dB (n=${integer(atsc.n)})</dd></div>` : ''}
      </dl>${chRows.length ? `<details class="statistics-table-details"><summary>Per-channel RF health</summary>${table(['Channel', 'CCR', 'Isolation', 'Noise floor', 'Noise std', 'Zero-Doppler'], chRows)}</details>` : ''}</section>`;
    };
    const rangeCurveSvg = curve => {
      const pts = array(curve?.points);
      if (pts.length < 2) return empty('Collecting range S-curve', 'Needs at least two slant-range bands with eligible passes.');
      const w = 520, h = 250, ml = 46, mr = 18, mt = 18, mb = 36;
      const pw = w - ml - mr, ph = h - mt - mb;
      const maxR = Math.max(50, ...pts.map(p => finite(p.max_km) ?? p.mid_km));
      const sx = r => ml + Math.min(1, Math.max(0, r / maxR)) * pw;
      const sy = y => mt + (1 - Math.min(1, Math.max(0, y))) * ph;
      const gridY = [0, 0.25, 0.5, 0.75, 0.9, 1].map(v => {
        const y = sy(v);
        const ref = v === 0.5 || v === 0.9;
        return `<line x1="${ml}" y1="${y.toFixed(1)}" x2="${w - mr}" y2="${y.toFixed(1)}" class="${ref ? 'curve-ref-line' : 'curve-grid-line'}"/>` +
          `<text x="${ml - 6}" y="${(y + 3.5).toFixed(1)}" class="curve-axis-label" text-anchor="end">${Math.round(v * 100)}%</text>`;
      }).join('');
      const xStep = maxR <= 60 ? 10 : maxR <= 150 ? 25 : 50;
      const gridX = [];
      for (let r = 0; r <= maxR; r += xStep) {
        const x = sx(r);
        gridX.push(`<line x1="${x.toFixed(1)}" y1="${mt}" x2="${x.toFixed(1)}" y2="${h - mb}" class="curve-grid-line"/>` +
          `<text x="${x.toFixed(1)}" y="${h - mb + 15}" class="curve-axis-label" text-anchor="middle">${r}</text>`);
      }
      const makePath = field => pts.filter(p => finite(p[field]))
        .map((p, i) => `${i === 0 ? 'M' : 'L'}${sx(p.mid_km).toFixed(1)} ${sy(p[field]).toFixed(1)}`).join(' ');
      const pdPath = makePath('pd_smooth') || makePath('pd');
      const ptPath = makePath('pt_smooth') || makePath('pt');
      const errorBars = pts.map(p => {
        const x = sx(p.mid_km).toFixed(1);
        const detBar = finite(p.pd_lo) && finite(p.pd_hi) ?
          `<line x1="${x}" y1="${sy(p.pd_hi).toFixed(1)}" x2="${x}" y2="${sy(p.pd_lo).toFixed(1)}" stroke="rgb(255 135 84 / .42)" stroke-width="1.5"/>` : '';
        const detDot = finite(p.pd) ? `<circle cx="${x}" cy="${sy(p.pd).toFixed(1)}" r="4" fill="#ff8754" stroke="#181311" stroke-width="1.2"><title>${escapeHtml(p.band)} km · Pd ${percent(p.pd, 1)} (${p.detected}/${p.eligible})</title></circle>` : '';
        const trkDot = finite(p.pt) ? `<circle cx="${x}" cy="${sy(p.pt).toFixed(1)}" r="3.5" fill="#4dd4b0" stroke="#181311" stroke-width="1.2"><title>${escapeHtml(p.band)} km · Tracked ${percent(p.pt, 1)} (${p.tracked}/${p.eligible})</title></circle>` : '';
        return detBar + detDot + trkDot;
      }).join('');
      const marker = (km, yFrac, label, color) => {
        if (!finite(km)) return '';
        const x = sx(km), y = sy(yFrac);
        const kmText = Math.abs(km - Math.round(km)) < 0.05 ? number(km, 0) : number(km, 1);
        const alignRight = x > w - mr - 75;
        const tx = alignRight ? Math.max(ml + 4, x - 6) : Math.min(w - mr - 4, x + 5);
        return `<line x1="${x.toFixed(1)}" y1="${y.toFixed(1)}" x2="${x.toFixed(1)}" y2="${h - mb}" stroke="${color}" stroke-width="1.4" stroke-dasharray="4 3"/>` +
          `<circle cx="${x.toFixed(1)}" cy="${y.toFixed(1)}" r="4.5" fill="${color}" stroke="#120e0d" stroke-width="1.5"/>` +
          `<text x="${tx.toFixed(1)}" y="${Math.max(mt + 11, y - 6).toFixed(1)}" fill="${color}" font-size="10" font-weight="700" text-anchor="${alignRight ? 'end' : 'start'}">${escapeHtml(label)} ${kmText} km</text>`;
      };
      return `<div class="range-curve-wrap"><svg class="range-curve-svg" viewBox="0 0 ${w} ${h}" role="img" aria-label="Empirical detection and tracking probability versus receiver slant range">${gridY}${gridX.join('')}` +
        `${pdPath ? `<path d="${pdPath}" fill="none" stroke="#ff8754" stroke-width="2.4" stroke-linejoin="round"/>` : ''}` +
        `${ptPath ? `<path d="${ptPath}" fill="none" stroke="#4dd4b0" stroke-width="2.2" stroke-linejoin="round"/>` : ''}` +
        `${errorBars}${marker(curve.r90_detection?.km, 0.9, 'R90', '#f7c75f')}${marker(curve.r50_detection?.km, 0.5, 'R50', '#ff8754')}` +
        `<text x="${(ml + w - mr) / 2}" y="${h - 4}" class="curve-axis-title" text-anchor="middle">Receiver slant range (km)</text></svg>` +
        `<div class="statistics-yield-legend"><span class="detected">Pd (detection)</span><span class="tracked">Ptrack (confirmed)</span><small>95% Wilson CI · isotonic fit</small></div></div>`;
    };
    const rangeCurveAndLeaderboardVisual = (curve, leaderboard, combined = false) => {
      const resolvedCurve = curve?.points?.length ? curve :
        (window.VectorWarpRadarMetrics ? window.VectorWarpRadarMetrics.computeRangeCurve(
          combined ? aggregateAssociation.unique_aircraft_passes?.directional_coverage?.receiver_slant_range_strata?.bands :
            coverage.receiver_slant_range_strata?.bands) : null);
      if (!resolvedCurve && !leaderboard) return '';
      const classes = array(leaderboard?.classes);
      const maxKm = Math.max(1, ...classes.map(c => finite(c.max_confirmed_track?.slant_range_km) ?? 0));
      const classRows = classes.map((cls, idx) => {
        const rec = cls.max_confirmed_track;
        const km = finite(rec?.slant_range_km);
        const width = km !== null ? Math.max(4, Math.min(100, km / maxKm * 100)) : 0;
        const color = colors[idx % colors.length];
        const callsign = rec ? [rec.flight || rec.hex, rec.icao_type].filter(Boolean).join(' · ') : '';
        const meta = rec ? [callsign, finite(rec.altitude_ft) ? `${integer(rec.altitude_ft)} ft` : '', rec.channel || ''].filter(Boolean).join(' · ') : 'No confirmed track yet';
        return `<div class="range-class-row"><div class="range-class-head"><strong>${escapeHtml(cls.label)}</strong><b>${km === null ? '—' : `${number(km, 1)} km`}</b></div><div class="range-class-bar"><i style="width:${width.toFixed(1)}%;background:${color}"></i></div><div class="range-class-meta"><span>${escapeHtml(meta)}</span><small>n=${integer(cls.eligible_passes)} · Pd ${percent(cls.detection_yield, 0)} · Trk ${percent(cls.tracking_yield, 0)}</small></div></div>`;
      }).join('');
      const topRows = array(leaderboard?.top_overall).map((rec, index) =>
        `<tr><td>${index + 1}</td><td>${escapeHtml(rec.flight || rec.hex || '—')}</td><td>${escapeHtml(rec.icao_type || humanize(rec.aircraft_class))}</td><td>${number(rec.slant_range_km, 1)} km</td><td>${number(rec.delay_km, 1)} km</td><td>${finite(rec.altitude_ft) ? `${integer(rec.altitude_ft)} ft` : '—'}</td>${combined ? `<td>${escapeHtml(rec.channel || '—')}</td>` : ''}</tr>`);
      const farthest = leaderboard?.farthest_confirmed_track;
      return `<section class="info-card statistics-wide radar-metrics-card"><header><div><h2>Detection range vs. aircraft size &amp; Pd curve</h2></div><div class="range-curve-badges"><span class="state-pill active">R₅₀ ${escapeHtml(formatThresholdKm(resolvedCurve?.r50_detection))}</span><span class="state-pill">R₉₀ ${escapeHtml(formatThresholdKm(resolvedCurve?.r90_detection))}</span><span class="state-pill">Max ${farthest ? `${number(farthest.slant_range_km, 1)} km` : '—'}</span></div></header><div class="range-performance-pair">
        <div class="range-curve-panel"><h3>Empirical Pd vs. slant range</h3>${rangeCurveSvg(resolvedCurve)}<dl>
          <div><dt>50% detection / tracking range (R₅₀)</dt><dd>${escapeHtml(formatThresholdKm(resolvedCurve?.r50_detection))} / ${escapeHtml(formatThresholdKm(resolvedCurve?.r50_tracking))}</dd></div>
          <div><dt>90% detection / tracking range (R₉₀)</dt><dd>${escapeHtml(formatThresholdKm(resolvedCurve?.r90_detection))} / ${escapeHtml(formatThresholdKm(resolvedCurve?.r90_tracking))}</dd></div>
        </dl></div>
        <div class="range-leaderboard-panel"><h3>Max confirmed track range by class</h3>${classRows ? `<div class="range-leaderboard-list">${classRows}</div>` : empty('No confirmed range records yet', 'Populates from radar tracks confirmed against ADS-B.')}${topRows.length ? `<details class="statistics-table-details"><summary>Farthest confirmed tracks (Top ${topRows.length})</summary>${table(['#', 'Aircraft', 'Type / class', 'Slant range', 'Excess delay', 'Altitude', ...(combined ? ['Channel'] : [])], topRows)}</details>` : ''}</div>
      </div></section>`;
    };
    const radarMetricsBlocks = (source, channels = null, combined = false) => {
      const blocks = [
        falseRatesVisual(source?.false_rates, channels, combined),
        accuracyVisual(source?.accuracy, channels, combined),
        fragmentationLatencyVisual(source?.track_fragmentation_latency, channels, combined),
        rfHealthVisual(source?.rf_health, channels, combined),
        rangeCurveAndLeaderboardVisual(source?.range_pd_curve, source?.range_leaderboard, combined)
      ].filter(Boolean);
      return blocks.length ? `<div class="statistics-grid radar-metrics-grid">${blocks.join('')}</div>` : '';
    };
    if (combinedScope) {
      const unique = aggregateAssociation.unique_aircraft_passes || {};
      const combinedRows = [
        ['Unique passes (any channel)', {eligible_passes: unique.eligible_adsb_passes,
          detection_yield: unique.detection?.yield, tracking_yield: unique.tracking?.yield}],
        ['Per-channel opportunities (sum)', {eligible_passes: aggregateAssociation.eligible_adsb_passes,
          detection_yield: aggregateAssociation.detection?.yield,
          tracking_yield: aggregateAssociation.tracking?.yield}],
        ...array(aggregate?.illuminators).map(channel => {
          const value = channel.association_statistics || {};
          return [channel.identity?.illuminator || channel.selected_channel,
            {eligible_passes: value.eligible_adsb_passes,
              detection_yield: value.detection?.yield,
              tracking_yield: value.tracking?.yield}];
        })
      ];
      const updatedAt = Math.max(0, ...array(aggregate?.illuminators)
        .map(channel => finite(channel.updated_at) ?? 0));
      const uniqueDetectionPercent = Math.max(0, Math.min(100,
        (finite(unique.detection?.yield) ?? 0) * 100)).toFixed(1);
      const uniqueTrackingPercent = Math.max(0, Math.min(100,
        (finite(unique.tracking?.yield) ?? 0) * 100)).toFixed(1);
      const channelCpiCards = `<div class="cpi-channel-grid">${array(aggregate?.illuminators).map(channel => {
        const exposure = channel.cpi_exposure || {};
        const label = channel.identity?.illuminator || channel.selected_channel || 'Channel';
        return `<article class="cpi-channel-card"><strong>${escapeHtml(label)}</strong><span>${presenceTime(exposure.seconds)} eligible</span><b>${percent(exposure.detection_fraction, 1)} detected</b><small>${percent(exposure.operational_track_fraction, 1)} operationally tracked</small></article>`;
      }).join('')}</div>`;
      renderHtml(root, `<div class="statistics-page"><section class="statistics-section statistics-channel-overview"><header><h2>Combined aircraft-pass results · ${escapeHtml(timingLabel)}</h2></header><div class="insight-stats insight-stats-four statistics-distance-hero">
          <article class="metric-card statistics-hero-eligible"><strong>${integer(unique.eligible_adsb_passes)}</strong><span>Unique eligible aircraft passes</span></article>
          <article class="metric-card good statistics-hero-detected" style="--glance-yield:${uniqueDetectionPercent}%"><strong>${percent(unique.detection?.yield, 1)}</strong><span>Detected on any channel</span><small>${integer(unique.detection?.associated_passes)} / ${integer(unique.detection?.eligible_adsb_passes)} passes</small></article>
          <article class="metric-card good statistics-hero-tracked" style="--glance-yield:${uniqueTrackingPercent}%"><strong>${percent(unique.tracking?.yield, 1)}</strong><span>Tracked after detection</span><small>${integer(unique.tracking?.associated_passes)} / ${integer(unique.tracking?.detected_passes)} detected passes</small></article>
        </div><details class="statistics-details"><summary>Per-channel pass yields</summary>${yieldChart(combinedRows, 'Deduplicated union and additive per-channel detection and tracking yield')}</details>${measuredCoverageSummary(aggregateAssociation.measured_track_coverage)}${cpiPresenceHero(aggregateAssociation.cpi_exposure, 'All nodes and channels · additive channel-opportunity time')}${channelCpiCards}${kioskCpiVisuals(aggregateAssociation.measured_track_coverage, array(aggregate?.illuminators))}</section>
        <section class="statistics-section"><div class="statistics-grid">
          <section class="info-card statistics-combined-catch-duplicate" hidden><h2>Combined catch rate</h2>${associationFlow('Unique aircraft passes', unique.eligible_adsb_passes, unique.detection, unique.tracking)}</section>
          <section class="info-card" hidden><h2>Channel opportunity totals</h2>${associationFlow('Eligible channel-passes', aggregateAssociation.eligible_adsb_passes, aggregateAssociation.detection, aggregateAssociation.tracking)}<dl>
            <div><dt>Eligible channel-passes</dt><dd>${integer(aggregateAssociation.eligible_adsb_passes)}</dd></div>
            <div><dt>Detection associations</dt><dd>${integer(aggregateAssociation.detection?.associated_passes)}</dd></div>
            <div><dt>Tracking associations</dt><dd>${integer(aggregateAssociation.tracking?.associated_passes)}</dd></div>
            <div><dt>Audited ADS-B CPIs</dt><dd>${integer(aggregateAssociation.timing?.audited_aircraft_cpis)}</dd></div>
            <div><dt>Eligible channel-time</dt><dd>${number(aggregateAssociation.cpi_exposure?.seconds, 1)} s</dd></div>
            <div><dt>CPI detection / miss</dt><dd>${percent(aggregateAssociation.cpi_exposure?.detection_fraction, 1)} / ${percent(aggregateAssociation.cpi_exposure?.missed_detection_fraction, 1)}</dd></div>
            <div><dt>CPI operational track / untracked</dt><dd>${percent(aggregateAssociation.cpi_exposure?.operational_track_fraction, 1)} / ${percent(aggregateAssociation.cpi_exposure?.operationally_untracked_fraction, 1)}</dd></div>
          </dl></section>
        </div>${radarMetricsBlocks(aggregate, array(aggregate?.illuminators), true)}${channelContributionVisual(unique.channel_contribution)}${trackPopulationVisual(aggregateAssociation.track_population, 'All-channel track population')}${directionalCoverage(unique.directional_coverage, 'Finalized 24 h · combined · deduplicated by aircraft pass', 'combined-direction')}${channelAssociationRows.length ? `<details class="statistics-table-details"><summary>Per-channel values</summary>${table(['Channel', 'Detected / eligible', 'Detection yield', 'Tracked / detected', 'Tracking yield', 'Eligible time', 'Detected CPIs', 'Tracked CPIs'], channelAssociationRows)}</details>` : ''}</section></div>`);
      bindDirectionCells();
      setState(updatedAt ? `All channels · ${timeLabel(updatedAt)} · ${timingLabel.replace(/receiver-event\s*/i, '')}` :
        'All channels combined · Waiting for eligible ADS-B evidence', updatedAt ? 'good' : 'warning');
      if (aggregate.stale_nodes?.length || aggregate.missing_nodes?.length)
        setState(aggregate.stale_nodes?.length ? 'Refresh delayed · showing cached node statistics' :
          'Partial statistics · radar node unavailable', 'warning');
      return;
    }
    if (document.body.classList?.contains('distance-view')) {
      const associationEligible = lifetime.association_eligible_passes ??
        lifetime.eligible_passes;
      const selectedChannel = {identity:{illuminator:context.enabled ? context.id : 'Primary channel'},
        node_label:fleet?.nodes?.find(node => node.local)?.label || 'Local',
        measured_track_coverage: lifetime.measured_track_coverage || {}};
      renderHtml(root, `<div class="statistics-page"><section class="statistics-section statistics-channel-overview"><header><h2>Selected channel aircraft-pass results · ${escapeHtml(timingLabel)}</h2></header><div class="insight-stats insight-stats-four statistics-distance-hero">
        <article class="metric-card statistics-hero-eligible"><strong>${integer(associationEligible)}</strong><span>Comparable aircraft passes</span></article>
        <article class="metric-card good statistics-hero-detected"><strong>${percent(lifetime.detection_yield, 1)}</strong><span>Detected comparable passes</span><small>${integer(lifetime.detected_passes)} / ${integer(associationEligible)} passes</small></article>
        <article class="metric-card good statistics-hero-tracked"><strong>${percent(lifetime.tracking_yield, 1)}</strong><span>Tracked comparable passes</span><small>${integer(lifetime.tracked_passes)} / ${integer(associationEligible)} passes</small></article>
      </div>${kioskCpiVisuals(lifetime.measured_track_coverage, [selectedChannel], true)}</section></div>`);
      const laneState = context.enabled ? `${context.id} · ` : '';
      setState(statistics.error ? `${laneState}Collection warning · ${statistics.error}` :
        statistics.updated_at ? `${laneState}Updated ${timeLabel(statistics.updated_at)} · ${timingLabel}` : `${laneState}Waiting for eligible ADS-B evidence`,
      statistics.error ? 'warning' : statistics.updated_at ? 'good' : 'warning');
      return;
    }
    const bandOrder = value => finite(String(value).match(/-?\d+(?:\.\d+)?/)?.[0]) ?? Infinity;
    const bandEntries = bands => Object.entries(bands || {}).map(([name, item]) => [name, item])
      .sort((left, right) => (finite(left[1]?.minimum) ?? bandOrder(left[0])) -
        (finite(right[1]?.minimum) ?? bandOrder(right[0])));
    const stratumRows = (definition, bands) => bandEntries(bands).map(([label, item]) =>
      `<tr><td>${escapeHtml(definition)}</td><td>${escapeHtml(label)}</td><td>${integer(item.eligible_passes)}</td><td>${integer(item.detected_passes)}</td><td>${integer(item.tracked_passes)}</td><td>${percent(item.tracking_yield, 1)}</td></tr>`);
    const rangeRows = [
      ...stratumRows('Excess delay km', coverage.delay_strata?.bands),
      ...stratumRows('Receiver slant km', coverage.receiver_slant_range_strata?.bands)];
    const angleRows = [
      ...stratumRows('Elevation deg', coverage.elevation_strata?.bands),
      ...stratumRows('True azimuth deg', coverage.azimuth_strata?.bands)];
    const jointRows = Object.entries(coverage.azimuth_elevation_strata?.bands || {})
      .sort((left, right) => bandOrder(left[1]?.azimuth_band || left[0].split('|')[0]) -
        bandOrder(right[1]?.azimuth_band || right[0].split('|')[0]) ||
        bandOrder(left[1]?.elevation_band || left[0].split('|')[1]) -
        bandOrder(right[1]?.elevation_band || right[0].split('|')[1]))
      .map(([label, item]) =>
      `<tr><td>${escapeHtml(item.azimuth_band || label.split('|')[0])}</td><td>${escapeHtml(item.elevation_band || label.split('|')[1])}</td><td>${integer(item.eligible_passes)}</td><td>${percent(item.detection_yield, 1)}</td><td>${percent(item.tracking_yield, 1)}</td></tr>`);
    const rawAdsbWarning = String(statistics.adsb_quality?.warning || '');
    const adsbWarning = /exact|host-arrival|timing uncertainty/i.test(rawAdsbWarning) ?
      '' : rawAdsbWarning;
    renderHtml(root, `<div class="statistics-page">${multiChannel ? `<section class="statistics-section statistics-channel-overview"><header><h2>All-channel association overview · ${escapeHtml(timingLabel)}</h2></header><div class="insight-stats insight-stats-four">
        ${card(integer(aggregateAssociation.eligible_adsb_passes), 'Eligible channel-passes')}
        ${card(`${integer(aggregateAssociation.detection?.associated_passes)} / ${integer(aggregateAssociation.detection?.eligible_adsb_passes)}`, 'Detection associations / eligible')}
        ${card(`${integer(aggregateAssociation.tracking?.associated_passes)} / ${integer(aggregateAssociation.tracking?.detected_passes)}`, 'Tracking associations / detections')}
        ${card(integer(aggregateAssociation.timing?.audited_aircraft_cpis), 'Audited ADS-B CPIs')}
      </div>${associationYieldRows.length ? yieldChart(associationYieldRows, 'Overall and per-channel detection and tracking association yield') : ''}${channelAssociationRows.length ? `<details class="statistics-table-details"><summary>Values and timing quality</summary>${table(['Channel', 'Detected / eligible', 'Detection yield', 'Tracked / detected', 'Tracking yield', 'Eligible time', 'Detected CPIs', 'Tracked CPIs'], channelAssociationRows)}</details>` : empty('No per-channel evidence yet', '')}</section>` : ''}${adsbWarning ? `<div class="evaluation-note"><strong>ADS-B data note:</strong> ${escapeHtml(adsbWarning)}</div>` : ''}<div class="insight-stats insight-stats-four">
      ${card(integer(lifetime.eligible_passes), 'All-time passes')}
      ${card(percent(lifetime.detection_yield, 1), 'All-time detection yield')}
      ${card(percent(lifetime.tracking_yield, 1), 'All-time tracking yield')}
      ${card(integer(activeEligible.length), 'Eligible aircraft now')}
    </div>${measuredCoverageSummary(lifetime.measured_track_coverage)}${cpiPresenceHero(lifetime.cpi_exposure, context.enabled ? context.id : 'Selected channel')}
    <section class="statistics-section"><div class="statistics-grid">
      <details class="statistics-details statistics-wide"><summary>Detailed pass and CPI windows</summary><div class="window-evidence-pair">${periods.map(([label, item = {}]) => associationFlow(label, item.eligible_passes, {associated_passes: item.detected_passes, yield: item.detection_yield}, {associated_passes: item.tracked_passes, yield: item.tracking_yield})).join('')}</div>${table(['Window', 'Eligible time', 'Detected CPIs', 'Missed CPIs', 'Operationally tracked CPIs', 'Operationally untracked CPIs', 'Coverage'], cpiExposureRows)}${table(['Window', 'Eligible passes', 'Detection yield', 'Tracking yield'], scoreRows)}</details>
      ${trackPopulationVisual(statistics.track_population, 'Radar-track population')}
    </div>${radarMetricsBlocks(statistics, null, false)}</section>
    <section class="statistics-section"><header><h2>Past 24 hours</h2></header><div class="statistics-grid">
      <section class="info-card statistics-wide"><h2>Range coverage</h2>${rangeRows.length ? `<div class="range-schematic-pair">${rangeSchematic(coverage.receiver_slant_range_strata?.bands, 'slant', 'Receiver slant range')}${rangeSchematic(coverage.delay_strata?.bands, 'delay', 'Excess-path contours')}</div><details class="statistics-table-details"><summary>Values</summary>${table(['Range measure', 'Band', 'Eligible', 'Detected', 'Tracked', 'Tracking yield'], rangeRows)}</details>` : empty('No range data', '')}</section>
    </div><div class="statistics-grid">${directionalCoverage(coverage, 'Finalized 24 h · selected channel', 'channel-direction')}</div><details class="statistics-details statistics-angle-details"><summary>Directional values</summary><div class="statistics-grid">
      <section class="info-card"><h2>Angle bands</h2>${angleRows.length ? table(['Angle', 'Band', 'Eligible', 'Detected', 'Tracked', 'Tracking yield'], angleRows) : empty('No angle data', '')}</section>
      <section class="info-card"><h2>Azimuth × elevation</h2>${jointRows.length ? table(['Azimuth', 'Elevation', 'Eligible', 'Detection yield', 'Tracking yield'], jointRows) : empty('No angle data', '')}</section>
    </div></details></section>
    <section class="statistics-section"><div class="statistics-grid">
      <section class="info-card"><h2>Eligible aircraft now</h2>${activeRows.length ? `<div class="pass-visual-list">${passCards(activeEligible)}</div><details class="statistics-table-details"><summary>Lookup table</summary><div class="statistics-evidence-list">${table(['Aircraft', 'Status', 'Eligible time', 'Detected CPIs', 'Tracked CPIs', 'Delay km', 'Doppler Hz'], activeRows)}</div></details>` : empty('No eligible aircraft now', '')}</section>
      <section class="info-card"><h2>Recent scored passes</h2>${finalizedRows.length ? `<div class="pass-visual-list">${passCards(scoredFinalized.slice(0, 8), true)}</div><details class="statistics-table-details"><summary>Lookup table</summary><div class="statistics-evidence-list">${table(['Aircraft', 'Outcome', 'Eligible time', 'Detected CPIs', 'Tracked CPIs', 'Finalized'], finalizedRows)}</div></details>` : empty('No scored passes yet', '')}</section>
    </div></section>
    <details class="statistics-details"><summary>Eligibility and scoring details</summary><div class="statistics-grid">
      <section class="info-card"><h2>Pass outcomes</h2><h3>Past 24 hours</h3>${outcomeVisual(day)}<h3>Setup lifetime</h3>${outcomeVisual(lifetime)}<details class="statistics-table-details"><summary>Values</summary>${table(['Window', 'Out of config', 'No radar return', 'Detected, not tracked', 'Tracked'], outcomeRows)}</details></section>
      <section class="info-card"><h2>Excluded opportunities</h2><h3>Past 24 hours · CPI counters</h3>${exclusionVisual(day)}<h3>Setup lifetime · CPI counters</h3>${exclusionVisual(lifetime)}<details class="statistics-table-details"><summary>Values</summary>${table(['Window', 'Below range', 'Above range', 'Outside Doppler', 'Stale truth', 'Unusable alignment', 'Beyond clutter'], exclusionRows)}</details></section>
      <section class="info-card"><h2>Search and match limits</h2>${limitsVisual()}<dl><div><dt>Physical delay span</dt><dd>${number(limits.delayMinKm, 3)}–${number(limits.delayMaxKm, 3)} km</dd></div><div><dt>Doppler span</dt><dd>${number(limits.dopplerMinHz, 0)} to ${number(limits.dopplerMaxHz, 0)} Hz</dd></div><div><dt>Clutter cancellation</dt><dd>Through ${number(limits.clutterMaxKm, 3)} km</dd></div><div><dt>Strict match gate</dt><dd>±${number(limits.matchDelayKm, 2)} km / ±${number(limits.matchDopplerHz, 1)} Hz</dd></div></dl></section>
      <section class="info-card"><h2>Scoring method</h2>${scoringPipeline()}<dl><div><dt>Timing</dt><dd>${escapeHtml(timingLabel)}</dd></div><div><dt>Frame hold</dt><dd>${integer(statistics.association_lag_cpis)} CPIs · ${integer(statistics.association_lag_ms)} ms</dd></div></dl><details class="statistics-table-details"><summary>Technical details</summary><dl><div><dt>Contract</dt><dd>${escapeHtml(String(statistics.evaluation_contract_hash || '').slice(0, 12))}</dd></div><div><dt>Nuisance accounting</dt><dd>${escapeHtml(humanize(quality.nuisance_accounting))}</dd></div></dl></details></section>
    </div></details></div>`);
    bindDirectionCells();
    const laneState = context.enabled ? `${context.id} · ` : '';
    setState(statistics.error ? `${laneState}Collection warning · ${statistics.error}` :
      statistics.updated_at ? `${laneState}Updated ${timeLabel(statistics.updated_at)} · ${timingLabel}` : `${laneState}Waiting for eligible ADS-B evidence`,
    statistics.error ? 'warning' : statistics.updated_at ? 'good' : 'warning');
  }

  async function renderCalibration() {
    if (!root.dataset.ready) {
      root.innerHTML = '<div class="insight-stats" id="view-summary"></div><div id="view-detail"></div>';
      root.dataset.ready = 'true';
    }
    const fleet = await readInsightFleet();
    const allNodes = fleet.nodes.length > 1 && isNodeAllActive(fleet);
    if (allNodes) {
      const nodeResults = await Promise.all(fleet.nodes.map(async node => {
        try {
          return {node, calibration: await nodeJson(node, '/api/array-calibration/status', {freshMs: 0, awaitFresh: true}), error: null};
        } catch (error) {
          return {node, calibration: null, error: error?.message || 'Unavailable'};
        }
      }));
      const totalAccepted = nodeResults.reduce((sum, row) => sum + (finite(row.calibration?.corpus?.accepted_samples_this_process) ?? 0), 0);
      const totalRetained = nodeResults.reduce((sum, row) => sum + (finite(row.calibration?.corpus?.accumulated_cohorts?.sampleRows) ?? 0), 0);
      const totalRef = nodeResults.reduce((sum, row) => sum + (finite(row.calibration?.reference?.samples) ?? 0), 0);
      const activeNodes = nodeResults.filter(row => row.calibration?.corpus?.active).length;
      const anyError = nodeResults.some(row => row.error || row.calibration?.corpus?.error);
      renderHtml(document.getElementById('view-summary'),
        `${card(`${activeNodes}/${nodeResults.length}`, 'Active recorders', anyError ? 'warning' : activeNodes ? 'good' : '')}` +
        `${card(integer(totalAccepted), 'Samples this process')}` +
        `${card(integer(totalRetained), 'Retained samples')}` +
        `${card(integer(totalRef), 'Reference samples')}`);
      renderDetail(`<div class="multi-node-card-grid">${nodeResults.map(({node, calibration, error}) => {
        if (error || !calibration) return `<section class="info-card"><div class="multi-node-card-header"><h2>${escapeHtml(node.label)}</h2><span class="state-pill">Unavailable</span></div><p>${escapeHtml(error || 'Calibration status unavailable')}</p></section>`;
        const recorder = calibration.corpus || {};
        const reference = calibration.reference || {};
        const bearing = calibration.bearing || {};
        const detection = calibration.detection || {};
        const cohorts = recorder.accumulated_cohorts || {};
        const recorderState = recorder.active ? 'Recording' : recorder.queued ? 'Waiting' :
          recorder.enabled ? 'Ready' : 'Disabled';
        const frequencyHz = finite(calibration.frequency_hz);
        return `<section class="info-card"><div class="multi-node-card-header"><h2>${escapeHtml(node.label)}</h2><span class="state-pill ${recorder.active ? 'active' : ''}">${escapeHtml(recorderState)}</span></div><dl>
          <div><dt>Frequency</dt><dd>${frequencyHz === null ? '—' : `${number(frequencyHz / 1e6, 3)} MHz`}</dd></div>
          <div><dt>Samples (process / retained)</dt><dd>${integer(recorder.accepted_samples_this_process)} / ${integer(cohorts.sampleRows)}</dd></div>
          <div><dt>Reference stability</dt><dd>${integer(reference.samples)} samples · ${number(reference.maximum_phase_step_deg, 2)}° / ${number(reference.maximum_amplitude_step_db, 2)} dB</dd></div>
          <div><dt>Bearing manifold</dt><dd>${bearing.active_model ? escapeHtml(bearing.active_model) : bearing.enabled ? 'Ideal steering model' : 'Disabled'}</dd></div>
          <div><dt>Detection manifold</dt><dd>${detection.active_model ? escapeHtml(detection.active_model) : detection.enabled ? 'Configured steering model' : 'Disabled'}</dd></div>
        </dl></section>`;
      }).join('')}</div>`);
      setState(`All nodes · ${activeNodes}/${nodeResults.length} active`, anyError ? 'warning' : activeNodes ? 'good' : 'warning');
      return;
    }
    const calibration = await apiJson('/api/array-calibration/status');
    const recorder = calibration?.corpus || {};
    const reference = calibration?.reference || {};
    const bearing = calibration?.bearing || {};
    const detection = calibration?.detection || {};
    const cohorts = recorder.accumulated_cohorts || {};
    const recorderState = recorder.active ? 'Recording' : recorder.queued ? 'Waiting' :
      recorder.enabled ? 'Ready' : 'Disabled';
    const frequencyHz = finite(calibration?.frequency_hz);
    renderHtml(document.getElementById('view-summary'),
      `${card(recorderState, 'Evidence recorder', recorder.error ? 'bad' : recorder.active ? 'good' : '')}` +
      `${card(integer(recorder.accepted_samples_this_process), 'Samples this process')}` +
      `${card(integer(cohorts.sampleRows), 'Retained samples')}` +
      `${card(integer(reference.samples), 'Reference samples')}`);
    renderDetail(`<div class="overview-grid">
      <section class="info-card"><h2>Evidence recorder</h2><dl>
        <div><dt>Frequency</dt><dd>${frequencyHz === null ? '—' : `${number(frequencyHz / 1e6, 3)} MHz`}</dd></div>
        <div><dt>State</dt><dd>${escapeHtml(recorderState)}${recorder.automatic ? ' · automatic collection' : ''}</dd></div>
        <div><dt>Calibration file</dt><dd>${recorder.path ? escapeHtml(recorder.path) : 'No file configured'}</dd></div>
        <div><dt>Retained cohorts</dt><dd>${integer(cohorts.files)}</dd></div>
        <div><dt>Last write</dt><dd>${recorder.last_write_at ? escapeHtml(timeLabel(recorder.last_write_at)) : 'No samples written'}</dd></div>
        <div><dt>Recorder errors</dt><dd>${recorder.error ? escapeHtml(recorder.error) : 'None'}</dd></div>
      </dl></section>
      <section class="info-card"><h2>Reference stability</h2><dl>
        <div><dt>Reference samples</dt><dd>${integer(reference.samples)}</dd></div>
        <div><dt>Latest phase step</dt><dd>${number(reference.maximum_phase_step_deg, 2)}°</dd></div>
        <div><dt>Latest amplitude step</dt><dd>${number(reference.maximum_amplitude_step_db, 2)} dB</dd></div>
        <div><dt>Last reference</dt><dd>${reference.last_sample_at ? escapeHtml(timeLabel(reference.last_sample_at)) : 'No reference recorded'}</dd></div>
      </dl></section>
      <section class="info-card"><h2>Active static models</h2><dl>
        <div><dt>Bearing manifold</dt><dd>${bearing.active_model ? escapeHtml(bearing.active_model) : bearing.enabled ? 'Ideal steering model' : 'Bearing output disabled'}</dd></div>
        <div><dt>Detection manifold</dt><dd>${detection.active_model ? escapeHtml(detection.active_model) : detection.enabled ? 'Configured steering model' : 'Detection disabled'}</dd></div>
      </dl></section>
    </div>`);
    setState(recorder.error ? `Recorder warning · ${recorder.error}` :
      `Evidence recorder · ${recorderState.toLowerCase()}`,
      recorder.error ? 'bad' : recorder.active ? 'good' : 'warning');
  }

  const renderers = {overview: renderOverview, detections: renderDetections, health: renderHealth, activity: renderActivity, locations: renderLocations, evaluation: renderEvaluation, tracks: renderTracks, statistics: renderStatistics, calibration: renderCalibration};

  async function refresh() {
    const now = Date.now();
    if (refreshing || now < nextRefreshAt || !renderers[view]) return;
    nextRefreshAt = now + minimumRefreshIntervalMs;
    refreshing = true;
    if (root.dataset.ready !== 'true' && root.dataset.loading !== 'true') {
      root.dataset.loading = 'true';
      root.setAttribute?.('aria-busy', 'true');
      root.innerHTML = '<div class="page-loading" role="status"><span class="loading-spinner" aria-hidden="true"></span><strong>Loading live data…</strong></div>';
    }
    try {
      await renderers[view]();
      // Every renderer, including HTML-only views, has now produced a valid
      // snapshot.  A later transient failure must never erase it.
      root.dataset.ready = 'true';
      consecutiveRefreshFailures = 0;
      window.blah2ViewLastError = null;
    } catch (error) {
      window.blah2ViewLastError = error?.message || String(error);
      consecutiveRefreshFailures++;
      const hasSnapshot = root.dataset.ready === 'true' && root.children.length > 0;
      if (!hasSnapshot) {
        setState('Data unavailable', 'bad');
        root.innerHTML = empty('This view cannot reach its live data', error.message || 'Check the radar API connection.');
      } else if (view === 'statistics' || consecutiveRefreshFailures >= 3) {
        // Preserve the last valid snapshot.  One or two missed polls are
        // intentionally silent so routine mobile jitter does not flash an
        // alarming state between healthy frames.
        setState('Refresh delayed · showing last update', 'warning');
        const kioskTitle = root.querySelector?.('#cpi-kiosk-title');
        if (kioskTitle) kioskTitle.textContent = 'Cached · refresh delayed';
      }
    } finally {
      root.dataset.loading = 'false';
      root.setAttribute?.('aria-busy', 'false');
      refreshing = false;
    }
  }

  window.addEventListener?.('vectorwarp:illuminator-change', () => {
    nextRefreshAt = 0;
    // A running refresh will complete first; the normal scheduler retries.
    if (!refreshing) void refresh();
  });
  window.addEventListener?.('vectorwarp:statistics-scope-change', () => {
    nextRefreshAt = 0;
    if (!refreshing) void refresh();
  });
  window.addEventListener?.('vectorwarp:scope-change', () => {
    nextRefreshAt = 0;
    if (!refreshing) void refresh();
  });
  startRadarUpdates(refresh);
}());
