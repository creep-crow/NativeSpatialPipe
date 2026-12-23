import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {listenerLines,listenerFaces,listenerConeFaces,listenerCore} from './assets/toilet-wire.js';
import {ListenerFollow,listenerBoundsCenter,listenerTransform} from './listener-follow.js';

const indexHtml=readFileSync(new URL('./index.html',import.meta.url),'utf8');
const appJs=readFileSync(new URL('./app.js',import.meta.url),'utf8');
const webHostZig=readFileSync(new URL('../zig-scheduler/web_host.zig',import.meta.url),'utf8');
const backendZig=readFileSync(new URL('../zig-scheduler/backend.zig',import.meta.url),'utf8');

const schemaJson=JSON.parse(readFileSync(new URL('../../contracts/visualization/v0/schema.json',import.meta.url),'utf8'));
const silenceJson=JSON.parse(readFileSync(new URL('../../contracts/visualization/v0/fixtures/silence.json',import.meta.url),'utf8'));
const layout714Json=JSON.parse(readFileSync(new URL('../../contracts/visualization/v0/fixtures/layout.json',import.meta.url),'utf8'));
const capabilitiesTemplate=JSON.parse(readFileSync(new URL('../../contracts/visualization/v0/fixtures/capabilities.json',import.meta.url),'utf8'));
const layout51Json={
  ...layout714Json,
  routeId:'route-b',
  layoutRevision:'ideal51-v1',
  channels:layout714Json.channels.slice(0,6),
};

// 1. Static HTML / copy / listener glyph contracts.
assert.ok(appJs.includes("source:'socket'"),'app.js initializes state.source to socket');
assert.ok(appJs.includes("location.hash==='#demo'||query.get('demo')==='1'"),'app.js opts into demo only via #demo or ?demo=1');
assert.ok(indexHtml.includes('<section id="liveBar"'),'index.html renders inline #liveBar');
for(const id of ['liveReconnect','liveDisconnect','liveEditEndpoint','liveSwitchDemo','liveConnectLive']){
  assert.ok(indexHtml.includes(`id="${id}"`),`#liveBar includes #${id} control`);
}
assert.ok(indexHtml.includes('<section id="navigationControls" class="navigation-controls" hidden>'),'#navigationControls is hidden on initial load');
assert.ok(indexHtml.includes('<button id="loadReplay" hidden>'),'#loadReplay starts hidden');
assert.ok(!appJs.includes('prepare-replay.py'),'app.js does not show prepare-replay.py error to end users');
assert.ok(!indexHtml.includes('马桶'),'index.html contains no toilet references');
assert.ok(indexHtml.includes('监听者高度'),'#saveView tooltip refers to listener elevation');
assert.ok(!indexHtml.includes('NAVIGATION PROTOTYPE 0.3'),'footer contains no prototype version badge');
assert.ok(listenerLines.length>100&&listenerFaces.length>100&&listenerConeFaces.length>=2,'listener glyph has geometric ring and cone');
assert.equal(listenerCore.length,3,'listener core is a 3D point');
const minZ=Math.min(...listenerLines.flatMap(([a,b])=>[a[2],b[2]]));
assert.ok(minZ<-.25,'forward directional cone points toward -Z');
const follow=new ListenerFollow();
for(let i=0;i<15;i++)follow.step([1,0,-1],1.2,.05);
assert.ok(Math.abs(follow.yaw)<=3*Math.PI/180&&Math.abs(follow.pitch)<=3.5*Math.PI/180&&Math.abs(follow.roll)<=4*Math.PI/180,'ListenerFollow stays within subtle degree bounds');
const center=listenerBoundsCenter(listenerLines);
assert.ok(listenerTransform(center,follow,.2)(center).every(Number.isFinite),'listenerTransform produces finite coordinates');
assert.ok(indexHtml.includes('<div id="signalPathSummary"></div>'),'#signalPath renders visible summary container');
assert.ok(indexHtml.includes('<details id="signalPathDiagnostics" class="signal-path-details">'),'#signalPath wraps full counters in collapsed <details>');
assert.ok(!indexHtml.includes('<details id="signalPathDiagnostics" class="signal-path-details" open'),'#signalPathDiagnostics defaults to collapsed');

