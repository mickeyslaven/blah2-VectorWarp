'use strict';
// Real headless-Chrome end-user click-through E2E suite for Setup Wizard & Settings.
// Exercises fresh Unconfigured setup across all 4 SDRs (Usrp, Kraken, RspDuo, HackRF),
// cross-SDR wizard transitions + 1-click Adapt, Replay exit, and every Settings tab on
// Desktop and Mobile using the real config-store / config-manager / config-rules backend.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const http = require('node:http');
const os = require('node:os');
const path = require('node:path');
const {spawn} = require('node:child_process');
const {once} = require('node:events');

const {configurationForReceiver, setupDefaults} = require('../../api/config-store');
const {getDeviceProfiles, FIELD_RULES, validateConfig} = require('../../api/config-manager');

const htmlRoot = path.resolve(__dirname, '../../html');
const shotDir = process.env.VECTORWARP_SETUP_E2E_SCREENSHOTS || '';
if (shotDir) fs.mkdirSync(shotDir, {recursive: true});

const clone = value => JSON.parse(JSON.stringify(value));

function findChrome() {
  const candidates = [
    process.env.VECTORWARP_CHROME_EXECUTABLE,
    process.env.CHROME,
    '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
    '/usr/bin/chromium-browser',
    '/usr/bin/chromium',
    '/usr/bin/google-chrome',
    '/usr/bin/google-chrome-stable'
  ].filter(Boolean);
  for (const bin of candidates) {
    if (fs.existsSync(bin)) return bin;
  }
  throw new Error('No Chrome/Chromium binary found (set VECTORWARP_CHROME_EXECUTABLE)');
}

