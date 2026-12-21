import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {listenerLines,listenerFaces,listenerConeFaces,listenerCore} from './assets/toilet-wire.js';
import {ListenerFollow,listenerBoundsCenter,listenerTransform} from './listener-follow.js';

const indexHtml=readFileSync(new URL('./index.html',import.meta.url),'utf8');
const appJs=readFileSync(new URL('./app.js',import.meta.url),'utf8');
const fsaC=readFileSync(new URL('../fsa-integration/native/final_spatial_audio.c',import.meta.url),'utf8');

// 1. FSA launches Observatory directly in #live mode.
assert.ok(fsaC.includes('L"http://127.0.0.1:8767/#live"'),'FSA web_open() launches http://127.0.0.1:8767/#live');

// 2. Live-default startup and demo opt-in in app.js.
assert.ok(appJs.includes("source:'socket'"),'app.js initializes state.source to socket');
assert.ok(appJs.includes("location.hash==='#demo'||query.get('demo')==='1'"),'app.js opts into demo only via #demo or ?demo=1');

// 3. Inline live-connection bar and hidden demo controls on initial load.
assert.ok(indexHtml.includes('<section id="liveBar"'),'index.html renders inline #liveBar');
for(const id of ['liveReconnect','liveDisconnect','liveEditEndpoint','liveSwitchDemo','liveConnectLive']){
  assert.ok(indexHtml.includes(`id="${id}"`),`#liveBar includes #${id} control`);
}
assert.ok(indexHtml.includes('<section id="navigationControls" class="navigation-controls" hidden>'),'#navigationControls is hidden on initial load');

// 4. #loadReplay is hidden until HEAD probe or ?dev=1, with no prepare-replay.py error.
assert.ok(indexHtml.includes('<button id="loadReplay" hidden>'),'#loadReplay starts hidden');
assert.ok(appJs.includes("fetch('/replay/manifest.json',{method:'HEAD'"),'app.js probes /replay/manifest.json with HEAD');
assert.ok(appJs.includes("query.get('dev')==='1'"),'app.js supports ?dev=1 for replay button');
assert.ok(!appJs.includes('prepare-replay.py'),'app.js does not show prepare-replay.py error to end users');

// 5. Geometric acoustic listener glyph and clean copy/tooltips/footer.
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

// 6. Collapsed Pipeline Diagnostics disclosure in #signalPath with 3-row summary.
assert.ok(indexHtml.includes('<div id="signalPathSummary"></div>'),'#signalPath renders visible summary container');
assert.ok(indexHtml.includes('<details id="signalPathDiagnostics" class="signal-path-details">'),'#signalPath wraps full counters in collapsed <details>');
assert.ok(!indexHtml.includes('<details id="signalPathDiagnostics" class="signal-path-details" open'),'#signalPathDiagnostics defaults to collapsed');

console.log('PASS live-default telemetry, inline connection bar, replay probe, listener glyph, clean footer, and collapsed diagnostics');
