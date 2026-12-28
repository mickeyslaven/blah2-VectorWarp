// Exercise Network IQ settings against an isolated, editable source API.
const {chromium} = require('playwright');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');
const {spawn} = require('node:child_process');
const yaml = require('../../api/node_modules/js-yaml');
const {setupDefaults} = require('../../api/config-store');

async function checkWizard(page,base,file,width,port) {
  const read=()=>yaml.load(fs.readFileSync(file,'utf8')).capture;
  const wizard=page.locator('dialog.setup-wizard[open]');
  const next=wizard.locator('[data-wizard-next]');
  const receiver=wizard.locator('[data-wizard-receiver]');
  const endpoint=wizard.locator('[data-receiver-field="endpoint"]');
  const saved='gnuradio://127.0.0.1:6512';
  // A connected B210 is the only detected USB receiver throughout setup.
  await page.route('**/api/receivers/discover', async route=>{
    const response=await route.fetch();
    const data=await response.json();
    for(const item of data.receivers) item.capabilities.detected=item.type==='Usrp';
    await route.fulfill({response,json:data});
  });
  const advance=async selector=>{
    await next.click();
    await wizard.locator(selector+', .setup-wizard-error:not([hidden])').first().waitFor();
    assert.equal(await wizard.locator('.setup-wizard-error:not([hidden])').count(),0,
      await wizard.locator('.setup-wizard-error').first().textContent());
    assert.deepEqual(read().device,{type:'NetworkIQ',endpoint:saved});
  };
  await page.goto(base+'/display/configuration/?setup=1',{waitUntil:'domcontentloaded'});
  await receiver.waitFor();
  assert.equal(await receiver.inputValue(),'Usrp','B210 preselected on fresh setup');
  await receiver.selectOption('NetworkIQ');
  assert.equal(await endpoint.inputValue(),'gnuradio://127.0.0.1:5555');
  for(const bad of ['','pairs://0.0.0.0:5555','vwiq://127.0.0.1:5555','pairs://127.0.0.1:'+port]){
    await endpoint.fill(bad);
    assert(await next.isDisabled());
    assert(await wizard.locator('[data-wizard-step="1"]').isDisabled());
    assert.equal(await endpoint.getAttribute('aria-invalid'),'true');
    assert.equal(read().device.type,'Unconfigured');
  }
  await endpoint.fill('vwiq://127.0.0.1:6511/station');
  assert.match(await wizard.locator('#wizard-iq-help').innerText(),/acquisition sender/);
  assert.match(await wizard.innerText(),/no gain settings.*manual channel roles/);
  await endpoint.fill('pairs://127.0.0.1:6511');
  assert.match(await wizard.locator('#wizard-iq-help').innerText(),/length 2 /);
  await endpoint.fill(saved);
  assert.match(await wizard.locator('#wizard-iq-help').innerText(),/tcp:\/\/127\.0\.0\.1:6512.*8192/);
  assert(await wizard.locator('.setup-wizard-content').evaluate(el=>el.scrollWidth<=el.clientWidth+1));
  if (process.env.NETWORK_IQ_SCREENSHOTS) await page.screenshot({
    path:path.join(process.env.NETWORK_IQ_SCREENSHOTS,'network-wizard-'+width+'.png')});
  await advance('[data-wizard-fc]');
  await wizard.locator('[data-wizard-back]').click();
  assert.equal(await endpoint.inputValue(),saved);
  await advance('[data-wizard-fc]');
  await wizard.locator('[data-wizard-fc]').fill('551');
  await wizard.locator('[data-wizard-fs]').fill('2');
  await advance('[data-site="rx.name"]');
  assert.equal(read().fc,551000000);
  assert.equal(read().fs,2000000);
  for(const [key,value] of Object.entries({'rx.name':'Test receiver','rx.latitude':40.44,
    'rx.longitude':-79.99,'rx.altitude':290,'tx.name':'Test illuminator','tx.latitude':40.46,
    'tx.longitude':-79.96,'tx.altitude':410}))
    await wizard.locator('[data-site="'+key+'"]').fill(String(value));
  await advance('[data-wizard-cpi]');
  await wizard.locator('[data-wizard-range]').fill('15');
  await advance('.setup-wizard-summary');
  await advance('.setup-wizard-review');
  assert((await wizard.innerText()).includes(saved));
  await next.click();
  await wizard.waitFor({state:'hidden'});
  assert.deepEqual(read().device,{type:'NetworkIQ',endpoint:saved});
  await page.reload({waitUntil:'domcontentloaded'});
  await wizard.locator('[data-wizard-step="0"]').click();
  assert.equal(await receiver.inputValue(),'NetworkIQ');
  assert.equal(await endpoint.inputValue(),saved);
  await endpoint.fill('pairs://127.0.0.1:6464');
  const failSave=route=>route.fulfill({status:422,json:{error:'Simulated configuration failure'}});
  await page.route('**/api/config?mode=pending&restart=false',failSave);
  await Promise.all([page.waitForResponse(r=>r.request().method()==='PUT' && r.status()===422),next.click()]);
  await page.unroute('**/api/config?mode=pending&restart=false',failSave);
  await endpoint.fill('pairs://127.0.0.1:6465');
  await endpoint.fill('pairs://127.0.0.1:6464');
  assert(await wizard.locator('[data-wizard-step="1"]').isDisabled(),'Failed save must not unlock later steps');
  await wizard.locator('[data-wizard-close]').click();
  assert.deepEqual(read().device,{type:'NetworkIQ',endpoint:saved});
  console.log('PASS',width,'fresh B210 discovery, manual Network IQ, tuning, finish, reload and cancel');
}