// 2. Zig web-host static routing contract: HEAD support + query stripping only on static routes.
assert.ok(backendZig.includes('pub fn sendHead('),'backend.zig exposes sendHead for bodyless HEAD responses');
assert.ok(webHostZig.includes('fn staticRoutePath(path: []const u8) []const u8'),'web_host.zig defines staticRoutePath helper');
assert.ok(webHostZig.includes('backend.staticFile(ctx.root, staticRoutePath(path))'),'web_host.zig strips query string only when serving static files');
assert.ok(webHostZig.includes('std.mem.eql(u8, method, "HEAD")'),'web_host.zig handles HEAD requests for static resources');
const apiCheckPos=webHostZig.indexOf('std.mem.startsWith(u8, path, "/api/")');
const staticCheckPos=webHostZig.indexOf('backend.staticFile(ctx.root, staticRoutePath(path))');
assert.ok(apiCheckPos>0&&staticCheckPos>apiCheckPos,'API routes are matched before staticRoutePath strips query strings');

// 3. Behavioral harness executing real app.js startup, replay probing, edit-endpoint, and generation races.
class MockClassList {
  constructor(){this.set=new Set();}
  add(...names){for(const n of names)this.set.add(n);}
  remove(...names){for(const n of names)this.set.delete(n);}
  toggle(name,force){if(force===undefined){if(this.set.has(name)){this.set.delete(name);return false;}this.set.add(name);return true;}if(force)this.set.add(name);else this.set.delete(name);return Boolean(force);}
  contains(name){return this.set.has(name);}
}
class MockElement {
  constructor(tag='div',id=''){
    this.tagName=tag.toUpperCase();
    this.id=id;
    this.className='';
    this.classList=new MockClassList();
    this.dataset={};
    this.style={};
    this.attrs={};
    this.children=[];
    this.listeners={};
    this.textContent='';
    this.value='';
    this.hidden=false;
    this.checked=false;
    this.open=false;
    this.focused=false;
    this.selected=false;
    this.clientWidth=800;
    this.clientHeight=600;
    this.width=800;
    this.height=600;
  }
  append(...nodes){for(const n of nodes)this.children.push(n);}
  replaceChildren(...nodes){this.children=[...nodes];}
  setAttribute(k,v){this.attrs[k]=String(v);}
  getAttribute(k){return this.attrs[k]??null;}
  addEventListener(type,fn){(this.listeners[type]??=[]).push(fn);}
  dispatch(type,event={}){
    const ev={target:this,preventDefault(){},...event};
    const handler=this[`on${type}`];
    if(typeof handler==='function')handler(ev);
    for(const fn of this.listeners[type]??[])fn(ev);
  }
  click(){this.dispatch('click');}
  focus(){this.focused=true;}
  select(){this.selected=true;}
  getContext(){return null;}
  querySelector(selector){
    if(selector==='.meter-fill')return this._meterFill??(this._meterFill=new MockElement('div'));
    if(selector==='.value')return this._valueNode??(this._valueNode=new MockElement('div'));
    return null;
  }
  querySelectorAll(){return [];}
}

function deferred(){
  let resolve,reject;
  const promise=new Promise((res,rej)=>{resolve=res;reject=rej;});
  return {promise,resolve,reject};
}

async function flushMicrotasks(turns=10){
  for(let i=0;i<turns;i++)await new Promise(resolve=>setImmediate(resolve));
}

