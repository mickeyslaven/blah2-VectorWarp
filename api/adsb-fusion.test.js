'use strict';

const assert = require('assert');
const {separationKm, projectAircraft, positionSource, providerName,
  fuseAircraftData} = require('./adsb-fusion');

const nowMs = 2_000_000_000_000;
const snapshot = (source, now, aircraft) => ({source, receivedAtMs: nowMs, data: {now, aircraft}});
const local = {id: 'local-readsb', kind: 'file', reliability: 1};
const publicA = {id: 'adsb-fi', kind: 'http', reliability: .75};
const publicB = {id: 'licensed-backup', kind: 'http', authenticated: true};

assert.ok(separationKm({lat: 40, lon: -80}, {lat: 40.01, lon: -80}) > 1);
const projected = projectAircraft({lat: 40, lon: -80, gs: 360, track: 90,
  alt_geom: 10000, geom_rate: 600}, 2);
assert.equal(projected.projected, true);
assert.ok(projected.aircraft.lon > -80 && Math.abs(projected.aircraft.lat - 40) < 1e-9);
assert.equal(projected.aircraft.alt_geom, 10020);

const single = fuseAircraftData([snapshot(local, nowMs / 1000 - .2, [
  {hex: 'ABC123', lat: 40, lon: -80, alt_geom: 10000, gs: 100, track: 90,
    seen_pos: 1.5, nic: 9}
])], {nowMs, maxObservationOffsetSeconds: 2});
assert.equal(single.now, nowMs / 1000);
assert.equal(single.aircraft[0].seen_pos, 0,
  'a moving observation is propagated to fused CPI time');
assert.ok(Math.abs(single.aircraft[0].vectorwarp.observation_position_timestamp_s -
  (nowMs / 1000 - 1.7)) < 1e-6);
assert.ok(Math.abs(single.aircraft[0].vectorwarp.observation_position_age_s - 1.7) < 1e-6);
assert.equal(single.aircraft[0].vectorwarp.position_timestamp_s, nowMs / 1000);
assert.equal(positionSource({type: 'mlat'}), 'MLAT');
assert.equal(positionSource({type: 'adsb_icao', mlat: ['gs']}), 'ADSB_DIRECT');
assert.equal(positionSource({type: 'adsb_icao', mlat: ['lat', 'lon']}), 'MLAT');
assert.equal(providerName({endpoint: 'https://api.adsb.lol/v2/point/1/2/60'}), 'api.adsb.lol');
assert.deepEqual(single.aircraft[0].vectorwarp.agreeing_sources, ['local-readsb']);
assert.deepEqual(single.vectorwarp_fusion.source_contributions.map(source => ({
  id: source.source_id, observations: source.candidate_observations,
  wins: source.position_wins, agreeing: source.agreeing_aircraft
})), [{id: 'local-readsb', observations: 1, wins: 1, agreeing: 1}]);
assert.equal(single.vectorwarp_fusion.selection_policy,
  'newest_position_event_then_quality');

const mlat = fuseAircraftData([snapshot({id: 'exchange:https://api.adsb.lol/v2/point/1/2/60',
  endpoint: 'https://api.adsb.lol/v2/point/1/2/60', kind: 'exchange'}, nowMs / 1000, [
  {hex: 'def456', type: 'mlat', mlat: ['lat', 'lon', 'gs'], lat: 40, lon: -80,
    alt_baro: 9000, gs: 120, track: 45, seen_pos: .1}
])], {nowMs});
assert.equal(mlat.aircraft[0].position_source, 'MLAT');
assert.deepEqual(mlat.aircraft[0].source_fields, ['lat', 'lon', 'gs']);
assert.equal(mlat.aircraft[0].vectorwarp.provider, 'api.adsb.lol');
assert.deepEqual(mlat.vectorwarp_fusion.position_sources, {MLAT: 1});

