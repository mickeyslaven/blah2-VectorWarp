'use strict';
// Isolated, read-only fixture server. No radio/API discovery or external network.
// Use installed Chromium and Node's WebSocket; no browser download is required.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const http = require('node:http');
const os = require('node:os');
const path = require('node:path');
const {spawn} = require('node:child_process');
const {once} = require('node:events');
const {routeInventory, copyIssues} = require('../helpers/ui-acceptance');
const root = path.resolve(__dirname, '../../html');
const {pages, aliases, routes} = routeInventory();
const selectedRoutes=process.env.VECTORWARP_LAYOUT_ROUTES?JSON.parse(process.env.VECTORWARP_LAYOUT_ROUTES):routes;
const interactionFixture=process.env.VECTORWARP_LAYOUT_INTERACTIONS==='1'?
  require('./setup-upgrade-fixture.cjs').createFixture():null;

// Exercise the shipped settings schema, including capability-disabled and
// experimental fields, rather than a shorter hand-maintained configuration.
const {configurationForReceiver} = require('../../api/config-store');
const {getDeviceProfiles, FIELD_RULES, validateConfig} = require('../../api/config-manager');
const config = configurationForReceiver('Kraken');
config.capture.fc = 509e6;
config.process.performance.acceleration = 'cpu';
config.truth.adsb.enabled = true;
config.location = {rx:{name:'Layout fixture receiver',latitude:40,longitude:-80,altitude:250},
  tx:{name:'Layout fixture transmitter',latitude:40.2,longitude:-80.1,altitude:400}};
config.save.path = '/tmp/layout-fixture/';
const radarFixtureMode = {finalProductsOnly:false, multiIlluminator:false};
const period = {passes:10,eligible_passes:8,detected_passes:6,tracked_passes:4,
  detection_yield:.75,tracking_yield:.5,out_of_config_passes:2,
  eligible_no_radar_return:2,detected_not_tracked:2,
  out_of_span:{below_detection_floor:1,above_delay_ceiling:1,outside_doppler_span:1},
  receiver_slant_range_strata:{bands:{'0–30':{eligible_passes:8,detected_passes:6,tracked_passes:4,tracking_yield:.5}}}};
const scorecard = {decision_grade:true,collecting:true,limits:{delayMinKm:1,delayMaxKm:100,
  dopplerMinHz:-100,dopplerMaxHz:100,clutterMaxKm:5,matchDelayKm:.5,matchDopplerHz:5},
  windows:Object.fromEntries(['hour','day','week','lifetime'].map(name=>[name,period])),
  data_quality:{exact_timed_cpi_frames:100,unique_cpi_frames:100},
  active_passes:[{flight:'LAYOUT123',status:'eligible',eligible_cpis:5,detected_cpis:4,
    tracked_cpis:3,last_truth:{delay_km:12,doppler_hz:45}}],recent_finalized_passes:[]};