let sessionCounter=0;
async function runAppSession({search='',hash='',fetchHandler,autoOpenSocket=true,onSocket=null}){
  const elements=new Map();
  const getEl=id=>{
    if(!elements.has(id))elements.set(id,new MockElement('div',id));
    return elements.get(id);
  };
  // Seed initial HTML defaults matching index.html.
  getEl('endpoint').value='ws://127.0.0.1:8766/v1/telemetry';
  getEl('connection').hidden=true;
  getEl('navigationControls').hidden=true;
  getEl('loadReplay').hidden=true;
  getEl('replayBar').hidden=true;
  getEl('signalPath').hidden=true;
  getEl('signalPathDiagnostics').open=false;
  getEl('connect').textContent='连接';
  const sourceTag=new MockElement('div');
  const liveDot=new MockElement('span');
  const scenePanel=new MockElement('div');
  const modeButtons=[new MockElement('button'),new MockElement('button')];
  modeButtons[0].dataset.mode='navigation';
  modeButtons[1].dataset.mode='spectrum';
  const viewButtons=['oblique','front','top','left'].map(v=>{const b=new MockElement('button');b.dataset.view=v;return b;});
  const windowButtons=[0,600,3600].map(w=>{const b=new MockElement('button');b.dataset.window=String(w);return b;});

  const sockets=[];
  class MockWebSocket {
    static CONNECTING=0;
    static OPEN=1;
    static CLOSING=2;
    static CLOSED=3;
    constructor(url){
      this.url=String(url);
      this.readyState=MockWebSocket.CONNECTING;
      this.sent=[];
      this.closed=false;
      sockets.push(this);
      if(onSocket){
        onSocket(this);
      }else if(autoOpenSocket){
        queueMicrotask(()=>{
          if(this.closed)return;
          this.readyState=MockWebSocket.OPEN;
          this.onopen?.();
        });
      }
    }
    send(data){this.sent.push(data);}
    close(){this.closed=true;this.readyState=MockWebSocket.CLOSED;}
  }

  const storage=new Map();
  const prior={
    document:globalThis.document,
    window:globalThis.window,
    location:globalThis.location,
    localStorage:globalThis.localStorage,
    matchMedia:globalThis.matchMedia,
    requestAnimationFrame:globalThis.requestAnimationFrame,
    WebSocket:globalThis.WebSocket,
    fetch:globalThis.fetch,
    setTimeout:globalThis.setTimeout,
    clearTimeout:globalThis.clearTimeout,
    setInterval:globalThis.setInterval,
    clearInterval:globalThis.clearInterval,
    Element:globalThis.Element,
  };
  const timers=new Map();
  const scheduledDelays=[];
  const noticeHistory=[];
  const offlineClassHistory=[];
  const noticeEl=getEl('notice');
  let noticeText='';
  Object.defineProperty(noticeEl,'textContent',{
    get(){return noticeText;},
    set(v){noticeText=String(v);noticeHistory.push(noticeText);},
    configurable:true,
  });
  const liveBarEl=getEl('liveBar');
  const origToggle=liveBarEl.classList.toggle.bind(liveBarEl.classList);
  liveBarEl.classList.toggle=(name,force)=>{
    const res=origToggle(name,force);
    if(name==='offline')offlineClassHistory.push(res);
    return res;
  };
  globalThis.Element=MockElement;
  globalThis.location={search,hash};
  globalThis.localStorage={
    getItem:k=>storage.has(k)?storage.get(k):null,
    setItem:(k,v)=>{storage.set(k,String(v));},
  };
  globalThis.matchMedia=()=>({matches:false});
  globalThis.requestAnimationFrame=()=>0;
  globalThis.window={addEventListener(){}};
  globalThis.document={
    hidden:false,
    fullscreenElement:null,
    documentElement:{lang:'zh-CN',dataset:{}},
    getElementById:getEl,
    createElement:tag=>new MockElement(tag),
    createTextNode:text=>({nodeValue:String(text)}),
    addEventListener(){},
    querySelector(selector){
      if(selector==='.source-tag')return sourceTag;
      if(selector==='.live-dot')return liveDot;
      if(selector==='.scene-panel')return scenePanel;
      const m=selector.match(/^\[data-channel="([^"]+)"\]$/);
      if(m)return getEl(`channel:${m[1]}`);
      return null;
    },
    querySelectorAll(selector){
      if(selector==='[data-mode]')return modeButtons;
      if(selector==='[data-view]')return viewButtons;
      if(selector==='[data-window]')return windowButtons;
      return [];
    },
  };
  globalThis.WebSocket=MockWebSocket;
  globalThis.setTimeout=(fn,delay=0)=>{const id=Symbol('timeout');timers.set(id,{fn,delay});scheduledDelays.push(delay);return id;};
  globalThis.clearTimeout=(id)=>{timers.delete(id);};
  globalThis.setInterval=(fn)=>{const id=Symbol('interval');return id;};
  globalThis.clearInterval=()=>{};
  globalThis.fetch=async(input,init={})=>{
    const url=String(input);
    const method=(init.method||'GET').toUpperCase();
    if(url==='/contracts/visualization/v0/schema.json')return {ok:true,status:200,json:async()=>structuredClone(schemaJson)};
    if(url==='/contracts/visualization/v0/fixtures/silence.json')return {ok:true,status:200,json:async()=>structuredClone(silenceJson)};
    if(url==='/contracts/visualization/v0/fixtures/layout.json')return {ok:true,status:200,json:async()=>structuredClone(layout714Json)};
    return fetchHandler(url,method,init);
  };

  const cleanup=()=>{
    Object.assign(globalThis,prior);
  };
  const fireNextTimeout=async()=>{
    const next=timers.entries().next();
    if(next.done)return false;
    const [id,{fn}]=next.value;
    timers.delete(id);
    fn();
    await flushMicrotasks();
    return true;
  };

  await import(new URL('./app.js',import.meta.url).href+`?test=${++sessionCounter}-${Date.now()}`);
  await flushMicrotasks();
  return {getEl,sockets,cleanup,timers,scheduledDelays,noticeHistory,offlineClassHistory,fireNextTimeout};
}