function createServer() {
  const profiles = getDeviceProfiles().map(profile => ({...profile, liveAvailable: true}));
  const state = {
    config: setupDefaults(),
    revision: 1,
    setupRequired: true,
    detectedReceivers: []
  };

  function reset(receiverType, mutate) {
    state.config = receiverType === 'Unconfigured' ? setupDefaults() : configurationForReceiver(receiverType);
    state.config.save.path = '/var/lib/vectorwarp/recordings/';
    state.revision += 1;
    state.setupRequired = receiverType === 'Unconfigured';
    state.detectedReceivers = [];
    if (mutate) mutate(state.config, state);
  }

  const server = http.createServer((req, res) => {
    const url = new URL(req.url, 'http://127.0.0.1');
    const json = (status, body, extraHeaders = {}) => {
      res.writeHead(status, {'Content-Type': 'application/json', 'ETag': `"e2e-${state.revision}"`, ...extraHeaders});
      res.end(JSON.stringify(body));
    };
    const readBody = () => new Promise((resolve, reject) => {
      let raw = '';
      req.on('data', chunk => { raw += chunk; });
      req.on('end', () => {
        try { resolve(raw ? JSON.parse(raw) : {}); } catch (error) { reject(error); }
      });
      req.on('error', reject);
    });

    if (url.pathname === '/api/config' && req.method === 'GET')
      return json(200, state.config);
    if (url.pathname === '/api/config/capabilities' && req.method === 'GET')
      return json(200, {
        editable: true,
        restartAvailable: false,
        changesRequireRestart: true,
        setupRequired: state.setupRequired,
        configRevision: `e2e-${state.revision}`,
        deviceProfiles: profiles,
        fieldRules: FIELD_RULES,
        receiverSynchronization: {
          pendingIntentValue: 'save-pending-v1',
          measuredGainSupported: true,
          applicationState: 'matched'
        },
        processingBackends: {stages: {resident: {selectable: true}}}
      });
    if (url.pathname === '/api/config/validate' && req.method === 'POST') {
      readBody().then(body => json(200, validateConfig(body, state.config)))
        .catch(err => json(400, {valid: false, errors: [err.message]}));
      return;
    }
    if (url.pathname === '/api/config' && req.method === 'PUT') {
      readBody().then(body => {
        const check = validateConfig(body, state.config);
        if (!check.valid) return json(422, {ok: false, errors: check.errors, message: check.errors[0]});
        const mode = url.searchParams.get('mode');
        state.config = body;
        state.revision += 1;
        if (mode !== 'pending') state.setupRequired = false;
        return json(200, {
          ok: true,
          restarting: false,
          revision: `e2e-${state.revision}`,
          config: state.config,
          receiverSync: {
            receiverType: state.config.capture?.device?.type,
            status: mode === 'pending' ? 'saved-pending' : 'not-required'
          },
          message: mode === 'pending' ? 'Saved for later.' : 'Settings saved.'
        });
      }).catch(err => json(400, {ok: false, message: err.message}));
      return;
    }
    if (url.pathname === '/api/receivers/discover' && req.method === 'POST') {
      return json(200, {
        configRevision: `e2e-${state.revision}`,
        buildCapabilitiesKnown: true,
        receivers: profiles.filter(p => p.type !== 'Unconfigured').map(p => ({
          type: p.type,
          label: p.label,
          capabilities: {
            detected: state.detectedReceivers.includes(p.type),
            liveCompiled: true,
            runtimeLoadable: true,
            localBuildable: p.type === 'RspDuo'
          },
          dependencies: {state: 'installed'}
        })),
        management: {actions: []},
        processor: {state: 'idle'}
      });
    }
    if (url.pathname === '/api/sdrplay-build')
      return json(200, {buildable: true, state: 'current', kit_id: 'e2e'});
    if (url.pathname === '/api/recordings/directories')
      return json(200, {directories: [
        {path: '/var/lib/vectorwarp/recordings/'},
        {path: '/var/lib/vectorwarp/recordings/archive/'}
      ]});
    if (url.pathname === '/api/upstream/status')
      return json(200, {supported: false, available: false, matched: false, message: 'Direct receiver.'});
    if (url.pathname === '/api/system/status')
      return json(200, {
        serverId: 'e2e-server',
        configRevision: `e2e-${state.revision}`,
        loadedRevision: `e2e-${state.revision}`,
        radar: 'receiving',
        adsb: 'receiving',
        adsbEnabled: true,
        errors: []
      });
    if (url.pathname === '/api/adsb/status')
      return json(200, {sources: []});
    if (url.pathname === '/api/federation/nodes')
      return json(200, {nodes: [{id: 'local', label: 'Local E2E', local: true}]});
    if (url.pathname.startsWith('/api/'))
      return json(200, {});

    let filename = path.resolve(htmlRoot, '.' + url.pathname);
    if (!filename.startsWith(htmlRoot + path.sep) && filename !== htmlRoot) {
      res.writeHead(404); res.end(); return;
    }
    if (fs.existsSync(filename) && fs.statSync(filename).isDirectory())
      filename = path.join(filename, 'index.html');
    if (!fs.existsSync(filename)) { res.writeHead(404); res.end(); return; }
    const types = {'.html': 'text/html', '.js': 'application/javascript', '.css': 'text/css',
      '.svg': 'image/svg+xml', '.json': 'application/json', '.png': 'image/png', '.woff2': 'font/woff2'};
    res.setHeader('Content-Type', types[path.extname(filename)] || 'application/octet-stream');
    if (filename.endsWith('.html')) {
      const port = server.address().port;
      res.end(fs.readFileSync(filename, 'utf8')
        .replaceAll('BLAH2_API_PORT="3000"', `BLAH2_API_PORT="${port}"`)
        .replace(/<head>/, `<head><script>window.BLAH2_API_PORT="${port}";</script>`));
    } else fs.createReadStream(filename).pipe(res);
  });

  return {server, state, reset};
}

async function connectCdp(endpoint) {
  const socket = new WebSocket(endpoint);
  await once(socket, 'open');
  let id = 0;
  const pending = new Map();
  const listeners = new Map();
  socket.addEventListener('message', event => {
    const msg = JSON.parse(event.data);
    if (msg.method) {
      for (const fn of listeners.get(msg.method) || []) fn(msg.params);
      return;
    }
    const item = pending.get(msg.id);
    if (!item) return;
    pending.delete(msg.id);
    clearTimeout(item.timeout);
    msg.error ? item.reject(new Error(JSON.stringify(msg.error))) : item.resolve(msg.result);
  });
  return {
    socket,
    on(method, fn) {
      if (!listeners.has(method)) listeners.set(method, new Set());
      listeners.get(method).add(fn);
    },
    send(method, params = {}) {
      return new Promise((resolve, reject) => {
        const next = ++id;
        const timeout = setTimeout(() => {
          pending.delete(next);
          reject(new Error(`CDP ${method} timed out`));
        }, 25000);
        pending.set(next, {resolve, reject, timeout});
        socket.send(JSON.stringify({id: next, method, params}));
      });
    }
  };
}