const relayed = fuseAircraftData([snapshot({id: 'coordinator', kind: 'http',
  endpoint: 'http://coordinator:3000/api/adsb/fused/data/aircraft.json'}, nowMs / 1000, [
  {...mlat.aircraft[0], seen_pos: .1}
])], {nowMs});
assert.equal(relayed.aircraft[0].vectorwarp.provider, 'api.adsb.lol',
  'a relay preserves the original public provider');
assert.equal(relayed.aircraft[0].vectorwarp.source_id,
  'exchange:https://api.adsb.lol/v2/point/1/2/60');
assert.equal(relayed.aircraft[0].vectorwarp.relay_provider, 'coordinator');
assert.equal(relayed.aircraft[0].vectorwarp.relay_source_id, 'coordinator');

const stale = fuseAircraftData([snapshot(local, nowMs / 1000, [
  {hex: 'abc123', lat: 40, lon: -80, alt_geom: 10000, seen_pos: 31}
])], {nowMs, maxPositionAgeSeconds: 30});
assert.deepEqual(stale.aircraft, [], 'stale individual positions are rejected despite a fresh feed');

const consensus = fuseAircraftData([
  snapshot(local, nowMs / 1000, [
    {hex: 'abc123', lat: 41, lon: -80, alt_geom: 10000, gs: 0, track: 0, seen_pos: .1}]),
  snapshot(publicA, nowMs / 1000, [
    {hex: 'abc123', lat: 40, lon: -80, alt_geom: 10020, gs: 0, track: 0, seen_pos: .5}]),
  snapshot(publicB, nowMs / 1000, [
    {hex: 'abc123', lat: 40.001, lon: -80, alt_geom: 10010, gs: 0, track: 0, seen_pos: .7}])
], {nowMs, disagreementKm: 3});
assert.equal(consensus.aircraft[0].lat, 41,
  'the freshest event wins even when older sources form a different consensus');
assert.deepEqual(consensus.aircraft[0].vectorwarp.agreeing_sources, ['local-readsb']);
assert.deepEqual(new Set(consensus.aircraft[0].vectorwarp.rejected_sources),
  new Set(['adsb-fi', 'licensed-backup']));
assert.equal(consensus.aircraft[0].vectorwarp.disagreement, true);

const duplicate = fuseAircraftData([
  snapshot(publicA, nowMs / 1000 - 1, [
    {hex: 'abc123', lat: 39, lon: -80, alt_geom: 9000, gs: 0, track: 0, seen_pos: 1}]),
  snapshot(publicA, nowMs / 1000, [
    {hex: 'abc123', lat: 40, lon: -80, alt_geom: 10000, gs: 0, track: 0, seen_pos: .2}])
], {nowMs});
assert.equal(duplicate.aircraft[0].lat, 40, 'latest observation wins within one source');

const newestPreferred = fuseAircraftData([
  snapshot({id: 'pi-zero', kind: 'http', authoritative: true, reliability: 1}, nowMs / 1000, [
    {hex: 'abc123', lat: 40, lon: -80, alt_geom: 10000, gs: 0, track: 0, seen_pos: .3}]),
  snapshot({id: 'online-a', kind: 'exchange', reliability: .65}, nowMs / 1000, [
    {hex: 'abc123', lat: 41, lon: -80, alt_geom: 10000, gs: 0, track: 0, seen_pos: .1}]),
  snapshot({id: 'online-b', kind: 'exchange', reliability: .65}, nowMs / 1000, [
    {hex: 'abc123', lat: 41.001, lon: -80, alt_geom: 10000, gs: 0, track: 0, seen_pos: .2}])
], {nowMs, disagreementKm: 3});
assert.equal(newestPreferred.aircraft.length, 1, 'all sources collapse to one aircraft per ICAO hex');
assert.equal(newestPreferred.aircraft[0].lat, 41,
  'the observation with the newest actual position timestamp wins across sources');