function fixture(url) {
  const interaction=interactionFixture?.read(url);
  if(interaction!==undefined)return interaction;
  if (['statistics-kiosk','statistics-single-kiosk'].includes(process.env.VECTORWARP_LAYOUT_FIXTURE)) {
    const result = require('./statistics-kiosk-fixture.cjs')(url,config,
      process.env.VECTORWARP_LAYOUT_FIXTURE === 'statistics-single-kiosk');
    if (result !== undefined) return result;
  }
  const timestamp = Number(url.searchParams.get('frame_timestamp')) || Date.now();
  const activeConfig = radarFixtureMode.multiIlluminator ? {...config,
    process:{...config.process,multi_illuminator:{enabled:true,illuminators:[{id:'fm-90.5',
      enabled:true,standard:'FM',frequency_hz:90500000,output_sample_rate_hz:300000}]}}} : config;
  const mapPayload = radarFixtureMode.finalProductsOnly ?
    {timestamp,available:false,reason:'final_products_only'} :
    {timestamp, delay:Array.from({length:32},(_,i)=>i),
      doppler:Array.from({length:24},(_,i)=>i*10-120), maxPower:30,
      data:Array.from({length:24},(_,r)=>Array.from({length:32},(_,c)=>
        3+27*Math.exp(-((r-15)**2+(c-14)**2)/3)))};
  const detectionsPayload = {timestamp,delay:[1,2,3],doppler:[10,20,30],snr:[12,13,14]};
  const tracksPayload = {timestamp,n:3,nActive:1,nAssociated:1,nCoasting:1,nTentative:0,
    data:['ACTIVE','ASSOCIATED','COASTING'].map((state,index)=>({id:`T${index}`,state,
      delay:index+1,doppler:10,n:3,associated_delay:[1,2,3],associated_doppler:[8,9,10],
      associated_state:['TENTATIVE','ASSOCIATED',state]}))};
  return {
    '/api/config':activeConfig, '/api/runtime/config':activeConfig,
    '/api/config/capabilities':{editable:true,restartAvailable:false,
      configRevision:'layout-fixture',deviceProfiles:getDeviceProfiles(),fieldRules:FIELD_RULES},
    '/api/system/status':{serverId:'layout-fixture',radar:'receiving',adsb:'receiving',adsbEnabled:true},
    '/api/illuminators/live':radarFixtureMode.multiIlluminator ? {enabled:true,primary:'fm-90.5',
      illuminators:[{id:'fm-90.5',standard:'FM',api_illuminator:true,frequency_hz:90500000,
        output_sample_rate_hz:300000,available:true,timestamp}]} :
      {enabled:false,primary:null,illuminators:[]},
    '/api/map':mapPayload,
    '/api/radar/frame':{schema:'vectorwarp-radar-display-frame-v1',timestamp,
      map_timestamp:timestamp,map:mapPayload,detections:detectionsPayload,tracks:tracksPayload},
    '/capture/status':{supported:false,available:false,recording:false},
    '/api/federation/nodes':{nodes:[{id:'local',label:'Layout fixture',local:true}]},
    '/api/timing':{timestamp,nCpi:10,uptime_s:50,cpi_data_ms:500,cpi_hop_ms:500,
      capture_backlog_ms:0,ambiguity_processing:20,detector:1,tracker:1,cpi:35},
    '/api/detection':detectionsPayload,
    '/api/tracker':tracksPayload,
    '/api/adsb':{now:timestamp/1000,aircraft:[{hex:'abc123',flight:'LAYOUT123',lat:40.1,
      lon:-80.05,alt_geom:5000,seen_pos:0,track:45}]},
    '/api/adsb/delay-doppler':{abc123:{hex:'abc123',flight:'LAYOUT123',alt_geom:5000,delay:12,doppler:45}},
    '/api/live-scorecard':{...scorecard,updated_at:timestamp},
    '/api/live-scorecard/provisional':{...scorecard,updated_at:timestamp},
    '/api/array-calibration/status':{frequency_hz:509e6,corpus:{enabled:true},reference:{samples:10},
      bearing:{automation:{enabled:true,state:'collecting'},progress:{samples:20,
        independent_passes:4,unique_aircraft:3,covered_sectors:2,required_covered_sectors:6,
        evidence_completion_fraction:.3,requirements:[],sectors:[],next_actions:[]}},
      detection:{automation:{enabled:false,state:'disabled'},progress:{accepted_samples:0,
        positive_control:{fit_ready:false},validation:{ready:false},production_replay:{}}}},
    '/api/recordings':{total:3,offset:0,limit:24,storage:{recording_bytes:3072,free_bytes:1e10},
      retention:{automaticCleanup:false,minimumFreeGb:5},recordings:Array.from({length:3},(_,index)=>({
        id:`layout-${index}`,filename:`aircraft-layout-fixture-${index}.blah2iq`,
        replay_file:`/tmp/layout-fixture/${index}.blah2iq`,title:`LAYOUT${index}`,
        created_at:timestamp-index,duration_seconds:4,size_bytes:1024,frequency_hz:509e6,
        receiver:'Kraken',channels:5,kind:'manual',complete:true,aircraft:[]}))}
  }[url.pathname] || {};
}
const server = http.createServer(async(request,response)=>{
  const url = new URL(request.url,'http://127.0.0.1');
  if (url.pathname.startsWith('/api/') || url.pathname.startsWith('/capture/')) {
    if(interactionFixture?.state&&await interactionFixture.write(request,response,url))return;
    if(request.method==='POST'&&url.pathname==='/api/config/validate') {
      let body='';request.on('data',chunk=>body+=chunk);
      request.on('end',()=>{response.setHeader('Content-Type','application/json');
        response.end(JSON.stringify(validateConfig(JSON.parse(body),config)));});return;
    }
    if(request.method!=='GET') {
      response.writeHead(405,{'Content-Type':'application/json'});
      response.end(JSON.stringify({error:'Read-only layout fixture'}));return;
    }
    response.setHeader('Content-Type','application/json');
    response.setHeader('ETag',interactionFixture?.state?`"interaction-${interactionFixture.state.revision}"`:'"layout-fixture"'); response.end(JSON.stringify(fixture(url))); return;
  }
  let filename = path.resolve(root,'.'+url.pathname);
  if (!filename.startsWith(root+path.sep) && filename!==root) {response.writeHead(404);response.end();return;}
  if (fs.existsSync(filename) && fs.statSync(filename).isDirectory()) filename=path.join(filename,'index.html');
  if (!fs.existsSync(filename)) {response.writeHead(404);response.end();return;}
  response.setHeader('Content-Type',{'.html':'text/html','.js':'application/javascript',
    '.mjs':'application/javascript','.css':'text/css','.svg':'image/svg+xml','.json':'application/json',
    '.png':'image/png','.woff2':'font/woff2'}[path.extname(filename)]||'application/octet-stream');
  if (filename.endsWith('.html')) response.end(fs.readFileSync(filename,'utf8')
    .replaceAll('BLAH2_API_PORT="3000"',`BLAH2_API_PORT="${server.address().port}"`)
    .replace(/<head>/,`<head><script>window.BLAH2_API_PORT="${server.address().port}";</script>`));
  else fs.createReadStream(filename).pipe(response);
});
async function connect(endpoint) {
  const socket=new WebSocket(endpoint); await once(socket,'open');
  let id=0; const pending=new Map(),events=new Map(),listeners=new Map();
  socket.addEventListener('message',event=>{
    const value=JSON.parse(event.data);
    if(value.method){
      events.get(value.method)?.(value.params);
      const set=listeners.get(value.method);
      if(set)for(const fn of [...set])fn(value.params);
      return;
    }
    const item=pending.get(value.id); if (!item) return;
    pending.delete(value.id);clearTimeout(item.timeout);
    value.error?item.reject(new Error(JSON.stringify(value.error))):item.resolve(value.result);
  });
  return {socket,on(method,callback){events.set(method,callback);},addListener(method,callback){
    let set=listeners.get(method);
    if(!set){set=new Set();listeners.set(method,set);}
    set.add(callback);
    return ()=>set.delete(callback);
  },send(method,params={}) {return new Promise((resolve,reject)=>{
    const next=++id,timeout=setTimeout(()=>{pending.delete(next);reject(new Error(`${method} timed out`));},30000);
    pending.set(next,{resolve,reject,timeout});socket.send(JSON.stringify({id:next,method,params}));
  });}};
}
async function runParallelOrchestrator() {
  const requested=Number.parseInt(process.env.VECTORWARP_LAYOUT_WORKERS||'',10);
  const controlShards=Number.isFinite(requested)&&requested>=2?Math.max(1,requested-3):4;
  const roles=['routes','flows','census',...Array.from({length:controlShards},(_,i)=>`controls:${i}/${controlShards}`)];
  const tmpDir=fs.mkdtempSync(path.join(os.tmpdir(),'vectorwarp-layout-workers-'));
  const report={pages:pages.length,aliases,checks:[],issues:[],exceptions:[],missingAssets:[]};
  if(process.env.VECTORWARP_LAYOUT_REPORT)fs.mkdirSync(path.dirname(process.env.VECTORWARP_LAYOUT_REPORT),{recursive:true});
  if(process.env.VECTORWARP_LAYOUT_SCREENSHOTS)fs.mkdirSync(process.env.VECTORWARP_LAYOUT_SCREENSHOTS,{recursive:true});
  try {
    const settled=await Promise.allSettled(roles.map((role,index)=>new Promise((resolve,reject)=>{
      const outPath=path.join(tmpDir,`worker-${index}.json`);
      const started=Date.now();
      const child=spawn(process.execPath,[__filename],{
        env:{...process.env,VECTORWARP_LAYOUT_WORKER_ROLE:role,VECTORWARP_LAYOUT_WORKER_OUT:outPath,VECTORWARP_LAYOUT_REPORT:''},
        stdio:['ignore','pipe','pipe']
      });
      let stderr='';
      child.stdout.on('data',chunk=>{process.stdout.write(`[${role}] ${chunk}`);});
      child.stderr.on('data',chunk=>{stderr+=chunk;process.stderr.write(`[${role}] ${chunk}`);});
      child.on('error',reject);
      child.on('close',(code,signal)=>{
        const secs=((Date.now()-started)/1000).toFixed(1);
        const partial=fs.existsSync(outPath)?JSON.parse(fs.readFileSync(outPath,'utf8')):null;
        if(code===0&&!signal&&partial){console.log(`[worker ${role}] finished in ${secs}s`);resolve(partial);}
        else reject(new Error(`Browser worker ${role} failed (${signal||`exit ${code}`}): ${partial?.failure?.message||stderr.slice(-800)}`));
      });
    })));
    const firstRejection=settled.find(item=>item.status==='rejected');
    if(firstRejection)throw firstRejection.reason;
    const partials=settled.map(item=>item.value);
    require('./setup-upgrade-fixture.cjs').finalizeMergedInteractions(report,partials);
    if(process.env.VECTORWARP_LAYOUT_REPORT)fs.writeFileSync(process.env.VECTORWARP_LAYOUT_REPORT,JSON.stringify(report,null,2));
    assert.equal(report.issues.length,0,JSON.stringify(report.issues.map(({route,state,width,reason,overflow,escaped})=>
      ({route,state,width,reason,overflow,escaped})),null,2));
    assert.deepEqual(report.exceptions,[],'Every reachable view must render without uncaught JavaScript exceptions');
    assert.deepEqual(report.missingAssets,[],'Every reachable view must load its scripts, styles, images and fonts');
    console.log(`${selectedRoutes.length} canonical/query views and ${report.checks.length} viewport/state checks passed.`);
  } finally {
    fs.rmSync(tmpDir,{recursive:true,force:true});
  }
}
(async()=>{
  const workerRole=process.env.VECTORWARP_LAYOUT_WORKER_ROLE||'';
  if(!workerRole&&interactionFixture&&!process.env.VECTORWARP_LAYOUT_ROUTES&&
     !process.env.VECTORWARP_LAYOUT_FIXTURE&&process.env.VECTORWARP_LAYOUT_WORKERS!=='1'){
    await runParallelOrchestrator();
    return;
  }
  const profile=fs.mkdtempSync(path.join(os.tmpdir(),'vectorwarp-all-routes-'));
  let browser,client,currentRoute; const report={pages:pages.length,aliases,checks:[],issues:[],exceptions:[],missingAssets:[]};
  if(process.env.VECTORWARP_LAYOUT_REPORT)fs.mkdirSync(path.dirname(process.env.VECTORWARP_LAYOUT_REPORT),{recursive:true});
  if(process.env.VECTORWARP_LAYOUT_SCREENSHOTS)fs.mkdirSync(process.env.VECTORWARP_LAYOUT_SCREENSHOTS,{recursive:true});
  await new Promise(resolve=>server.listen(0,'127.0.0.1',resolve));
  try {
    browser=spawn(process.env.VECTORWARP_CHROME_EXECUTABLE||'/usr/bin/chromium-browser',
      ['--headless','--no-sandbox','--disable-gpu','--enable-unsafe-swiftshader','--disable-dev-shm-usage',
        '--disable-background-networking','--disable-background-timer-throttling',
        '--disable-backgrounding-occluded-windows','--disable-renderer-backgrounding',
        '--disable-extensions','--no-first-run','--remote-debugging-port=0',
        `--user-data-dir=${profile}`,'about:blank'],{stdio:['ignore','ignore','pipe']});
    const endpoint=await new Promise((resolve,reject)=>{
      let stderr='';const timeout=setTimeout(()=>reject(new Error(`Chromium startup: ${stderr.slice(-1000)}`)),30000);
      browser.on('error',reject);browser.stderr.on('data',chunk=>{
        stderr+=chunk;const match=stderr.match(/DevTools listening on (ws:\/\/\S+)/);
        if(match){clearTimeout(timeout);resolve(match[1]);}
      });
    });
    const targets=await(await fetch(`http://${new URL(endpoint).host}/json/list`)).json();
    client=await connect(targets.find(item=>item.type==='page').webSocketDebuggerUrl);
    await client.send('Page.enable');
    client.on('Page.frameNavigated',({frame})=>{
      if(!frame.parentId&&frame.url.startsWith('http:')){const url=new URL(frame.url);currentRoute=url.pathname+url.search;}
    });
    client.on('Runtime.exceptionThrown',event=>report.exceptions.push({route:currentRoute,
      message:event.exceptionDetails?.exception?.description||event.exceptionDetails?.text}));
    await client.send('Runtime.enable');
    await client.send('Network.enable');
    client.on('Network.responseReceived',({response,type})=>{
      if(response.status>=400&&!['Fetch','XHR'].includes(type))
        report.missingAssets.push({route:currentRoute,url:response.url,status:response.status,type});
    });
    client.on('Network.loadingFailed',({type,errorText,canceled})=>{
      if(!canceled&&['Document','Script','Stylesheet','Image','Font'].includes(type))
        report.missingAssets.push({route:currentRoute,type,error:errorText});
    });
    client.on('Fetch.requestPaused',event=>{
      const json=event.request.url.endsWith('tilejson.json');
      const body=json?Buffer.from(JSON.stringify({tilejson:'3.0.0',tiles:['https://tiles.example.test/{z}/{x}/{y}.png'],minzoom:0,maxzoom:12})).toString('base64'):
        'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=';
      client.send('Fetch.fulfillRequest',{requestId:event.requestId,responseCode:200,
        responseHeaders:[{name:'Content-Type',value:json?'application/json':'image/png'}],body}).catch(()=>{});
    });
    await client.send('Fetch.enable',{patterns:[{urlPattern:'https://*'}]});
    const evaluate=async expression=>{const value=await client.send('Runtime.evaluate',
      {expression,returnByValue:true,awaitPromise:true});
      if(value.exceptionDetails)throw new Error(JSON.stringify(value.exceptionDetails));return value.result.value;};
    const base=`http://127.0.0.1:${server.address().port}`;
    const normalizeRoute=value=>value.replace(/\/(?=\?|$)/,'');
    const navigate=async(route,requireView=true,expectedRedirect=null)=>{
      currentRoute=route;
      let settled=false;
      let timeout,pollTimer,unsubLoad=()=>{},unsubStopped=()=>{};
      const loaded=new Promise((resolve,reject)=>{
        const finish=()=>{
          if(settled)return;
          settled=true;
          clearTimeout(timeout);
          clearInterval(pollTimer);
          unsubLoad();
          unsubStopped();
          resolve();
        };
        timeout=setTimeout(()=>{
          if(settled)return;
          settled=true;
          clearInterval(pollTimer);
          unsubLoad();
          unsubStopped();
          reject(new Error(`Load timed out: ${route}`));
        },30000);
        unsubLoad=client.addListener('Page.loadEventFired',()=>{if(!expectedRedirect)finish();});
        unsubStopped=client.addListener('Page.frameStoppedLoading',()=>{
          if(!expectedRedirect)evaluate('document.readyState==="complete"').then(ok=>{if(ok)finish();}).catch(()=>{});
        });
        pollTimer=setInterval(()=>{
          if(expectedRedirect){
            evaluate('({ready:document.readyState==="complete",loc:location.pathname+location.search})').then(state=>{
              if(state?.ready&&normalizeRoute(state.loc)===normalizeRoute(expectedRedirect))finish();
            }).catch(()=>{});
          }else{
            evaluate('document.readyState==="complete"&&!!document.querySelector(".app-nav")').then(ok=>{if(ok)finish();}).catch(()=>{});
          }
        },150);
      });
      const navResult=await client.send('Page.navigate',{url:base+route});
      if(navResult?.errorText&&navResult.errorText!=='net::ERR_ABORTED')
        throw new Error(`Navigation error for ${route}: ${navResult.errorText}`);
      await loaded;
      await evaluate(`new Promise((resolve,reject)=>{const start=Date.now();const check=()=>{
        const root=document.querySelector('#view-root'),config=document.querySelector('#configuration');
        if(document.readyState==='complete'&&document.querySelector('.app-nav')&&
          (!${requireView}||((!root||root.dataset.ready==='true')&&(!config||config.querySelector('.config-tabs'))&&
          (!document.querySelector('.location-map-panel')||document.getElementById('data')?._vectorwarpMap)&&
          (!document.querySelector('#recording-list')||document.querySelector('.recording-card')))))
          resolve(true);
        else if(Date.now()-start>20000)reject(new Error('Route not ready: '+location.pathname+' '+document.body.innerText.slice(-400)));
        else setTimeout(check,100);};check();})`);
    };
    const measure=()=>evaluate(`(()=>{
      const visible=e=>{const closed=e.closest('details:not([open])');return !!e.getClientRects().length&&getComputedStyle(e).visibility!=='hidden'&&
        (!closed||closed.querySelector(':scope > summary')?.contains(e));};
      const box=e=>{const r=e.getBoundingClientRect();return {x:r.x,y:r.y,right:r.right,bottom:r.bottom,width:r.width,height:r.height};};
      const nav=[...document.querySelectorAll('.app-nav a')].map(e=>({label:e.textContent,clipped:e.scrollWidth>e.clientWidth+1,...box(e)}));
      const escaped=[...document.querySelectorAll('.app-header,.insight-topbar,.view-state,.controller-intro,.info-card,.metric-card,.data-table-wrap,.view-tabs,.config-tabs,.recording-card,input,select,button,#data .annotation-text')]
        .filter(visible).filter(e=>!e.parentElement?.closest('.data-table-wrap')&&
          !e.closest('.location-aircraft-detail,.maplibregl-control-container'))
        .map(e=>({tag:e.tagName,id:e.id,classes:e.className,text:e.textContent.slice(0,60),...box(e)}))
        .filter(r=>r.right>innerWidth+2||r.x < -2);
      return {text:document.body.innerText,width:innerWidth,height:innerHeight,overflow:Math.max(document.documentElement.scrollWidth,document.body.scrollWidth)-innerWidth,
        nav,escaped,current:document.querySelectorAll('.app-nav [aria-current="page"]').length,
        overflowNodes:[...document.querySelectorAll('body *')].filter(visible).filter(e=>e.getBoundingClientRect().right>innerWidth+2)
          .slice(0,12).map(e=>({tag:e.tagName,classes:e.getAttribute('class'),id:e.id,...box(e)})),
        clippedSettingsControls:[...document.querySelectorAll('.config-field-adsb-sources input,.config-field-adsb-sources select,.config-field-adsb-sources button')]
          .filter(visible).filter(e=>{const r=box(e),p=box(e.closest('.config-field-adsb-sources'));
            return r.x<p.x-2||r.right>p.right+2;}).map(e=>({id:e.id,...box(e)})),
        controls:[...document.querySelectorAll('.radar-toolbar > .radar-overlay-control')].filter(visible).map(box),
        wizardActions:[...document.querySelectorAll('.setup-wizard-content > footer button')].filter(visible).map(box),
        recording:[...document.querySelectorAll('.radar-panel > .plot-state,.radar-panel > .recording-control')].filter(visible).map(box),
        h1:document.querySelectorAll('h1').length,tables:document.querySelectorAll('.data-table-wrap').length,
        visibleHeaders:document.querySelectorAll('.app-header').length};})()`);
    const record=async(route,state='default')=>{
      const {text:copy,...result}=await measure();report.checks.push({route,state,...result});
      assert.deepEqual(copyIssues(copy),[],`${route}/${state}: useful visible copy`);
      if(process.env.VECTORWARP_LAYOUT_SCREENSHOTS&&state==='default'&&[320,720,768,1080,1440].includes(result.width)){
        const shot=await client.send('Page.captureScreenshot',{format:'png',captureBeyondViewport:false});
        fs.writeFileSync(path.join(process.env.VECTORWARP_LAYOUT_SCREENSHOTS,
          `${route.replace(/[^a-z0-9]/gi,'_')}-${result.width}.png`),Buffer.from(shot.data,'base64'));
      }
      if(result.overflow>2||result.escaped.length||result.clippedSettingsControls.length||result.current!==1||result.visibleHeaders!==1)
        report.issues.push({route,state,...result});
      if(result.width<=760&&new Set(result.nav.map(item=>Math.round((item.y+item.bottom)/2))).size!==1)
        report.issues.push({route,state,width:result.width,reason:'Primary navigation wraps into multiple rows',nav:result.nav});
      if(result.nav.some(item=>item.clipped))
        report.issues.push({route,state,width:result.width,reason:'Primary navigation labels are clipped',nav:result.nav});
      for(const [kind,controls] of [['Radar toolbar',result.controls],['Setup',result.wizardActions]])
      for(let i=0;i<controls.length;i++)for(let j=i+1;j<controls.length;j++){
        const a=controls[i],b=controls[j];
        if(Math.min(a.right,b.right)-Math.max(a.x,b.x)>2&&Math.min(a.bottom,b.bottom)-Math.max(a.y,b.y)>2)
          report.issues.push({route,state,width:result.width,reason:kind+' controls overlap',controls});
      }
      if(result.recording.length===2){const [a,b]=result.recording;
        if(Math.min(a.bottom,b.bottom)-Math.max(a.y,b.y)>2)
          report.issues.push({route,state,width:result.width,reason:'Plot status covers recording controls',recording:result.recording});}
      if(['statistics-kiosk','statistics-single-kiosk'].includes(process.env.VECTORWARP_LAYOUT_FIXTURE)&&state==='default'){
        const single=process.env.VECTORWARP_LAYOUT_FIXTURE==='statistics-single-kiosk';
        const incomplete=process.env.VECTORWARP_COVERAGE_INCOMPLETE==='1';
        const missingNode=process.env.VECTORWARP_COVERAGE_MISSING_NODE==='1';
        const unavailable=!single&&(missingNode||process.env.VECTORWARP_COVERAGE_MISSING_BASIS==='1');
        const kiosk=await evaluate(`(()=>{const view=document.querySelector('.statistics-kiosk-visuals');
          const shown=!!view&&getComputedStyle(view).display!=='none';
          const rect=e=>{const r=e.getBoundingClientRect();return {x:r.x,y:r.y,right:r.right,bottom:r.bottom};};
          return {shown,headlines:[...document.querySelectorAll('.statistics-channel-overview>.statistics-distance-hero strong')].map(e=>e.textContent),
            normalHeadlines:[...document.querySelectorAll('.statistics-page>.insight-stats .metric-card strong')].map(e=>e.textContent),
            legacyPresenceCards:document.querySelectorAll('.cpi-presence-hero .metric-card').length,
            scrollHeight:Math.max(document.documentElement.scrollHeight,document.body.scrollHeight),
            headlineRows:[...document.querySelectorAll('.statistics-channel-overview>.statistics-distance-hero .metric-card')].map(e=>Math.round(e.getBoundingClientRect().top)),
            escapedHeadlineText:shown?[...document.querySelectorAll('.statistics-channel-overview>.statistics-distance-hero .metric-card>*')].filter(e=>{const r=e.getBoundingClientRect(),p=e.parentElement.getBoundingClientRect();return r.top<p.top||r.bottom>p.bottom;}).map(e=>e.textContent):[],
            gaugeRows:[...document.querySelectorAll('.cpi-kiosk-gauge')].map(e=>Math.round(e.getBoundingClientRect().top)),
            internalScroll:shown?[...view.querySelectorAll('.cpi-kiosk-channels,.cpi-kiosk-gauge,.cpi-kiosk-comparison')].filter(e=>e.scrollHeight>e.clientHeight+2).map(e=>({className:e.className,scrollHeight:e.scrollHeight,clientHeight:e.clientHeight})):[],
            horizontalScroll:shown?[...view.querySelectorAll('[class*="cpi-kiosk-"]')].filter(e=>e.scrollWidth>e.clientWidth).map(e=>({className:e.className,scrollWidth:e.scrollWidth,clientWidth:e.clientWidth})):[],
            measuredLabels:[...(view?.querySelectorAll('.cpi-kiosk-bar.tracked b')||[])].map(e=>e.textContent),
            gapLabels:[...(view?.querySelectorAll('.cpi-kiosk-continuity dd')||[])].map(e=>e.textContent),
            coverageState:view?.querySelector('.cpi-kiosk-ring span')?.textContent,
            coverageSeconds:[...(view?.querySelectorAll('.cpi-kiosk-gauge.tracked footer strong')||[])].map(e=>e.textContent),
            gauges:[...document.querySelectorAll('.cpi-kiosk-ring')].map(e=>e.getAttribute('aria-label')),
            channels:document.querySelectorAll('.cpi-kiosk-channel').length,
            comparison:document.querySelector('.cpi-kiosk-comparison')?rect(document.querySelector('.cpi-kiosk-comparison')):null,
            clipped:shown?[...document.querySelectorAll('.statistics-distance-hero strong'),...view.querySelectorAll('h2,h3,strong,b,footer span,.cpi-kiosk-channel header span')]
              .filter(e=>e.scrollWidth>e.clientWidth+2||(['hidden','clip'].includes(getComputedStyle(e).overflowY)&&e.scrollHeight>e.clientHeight+2)||e.getBoundingClientRect().right>innerWidth+2).map(e=>e.textContent):[],
            escapedRings:shown?[...view.querySelectorAll('.cpi-kiosk-ring')].filter(e=>e.getBoundingClientRect().right>e.parentElement.getBoundingClientRect().right).length:0};})()`);
        report.checks[report.checks.length-1].kiosk=kiosk;
        assert.equal(kiosk.shown,new URL(route,'http://fixture').searchParams.get('distance_view')==='1');
        if(!single||kiosk.shown){
          assert.deepEqual(kiosk.headlines,['239','65.3%',single?'54.4%':'83.3%'],'Existing pass headline semantics');
          assert.equal(kiosk.channels,single?1:missingNode?3:4,'Every available channel is charted');
          assert.match(kiosk.gauges[0],incomplete||unavailable?/Measured track coverage: — of scored aircraft time/:single?/Measured track coverage: 60.0% of eligible aircraft time/:/Measured track coverage: 80.0% of eligible aircraft time/);
          assert.equal(kiosk.gauges.length,1,'Primary metric is measured aircraft-time coverage');
          assert.equal(kiosk.coverageState,unavailable?'Unavailable':incomplete?'Partial':'Measured');
          assert.deepEqual(kiosk.coverageSeconds,unavailable?['—','—']:incomplete?['0.0 s','0.0 s']:single?['1.0 min','1.7 min']:['1.3 min','1.7 min']);
          assert.deepEqual(kiosk.measuredLabels,incomplete?Array(kiosk.channels).fill('—'):single?['60.0%']:missingNode?['40.0%','60.0%','70.0%']:['40.0%','60.0%','70.0%','20.0%']);
          assert.deepEqual(kiosk.gapLabels,unavailable?['— gaps','—','—']:incomplete?['0 gaps','0.0%','1.7 min']:single?['10.0 s','10.0 s','10.0 s']:['—','—','—']);
          if(single)assert.equal(kiosk.legacyPresenceCards,0,'Single kiosk replaces legacy stretched text cards');
        }else{
          assert.deepEqual(kiosk.normalHeadlines,['300','65.3%','54.4%','0'],'Normal single-channel presence headline and comparable pass yields remain unchanged');
          assert.equal(kiosk.legacyPresenceCards,4,'Normal single-channel CPI detail cards remain available');
        }
        if(kiosk.shown){
          assert.deepEqual(kiosk.clipped,[],`No kiosk label clipping at ${result.width}`);
          assert.deepEqual(kiosk.escapedHeadlineText,[],`Headline text stays inside each card at ${result.width}`);
          assert.equal(kiosk.escapedRings,0,`Gauges stay within cards at ${result.width}`);
          assert.deepEqual(kiosk.horizontalScroll,[],`Every kiosk container fits horizontally at ${result.width}`);
          if(result.width===1080||result.width===720){
            assert.ok(kiosk.comparison.bottom<=result.height, 'Portrait comparison fits the canvas');
            assert.ok(kiosk.comparison.bottom>result.height-90, 'Portrait uses the lower canvas');
            assert.ok(kiosk.scrollHeight<=result.height, `Portrait has no document scrolling at ${result.width}`);
            assert.equal(new Set(kiosk.headlineRows).size,1,'Portrait keeps three headline KPIs together');
            assert.equal(new Set(kiosk.gaugeRows).size,1,'Portrait keeps primary coverage and continuity side by side');
            assert.deepEqual(kiosk.internalScroll,[],'Portrait shows every channel without internal scrolling');
          }
        }
      }
    };
    const screenshot=async name=>{
      if(!process.env.VECTORWARP_LAYOUT_SCREENSHOTS)return;
      const shot=await client.send('Page.captureScreenshot',{format:'png',captureBeyondViewport:false});
      fs.writeFileSync(path.join(process.env.VECTORWARP_LAYOUT_SCREENSHOTS,`${name}.png`),Buffer.from(shot.data,'base64'));
    };
    if(!workerRole||workerRole==='routes'){
    for(const route of selectedRoutes){
      await navigate(route);
      for(const [width,height] of [[320,844],[390,844],[720,1280],[768,1024],[1440,900],[1080,1920]]){
        await client.send('Emulation.setDeviceMetricsOverride',{width,height,deviceScaleFactor:Number(process.env.VECTORWARP_LAYOUT_DPR)||1,mobile:false});
        await evaluate(`new Promise((resolve,reject)=>{const start=Date.now();const check=()=>{
          const plots=[...document.querySelectorAll('.js-plotly-plot')].filter(e=>e.getClientRects().length&&e.clientWidth>0);
          if(innerWidth===${width}&&innerHeight===${height}&&plots.every(e=>!e._fullLayout||Math.abs(e._fullLayout.width-e.clientWidth)<=3))
            resolve(true);
          else if(Date.now()-start>10000)reject(new Error('Responsive viewport/plot resize did not settle'));
          else setTimeout(check,40);};check();})`);
        if(!interactionFixture&&(route==='/'||route==='/display/signal/?view=maxhold')&&[390,1440].includes(width)){
          await evaluate(`new Promise((resolve,reject)=>{const start=Date.now();const check=()=>{
            const d=document.querySelector('#data')?.data||[];
            if(d.length===6&&d[0]?.type==='heatmap'&&d[0].z?.length>0&&d[1]?.x?.length>0&&d[2]?.x?.length>0&&d[3]?.x?.length>0&&d[4]?.x?.length>0)
              resolve(true);
            else if(Date.now()-start>10000)reject(new Error('Delay-Doppler plot failed to display heatmap, detections, ADS-B, and tracks on ${route} at ${width}px: '+JSON.stringify(d.map(t=>({type:t.type,z:t.z?.length,x:t.x?.length})))));
            else setTimeout(check,100);};check();})`);
        }
        if(route==='/display/signal/?view=maxhold'&&width<=600) {
          await evaluate(`new Promise((resolve,reject)=>{const start=Date.now();const check=()=>{
            const plot=document.querySelector('#data'),size=plot?._fullLayout?._size;
            if(plot?.data?.[0]?.type==='heatmap'&&size?.w>innerWidth*.55)resolve({width:size.w,left:size.l,right:size.r});
            else if(Date.now()-start>10000)reject(new Error('Compact max-hold plot is too narrow: '+JSON.stringify(size)));
            else setTimeout(check,100);};check();})`);
        }
        await record(route);
        if(process.env.VECTORWARP_LAYOUT_SCREENSHOT && width===720 && new URL(route,'http://fixture').searchParams.get('distance_view')==='1') {
          const screenshot=await client.send('Page.captureScreenshot',{format:'png'});
          fs.writeFileSync(process.env.VECTORWARP_LAYOUT_SCREENSHOT.replace(/\.png$/, '-720x1280.png'),Buffer.from(screenshot.data,'base64'));
        }
        if(route==='/display/configuration/'){
          const tabs=await evaluate(`[...document.querySelectorAll('.config-tabs button')].map(button=>button.dataset.tab)`);
          for(const tab of tabs){
            await evaluate(`document.querySelector('.config-tabs button[data-tab="${tab}"]').click();
              document.querySelectorAll('.config-tab-panels [role="tabpanel"]:not([hidden]) details').forEach(item=>item.open=true);`);
            await record(route,`settings:${tab}`);
            if(tab==='process') {
              const decay=await evaluate(`(()=>{const field=document.querySelector('[data-path="display.max_hold_decay_db_per_second"]');
                const input=field.querySelector('input');field.scrollIntoView({block:'center'});
                const original=input.value,valid=[0,.001,20].every(value=>{input.value=value;return input.checkValidity();});
                const refused=[-.001,20.001].every(value=>{input.value=value;return !input.checkValidity();});input.value=original;
                const box=field.getBoundingClientRect(),control=input.getBoundingClientRect();
                return {value:original,valid,refused,disabled:input.disabled,technical:!!field.closest('.settings-technical'),
                  label:input.getAttribute('aria-label'),clipped:box.left<0||box.right>innerWidth||control.left<box.left||control.right>box.right};})()`);
              assert.deepEqual(decay,{value:'1',valid:true,refused:true,disabled:false,technical:false,
                label:'Max-hold decay (0 holds)',clipped:false});
              report.checks.at(-1).maxHoldDecay=decay;
              if(process.env.VECTORWARP_LAYOUT_SCREENSHOTS&&[390,1440].includes(width)) {
                const shot=await client.send('Page.captureScreenshot',{format:'png',captureBeyondViewport:false});
                fs.writeFileSync(path.join(process.env.VECTORWARP_LAYOUT_SCREENSHOTS,`settings-maxhold-${width}.png`),Buffer.from(shot.data,'base64'));
              }
              await evaluate('window.scrollTo(0,0)');
            }
          }
        }
        if(new URL(route,'http://fixture').searchParams.get('setup')==='1') {
          for(let step=0;step<6;step++) {
            await evaluate(`document.querySelector('[data-wizard-step="${step}"]').click()`);
            await record(route,`wizard:${step}`);
          }
        }
        const expanded=await evaluate(`(()=>{const items=[...document.querySelectorAll('details.statistics-details,details.statistics-table-details,details.recording-card')];
          items.forEach(item=>item.open=true);return items.length;})()`);
        if(expanded){await record(route,'expanded-details');
          await evaluate(`document.querySelectorAll('details.statistics-details,details.statistics-table-details,details.recording-card').forEach(item=>item.open=false)`);}
      }
      console.log(`Checked ${route} at six viewports`);
      if(process.env.VECTORWARP_LAYOUT_SCREENSHOT && new URL(route,'http://fixture').searchParams.get('distance_view')==='1') {
        const screenshot=await client.send('Page.captureScreenshot',{format:'png'});
        fs.writeFileSync(process.env.VECTORWARP_LAYOUT_SCREENSHOT,Buffer.from(screenshot.data,'base64'));
      }
    }
    // Regression: when /api/map or /api/radar/frame reports available:false
    // (final_products_only), real Chromium must still display detections, ADS-B,
    // and tracks on desktop and mobile rather than wiping the plot to empty.
    if(!interactionFixture&&!process.env.VECTORWARP_LAYOUT_FIXTURE&&
       selectedRoutes.some(r=>r==='/'||r==='/display/signal/?view=maxhold')){
      try{
        radarFixtureMode.finalProductsOnly=true;
        for(const [route,multi,state] of [
          ['/',false,'final-products-map'],
          ['/display/signal/?view=maxhold',false,'final-products-maxhold'],
          ['/?radar_view=channel',true,'final-products-atomic-frame']
        ]){
          radarFixtureMode.multiIlluminator=multi;
          await navigate(route);
          for(const [width,height] of [[390,844],[1440,900]]){
            await client.send('Emulation.setDeviceMetricsOverride',{width,height,deviceScaleFactor:Number(process.env.VECTORWARP_LAYOUT_DPR)||1,mobile:false});
            await evaluate(`new Promise((resolve,reject)=>{const start=Date.now();const check=()=>{
              const plot=document.querySelector('#data'),d=plot?.data||[];
              if(innerWidth===${width}&&innerHeight===${height}&&d.length===6&&d[0]?.type==='scatter'&&d[1]?.x?.length>0&&d[2]?.x?.length>0&&d[3]?.x?.length>0&&d[4]?.x?.length>0&&plot?._fullLayout?.annotations?.length>0&&Math.abs(plot._fullLayout.width-plot.clientWidth)<=3)
                resolve(true);
              else if(Date.now()-start>10000)reject(new Error('Scatter-only fallback failed on ${route} (${state}) at ${width}px: '+JSON.stringify(d.map(t=>({type:t.type,x:t.x?.length})))));
              else setTimeout(check,100);};check();})`);
            await record(route,state);
          }
        }
        console.log('Checked final_products_only overlay-preservation regression on desktop and mobile');
      }finally{
        radarFixtureMode.finalProductsOnly=false;
        radarFixtureMode.multiIlluminator=false;
      }
    }
    // Compatibility URLs must reach the same tested canonical surfaces.
    for(const alias of process.env.VECTORWARP_LAYOUT_ROUTES?[]:aliases){
      await navigate(alias.route,false,alias.destination);
      const actual=await evaluate('location.pathname+location.search');
      assert.equal(actual.replace(/\/(?=\?|$)/,''),alias.destination.replace(/\/(?=\?|$)/,''),alias.route);
    }
    }
    if(interactionFixture&&workerRole!=='routes'){
      let phase='all',controlShard=null;
      if(workerRole==='flows'||workerRole==='census')phase=workerRole;
      else if(workerRole.startsWith('controls:')){
        phase='controls';
        const [index,total]=workerRole.slice('controls:'.length).split('/').map(Number);
        controlShard={index,total};
      }
      await require('./setup-upgrade-fixture.cjs').runInteractions({
        fixture:interactionFixture,client,evaluate,navigate,record,screenshot,report,profile,phase,controlShard});
    }
    if(process.env.VECTORWARP_LAYOUT_WORKER_OUT){
      fs.writeFileSync(process.env.VECTORWARP_LAYOUT_WORKER_OUT,JSON.stringify(report));
    }else{
      if(process.env.VECTORWARP_LAYOUT_REPORT)fs.writeFileSync(process.env.VECTORWARP_LAYOUT_REPORT,JSON.stringify(report,null,2));
      assert.equal(report.issues.length,0,JSON.stringify(report.issues.map(({route,state,width,reason,overflow,escaped})=>
        ({route,state,width,reason,overflow,escaped})),null,2));
      assert.deepEqual(report.exceptions,[],'Every reachable view must render without uncaught JavaScript exceptions');
      assert.deepEqual(report.missingAssets,[],'Every reachable view must load its scripts, styles, images and fonts');
      console.log(`${selectedRoutes.length} canonical/query views and ${report.checks.length} viewport/state checks passed.`);
    }
  }catch(error){
    report.failure={route:currentRoute,message:error.message};
    console.error(`Browser acceptance failed: ${error.message}`);
    if(client&&process.env.VECTORWARP_LAYOUT_SCREENSHOTS){
      const shot=await client.send('Page.captureScreenshot',{format:'png',captureBeyondViewport:false}).catch(()=>null);
      if(shot)fs.writeFileSync(path.join(process.env.VECTORWARP_LAYOUT_SCREENSHOTS,'failure.png'),Buffer.from(shot.data,'base64'));
    }
    throw error;
  }finally{
    if(process.env.VECTORWARP_LAYOUT_WORKER_OUT)fs.writeFileSync(process.env.VECTORWARP_LAYOUT_WORKER_OUT,JSON.stringify(report));
    else if(process.env.VECTORWARP_LAYOUT_REPORT)fs.writeFileSync(process.env.VECTORWARP_LAYOUT_REPORT,JSON.stringify(report,null,2));
    await client?.send('Browser.close').catch(()=>browser?.kill('SIGTERM'));
    client?.socket.close();
    if(browser&&browser.exitCode===null)await Promise.race([once(browser,'exit'),new Promise(resolve=>setTimeout(resolve,3000))]);
    server.closeAllConnections();await new Promise(resolve=>server.close(resolve));
    fs.rmSync(profile,{recursive:true,force:true,maxRetries:3,retryDelay:150});
  }
})().catch(error=>{console.error(error);process.exitCode=1;});