async function run() {
  const {server, state, reset} = createServer();
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  const baseUrl = `http://127.0.0.1:${server.address().port}`;
  const profileDir = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-setup-e2e-'));
  const chromeBin = findChrome();
  const browser = spawn(chromeBin, [
    '--headless=new', '--no-sandbox', '--disable-gpu', '--enable-unsafe-swiftshader',
    '--disable-dev-shm-usage', '--disable-background-networking', '--disable-extensions',
    '--no-first-run', '--remote-debugging-port=0', `--user-data-dir=${profileDir}`, 'about:blank'
  ], {stdio: ['ignore', 'ignore', 'pipe']});

  const exceptions = [];
  const consoleErrors = [];
  let client;

  try {
    const endpoint = await new Promise((resolve, reject) => {
      let stderr = '';
      const timer = setTimeout(() => reject(new Error(`Chrome startup failed: ${stderr.slice(-800)}`)), 30000);
      browser.on('error', reject);
      browser.stderr.on('data', chunk => {
        stderr += chunk;
        const match = stderr.match(/DevTools listening on (ws:\/\/\S+)/);
        if (match) { clearTimeout(timer); resolve(match[1]); }
      });
    });
    const targets = await (await fetch(`http://${new URL(endpoint).host}/json/list`)).json();
    client = await connectCdp(targets.find(t => t.type === 'page').webSocketDebuggerUrl);
    await client.send('Page.enable');
    await client.send('Runtime.enable');
    client.on('Runtime.exceptionThrown', ev => {
      exceptions.push(ev.exceptionDetails?.exception?.description || ev.exceptionDetails?.text);
    });
    client.on('Runtime.consoleAPICalled', ev => {
      if (ev.type === 'error')
        consoleErrors.push(ev.args.map(a => a.value ?? a.description).join(' '));
    });

    const evalJs = async expression => {
      const result = await client.send('Runtime.evaluate', {
        expression: `(async () => { ${expression} })()`,
        awaitPromise: true,
        returnByValue: true
      });
      if (result.exceptionDetails)
        throw new Error(`Eval error: ${result.exceptionDetails.exception?.description || result.exceptionDetails.text}`);
      return result.result?.value;
    };

    const waitFor = async (predicateExpr, label, timeoutMs = 10000) => {
      const start = Date.now();
      while (Date.now() - start < timeoutMs) {
        const ok = await evalJs(`return Boolean(${predicateExpr});`);
        if (ok) return;
        await new Promise(r => setTimeout(r, 80));
      }
      throw new Error(`Timed out waiting for: ${label}`);
    };

    const setViewport = async (width, height) => {
      await client.send('Emulation.setDeviceMetricsOverride', {
        width, height, deviceScaleFactor: 1, mobile: width < 500
      });
    };

    const snap = async (name, fullPage = false) => {
      if (!shotDir) return;
      const {data} = await client.send('Page.captureScreenshot', {
        format: 'png', captureBeyondViewport: fullPage
      });
      fs.writeFileSync(path.join(shotDir, `${name}.png`), Buffer.from(data, 'base64'));
    };

    const openSettings = async (width = 1360, height = 920) => {
      await setViewport(width, height);
      await client.send('Page.navigate', {url: `${baseUrl}/display/configuration/`});
      await waitFor(`document.querySelector('#config-fields .config-tabs')`, 'settings tabs');
      await waitFor(`document.querySelector('#setup-assistant-root .setup-assistant-summary')`, 'setup assistant');
      await new Promise(r => setTimeout(r, 150));
    };

    const clickWizardNext = async expectedHeadingRegex => {
      await evalJs(`document.querySelector('dialog.setup-wizard [data-wizard-next]').click();`);
      if (expectedHeadingRegex) {
        await waitFor(`
          (() => {
            const dlg = document.querySelector('dialog.setup-wizard[open]');
            if (!dlg) return false;
            const err = dlg.querySelector('.setup-wizard-error');
            if (err && !err.hidden && err.textContent.trim())
              throw new Error('Unexpected wizard error: ' + err.textContent.trim());
            const h2 = dlg.querySelector('h2')?.textContent || '';
            return ${expectedHeadingRegex}.test(h2);
          })()
        `, `wizard heading ${expectedHeadingRegex}`);
      }
    };

    const fillSites = async () => {
      await evalJs(`
        const set = (sel, val) => {
          const el = document.querySelector('dialog.setup-wizard ' + sel);
          el.value = String(val);
          el.dispatchEvent(new Event('input', {bubbles: true}));
        };
        set('[data-site="rx.name"]', 'E2E Receiver');
        set('[data-site="rx.latitude"]', 40.4406);
        set('[data-site="rx.longitude"]', -79.9959);
        set('[data-site="rx.altitude"]', 290);
        set('[data-site="tx.name"]', 'E2E Transmitter');
        set('[data-site="tx.latitude"]', 40.4640);
        set('[data-site="tx.longitude"]', -79.9610);
        set('[data-site="tx.altitude"]', 410);
      `);
    };

    const finishWizard = async () => {
      await evalJs(`document.querySelector('dialog.setup-wizard [data-wizard-next]').click();`);
      await waitFor(`!document.querySelector('dialog.setup-wizard[open]')`, 'wizard close after Finish');
      await waitFor(`document.querySelector('#setup-assistant-root')?.textContent.includes('Setup complete')`, 'Setup complete banner');
    };

    // 1. Fresh Unconfigured -> USRP B210 S-band (2330.21 MHz / 2 MS/s / 0.75 s CPI)
    reset('Unconfigured');
    await openSettings();
    await evalJs(`document.querySelector('[data-start-setup]').click();`);
    await waitFor(`document.querySelector('dialog.setup-wizard[open] [data-wizard-receiver]')`, 'Step 0 open');
    const placeholderDisabled = await evalJs(`return document.querySelector('dialog.setup-wizard [data-wizard-next]').disabled;`);
    assert.equal(placeholderDisabled, true, 'Next must be disabled on Choose a receiver placeholder');
    await evalJs(`
      const sel = document.querySelector('dialog.setup-wizard [data-wizard-receiver]');
      sel.value = 'Usrp';
      sel.dispatchEvent(new Event('change', {bubbles: true}));
    `);
    await waitFor(`!document.querySelector('dialog.setup-wizard [data-wizard-next]').disabled`, 'Next enabled after selecting Usrp');
    await clickWizardNext('/Set frequency/');
    const step1NoticeHidden = await evalJs(`return document.querySelector('dialog.setup-wizard .setup-wizard-notice').hidden;`);
    assert.equal(step1NoticeHidden, true, 'Stale Step 0 notice must be cleared on Step 1');
    await evalJs(`
      const fc = document.querySelector('dialog.setup-wizard [data-wizard-fc]');
      const fsEl = document.querySelector('dialog.setup-wizard [data-wizard-fs]');
      fc.value = '2330.21'; fsEl.value = '2';
    `);
    await snap('proof_wizard_step1_clean');
    await clickWizardNext('/Locate the receiver/');
    // Verify blank/zero sites are rejected cleanly
    await evalJs(`document.querySelector('dialog.setup-wizard [data-wizard-next]').click();`);
    await waitFor(`!document.querySelector('dialog.setup-wizard .setup-wizard-error').hidden`, 'Step 2 rejects placeholder sites');
    await fillSites();
    await clickWizardNext('/Choose the radar search/');
    await evalJs(`
      const cpi = document.querySelector('dialog.setup-wizard [data-wizard-cpi]');
      cpi.value = '0.75'; cpi.dispatchEvent(new Event('input', {bubbles: true}));
      const range = document.querySelector('dialog.setup-wizard [data-wizard-range]');
      range.value = '15'; range.dispatchEvent(new Event('input', {bubbles: true}));
    `);
    await clickWizardNext('/Review storage/');
    await clickWizardNext('/Review setup/');
    // Verify unchecking detection auto-unchecks tracker, then re-enable both
    const autoSyncOk = await evalJs(`
      const det = document.querySelector('dialog.setup-wizard [data-wizard-automatic="detection"]');
      const trk = document.querySelector('dialog.setup-wizard [data-wizard-automatic="tracker"]');
      det.checked = false; det.dispatchEvent(new Event('change'));
      const afterOff = trk.checked;
      trk.checked = true; trk.dispatchEvent(new Event('change'));
      const afterOn = det.checked && trk.checked;
      return !afterOff && afterOn;
    `);
    assert.equal(autoSyncOk, true, 'Step 5 detection/tracker checkboxes must stay consistent');
    await snap('proof_wizard_step5_clean');
    await finishWizard();
    assert.equal(state.config.capture.device.type, 'Usrp');
    assert.equal(state.config.capture.fc, 2330210000);
    assert.equal(state.setupRequired, false);
    console.log('PASS 1: Fresh Unconfigured -> USRP B210 S-band full wizard');

    // 2. Fresh Unconfigured -> USRP B210 wideband 30.72 MS/s
    reset('Unconfigured');
    await openSettings();
    await evalJs(`document.querySelector('[data-start-setup]').click();`);
    await waitFor(`document.querySelector('dialog.setup-wizard[open] [data-wizard-receiver]')`, 'Step 0');
    await evalJs(`const s = document.querySelector('[data-wizard-receiver]'); s.value='Usrp'; s.dispatchEvent(new Event('change'));`);
    await clickWizardNext('/Set frequency/');
    await evalJs(`document.querySelector('[data-wizard-fc]').value='550'; document.querySelector('[data-wizard-fs]').value='30.72';`);
    await clickWizardNext('/Locate the receiver/');
    await fillSites();
    await clickWizardNext('/Choose the radar search/');
    await clickWizardNext('/Review storage/');
    await clickWizardNext('/Review setup/');
    await finishWizard();
    assert.equal(state.config.capture.fs, 30720000);
    console.log('PASS 2: Fresh Unconfigured -> USRP B210 wideband 30.72 MS/s');

    // 3. Fresh Unconfigured -> KrakenSDR
    reset('Unconfigured');
    await openSettings();
    await evalJs(`document.querySelector('[data-start-setup]').click();`);
    await waitFor(`document.querySelector('dialog.setup-wizard[open] [data-wizard-receiver]')`, 'Step 0');
    await evalJs(`const s = document.querySelector('[data-wizard-receiver]'); s.value='Kraken'; s.dispatchEvent(new Event('change'));`);
    await clickWizardNext('/Set frequency/');
    await evalJs(`document.querySelector('[data-wizard-fc]').value='509';`);
    await clickWizardNext('/Locate the receiver/');
    await fillSites();
    await clickWizardNext('/Choose the radar search/');
    await clickWizardNext('/Review storage/');
    await clickWizardNext('/Review setup/');
    await finishWizard();
    assert.equal(state.config.capture.device.type, 'Kraken');
    console.log('PASS 3: Fresh Unconfigured -> KrakenSDR full wizard');

    // 4. Fresh Unconfigured -> RSPduo (1500 MHz L-band + LNA band auto-clamp)
    reset('Unconfigured');
    await openSettings();
    await evalJs(`document.querySelector('[data-start-setup]').click();`);
    await waitFor(`document.querySelector('dialog.setup-wizard[open] [data-wizard-receiver]')`, 'Step 0');
    await evalJs(`const s = document.querySelector('[data-wizard-receiver]'); s.value='RspDuo'; s.dispatchEvent(new Event('change'));`);
    await clickWizardNext('/Set frequency/');
    await evalJs(`document.querySelector('[data-wizard-fc]').value='1500'; document.querySelector('[data-wizard-fs]').value='0.5';`);
    await clickWizardNext('/Locate the receiver/');
    await fillSites();
    await clickWizardNext('/Choose the radar search/');
    await clickWizardNext('/Review storage/');
    await clickWizardNext('/Review setup/');
    await finishWizard();
    assert.equal(state.config.capture.device.type, 'RspDuo');
    assert.ok(state.config.capture.device.lnaState <= 8, 'RSPduo >1 GHz lnaState must clamp <= 8');
    console.log('PASS 4: Fresh Unconfigured -> RSPduo L-band full wizard');

    // 5. Fresh Unconfigured -> HackRF (dual hex serials)
    reset('Unconfigured');
    await openSettings();
    await evalJs(`document.querySelector('[data-start-setup]').click();`);
    await waitFor(`document.querySelector('dialog.setup-wizard[open] [data-wizard-receiver]')`, 'Step 0');
    await evalJs(`const s = document.querySelector('[data-wizard-receiver]'); s.value='HackRF'; s.dispatchEvent(new Event('change'));`);
    await waitFor(`document.querySelector('[data-receiver-field="serial.0"]')`, 'HackRF serial fields');
    await evalJs(`
      document.querySelector('[data-receiver-field="serial.0"]').value = '0000000000000000a06063c8256a925f';
      document.querySelector('[data-receiver-field="serial.1"]').value = '0000000000000000a06063c8256a925e';
    `);
    await clickWizardNext('/Set frequency/');
    await evalJs(`document.querySelector('[data-wizard-fc]').value='509';`);
    await clickWizardNext('/Locate the receiver/');
    await fillSites();
    await clickWizardNext('/Choose the radar search/');
    await clickWizardNext('/Review storage/');
    await clickWizardNext('/Review setup/');
    await finishWizard();
    assert.equal(state.config.capture.device.type, 'HackRF');
    console.log('PASS 5: Fresh Unconfigured -> HackRF dual-serial full wizard');

    // 6. P0 Transition: Kraken (5-ch array_eigenbeam + coherent + bearing) -> USRP + Adapt
    reset('Kraken', cfg => {
      cfg.location = {rx: {name: 'Rx', latitude: 40.44, longitude: -79.99, altitude: 290},
        tx: {name: 'Tx', latitude: 40.46, longitude: -79.96, altitude: 410}};
      cfg.process.reference_synthesis = {...cfg.process.reference_synthesis, mode: 'array_eigenbeam', channels: [0, 1, 2, 3, 4]};
      cfg.process.surveillance_fusion = {...cfg.process.surveillance_fusion, mode: 'coherent_beam_bank', beams: 16, effective_beam_trials: 16};
      cfg.process.bearing = {...cfg.process.bearing, enable: true, method: 'covariance_mvdr', reference_anchor: 'fixed_site_projected'};
    });
    await openSettings();
    await evalJs(`document.querySelector('[data-start-setup]').click();`);
    await waitFor(`document.querySelector('dialog.setup-wizard[open]')`, 'Review wizard open');
    await evalJs(`document.querySelector('dialog.setup-wizard [data-wizard-step="0"]').click();`);
    await evalJs(`const s = document.querySelector('[data-wizard-receiver]'); s.value='Usrp'; s.dispatchEvent(new Event('change'));`);
    await waitFor(`document.querySelector('[data-wizard-adapt-receiver]')`, 'Kraken->USRP Adapt button');
    await evalJs(`document.querySelector('[data-wizard-adapt-receiver]').click();`);
    await waitFor(`!document.querySelector('[data-wizard-adapt-receiver]')`, 'Kraken->USRP conflicts cleared');
    await snap('proof_transition_kraken_to_usrp_adapted');
    await clickWizardNext('/Set frequency/');
    assert.equal(state.config.capture.device.type, 'Usrp');
    assert.deepEqual(state.config.process.reference_synthesis.channels, [0]);
    console.log('PASS 6: P0 Transition Kraken (5-ch array) -> USRP via 1-click Adapt');

    // 7. P0 Transition: USRP (2330.21 MHz / 30.72 MS/s) -> RSPduo + Adapt
    reset('Usrp', cfg => {
      cfg.capture.fc = 2330210000;
      cfg.capture.fs = 30720000;
      cfg.process.ambiguity.delayMax = 1000;
      cfg.process.ambiguity.dopplerMin = -4670;
      cfg.process.ambiguity.dopplerMax = 4670;
      cfg.location = {rx: {name: 'Rx', latitude: 40.44, longitude: -79.99, altitude: 290},
        tx: {name: 'Tx', latitude: 40.46, longitude: -79.96, altitude: 410}};
    });
    await openSettings();
    await evalJs(`document.querySelector('[data-start-setup]').click();`);
    await waitFor(`document.querySelector('dialog.setup-wizard[open]')`, 'wizard open');
    await evalJs(`document.querySelector('dialog.setup-wizard [data-wizard-step="0"]').click();`);
    await evalJs(`const s = document.querySelector('[data-wizard-receiver]'); s.value='RspDuo'; s.dispatchEvent(new Event('change'));`);
    await waitFor(`document.querySelector('[data-wizard-adapt-receiver]')`, 'USRP->RSPduo Adapt button');
    await snap('proof_transition_usrp_to_rspduo_prompt');
    await evalJs(`document.querySelector('[data-wizard-adapt-receiver]').click();`);
    await waitFor(`!document.querySelector('[data-wizard-adapt-receiver]')`, 'USRP->RSPduo conflicts cleared');
    await clickWizardNext('/Set frequency/');
    assert.equal(state.config.capture.device.type, 'RspDuo');
    assert.ok(state.config.capture.fc <= 2000000000);
    console.log('PASS 7: P0 Transition USRP (2330 MHz / 30.72 MS/s) -> RSPduo via 1-click Adapt');

    // 8. P0 Transition: USRP -> Kraken + Adapt
    reset('Usrp', cfg => {
      delete cfg.process.reference_synthesis;
      delete cfg.process.surveillance_fusion;
      cfg.location = {rx: {name: 'Rx', latitude: 40.44, longitude: -79.99, altitude: 290},
        tx: {name: 'Tx', latitude: 40.46, longitude: -79.96, altitude: 410}};
    });
    await openSettings();
    await evalJs(`document.querySelector('[data-start-setup]').click();`);
    await waitFor(`document.querySelector('dialog.setup-wizard[open]')`, 'wizard open');
    await evalJs(`document.querySelector('dialog.setup-wizard [data-wizard-step="0"]').click();`);
    await evalJs(`const s = document.querySelector('[data-wizard-receiver]'); s.value='Kraken'; s.dispatchEvent(new Event('change'));`);
    await waitFor(`document.querySelector('[data-wizard-adapt-receiver]')`, 'USRP->Kraken Adapt button');
    await evalJs(`document.querySelector('[data-wizard-adapt-receiver]').click();`);
    await waitFor(`!document.querySelector('[data-wizard-adapt-receiver]')`, 'USRP->Kraken conflicts cleared');
    await clickWizardNext('/Set frequency/');
    assert.equal(state.config.capture.device.type, 'Kraken');
    console.log('PASS 8: P0 Transition USRP -> Kraken via 1-click Adapt');

    // 9. P0 Replay Exit Control
    reset('Usrp', cfg => {
      cfg.capture.replay = {state: true, loop: true, file: '/var/lib/vectorwarp/recordings/test.blah2iq', format: 'auto'};
      cfg.location = {rx: {name: 'Rx', latitude: 40.44, longitude: -79.99, altitude: 290},
        tx: {name: 'Tx', latitude: 40.46, longitude: -79.96, altitude: 410}};
    });
    await openSettings();
    await waitFor(`document.querySelector('#replay-active-card [data-exit-replay]')`, 'Return to live receiver button');
    await snap('proof_replay_exit_card');
    await evalJs(`document.querySelector('[data-exit-replay]').click();`);
    await waitFor(`!document.querySelector('#replay-active-card') && document.querySelector('[data-path="capture.device.type"]')`, 'Live receiver controls restored');
    console.log('PASS 9: P0 Replay active card + Return to live receiver');

    // 10. All Settings Tabs & Visual Layout Audit (Desktop + Mobile)
    reset('Usrp', cfg => {
      cfg.location = {rx: {name: 'Rx', latitude: 40.44, longitude: -79.99, altitude: 290},
        tx: {name: 'Tx', latitude: 40.46, longitude: -79.96, altitude: 410}};
    });
    await openSettings(1360, 920);
    await waitFor(`document.querySelectorAll('#receiver-setup .receiver-software-card').length >= 4`, 'receiver software cards');
    const receiverAudit = await evalJs(`
      const cards = [...document.querySelectorAll('#receiver-setup .receiver-software-card')];
      const selectedCard = cards.find(c => c.classList.contains('selected'));
      const selectedUseBtn = [...(selectedCard?.querySelectorAll('button') || [])].some(b => /^Use /.test(b.textContent));
      const strayButtons = [...document.querySelectorAll('#receiver-setup [role="status"] > button')].length;
      const note = document.querySelector('#processing-capability-note')?.textContent || '';
      const badBanner = note && /^[a-z]/.test(note.trim());
      return {cardCount: cards.length, selectedUseBtn, strayButtons, note, badBanner};
    `);
    assert.equal(receiverAudit.selectedUseBtn, false, 'Selected receiver card must not show redundant Use button');
    assert.equal(receiverAudit.strayButtons, 0, 'Receiver software card buttons must render inside their cards');
    assert.equal(receiverAudit.badBanner, false, `Capability banner must be properly capitalized: ${receiverAudit.note}`);
    await evalJs(`document.querySelector('#receiver-setup').scrollIntoView({block: 'center'});`);
    await new Promise(r => setTimeout(r, 100));
    await snap('proof_settings_receiver_cards');

    // Check Recording folder select width
    await evalJs(`document.querySelector('[data-tab="save"]').click();`);
    await new Promise(r => setTimeout(r, 150));
    const folderWidth = await evalJs(`return Math.round(document.querySelector('[data-path="save.path"] select').getBoundingClientRect().width);`);
    assert.ok(folderWidth >= 240, `Recording folder select must not be cramped (got ${folderWidth}px)`);
    await snap('proof_settings_recording_folder');

    // Check Experimental -> RF channels grouping row spacing
    await evalJs(`document.querySelector('[data-tab="experimental"]').click();`);
    await new Promise(r => setTimeout(r, 100));
    await evalJs(`document.querySelectorAll('#settings-panel-experimental details').forEach(d => { d.open = true; });`);
    await new Promise(r => setTimeout(r, 100));
    const groupingAudit = await evalJs(`
      const row = document.querySelector('.illuminator-grouping-row');
      const labels = [...(row?.querySelectorAll('label') || [])];
      if (labels.length < 2) return {ok: false, reason: 'missing labels'};
      const r0 = labels[0].getBoundingClientRect();
      const r1 = labels[1].getBoundingClientRect();
      const gap = Math.round(r1.left - r0.right);
      const selWidth = Math.round(labels[0].querySelector('select').getBoundingClientRect().width);
      return {ok: gap >= 8 && selWidth >= 220, gap, selWidth};
    `);
    assert.equal(groupingAudit.ok, true, `RF channels grouping layout must have clean gap & width: ${JSON.stringify(groupingAudit)}`);
    await evalJs(`document.querySelector('.illuminator-grouping-row').scrollIntoView({block: 'center'});`);
    await new Promise(r => setTimeout(r, 100));
    await snap('proof_settings_experimental_rf_channels');

    // Check every tab for 0 horizontal overflow on Desktop & Mobile
    for (const [label, w, h] of [['desktop', 1360, 920], ['mobile', 390, 844]]) {
      await setViewport(w, h);
      await new Promise(r => setTimeout(r, 100));
      const tabs = await evalJs(`return [...document.querySelectorAll('[role="tab"]')].map(b => b.dataset.tab);`);
      for (const tab of tabs) {
        await evalJs(`document.querySelector('[data-tab="${tab}"]').click();`);
        await new Promise(r => setTimeout(r, 60));
        const overflow = await evalJs(`return document.documentElement.scrollWidth - document.documentElement.clientWidth;`);
        assert.ok(overflow <= 2, `${label} tab=${tab} has horizontal overflow: ${overflow}px`);
      }
    }
    console.log('PASS 10: All Settings tabs & visual layout checks passed (Desktop & Mobile)');

    assert.deepEqual(exceptions, [], `Uncaught JS exceptions: ${JSON.stringify(exceptions)}`);
    assert.deepEqual(consoleErrors, [], `Console errors: ${JSON.stringify(consoleErrors)}`);
    console.log('ALL 10 Setup Wizard & Settings end-user click-through E2E checks passed.');
  } finally {
    try { client?.socket?.close(); } catch (_) {}
    try { browser.kill('SIGKILL'); } catch (_) {}
    server.close();
    try { fs.rmSync(profileDir, {recursive: true, force: true, maxRetries: 5, retryDelay: 100}); } catch (_) {}
  }
}

run().catch(error => {
  console.error(error);
  process.exit(1);
});