assert.equal(newestPreferred.aircraft[0].vectorwarp.source_id, 'online-a');
assert.deepEqual(Object.fromEntries(newestPreferred.vectorwarp_fusion.source_contributions
  .map(source => [source.source_id, source.position_wins])),
  {'pi-zero': 0, 'online-a': 1, 'online-b': 0});

const bounded = fuseAircraftData([snapshot(local, nowMs / 1000 + 1.1, [
  {hex: 'abc123', lat: 40, lon: -80, alt_geom: 10000, gs: 100, track: 90, seen_pos: 0}
])], {nowMs});
assert.deepEqual(bounded.aircraft, [], 'raw observations outside the absolute one-second policy are rejected');

for (const [offset, accepted] of [[-2.4, true], [1, true], [1.5, false], [2, false], [-3.1, false]]) {
  const directional = fuseAircraftData([snapshot(local, nowMs / 1000 - offset, [
    {hex: 'abc123', lat: 40, lon: -80, alt_geom: 10000, gs: 100, track: 90, seen_pos: 0}
  ])], {nowMs, maxPositionAgeSeconds: 5,
    maxPastObservationOffsetSeconds: 1, maxFutureObservationOffsetSeconds: 3});
  assert.equal(directional.aircraft.length, Number(accepted),
    `Future catch-up must not widen old-truth freshness at offset ${offset}`);
}

const olderRelay = fuseAircraftData([snapshot(local, nowMs / 1000 - 2, [
  {hex: 'abc123', lat: 40, lon: -80, alt_geom: 10000, gs: 100, track: 90, seen_pos: 0}
])], {nowMs, maxObservationOffsetSeconds: 3});
const directionallyFilteredRelay = fuseAircraftData([{source: local, receivedAtMs: nowMs,
  data: olderRelay}], {nowMs, maxPastObservationOffsetSeconds: 1,
  maxFutureObservationOffsetSeconds: 3});
assert.equal(directionallyFilteredRelay.aircraft.length, 0,
  'A relay cannot launder an older observation through a projected timestamp');

const relayTargetTime = nowMs / 1000;
const relayPositionTime = relayTargetTime + 2;
const relayOriginalTime = relayTargetTime - 3;
const relayOriginal = {lat: 40, lon: -80, gs: 360, track: 90};
const relayAtPublication = projectAircraft(relayOriginal, 5).aircraft;
const relayedTarget = fuseAircraftData([{source: {id: 'coordinator', kind: 'http'},
  receivedAtMs: nowMs + 2000, data: {now: relayPositionTime,
    vectorwarp_fusion: {schema: 'vectorwarp-adsb-fusion-v1'}, aircraft: [{
      ...relayAtPublication, hex: 'abc123', seen_pos: 0, vectorwarp: {
        source_id: 'upstream-readsb', provider: 'upstream',
        observation_position_timestamp_s: relayOriginalTime,
        position_timestamp_s: relayPositionTime}}]}}], {nowMs});
assert.equal(relayedTarget.aircraft.length, 1,
  'a coordinator position may be projected backward to the requested follower CPI');
const expectedAtTarget = projectAircraft(relayOriginal, 3).aircraft;
assert.ok(separationKm(relayedTarget.aircraft[0], expectedAtTarget) < .001,
  'relay projection is normalized to follower event time without double projection');
assert.equal(relayedTarget.aircraft[0].vectorwarp.observation_position_timestamp_s,
  relayOriginalTime, 'relay preserves the original position observation epoch');
assert.equal(relayedTarget.aircraft[0].vectorwarp.position_timestamp_s, relayTargetTime);
assert.equal(fuseAircraftData([{source: local, receivedAtMs: nowMs,
  data: relayedTarget}], {nowMs, maxPastObservationOffsetSeconds: 1,
  maxFutureObservationOffsetSeconds: 3}).aircraft.length, 0,
'Legacy relays also retain the original-observation directional age bound');