function makeCaps(routeId){
  return {
    ...structuredClone(capabilitiesTemplate),
    routes:[{...structuredClone(capabilitiesTemplate.routes[0]),routeId}],
  };
}

// Scenario A: Unified `/` (no hash) defaults to live AND discovers replay via GET even when HEAD returns 405.
{
  const seen=[];
  const session=await runAppSession({
    search:'',
    hash:'',
    fetchHandler:async(url,method)=>{
      seen.push(`${method} ${url}`);
      if(url==='/replay/manifest.json'){
        if(method==='HEAD')return {ok:false,status:405,json:async()=>({error:'ControlNotExposed'})};
        return {ok:true,status:200,json:async()=>({durationUs:60000000})};
      }
      if(url.endsWith('/v1/capabilities'))return {ok:true,status:200,json:async()=>makeCaps('native-route')};
      if(url.endsWith('/layout'))return {ok:true,status:200,json:async()=>structuredClone(layout714Json)};
      if(url.endsWith('/signal-path'))return {ok:false,status:404,json:async()=>null};
      throw new Error(`Unexpected fetch ${method} ${url}`);
    },
  });
  try{
    assert.ok(seen.includes('GET /replay/manifest.json'),'probes /replay/manifest.json with GET (compatible with Zig web-host)');
    assert.ok(!seen.includes('HEAD /replay/manifest.json'),'does not rely on HEAD for /replay/manifest.json');
    assert.equal(session.getEl('loadReplay').hidden,false,'reveals #loadReplay when manifest exists');
    assert.equal(session.getEl('navigationControls').hidden,true,'keeps #navigationControls hidden on unified / live launch');
    assert.equal(session.sockets.length,1,'opens live WebSocket on unified / without #live hash');
    assert.equal(session.getEl('liveStatus').textContent,'已连接','reports connected state on /');
  }finally{session.cleanup();}
}

// Scenario B: Missing replay manifest keeps #loadReplay hidden; ?dev=1 reveals #loadReplay in live mode.
{
  const session=await runAppSession({
    search:'',
    hash:'',
    fetchHandler:async(url)=>{
      if(url==='/replay/manifest.json')return {ok:false,status:404,json:async()=>({error:'NotFound'})};
      return {ok:false,status:503,json:async()=>({})};
    },
  });
  try{
    assert.equal(session.getEl('loadReplay').hidden,true,'keeps #loadReplay hidden when manifest is missing');
  }finally{session.cleanup();}
}
{
  let replayFetched=false;
  let capsFetched=0;
  const session=await runAppSession({
    search:'?dev=1',
    hash:'',
    fetchHandler:async(url)=>{
      if(url==='/replay/manifest.json'){replayFetched=true;return {ok:false,status:404,json:async()=>({})};}
      if(url.endsWith('/v1/capabilities')){capsFetched++;return {ok:false,status:503,json:async()=>({})};}
      return {ok:false,status:404,json:async()=>({})};
    },
  });
  try{
    assert.equal(session.getEl('loadReplay').hidden,false,'?dev=1 reveals #loadReplay even when manifest is absent');
    assert.equal(replayFetched,false,'?dev=1 does not need to fetch manifest to show #loadReplay');
    assert.equal(capsFetched,1,'?dev=1 stays in live telemetry mode');
    assert.equal(session.getEl('navigationControls').hidden,true,'?dev=1 keeps #navigationControls hidden');
  }finally{session.cleanup();}
}

// Scenario C: ?demo=1 and #demo enter demo mode without connecting live.
for(const entry of [{search:'?demo=1',hash:''},{search:'',hash:'#demo'}]){
  let capsFetched=0;
  const session=await runAppSession({
    ...entry,
    fetchHandler:async(url)=>{
      if(url==='/replay/manifest.json')return {ok:false,status:404,json:async()=>({})};
      if(url.endsWith('/v1/capabilities')){capsFetched++;return {ok:false,status:503,json:async()=>({})};}
      return {ok:false,status:404,json:async()=>({})};
    },
  });
  try{
    assert.equal(capsFetched,0,`demo entry (${entry.search||entry.hash}) skips live capabilities fetch`);
    assert.equal(session.getEl('navigationControls').hidden,false,`demo entry (${entry.search||entry.hash}) reveals #navigationControls`);
    assert.equal(session.getEl('liveConnectLive').hidden,false,`demo entry (${entry.search||entry.hash}) shows Connect Live action`);
  }finally{session.cleanup();}
}