async function exercise(browser,width) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'network-iq-ui-'));
  const port = Number(process.env.NETWORK_IQ_TEST_PORT || 29190);
  const base = 'http://127.0.0.1:' + port;
  const cfg = setupDefaults();
  cfg.network.ip = '127.0.0.1';
  Object.keys(cfg.network.ports).forEach((key, i) => cfg.network.ports[key] = port+i);
  cfg.save.path = dir + '/';
  const file = path.join(dir, 'test.yml');
  fs.writeFileSync(file, yaml.dump(cfg));
  let child;
  const stop = async () => {
    if (child?.exitCode === null && child.signalCode === null) {
      const exited = new Promise(resolve=>child.once('exit',resolve));
      child.kill();
      await exited;
    }
  };
  const start = async () => {
    child = spawn(process.execPath, [path.resolve(__dirname, '../../api/server.js'), file], {
      env: {...process.env, BLAH2_RECEIVER_TYPES: 'Kraken,Usrp,NetworkIQ', VECTORWARP_CYCLE_LEDGER_DIR: dir,
        VECTORWARP_NODE_REGISTRY: path.join(dir,'nodes.json'),
        BLAH2_CONFIG_RESTART_COMMAND: JSON.stringify([process.execPath, '-e', 'process.exit(0)'])},
      stdio: ['ignore', 'ignore', 'inherit']
    });
    const deadline = Date.now()+15000;
    while (Date.now()<deadline && child.exitCode === null) {
      try {
        const response = await fetch(base + '/api/config/capabilities');
        if (response.ok) return await response.json();
      } catch {}
      await new Promise(resolve => setTimeout(resolve,100));
    }
    throw new Error('Test API failed to start');
  };
  try {
    assert((await start()).setupRequired);
    const page = await browser.newPage({viewport:{width,height:900}});
    const errors = [];
    page.on('pageerror', error => errors.push(error.message));
    page.setDefaultTimeout(9000);
    // Supply realistic live Network IQ telemetry without requiring hardware in the UI test.
    let statusMode = 'rate-warning';
    let fakeReceivedAt = Date.now();
    await page.route('**/api/system/status*', async route => {
      const response = await route.fetch();
      const data = await response.json();
      const disk = yaml.load(fs.readFileSync(file,'utf8')).capture || {};
      const endpoint = String(disk.device?.endpoint || 'gnuradio://127.0.0.1:5555');
      const match = /^(?:(gnuradio|pairs):\/\/127\.0\.0\.1:\d+|(vwiq):\/\/127\.0\.0\.1:\d+\/([a-z0-9_-]{1,31}))$/.exec(endpoint);
      const format = match ? (match[1] || match[2]) : 'gnuradio';
      const station = match?.[3] || '';
      if (data.restart?.state === 'command-complete') {
        data.loadedRevision = data.configRevision;
        if (!Number.isFinite(data.restart.startedAt) || data.restart.startedAt <= 0)
          data.restart.startedAt = Date.now() - 50;
      }
      fakeReceivedAt = Math.max(fakeReceivedAt + 10, (data.restart?.startedAt || Date.now()) + 100);
      data.processorFresh = true;
      if (statusMode === 'port-busy') {
        data.processor = {receiver:'NetworkIQ', input:'live', state:'error',
          error:'Network IQ port busy, select a different loopback port', receivedAt: fakeReceivedAt};
      } else if (statusMode === 'waiting') {
        data.processor = {receiver:'NetworkIQ', input:'live', state:'live',
          sampleRate: disk.fs || 2000000, frequency: disk.fc || 551000000, receivedAt: fakeReceivedAt,
          receiverHealth:{receiver:'NetworkIQ', format, station, receiving:false, warmingUp:false,
            warmupPairs:'0', reason:'Waiting for a single sender', timing:'unverified',
            measuredRateHz:0, configuredRateHz: disk.fs || 2000000, samples:0, rateMismatch:false,
            discontinuities:0, invalidMessages:0, reconnects:0,
            knownMissingPairs:'0', discardedPairs:'0', bufferedMsAtAppend:0}};
      } else {
        data.processor = {receiver:'NetworkIQ', input:'live', state:'live',
          sampleRate: disk.fs || 2000000, frequency: disk.fc || 551000000, receivedAt: fakeReceivedAt,
          receiverHealth:{receiver:'NetworkIQ', format, station, receiving:false, warmingUp:true,
            warmupPairs:'1320000', reason:'Checking incoming IQ rate', timing:'unverified',
            measuredRateHz:1000000, configuredRateHz: disk.fs || 2000000, samples:5000000,
            rateMismatch:true, discontinuities:0, invalidMessages:0, reconnects:0,
            knownMissingPairs:'0', discardedPairs:'0', bufferedMsAtAppend:7}};
      }
      await route.fulfill({response, json:data});
    });
    try {
      await checkWizard(page,base,file,width,port);
      await page.goto(base+'/display/configuration/', {waitUntil:'domcontentloaded'});
      const field = page.locator('[data-path="capture.device.endpoint"] input');
      const reveal = async () => {
        await field.waitFor({state:'attached'});
        const panel = await field.evaluate(el=>el.closest('[role=tabpanel]').id);
        await page.locator('[aria-controls="'+panel+'"]').click();
        for (const group of await field.locator('xpath=ancestor::details').all())
          if (await group.getAttribute('open') === null) await group.locator(':scope > summary').click();
        await field.scrollIntoViewIfNeeded();
      };
      await reveal();
      const scan=page.getByRole('button',{name:'Scan for receivers',exact:true});
      await scan.click();
      await page.locator('#receiver-setup [data-receiver-type="Usrp"]').getByText('Detected',{exact:true}).waitFor();
      await page.locator('#receiver-setup [data-receiver-type="NetworkIQ"].selected').waitFor();
      assert.equal(await field.inputValue(),'gnuradio://127.0.0.1:6512');
      assert.equal(yaml.load(fs.readFileSync(file,'utf8')).capture.device.type,'NetworkIQ');
      console.log('PASS',width,'rescan sees B210 and keeps Network IQ');
      await page.waitForFunction(() => {
        const message = document.getElementById('receiver-startup')?.textContent || '';
        return message.includes('Rate warning') && message.includes('1.000 MS/s received') &&
          message.includes('Source timing unverified') && message.includes('Checking incoming IQ rate') &&
          message.includes('1320000 skipped during warmup');
      });
      await field.fill('gnuradio://0.0.0.0:5555');
      await field.blur();
      const save = page.locator('#config-save-later');
      await page.waitForFunction(()=>document.querySelector('#config-save-later')?.disabled &&
        document.body.innerText.includes('1024'));
      const valid = width===390?'pairs://127.0.0.1:6500':'vwiq://127.0.0.1:6501/lab';
      await field.fill(valid);
      await field.blur();
      const response = page.waitForResponse(r=>r.url().includes('/api/config?') && r.request().method()==='PUT');
      await save.click();
      assert.equal((await response).status(),200);
      await page.reload({waitUntil:'domcontentloaded'});
      await reveal();
      await page.locator('#receiver-setup [data-receiver-type="Usrp"]').getByText('Detected',{exact:true}).waitFor();
      assert.equal(await field.inputValue(),valid);
      assert.equal(yaml.load(fs.readFileSync(file,'utf8')).capture.device.endpoint,valid);
      // Exercise real Save & Restart (#config-save) in the browser across waiting, warning, and port-busy error.
      const saveRestart = page.locator('#config-save');
      const saveAndWaitMessage = async (nextEndpoint, mode, pattern, expectedClass) => {
        statusMode = mode;
        await field.fill(nextEndpoint);
        await field.blur();
        const put = page.waitForResponse(r => r.url().includes('/api/config?restart=true') && r.request().method() === 'PUT');
        await saveRestart.click();
        assert.equal((await put).status(), 200);
        await page.waitForFunction(({re, cls}) => {
          const el = document.getElementById('config-message');
          return el && new RegExp(re).test(el.textContent || '') && (!cls || el.className.includes(cls));
        }, {re: pattern, cls: expectedClass});
      };
      const restartWaitEp = width === 390 ? 'gnuradio://127.0.0.1:6520' : 'gnuradio://127.0.0.1:6521';
      await saveAndWaitMessage(restartWaitEp, 'waiting', 'Network IQ is listening \\(Waiting for a single sender\\)', 'success');
      const restartWarnEp = width === 390 ? 'pairs://127.0.0.1:6522' : 'vwiq://127.0.0.1:6523/lab';
      await saveAndWaitMessage(restartWarnEp, 'rate-warning', 'Network IQ input needs attention', 'warning');
      await saveAndWaitMessage(valid, 'port-busy', 'Network IQ port busy', 'error');
      statusMode = 'waiting';
      assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth+1));
      assert.deepEqual(errors,[]);
      console.log('PASS',width,valid,'+ real browser Save & Restart (waiting, rate-warning, port-busy)');
    } catch (error) {
      console.error(await page.locator("dialog[open]").allInnerTexts().catch(()=>[]));
      throw error;
    } finally {
      if (process.env.NETWORK_IQ_SCREENSHOTS) await page.screenshot({path:path.join(process.env.NETWORK_IQ_SCREENSHOTS,'network-'+width+'.png')});
      await page.unrouteAll({behavior:'ignoreErrors'});
      await page.close();
    }
    await stop();
    const saved = yaml.load(fs.readFileSync(file,'utf8')).capture.device;
    assert.equal(saved.type,'NetworkIQ');
    const capabilities = await start();
    assert.equal(capabilities.setupRequired,false);
    assert(capabilities.compiledLiveTypes.includes('Usrp'));
    assert.deepEqual((await (await fetch(base+'/api/config')).json()).capture.device,saved);
    console.log('PASS',width,'cold API restart retains receiver and endpoint with USRP enabled');
  } finally {
    await stop();
    fs.rmSync(dir,{recursive:true,force:true});
  }
}

(async()=>{
  const browser=await chromium.launch({headless:true});
  try {
    for (const width of [1440,390]) await exercise(browser,width);
  } finally { await browser.close(); }
})().catch(e=>{console.error(e);process.exitCode=1;});