const spoofedRelay = fuseAircraftData([{source: {id: 'external', kind: 'http'},
  receivedAtMs: nowMs + 2000, data: {now: relayPositionTime, aircraft: [{
    ...relayAtPublication, hex: 'abc123', seen_pos: 0, vectorwarp: {
      observation_position_timestamp_s: relayOriginalTime,
      position_timestamp_s: relayPositionTime}}]}}], {nowMs});
assert.deepEqual(spoofedRelay.aircraft, [],
  'unmarked external payloads cannot relax strict raw event-time bounds');

const metadataCache = new Map();
const enriched = fuseAircraftData([
  snapshot({id: 'local-readsb', kind: 'http', reliability: 1}, nowMs / 1000, [
    {hex: 'abc123', flight: 'TEST1', lat: 40, lon: -80, alt_geom: 10000,
      gs: 100, track: 90, seen_pos: .1}]),
  snapshot({id: 'online-metadata', kind: 'exchange', reliability: .65}, nowMs / 1000, [
    {hex: 'abc123', r: 'N123AB', t: 'C172', desc: 'Cessna 172 Skyhawk',
      ownOp: 'Example Flying Club', year: '2001', category: 'A1'}])
], {nowMs, metadataCache});
assert.equal(enriched.aircraft[0].lat, 40,
  'metadata-only online rows never replace the newest local position');
assert.equal(enriched.aircraft[0].desc, 'Cessna 172 Skyhawk');
assert.equal(enriched.aircraft[0].r, 'N123AB');
assert.equal(enriched.aircraft[0].t, 'C172');
assert.deepEqual(new Set(enriched.aircraft[0].vectorwarp.metadata_sources),
  new Set(['local-readsb', 'online-metadata']));

const retained = fuseAircraftData([
  snapshot({id: 'local-readsb', kind: 'http', reliability: 1}, nowMs / 1000 + 1, [
    {hex: 'abc123', flight: 'TEST1', lat: 40.001, lon: -80, alt_geom: 10020,
      gs: 101, track: 91, seen_pos: .1}])
], {nowMs: nowMs + 1000, metadataCache});
assert.ok(Math.abs(retained.aircraft[0].lat - 40.001) < .00001);
assert.equal(retained.aircraft[0].desc, 'Cessna 172 Skyhawk',
  'rich metadata survives when a later local-only position wins');
assert.equal(retained.aircraft[0].r, 'N123AB');
assert.equal(retained.aircraft[0].vectorwarp.source_id, 'local-readsb');

// Surface aircraft missing track/gs remain excluded from strict scoring fusion,
// but survive presentation fusion (and downstream relays) at observed coordinates.
const surfaceSnap = [snapshot({id: 'exchange-a', kind: 'exchange', reliability: .7}, nowMs / 1000, [
  {hex: 'ac685d', flight: 'SKW3857', lat: 40.491, lon: -80.233, alt_baro: 'ground',
    gs: 28.5, track: null, seen_pos: 1.5},
  {hex: 'a1b449', flight: 'PARKED1', lat: 40.492, lon: -80.231, alt_baro: 'ground',
    seen_pos: 6.0}
])];
const strictSurface = fuseAircraftData(surfaceSnap, {nowMs, maxPositionAgeSeconds: 15,
  maxObservationOffsetSeconds: 15});
assert.equal(strictSurface.aircraft.length, 0,
  'strict fusion continues to drop unprojected aircraft missing track or ground speed');
const presentationSurface = fuseAircraftData(surfaceSnap, {nowMs, maxPositionAgeSeconds: 15,
  maxObservationOffsetSeconds: 15, allowUnprojected: true});