// Scenario D: Edit Endpoint while initial connection A is still pending -> clicking #connect connects directly to B (not disconnect!).
{
  const pendingA=deferred();
  const capsRequests=[];
  const session=await runAppSession({
    search:'',
    hash:'',
    fetchHandler:async(url)=>{
      if(url==='/replay/manifest.json')return {ok:false,status:404,json:async()=>({})};
      if(url==='http://127.0.0.1:8766/v1/capabilities'){
        capsRequests.push(url);
        return pendingA.promise;
      }
      if(url==='http://127.0.0.1:9999/v1/capabilities'){
        capsRequests.push(url);
        return {ok:true,status:200,json:async()=>makeCaps('route-b')};
      }
      if(url==='http://127.0.0.1:9999/v1/routes/route-b/layout'){
        return {ok:true,status:200,json:async()=>structuredClone(layout51Json)};
      }
      if(url==='http://127.0.0.1:9998/v1/capabilities'){
        capsRequests.push(url);
        return {ok:true,status:200,json:async()=>makeCaps('route-c')};
      }
      if(url==='http://127.0.0.1:9998/v1/routes/route-c/layout'){
        return {ok:true,status:200,json:async()=>structuredClone(layout714Json)};
      }
      if(url.endsWith('/signal-path'))return {ok:false,status:404,json:async()=>null};
      throw new Error(`Unexpected fetch ${url}`);
    },
  });
  try{
    assert.equal(capsRequests.length,1,'initial live launch sends 1 capabilities request to endpoint A');
    assert.equal(session.getEl('connect').textContent,'连接','while connecting to A, #connect button says 连接');
    session.getEl('liveEditEndpoint').click();
    assert.equal(session.getEl('connection').hidden,false,'Edit Endpoint opens #connection');
    assert.equal(session.getEl('endpoint').focused,true,'Edit Endpoint focuses #endpoint');
    session.getEl('endpoint').value='ws://127.0.0.1:9999/v1/telemetry';
    session.getEl('endpoint').dispatch('input');
    assert.equal(session.getEl('connect').textContent,'连接','editing endpoint keeps #connect labeled 连接');
    session.getEl('connect').click();
    await flushMicrotasks();
    assert.equal(capsRequests.length,2,'clicking #connect immediately issues request #2 to endpoint B');
    assert.equal(capsRequests[1],'http://127.0.0.1:9999/v1/capabilities');
    assert.equal(session.sockets.length,1,'opens WebSocket to endpoint B');
    assert.equal(session.sockets[0].url,'ws://127.0.0.1:9999/v1/telemetry');
    assert.equal(session.getEl('liveStatus').textContent,'已连接','connects to B instead of disconnecting');
    assert.equal(session.getEl('connect').textContent,'断开','once connected to B, #connect label switches to 断开');

    // Editing endpoint while connected flips #connect back to 连接 and submits directly to C.
    session.getEl('endpoint').value='ws://127.0.0.1:9998/v1/telemetry';
    session.getEl('endpoint').dispatch('input');
    assert.equal(session.getEl('connect').textContent,'连接','editing endpoint while connected flips #connect label to 连接');
    session.getEl('connect').click();
    await flushMicrotasks();
    assert.equal(capsRequests.length,3,'submitting edited endpoint while connected immediately connects to C');
    assert.equal(session.sockets.at(-1).url,'ws://127.0.0.1:9998/v1/telemetry');
    assert.equal(session.getEl('connect').textContent,'断开','connected to C shows 断开');

    // Clicking #connect when unchanged disconnects cleanly.
    session.getEl('connect').click();
    await flushMicrotasks();
    assert.equal(session.getEl('liveStatus').textContent,'已断开','clicking 断开 disconnects active endpoint');
    assert.equal(session.getEl('connect').textContent,'连接','after disconnect #connect shows 连接');
  }finally{session.cleanup();}
}

