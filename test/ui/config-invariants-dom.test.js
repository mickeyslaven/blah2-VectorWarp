'use strict';

const assert = require('assert/strict');
const fs = require('fs');
const path = require('path');
const {JSDOM} = require('./jsdom');
const {getDeviceProfiles, validateConfig, FIELD_RULES} = require('../../api/config-manager');
const {configurationForReceiver} = require('../../api/config-store');

const clone = value => JSON.parse(JSON.stringify(value));
const read = rel => fs.readFileSync(path.join(__dirname, '..', '..', rel), 'utf8');

async function buildFixture(initialConfig, notices = []) {
  const dom = new JSDOM('<div id="configuration"></div>', {
    url: 'http://127.0.0.1:3000/display/configuration/', runScripts: 'outside-only'
  });
  const {window} = dom;
  let saved = clone(initialConfig);
  window.liveApiUrl = value => value;
  window.fetchStatusResource = (url, options) => window.fetch(url, options);
  window.rememberApiPort = () => {};
  window.localStorage.setItem('vectorwarp-settings-mode', 'advanced');
  window.fetch = async (url, options = {}) => {
    let body;
    if (url === '/api/config/validate') {
      const res = validateConfig(JSON.parse(options.body), saved);
      body = notices.length ? {...res, notices} : res;
    } else if (url === '/api/config') body = saved;
    else if (url === '/api/config/capabilities') body = {
      editable: true, restartAvailable: false, configRevision: 'inv-0',
      fieldRules: FIELD_RULES,
      deviceProfiles: getDeviceProfiles().map(profile => ({...profile, liveAvailable: false}))
    };
    else if (url === '/api/upstream/status') body = {supported: false, available: false, matched: false, message: ''};
    else if (url === '/api/system/status') body = {serverId: 'inv', configRevision: 'inv-0', loadedRevision: 'inv-0', radar: 'no-data', errors: []};
    else if (url === '/api/recordings/directories') body = {root: '/tmp/', directories: []};
    else body = {};
    return {ok: true, status: 200, headers: {get: key => key === 'ETag' ? '"inv-0"' : null}, json: async () => clone(body)};
  };
  window.eval(read('html/js/processing_capabilities.js'));
  window.eval(read('html/js/config_profiles.js'));
  window.eval(read('html/js/kraken_geometry.js'));
  window.eval(read('html/js/config_ui.js') + '\nwindow.fixtureSet = (cfg, n) => { activeConfig = cfg; if (n) validationNotices = n; }; window.fixtureDraft = () => activeConfig;');
  await window.renderConfiguration();
  return window;
}