assert.deepEqual(presentationSurface.aircraft.map(item => item.hex), ['a1b449', 'ac685d']);
const taxiing = presentationSurface.aircraft.find(item => item.hex === 'ac685d');
assert.equal(taxiing.lat, 40.491);
assert.equal(taxiing.lon, -80.233);
assert.ok(Math.abs(taxiing.seen_pos - 1.5) < 1e-6, 'unprojected presentation preserves true seen_pos');
assert.equal(taxiing.vectorwarp.projected_seconds, 0);
assert.equal(taxiing.vectorwarp.projection_model, 'unprojected_observation');
const relayedSurfaceStrict = fuseAircraftData([
  snapshot({id: 'coordinator-relay', kind: 'http', reliability: .9}, presentationSurface.now,
    presentationSurface.aircraft, {vectorwarp_fusion: presentationSurface.vectorwarp_fusion})
], {nowMs: nowMs + 1000, maxPositionAgeSeconds: 15, maxObservationOffsetSeconds: 15});
assert.equal(relayedSurfaceStrict.aircraft.length, 0,
  'relayed unprojected ground aircraft never bypass strict follower scoring');
const relayedSurfacePresentation = fuseAircraftData([
  snapshot({id: 'coordinator-relay', kind: 'http', reliability: .9}, presentationSurface.now,
    presentationSurface.aircraft, {vectorwarp_fusion: presentationSurface.vectorwarp_fusion})
], {nowMs: nowMs + 1000, maxPositionAgeSeconds: 15, maxObservationOffsetSeconds: 15, allowUnprojected: true});
assert.deepEqual(relayedSurfacePresentation.aircraft.map(item => item.hex), ['a1b449', 'ac685d'],
  'relayed unprojected ground aircraft survive follower presentation without blinking');

// Projected velocity-bearing observation must beat a newer velocity-less frame
// (e.g. tar1090 CPR-only packet vs adsb.fi full packet), and moving/airborne
// unprojected observations must not freeze for 18s.
const mixedVel = fuseAircraftData([
  snapshot({id: 'tar1090', kind: 'http', reliability: 1}, nowMs / 1000, [
    {hex: 'a66d27', flight: 'LXJ513', lat: 40.5, lon: -80.1, alt_baro: 42975, seen_pos: .5}]),
  snapshot({id: 'adsb.fi', kind: 'exchange', reliability: .65}, nowMs / 1000, [
    {hex: 'a66d27', flight: 'LXJ513', lat: 40.5, lon: -80.1, alt_baro: 42975,
      gs: 365, track: 90, seen_pos: 3.5}])
], {nowMs, maxPositionAgeSeconds: 18.25, maxObservationOffsetSeconds: 18.25, allowUnprojected: true});
assert.equal(mixedVel.aircraft.length, 1);
assert.equal(mixedVel.aircraft[0].vectorwarp.projection_model, 'constant_velocity_ground_track',
  'projected source must win over newer velocity-less packet so airborne aircraft never freeze');

const staleAirborneUnproj = fuseAircraftData([
  snapshot({id: 'adsb.fi', kind: 'exchange', reliability: .65}, nowMs / 1000, [
    {hex: 'ab786d', flight: 'N8380C', lat: 40.3, lon: -80.2, alt_baro: 2000, seen_pos: 8.0},
    {hex: 'a45051', flight: 'DAL1974', lat: 40.49, lon: -80.23, alt_baro: 'ground', gs: 59.5, track: null, seen_pos: 8.0},
    {hex: 'a1b449', flight: 'PARKED1', lat: 40.49, lon: -80.23, alt_baro: 'ground', gs: 0, seen_pos: 12.0}])
], {nowMs, maxPositionAgeSeconds: 18.25, maxObservationOffsetSeconds: 18.25, allowUnprojected: true});
assert.deepEqual(staleAirborneUnproj.aircraft.map(item => item.hex), ['a1b449'],
  'airborne and fast-rolling unprojected aircraft expire after 5s instead of freezing for 18s, while parked ground planes stay steady');

console.log('PASS ADS-B event-time normalization, freshness, deduplication and consensus fusion');