// Scenario E: Generation race guard — delayed layout resolve and delayed failure from stale connection A do not corrupt B.
{
  const delayedLayoutA=deferred();
  const delayedErrorC=deferred();
  const session=await runAppSession({
    search:'',
    hash:'',
    fetchHandler:async(url)=>{
      if(url==='/replay/manifest.json')return {ok:false,status:404,json:async()=>({})};
      if(url==='http://127.0.0.1:8766/v1/capabilities')return {ok:true,status:200,json:async()=>makeCaps('route-a')};
      if(url==='http://127.0.0.1:8766/v1/routes/route-a/layout')return delayedLayoutA.promise;
      if(url==='http://127.0.0.1:9999/v1/capabilities')return {ok:true,status:200,json:async()=>makeCaps('route-b')};
      if(url==='http://127.0.0.1:9999/v1/routes/route-b/layout')return {ok:true,status:200,json:async()=>structuredClone(layout51Json)};
      if(url==='http://127.0.0.1:9997/v1/capabilities')return delayedErrorC.promise;
      if(url==='http://127.0.0.1:9996/v1/capabilities')return {ok:true,status:200,json:async()=>makeCaps('route-d')};
      if(url==='http://127.0.0.1:9996/v1/routes/route-d/layout')return {ok:true,status:200,json:async()=>structuredClone(layout51Json)};
      if(url.endsWith('/signal-path'))return {ok:false,status:404,json:async()=>null};
      throw new Error(`Unexpected fetch ${url}`);
    },
  });
  try{
    // A is now waiting on delayedLayoutA. Switch to B (6-channel 5.1 layout) via Reconnect.
    session.getEl('endpoint').value='ws://127.0.0.1:9999/v1/telemetry';
    session.getEl('liveReconnect').click();
    await flushMicrotasks();
    assert.equal(session.sockets.length,1);
    assert.equal(session.sockets[0].url,'ws://127.0.0.1:9999/v1/telemetry');
    assert.equal(session.getEl('liveStatus').textContent,'已连接');
    assert.equal(session.getEl('channelCaption').textContent,'6 声道 · 固定色标','connected to B with 6-channel layout');

    // Now resolve A's delayed 12-channel layout response.
    delayedLayoutA.resolve({ok:true,status:200,json:async()=>structuredClone(layout714Json)});
    await flushMicrotasks();
    assert.equal(session.sockets.length,1,'stale A does not open a second WebSocket');
    assert.equal(session.sockets[0].url,'ws://127.0.0.1:9999/v1/telemetry','WebSocket remains pointed at B');
    assert.equal(session.getEl('channelCaption').textContent,'6 声道 · 固定色标','stale A layout does not overwrite B layout');
    assert.equal(session.getEl('liveStatus').textContent,'已连接');

    // Now start C (which will fail later), immediately switch to D (which connects), then reject C.
    session.getEl('endpoint').value='ws://127.0.0.1:9997/v1/telemetry';
    session.getEl('liveReconnect').click();
    await flushMicrotasks();
    session.getEl('endpoint').value='ws://127.0.0.1:9996/v1/telemetry';
    session.getEl('liveReconnect').click();
    await flushMicrotasks();
    assert.equal(session.sockets.at(-1).url,'ws://127.0.0.1:9996/v1/telemetry');
    assert.equal(session.getEl('liveStatus').textContent,'已连接');

    delayedErrorC.reject(new Error('stale-c-network-failure'));
    await flushMicrotasks();
    assert.equal(session.getEl('liveStatus').textContent,'已连接','stale C failure does not mark D disconnected');
    assert.ok(!session.getEl('liveDetail').textContent.includes('stale-c-network-failure'),'stale C error does not overwrite D status detail');
    assert.ok(!session.getEl('notice').textContent.includes('stale-c-network-failure'),'stale C error does not overwrite D notice');
  }finally{session.cleanup();}
}

