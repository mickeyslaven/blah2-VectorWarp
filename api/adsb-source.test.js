'use strict';
const assert = require('assert');
const http = require('http');
const {sourceAddress, aircraftUrl, configuredSources, configuredAircraftSource,
  normalizeAircraftSnapshot, readJson,
  publicationCadence, createAdsbSource} = require('./adsb-source');
const {DelayDopplerHistory} = require('./adsb-geometry');

(async () => {
  const config = {capture: {fc: 100000000}, truth: {adsb: {enabled: true,
    tar1090: 'receiver.local:8080', smoothing_window: 10, max_position_age: 30}},
  location: {rx: {latitude: 1, longitude: 2, altitude: 3}, tx: {latitude: 4, longitude: 5, altitude: 6}}};
  assert.equal(aircraftUrl(config).href, 'http://receiver.local:8080/data/aircraft.json');
  for (const base of ['tar1090', 'dump1090-fa', 'dump1090']) {
    const compatible = {...config, truth: {adsb: {...config.truth.adsb,
      tar1090: `http://receiver.local/${base}`}}};
    assert.equal(aircraftUrl(compatible).href, `http://receiver.local/${base}/data/aircraft.json`);
  }
  assert.equal(sourceAddress('https://receiver.example/tar1090').href, 'https://receiver.example/tar1090/');
  assert.equal(sourceAddress('[::1]:8080/tar1090').href, 'http://[::1]:8080/tar1090/');
  assert.deepEqual(configuredSources(config), ['receiver.local:8080']);
  assert.deepEqual(configuredSources({...config, truth: {adsb: {...config.truth.adsb,
    sources: ['local:readsb', 'backup.example']}}}), ['local:readsb', 'backup.example']);
  const exchange = configuredAircraftSource(
    'exchange:https://api.adsb.lol/v2/point/40.44/-80.06/60');
  assert.equal(exchange.url.href, 'https://api.adsb.lol/v2/point/40.44/-80.06/60');
  assert.equal(exchange.adapter, 'adsbx-v2');
  assert.deepEqual(normalizeAircraftSnapshot({now: 2000000000123,
    ac: [{hex: 'abc123', seen_pos: .5}]}, 'adsbx-v2'),
  {now: 2000000000.123, aircraft: [{hex: 'abc123', seen_pos: .5}]});
  const cadenceSlot = {state: {}};
  assert.equal(publicationCadence(cadenceSlot, 10).state, 'measuring');
  assert.equal(publicationCadence(cadenceSlot, 10.25).statistics_suitable, true);
  publicationCadence(cadenceSlot, 11.25);
  assert.equal(publicationCadence(cadenceSlot, 12.25).statistics_suitable, false,
    'Observed one-second publication is reported as unsuitable for CPI-level pass statistics');
  for (const address of ['file:///etc/passwd', 'ftp://receiver', 'http://name:password@receiver', 'receiver?url=other', 'receiver#bad', 'bad host'])
    assert.throws(() => sourceAddress(address), undefined, address);

  let clock = 100000;
  const reads = [];
  let aircraft = {now: 100, aircraft: [{hex: 'abc123', flight: 'TEST', lat: 1, lon: 2, alt_geom: 1000, seen_pos: 0}]};
  const options = {now: () => clock, fetchJson: async url => {
    reads.push(url.href);
    return aircraft;
  }};
  const source = createAdsbSource(config, options);
  const [positions, convertedData, status] = await Promise.all([
    source.get('aircraft'), source.get('delayDoppler'), source.status()]);
  assert.equal(reads.length, 1, 'Concurrent clients share one raw aircraft request');
  assert.equal(positions.aircraft.length, 1);
  assert.deepEqual(Object.keys(convertedData), [], 'One position is motion warmup, not a Doppler result');
  assert.equal(status.online, true);
  const uncertaintySource = createAdsbSource({...config,
    truth: {adsb: {...config.truth.adsb, uncertainty_association: {enable: true}}}}, {
    now: () => 100000, fetchJson: async () => ({now: 100, aircraft: [{hex: 'abc123',
      type: 'adsb_icao', lat: 1, lon: 2, alt_geom: 1000, gs: 100, track: 90,
      seen_pos: 2.9, nic: 9, nac_p: 9}]})});
  const uncertaintyAircraft = await uncertaintySource.getAt('aircraft', 100000);
  assert.equal(uncertaintyAircraft.aircraft.length, 1,
    'opt-in scoring admits predeclared 2.9-second projection without changing default one-second raw policy');
  assert.ok(Math.abs(uncertaintyAircraft.aircraft[0].vectorwarp.observation_time_offset_s - 2.9) < 1e-9);
  uncertaintySource.clear();
  assert.equal((await source.status()).delayDoppler.warming, 1,
    'Completed first-position conversion remains visible as motion warmup');

  const delayedStatusConfig = {...config, process: {data: {cpi: .5}},
    truth: {adsb: {...config.truth.adsb, association_lag_cpis: 4}}};
  const delayedStatus = createAdsbSource(delayedStatusConfig, {now: () => clock,
    fetchJson: async () => aircraft});
  const statusStarted = Date.now();
  assert.equal((await delayedStatus.status()).online, true);
  assert.ok(Date.now() - statusStarted < 250,
    'Health status must not inherit the two-second CPI association hold');
  const scheduledAssociationWaits = [];
  const associationOrder = [];
  const delayedAssociation = createAdsbSource(delayedStatusConfig, {now: () => clock,
    fetchJson: async () => { associationOrder.push('fetch'); return aircraft; },
    setTimeoutFn: (callback, delay) => {
      scheduledAssociationWaits.push(delay); associationOrder.push('wait'); callback();
    }});
  await delayedAssociation.getAt('aircraft', clock);
  assert.deepEqual(scheduledAssociationWaits, [2000],
    'Four 500 ms CPIs must create exactly a two-second scoring wait');
  assert.deepEqual(associationOrder, ['wait', 'fetch'],
    'The catch-up wait must precede acquisition of the newest ADS-B snapshot');

  let projectionClock = 100000;
  const delayedProjection = createAdsbSource(delayedStatusConfig, {
    now: () => projectionClock,
    setTimeoutFn: (callback, delay) => { projectionClock += delay; callback(); },
    fetchJson: async () => ({now: projectionClock / 1000,
      aircraft: [{hex: 'abc123', type: 'adsb_icao', lat: 1, lon: 2,
        alt_geom: 1000, gs: 360, track: 90, seen_pos: 0}]})});
  const projectedBack = await delayedProjection.getAt('aircraft', 100000);
  assert.equal(projectedBack.aircraft.length, 1,
    'The intentional association hold must not discard a healthy local position newer than the scored CPI');
  assert.ok(Math.abs(projectedBack.aircraft[0].vectorwarp.projected_seconds + 2) < 1e-9,
    'A post-hold local observation is projected back to the requested CPI');
  assert.deepEqual((await delayedProjection.status()).association_projection, {
    schema: 'vectorwarp-adsb-scoring-projection-v1', past_s: 1, future_s: 30,
    future_bound: 'elapsed-target-to-fetch'},
  'Catch-up projection preserves the old-truth limit and declares its future cap');
  delayedProjection.clear(); projectionClock = 100000;
  assert.equal((await delayedProjection.get('aircraft')).aircraft[0].vectorwarp.projected_seconds, -2,
    'Cached-kind scoring uses the same directional catch-up policy as exact-CPI scoring');

  for (const fixture of [
    {name: 'delivery and fetch latency', arrival: .4, fetch: .35, offset: -2.75, accepted: true},
    {name: 'old 1.5-second truth', offset: 1.5, accepted: false},
    {name: 'old 2-second truth', offset: 2, accepted: false},
    {name: 'future clock skew beyond completed fetch', offset: -2.2, accepted: false},
    {name: 'position-age cap', arrival: 3.1, offset: -5.1, accepted: false},
    {name: 'explicit uncertainty horizon', offset: -2, horizon: 1, accepted: false},
    {name: 'no-hold polling cannot widen freshness', lag: 0, poll: 2, offset: 1.5, accepted: false},
    {name: 'no-hold future limit', lag: 0, offset: -1.1, accepted: false}
  ]) {
    let at = 100000 + (fixture.arrival || 0) * 1000;
    const boundedConfig = {...delayedStatusConfig, truth: {adsb: {
      ...delayedStatusConfig.truth.adsb, max_position_age: 5,
      poll_interval: fixture.poll ?? .25, association_lag_cpis: fixture.lag ?? 4,
      ...(fixture.horizon ? {uncertainty_association: {
        enable: true, max_projection_s: fixture.horizon}} : {})}}};
    const boundedSource = createAdsbSource(boundedConfig, {now: () => at,
      setTimeoutFn: (callback, delay) => { at += delay; callback(); },
      fetchJson: async () => {
        at += (fixture.fetch || 0) * 1000;
        const observationAt = 100 - fixture.offset;
        return {now: Math.max(at / 1000, observationAt), aircraft: [{hex: 'abc123',
          type: 'adsb_icao', lat: 1, lon: 2, alt_geom: 1000, gs: 360, track: 90,
          seen_pos: Math.max(0, at / 1000 - observationAt)}]};
      }});
    const result = await boundedSource.getAt('aircraft', 100000);
    assert.equal(result.aircraft.length, Number(fixture.accepted), fixture.name);
    if (fixture.accepted) assert.ok(Math.abs(result.aircraft[0].vectorwarp.projected_seconds -
      fixture.offset) < 1e-9, fixture.name);
  }

  let displayClock = 102000;
  const displaySource = createAdsbSource(delayedStatusConfig, {now: () => displayClock,
    fetchJson: async () => {
      displayClock += 250;
      return {now: 100.5, aircraft: [{hex: 'fed123', flight: 'DISPLAY',
        lat: 1, lon: 2, alt_geom: 1000, gs: 0, track: 0, seen_pos: 0}]};
    }});
  const latestDisplay = await displaySource.getPresentation('aircraft');
  assert.equal(latestDisplay.aircraft.length, 1,
    'Latest display positions accept and project feeder snapshots within max_position_age');
  assert.equal(latestDisplay.aircraft[0].vectorwarp.projected_seconds, 1.75,
    'Display freshness is measured after source I/O instead of before it');
  assert.equal(latestDisplay.vectorwarp_presentation.max_position_age_s,
    (await displaySource.status()).presentation_max_position_age_s,
    'The aircraft response carries the canonical presentation budget without a second status request');

  let exactReads = 0;
  const exactProjection = createAdsbSource(config, {now: () => 100000,
    fetchJson: async () => {
      exactReads += 1;
      return {now: 100, aircraft: [{hex: 'fed123', flight: 'EXACT', lat: 1, lon: 2,
        alt_geom: 1000, gs: 360, track: 90, seen_pos: 0}]};
    }});
  const [atFirstCpi, atSecondCpi] = await Promise.all([
    exactProjection.getAt('aircraft', 100000), exactProjection.getAt('aircraft', 100500)]);
  assert.equal(exactReads, 1, 'Distinct CPI projections must share raw ADS-B I/O');
  assert.equal(atFirstCpi.now, 100);
  assert.equal(atSecondCpi.now, 100.5);
  assert.notEqual(atFirstCpi.aircraft[0].lon, atSecondCpi.aircraft[0].lon,
    'Each CPI must receive its own event-time projection, not a cached fused position');
  clock += 1001;
  aircraft = {now: clock / 1000, aircraft: [{hex: 'abc123', flight: 'TEST', lat: 1.1, lon: 2.1, alt_geom: 1100, seen_pos: 0}]};
  const derived = await source.get('delayDoppler');
  assert.ok(Number.isFinite(derived.abc123.delay) && Number.isFinite(derived.abc123.doppler));
  assert.equal(derived.abc123.provenance.source_id, 'receiver.local:8080');
  assert.equal(derived.abc123.provenance.position_age_s, 0);
  const expectedHistory = new DelayDopplerHistory(config);
  expectedHistory.update({now: 100, aircraft: [{hex: 'abc123', flight: 'TEST', lat: 1, lon: 2, alt_geom: 1000, seen_pos: 0}]});
  const expected = expectedHistory.update(aircraft).data.abc123;
  assert.equal(derived.abc123.delay, expected.delay, 'Configured RX/TX/frequency geometry is used in-process');
  const recreated = createAdsbSource(config, options);
  assert.deepEqual(await recreated.get('delayDoppler'), {}, 'A recreated source resets motion history to warmup');
  clock += 31000;
  await assert.rejects(source.get('aircraft'), /stale/);
  assert.equal((await source.status()).online, false);
  clock += 1001;
  aircraft = {now: clock / 1000, aircraft: []};
  assert.equal((await source.status()).online, true, 'Empty aircraft and warmup DD are valid');
  const disabled = createAdsbSource({...config, truth: {adsb: {enabled: false}}}, options);
  const count = reads.length;
  assert.equal((await disabled.status()).enabled, false);
  await assert.rejects(disabled.get('aircraft'), /disabled/);
  const preview = createAdsbSource(config, {...options, preview: true});
  assert.equal((await preview.status()).online, false);
  assert.equal(reads.length, count, 'Disabled/preview must not contact upstream services');

  let discoveries = 0;
  let explicitOnline = false;
  const explicitFailure = createAdsbSource(config, {now: () => clock,
    fetchJson: async () => {
      if (!explicitOnline) throw new Error('configured endpoint offline');
      return {now: clock / 1000, aircraft: []};
    },
    discover: async () => { discoveries += 1; throw new Error('must not discover'); }});
  await assert.rejects(explicitFailure.get('aircraft'), /configured endpoint offline/);
  assert.equal(discoveries, 0, 'An explicit remote endpoint never falls back to local discovery');
  assert.equal((await explicitFailure.status()).source.mode, 'explicit');
  explicitOnline = true;
  clock += 1001;
  const recoveredStatus = await explicitFailure.status();
  assert.equal(recoveredStatus.online, true);
  assert.equal(Object.prototype.hasOwnProperty.call(recoveredStatus.source, 'message'), false,
    'Recovered source status does not retain a stale error');

  let autoReads = 0;
  const autoConfig = {...config, truth: {adsb: {...config.truth.adsb, tar1090: 'auto'}}};
  const automatic = createAdsbSource(autoConfig, {now: () => clock, discoveryCacheMs: 30000,
    discover: async () => {
      discoveries += 1;
      return {source: {mode: 'auto', kind: 'file', value: 'local:readsb',
        label: 'Local readsb', path: '/run/readsb/aircraft.json'},
      read: async () => { autoReads += 1; return {now: clock / 1000, aircraft: []}; }};
    }});
  assert.deepEqual((await automatic.get('aircraft')).aircraft, []);
  const automaticStatus = await automatic.status();
  assert.equal(automaticStatus.source.mode, 'auto');
  assert.equal(automaticStatus.source.value, 'local:readsb');
  assert.equal(discoveries, 1);
  assert.equal(autoReads, 1, 'Raw result cache is shared by automatic-source clients');

  const replay = createAdsbSource({...autoConfig, capture: {...autoConfig.capture,
    replay: {state: true}}}, {now: () => clock,
    discover: async () => { discoveries += 1; throw new Error('must not discover'); }});
  const replayStatus = await replay.status();
  assert.equal(replayStatus.online, false);
  assert.equal(replayStatus.source.state, 'inactive');
  assert.equal(discoveries, 1, 'Replay must not probe live ADS-B sources');

  let localSelections = 0;
  const localConfig = {...config, truth: {adsb: {...config.truth.adsb,
    tar1090: 'local:readsb'}}};
  const local = createAdsbSource(localConfig, {now: () => clock,
    selectLocal: async value => {
      localSelections += 1;
      assert.equal(value, 'local:readsb');
      throw new Error('Selected local readsb is offline');
    }, discover: async () => { discoveries += 1; throw new Error('must not discover'); }});
  await assert.rejects(local.get('aircraft'), /readsb is offline/);
  assert.equal(localSelections, 1);
  assert.equal(discoveries, 1, 'A selected local source never falls back to auto discovery');

  const multiReads = [];
  const started = new Set();
  let releaseConcurrent;
  const bothStarted = new Promise(resolve => { releaseConcurrent = resolve; });
  const multiConfig = {...config, truth: {adsb: {...config.truth.adsb,
    sources: ['primary.example', 'backup.example'], source_timeout: .25}}};
  const multi = createAdsbSource(multiConfig, {now: () => clock,
    fetchJson: async (url, readOptions) => {
      multiReads.push([url.hostname, readOptions.timeoutMs]);
      started.add(url.hostname);
      if (started.size === 2) releaseConcurrent();
      await bothStarted;
      if (url.hostname === 'primary.example') throw new Error('primary unavailable');
      return {now: clock / 1000, aircraft: [{hex: 'def456', lat: 1.2, lon: 2.2,
        alt_geom: 1200, gs: 0, track: 0, seen_pos: .5}]};
    }});
  const multiAircraft = await multi.get('aircraft');
  assert.deepEqual(started, new Set(['primary.example', 'backup.example']),
    'Configured sources start concurrently');
  assert.deepEqual(multiReads.map(item => item[1]), [250, 250],
    'Each HTTP source receives the configured independent timeout');
  assert.equal(multiAircraft.aircraft[0].vectorwarp.source_id, 'backup.example');
  assert.equal(multiAircraft.aircraft[0].vectorwarp.source_endpoint,
    'http://backup.example/data/aircraft.json');
  const multiStatus = await multi.status();
  assert.equal(multiStatus.online, true, 'One healthy source keeps fused truth online');
  assert.equal(multiStatus.degraded, true);
  assert.equal(multiStatus.sources.length, 2);
  assert.equal(multiStatus.sources[0].healthy, false);
  assert.equal(multiStatus.sources[0].consecutive_failures, 1);
  assert.equal(multiStatus.sources[1].healthy, true);
  assert.equal(multiStatus.sources[1].freshness.fresh_positions, 1);
  assert.deepEqual(multiStatus.fusion, {...multiAircraft.vectorwarp_fusion,
    fused_at: clock, healthy_sources: 1, failed_sources: 1});

  let localPacedReads = 0;
  let exchangePacedReads = 0;
  const pacedConfig = {...config, truth: {adsb: {...config.truth.adsb,
    poll_interval: 1, sources: ['local.example',
      'exchange:https://api.adsb.lol/v2/point/40.44/-80.06/75']}}};
  const paced = createAdsbSource(pacedConfig, {now: () => clock,
    fetchJson: async url => {
      if (url.hostname === 'api.adsb.lol') exchangePacedReads += 1;
      else localPacedReads += 1;
      return url.hostname === 'api.adsb.lol' ? {now: clock / 1000, ac: []} :
        {now: clock / 1000, aircraft: []};
    }});
  await paced.get('aircraft');
  clock += 1001;
  await paced.get('aircraft');
  assert.equal(localPacedReads, 2, 'LAN ADS-B sources retain the configured one-second cadence');
  assert.equal(exchangePacedReads, 1, 'Public exchange snapshots are reused for at least two seconds');
  clock += 1000;
  await paced.get('aircraft');
  assert.equal(exchangePacedReads, 2, 'Public exchange sources refresh after their independent interval');

  const rotatedReads = [];
  const rotatedConfig = {...config, truth: {adsb: {...config.truth.adsb,
    poll_interval: .1, exchange_poll_interval: 1,
    sources: ['exchange:https://one.example/v2/point/1/2/60',
      'exchange:https://two.example/v2/point/1/2/60']}}};
  const rotated = createAdsbSource(rotatedConfig, {now: () => clock,
    fetchJson: async url => {
      rotatedReads.push(url.hostname);
      return {now: clock / 1000, ac: []};
    }});
  await rotated.getPresentation('aircraft');
  clock += 101;
  await rotated.getPresentation('aircraft');
  assert.deepEqual(rotatedReads, ['one.example', 'two.example'],
    'Every public provider receives one initial read');
  clock += 900;
  await rotated.getPresentation('aircraft');
  await new Promise(resolve => setImmediate(resolve));
  assert.deepEqual(rotatedReads, ['one.example', 'two.example', 'one.example', 'two.example'],
    'Each public provider refreshes after its own configured interval');
  clock += 1001;
  await rotated.getPresentation('aircraft');
  await new Promise(resolve => setImmediate(resolve));
  assert.deepEqual(rotatedReads, ['one.example', 'two.example', 'one.example', 'two.example',
    'one.example', 'two.example']);
  assert.equal((await rotated.status()).provider_pool.strategy, 'independent_per_provider');

  const failoverReads = [];
  const failoverConfig = {...config, truth: {adsb: {...config.truth.adsb,
    poll_interval: .1, exchange_poll_interval: 1,
    sources: ['exchange:https://down.example/v2/point/1/2/60',
      'exchange:https://up.example/v2/point/1/2/60']}}};
  const failover = createAdsbSource(failoverConfig, {now: () => clock,
    fetchJson: async url => {
      failoverReads.push(url.hostname);
      if (url.hostname === 'down.example') throw new Error('offline');
      return {now: clock / 1000, ac: []};
    }});
  await failover.getPresentation('aircraft');
  clock += 1001;
  await failover.getPresentation('aircraft');
  await new Promise(resolve => setImmediate(resolve));
  clock += 1001;
  await failover.getPresentation('aircraft');
  await new Promise(resolve => setImmediate(resolve));
  assert.deepEqual(failoverReads, ['down.example','up.example','down.example','up.example',
    'down.example','up.example'],
    'An unavailable provider cannot delay the healthy provider cadence');
  clock += 1001;
  await failover.getPresentation('aircraft');
  await new Promise(resolve => setImmediate(resolve));
  assert.deepEqual(failoverReads, ['down.example','up.example','down.example','up.example',
    'down.example','up.example','down.example','up.example']);

  const retainedConfig = {...config, truth: {adsb: {...config.truth.adsb,
    max_position_age: 2, poll_interval: .1, exchange_poll_interval: 4,
    sources: ['exchange:https://one.example/v2/point/1/2/60',
      'exchange:https://two.example/v2/point/1/2/60']}}};
  const retained = createAdsbSource(retainedConfig, {now: () => clock,
    fetchJson: async url => ({now: clock / 1000, ac: [{hex: url.hostname === 'one.example' ?
      'abc001' : 'abc002', lat: 40.4, lon: -80.1, gs: 100, track: 90, seen_pos: 0}]})});
  const retainedFirst = await retained.getPresentation('aircraft');
  assert.deepEqual(retainedFirst.aircraft.map(item => item.hex), ['abc001','abc002']);
  clock += 5000;
  await retained.getPresentation('aircraft');
  await new Promise(resolve => setImmediate(resolve));
  const retainedRound = await retained.getPresentation('aircraft');
  assert.deepEqual(retainedRound.aircraft.map(item => item.hex), ['abc001', 'abc002'],
    'Presentation retains each validated public source for a complete provider-pool round');
  assert.equal((await retained.status()).presentation_max_position_age_s, 15.6);

  // Grounded aircraft are excluded from both presentation and strict scoring,
  // while airborne aircraft bridge a single backed-off exchange failure.
  let surfaceFails = false;
  const surfaceSource = createAdsbSource({...config, truth: {adsb: {...config.truth.adsb,
    max_position_age: 5, poll_interval: .25, exchange_poll_interval: 4, source_timeout: 4,
    sources: ['exchange:https://surface.example/v2/point/1/2/60']}}}, {
    now: () => clock,
    fetchJson: async () => {
      if (surfaceFails) throw new Error('HTTP 503');
      return {now: clock / 1000, ac: [
        {hex: 'ac685d', flight: 'SKW3857', lat: 40.491, lon: -80.233, alt_baro: 'ground',
          alt_geom: 1175, gs: 0, track: null, seen_pos: 1.0},
        {hex: 'a87654', flight: 'DAL1974', lat: 40.492, lon: -80.231, alt_baro: 'ground',
          alt_geom: 1180, gs: 59.5, track: 280, seen_pos: 1.0},
        {hex: 'ab9999', flight: 'AIR99', lat: 40.51, lon: -80.22, alt_baro: 3500,
          alt_geom: 3600, gs: 150, track: 90, seen_pos: 2.0}]};
    }});
  const surfPres0 = await surfaceSource.getPresentation('aircraft');
  assert.deepEqual(surfPres0.aircraft.map(item => item.hex), ['ab9999'],
    'presentation excludes grounded aircraft (even with numeric alt_geom) and keeps airborne traffic');
  assert.equal(surfPres0.vectorwarp_presentation.max_position_age_s, 18.25);
  surfaceFails = true;
  clock += 9000;
  const surfPresRetry = await surfaceSource.getPresentation('aircraft');
  assert.deepEqual(surfPresRetry.aircraft.map(item => item.hex), ['ab9999'],
    'presentation bridges a single backed-off exchange failure on airborne aircraft');

  let presentationRelease;
  let presentationReads = 0;
  const presentationConfig = {...config, truth: {adsb: {...config.truth.adsb,
    poll_interval: .1}}};
  const nonblockingPresentation = createAdsbSource(presentationConfig, {now: () => clock,
    fetchJson: async () => {
      presentationReads += 1;
      if (presentationReads > 1) await new Promise(resolve => { presentationRelease = resolve; });
      return {now: clock / 1000, aircraft: [{hex: 'abc123', lat: 1, lon: 2,
        alt_geom: 1000, gs: 0, track: 0, seen_pos: 0}]};
    }});
  await nonblockingPresentation.getPresentation('aircraft');
  clock += 101;
  const cachedPresentation = await Promise.race([
    nonblockingPresentation.getPresentation('aircraft'),
    new Promise((_, reject) => setTimeout(() => reject(new Error(
      'Presentation waited for an upstream refresh')), 50))]);
  assert.equal(cachedPresentation.aircraft.length, 1,
    'Presentation reuses the last validated snapshot while upstream refreshes');
  presentationRelease();

  let throttledReads = 0;
  const throttled = createAdsbSource(presentationConfig, {now: () => clock,
    fetchJson: async () => {
      throttledReads += 1;
      if (throttledReads > 1) throw new Error('HTTP 429');
      return {now: clock / 1000, aircraft: [{hex: 'abc123', lat: 1, lon: 2,
        alt_geom: 1000, gs: 0, track: 0, seen_pos: 0}]};
    }});
  await throttled.getPresentation('aircraft');
  clock += 101;
  assert.equal((await throttled.getPresentation('aircraft')).aircraft.length, 1,
    'A failed refresh retains the last validated presentation snapshot');
  clock += 101;
  await throttled.getPresentation('aircraft');
  assert.equal(throttledReads, 2,
    'A failed refresh enters backoff instead of retrying on every CPI');

  const server = http.createServer((req, res) => {
    if (req.url === '/stall') { res.writeHead(200); res.write('{'); return; }
    if (req.url === '/large') return res.end('x'.repeat(200));
    if (req.url === '/redirect') { res.writeHead(302, {Location: 'http://other.invalid'}); return res.end(); }
    if (req.url === '/html') return res.end('<html>Login</html>');
    if (req.url === '/throttle') { res.writeHead(429, {'Retry-After': '7'}); return res.end(); }
    res.end('{}');
  });
  const sockets = new Set();
  server.on('connection', socket => { sockets.add(socket); socket.on('close', () => sockets.delete(socket)); });
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  const url = route => new URL(`http://127.0.0.1:${server.address().port}${route}`);
  try {
    assert.deepEqual(await readJson(url('/')), {});
    await assert.rejects(readJson(url('/stall'), {timeoutMs: 30}), /timed out/);
    await assert.rejects(readJson(url('/large'), {maxBytes: 64}), /size limit/);
    await assert.rejects(readJson(url('/redirect')), /302/);
    await assert.rejects(readJson(url('/html')), /invalid JSON/);
    await assert.rejects(readJson(url('/throttle')), error =>
      error.statusCode === 429 && error.retryAfterMs === 7000);
  } finally { for (const socket of sockets) socket.destroy(); await new Promise(resolve => server.close(resolve)); }
  console.log('ADS-B source addressing, freshness, warmup, cache, timeout and disabled/preview tests passed.');
})().catch(error => { console.error(error); process.exitCode = 1; });