(async () => {
  // 1. syncProcessControlsInDom() must preserve scaled delay_reference_sample_rate_hz and composite selects.
  {
    const cfg = configurationForReceiver('Usrp');
    cfg.process.clutter.enable = true;
    cfg.process.clutter.followAmbiguity = true;
    cfg.process.performance.acceleration = 'auto';
    const window = await buildFixture(cfg);
    try {
      window.syncProcessControlsInDom();
      const rateInput = window.document.querySelector('.config-field[data-path="process.delay_reference_sample_rate_hz"] input');
      assert.equal(rateInput.value, '2', 'delay_reference_sample_rate_hz stays scaled in MS/s after syncProcessControlsInDom');
      assert.equal(rateInput.checkValidity(), true, 'scaled delay_reference_sample_rate_hz remains HTML5 valid');
      assert.equal(window.document.querySelector('.config-field[data-path="process.clutter.enable"] select').value, 'eca',
        'clutter algorithm select must not blank on syncProcessControlsInDom');
      assert.equal(window.document.querySelector('.config-field[data-path="process.clutter.followAmbiguity"] select').value, 'automatic',
        'clutter range select must not blank on syncProcessControlsInDom');
      assert.equal(window.document.querySelector('.config-field[data-path="process.performance.acceleration"] select').value, 'automatic',
        'acceleration select must not blank on syncProcessControlsInDom');
      // No hidden <details> inside composite-custom (prevents browser actionCensus covered-action failure).
      const hiddenDetails = [...window.document.querySelectorAll('.composite-custom details[hidden], details.composite-custom[hidden]')];
      assert.equal(hiddenDetails.length, 0, 'composite-custom must never hide a <details> element');
      // truth.adsb.uncertainty_association.enable renders when uncertainty_association is present.
      const cfgWithUnc = clone(cfg);
      cfgWithUnc.truth.adsb.uncertainty_association = {enable: false, max_projection_s: 1};
      window.fixtureSet(cfgWithUnc);
      window.renderEditor();
      assert.ok(window.document.querySelector('.config-field[data-path="truth.adsb.uncertainty_association.enable"]'),
        'truth.adsb.uncertainty_association.enable must render in Settings UI');
      // display.max_hold_decay_db_per_second renders even when activeConfig.display is omitted.
      const cfgNoDisplay = clone(cfg);
      delete cfgNoDisplay.display;
      window.fixtureSet(cfgNoDisplay);
      window.renderEditor();
      assert.ok(window.document.querySelector('.config-field[data-path="display.max_hold_decay_db_per_second"]'),
        'display.max_hold_decay_db_per_second must remain reachable when display is omitted');
    } finally {
      window.close();
    }
  }

  // 2. displayValidationNotices() renders notices for clutter, collapsed minDelay, multi-illuminator lanes, and fallback banner.
  {
    const cfg = configurationForReceiver('Usrp');
    cfg.process.clutter.sliding_eca.enable = true;
    cfg.process.detection.minDelay = 5;
    cfg.process.multi_illuminator = {
      enabled: true, transmitter_site_grouping: 'automatic', co_location_radius_m: 100,
      illuminators: [{
        id: 'lane-0', enabled: true, standard: 'ATSC-1.0',
        frequency_hz: 539000000, output_sample_rate_hz: 6144000,
        occupied_bandwidth_hz: 5380000, filter_taps_per_phase: 16
      }]
    };
    const window = await buildFixture(cfg);
    try {
      const notices = [
        {field: 'process.clutter.enable', message: 'Sliding ECA skip notice'},
        {field: 'process.detection.minDelay', message: 'CA-CFAR overlap notice'},
        {field: 'process.multi_illuminator.illuminators[0].occupied_bandwidth_hz', message: 'Lane bandwidth notice'},
        {field: 'capture.device.unrendered_hidden_field', message: 'Hidden field fallback notice'}
      ];
      window.fixtureSet(cfg, notices);
      window.displayValidationNotices();
      const rendered = [...window.document.querySelectorAll('.config-advice')].map(el => el.textContent);
      for (const n of notices)
        assert.ok(rendered.includes(n.message), `Notice must mount in DOM: ${n.field}`);
      const minDelayField = window.document.querySelector('.config-field[data-path="process.detection.minDelay"]');
      let anc = minDelayField.parentElement;
      while (anc) {
        if (anc.tagName === 'DETAILS') assert.equal(anc.open, true, 'Ancestor <details> of noticed field must open');
        anc = anc.parentElement;
      }
    } finally {
      window.close();
    }
  }

  // 3. Malformed-draft resilience in renderEditor(): location: null, illuminators: [null], omitted sliding_eca.
  {
    const cfg = configurationForReceiver('Usrp');
    const window = await buildFixture(cfg);
    try {
      const malformed = clone(cfg);
      malformed.location = null;
      malformed.process.multi_illuminator = {enabled: true, illuminators: [null]};
      delete malformed.process.clutter.sliding_eca;
      window.fixtureSet(malformed);
      assert.doesNotThrow(() => window.renderEditor(), 'renderEditor must survive malformed location: null and illuminators: [null]');
      assert.doesNotThrow(() => window.setValue(['process', 'clutter', 'sliding_eca', 'min_lag'], -2),
        'setValue must safely initialize missing parent object');
    } finally {
      window.close();
    }
  }

  // 4. target_protection_enabled switch-off recovery works in UI.
  {
    const cfg = configurationForReceiver('Kraken');
    cfg.process.reference_synthesis.target_protection_enabled = true;
    const window = await buildFixture(cfg);
    try {
      const tp = window.document.querySelector('.config-field[data-path="process.reference_synthesis.target_protection_enabled"] input');
      assert.ok(tp, 'target_protection_enabled control renders');
      assert.equal(tp.disabled, false, 'Imported target_protection_enabled=true stays switch-off recoverable');
    } finally {
      window.close();
    }
  }

  console.log('UI settings invariants DOM tests passed.');
})().catch(error => { console.error(error); process.exitCode = 1; });