// Scenario F: Offline startup caps at 5 automatic /v1/capabilities attempts with exponential backoff, plain error copy, no flicker, and offline overlay controls.
{
  let capsRequests=0;
  const session=await runAppSession({
    search:'',
    hash:'',
    fetchHandler:async(url)=>{
      if(url==='/replay/manifest.json')return {ok:false,status:404,json:async()=>({})};
      if(url.endsWith('/v1/capabilities')){capsRequests++;throw new TypeError('Failed to fetch');}
      return {ok:false,status:404,json:async()=>({})};
    },
  });
  try{
    assert.equal(capsRequests,1,'initial offline startup sends 1 capabilities request');
    assert.ok(!session.getEl('liveDetail').textContent.includes('Failed to fetch'),'#liveDetail never surfaces raw Failed to fetch');
    assert.ok(!session.getEl('notice').textContent.includes('Failed to fetch'),'#notice never surfaces raw Failed to fetch');
    assert.equal(session.getEl('offlineOverlay').hidden,false,'offline overlay is visible when disconnected with no snapshot');
    const noticesAfterFirstDisconnect=session.noticeHistory.length;
    const offlineStateBeforeRetries=session.offlineClassHistory.length;

    while(await session.fireNextTimeout()){}

    assert.equal(capsRequests,5,'offline startup makes at most 5 automatic /v1/capabilities requests');
    assert.deepEqual(session.scheduledDelays,[2000,4000,8000,16000],'exponential backoff delays increase from 2s to 16s across startup retries');
    assert.equal(session.timers.size,0,'no further automatic retry timer is scheduled after cap');
    assert.equal(session.noticeHistory.length,noticesAfterFirstDisconnect+1,'#notice announces only on first disconnect and when automatic retries pause');
    assert.ok(session.offlineClassHistory.slice(offlineStateBeforeRetries).every(Boolean),'.live-bar.offline stays true without flickering during retry attempts');

    // Clicking Retry now in offline overlay resets the attempt counter and triggers a new request.
    session.getEl('offlineRetryNow').click();
    await flushMicrotasks();
    assert.equal(capsRequests,6,'clicking Retry now resets attempts and issues a fresh capabilities request');
    assert.equal(session.timers.size,1,'fresh retry schedules a new backoff timer');

    // Clicking Switch to Demo hides the offline overlay immediately and cancels timers.
    session.getEl('offlineSwitchDemo').click();
    await flushMicrotasks();
    assert.equal(session.getEl('offlineOverlay').hidden,true,'offline overlay hides immediately when Demo mode starts');
    assert.equal(session.timers.size,0,'switching to Demo cancels pending reconnect timer');
  }finally{session.cleanup();}
}

// Scenario G: Stop retrying cancels pending reconnect timer before any WebSocket opens (via both #liveDisconnect and #connect).
{
  let capsRequests=0;
  const session=await runAppSession({
    search:'',
    hash:'',
    fetchHandler:async(url)=>{
      if(url==='/replay/manifest.json')return {ok:false,status:404,json:async()=>({})};
      if(url.endsWith('/v1/capabilities')){capsRequests++;throw new TypeError('Failed to fetch');}
      return {ok:false,status:404,json:async()=>({})};
    },
  });
  try{
    assert.equal(session.sockets.length,0,'no WebSocket opened while offline');
    assert.equal(session.timers.size,1,'pending reconnect timer is active');
    assert.equal(session.getEl('liveDisconnect').hidden,false,'#liveDisconnect (Stop retrying) is visible while retrying before socket opens');
    assert.equal(session.getEl('liveDisconnect').textContent,'停止重连','#liveDisconnect shows Stop retrying label');
    assert.equal(session.getEl('connect').textContent,'停止重连','#connect can cancel pending reconnect before socket opens');

    // Cancel via #liveDisconnect.
    session.getEl('liveDisconnect').click();
    await flushMicrotasks();
    assert.equal(session.timers.size,0,'clicking #liveDisconnect cancels pending reconnect timer immediately');
    assert.equal(session.getEl('liveDisconnect').hidden,true,'#liveDisconnect hides once retrying is stopped');
    assert.equal(session.getEl('connect').textContent,'连接','#connect returns to Connect once retrying is stopped');

    // Restart and cancel via #connect.
    session.getEl('liveReconnect').click();
    await flushMicrotasks();
    assert.equal(capsRequests,2);
    assert.equal(session.timers.size,1,'pending reconnect timer scheduled again');
    assert.equal(session.getEl('connect').textContent,'停止重连','#connect shows Stop retrying again');
    session.getEl('connect').click();
    await flushMicrotasks();
    assert.equal(session.timers.size,0,'clicking #connect cancels pending reconnect timer without opening a socket');
  }finally{session.cleanup();}
}

// Scenario H: Socket disconnect backs off through 2s, 4s, 8s, 16s, 30s and caps at 5 attempts.
{
  let allowConnect=true;
  let capsRequests=0;
  const session=await runAppSession({
    search:'',
    hash:'',
    fetchHandler:async(url)=>{
      if(url==='/replay/manifest.json')return {ok:false,status:404,json:async()=>({})};
      if(url.endsWith('/v1/capabilities')){
        capsRequests++;
        if(!allowConnect)throw new TypeError('Failed to fetch');
        return {ok:true,status:200,json:async()=>makeCaps('native-route')};
      }
      if(url.endsWith('/layout'))return {ok:true,status:200,json:async()=>structuredClone(layout714Json)};
      if(url.endsWith('/signal-path'))return {ok:false,status:404,json:async()=>null};
      return {ok:false,status:404,json:async()=>({})};
    },
  });
  try{
    assert.equal(session.sockets.length,1);
    assert.equal(session.getEl('offlineOverlay').hidden,true,'offline overlay hides when live telemetry connects');
    allowConnect=false;
    capsRequests=0;
    session.scheduledDelays.length=0;
    session.sockets[0].onclose();
    await flushMicrotasks();
    while(await session.fireNextTimeout()){}
    assert.equal(capsRequests,5,'socket disconnect caps automatic reconnect attempts at 5');
    assert.deepEqual(session.scheduledDelays,[2000,4000,8000,16000,30000],'socket disconnect exponential backoff reaches 30s');
  }finally{session.cleanup();}
}

// Scenario I: Repeated WebSocket error + close before open preserves failure count, uses bounded delays, leaves no timers at the cap, and recovers via Retry now.
{
  let allowOpen=false;
  let capsRequests=0;
  const session=await runAppSession({
    search:'',
    hash:'',
    onSocket:ws=>{
      queueMicrotask(()=>{
        if(ws.closed)return;
        if(allowOpen){
          ws.readyState=1;
          ws.onopen?.();
        }else{
          ws.onerror?.({});
          ws.readyState=3;
          ws.onclose?.({code:1006,wasClean:false});
        }
      });
    },
    fetchHandler:async(url)=>{
      if(url==='/replay/manifest.json')return {ok:false,status:404,json:async()=>({})};
      if(url.endsWith('/v1/capabilities')){capsRequests++;return {ok:true,status:200,json:async()=>makeCaps('native-route')};}
      if(url.endsWith('/layout'))return {ok:true,status:200,json:async()=>structuredClone(layout714Json)};
      if(url.endsWith('/signal-path'))return {ok:false,status:404,json:async()=>null};
      return {ok:false,status:404,json:async()=>({})};
    },
  });
  try{
    assert.equal(capsRequests,1,'initial WebSocket handshake failure sends 1 capabilities request');
    assert.equal(session.sockets.length,1,'initial WebSocket handshake failure creates 1 socket');
    const noticesAfterFirstFailure=session.noticeHistory.length;
    assert.equal(session.timers.size,1,'initial WebSocket handshake failure schedules first retry timer');

    while(await session.fireNextTimeout()){}

    assert.equal(capsRequests,5,'repeated error + close before open caps at 5 automatic attempts');
    assert.equal(session.sockets.length,5,'creates 5 WebSocket attempts before pausing');
    assert.deepEqual(session.scheduledDelays,[2000,4000,8000,16000],'repeated error + close before open uses bounded exponential backoff delays');
    assert.equal(session.timers.size,0,'no reconnect timers remain scheduled at the cap');
    assert.ok(session.getEl('liveDetail').textContent.includes('已暂停自动重试'),'#liveDetail shows paused status at the cap');
    assert.ok(session.getEl('notice').textContent.includes('Auto-retry paused')||session.getEl('notice').textContent.includes('已暂停自动重试'),'#notice announces paused state at the cap');
    assert.equal(session.noticeHistory.length,noticesAfterFirstFailure+1,'#notice announces only on first failure and when paused at the cap');
    assert.equal(session.getEl('liveDisconnect').hidden,true,'#liveDisconnect hides once automatic retries are paused');

    // Recovery via Retry now resets counters and connects when WebSocket opens.
    allowOpen=true;
    session.getEl('liveReconnect').click();
    await flushMicrotasks();
    assert.equal(capsRequests,6,'Retry now resets failure count and issues a fresh capabilities request');
    assert.equal(session.sockets.length,6,'Retry now opens a new WebSocket');
    assert.equal(session.getEl('liveStatus').textContent,'已连接','Retry now recovers to connected state once WebSocket opens');
    assert.equal(session.getEl('offlineOverlay').hidden,true,'offline overlay hides upon recovery');
    assert.equal(session.timers.size,0,'no reconnect timers remain after recovery');
  }finally{session.cleanup();}
}

console.log('PASS live-default telemetry, unified / routing, replay GET probe, Zig static HEAD/query contract, consistent #connect, generation race guards, bounded backoff, cancelable retries, and offline overlay');
