// DOM contract fixture only: does not drive a browser or operate the desktop.
import assert from 'node:assert/strict';
import {execFileSync} from 'node:child_process';
import {mkdtempSync,rmSync,writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {dirname,join,resolve} from 'node:path';
import {hasStructuralChanges} from './configuration-model.js';
import {getLanguage,setLanguage} from './i18n.js';
function normalizeWindowsPath(value){
 return String(value??'').replaceAll('/','\\').replace(/\\+$/,'').toLowerCase();
}
function assertResolvedInstallModule(actual,relativePath){
 const exe=process.env.NSP_SCHEDULER_TEST_EXE;
 assert.ok(exe,'NSP_SCHEDULER_TEST_EXE must be set');
 const root=dirname(dirname(dirname(resolve(exe))));
 const actualNorm=normalizeWindowsPath(actual);
 const expectedNorm=normalizeWindowsPath(join(root,relativePath));
 if(/^[a-z]:\\/i.test(expectedNorm)){
  assert.equal(actualNorm,expectedNorm);
 }else{
  const suffix=`\\${normalizeWindowsPath(relativePath)}`;
  assert.ok(actualNorm.endsWith(suffix),`Expected ${actual} to end with ${suffix}`);
 }
}
function validatePlayback(config){
 const exe=process.env.NSP_SCHEDULER_TEST_EXE;
 if(!exe)return null;
 const dir=mkdtempSync(join(tmpdir(),'nsp-validate-'));
 try{
  const file=join(dir,'playback.json');
  writeFileSync(file,JSON.stringify(config),'utf8');
  const parsed=JSON.parse(execFileSync(exe,['validate-playback','--playback-config',file],{encoding:'utf8',stdio:['ignore','pipe','pipe']}));
  assert.equal(parsed.valid,true);
  return parsed;
 }finally{
  rmSync(dir,{recursive:true,force:true});
 }
}
function assertValidatePlaybackError(config,expectedError){
 assert.throws(
  ()=>validatePlayback(config),
  err=>{
   const output=`${err?.stderr??''}\n${err?.stdout??''}\n${err?.message??''}`;
   assert.match(output,new RegExp(`\\b${expectedError}\\b`),`Expected ${expectedError}, got: ${output.trim()}`);
   return true;
  }
 );
}
class Element {
 constructor(tag='div'){this.tag=tag;this.tagName=tag.toUpperCase();this.children=[];this.dataset={};this.listeners={};this.value='';this.checked=false;this.hidden=false;this.open=false;this.attrs={};this.focused=false;}
 set value(value){this._value=String(value);}
 get value(){return this._value;}
 append(...children){for(const child of children){child.parentElement=this;this.children.push(child);}}
 replaceChildren(...children){this.children=[];this.append(...children);}
 setAttribute(key,value){this.attrs[key]=value;}
 removeAttribute(key){delete this.attrs[key];}
 focus(){this.focused=true;focusedElement=this;}
 scrollIntoView(){}
 remove(){if(this.parentElement)this.parentElement.children=this.parentElement.children.filter(c=>c!==this);}
 addEventListener(key,fn){const previous=this.listeners[key];this.listeners[key]=previous?(...args)=>{previous(...args);return fn(...args);}:fn;}
 querySelectorAll(selector){const result=[];for(const child of this.children){const match=selector==='[data-path]'?Boolean(child.dataset.path):selector.startsWith('.')?String(child.className||'').split(/\s+/).includes(selector.slice(1)):child.tag===selector;if(match)result.push(child);result.push(...child.querySelectorAll(selector));}return result;}
 querySelector(selector){return this.querySelectorAll(selector)[0]??null;}
}
let focusedElement=null;
const elements=new Map();
const element=id=>{if(!elements.has(id))elements.set(id,new Element());return elements.get(id);};
const prior={document:globalThis.document,window:globalThis.window,fetch:globalThis.fetch,setTimeout:globalThis.setTimeout,clearTimeout:globalThis.clearTimeout,confirm:globalThis.confirm,localStorage:globalThis.localStorage};
const storageMap=new Map();
globalThis.localStorage={getItem:k=>storageMap.has(k)?storageMap.get(k):null,setItem:(k,v)=>storageMap.set(k,String(v)),removeItem:k=>storageMap.delete(k),clear:()=>storageMap.clear()};
globalThis.document={getElementById:element,createElement:tag=>new Element(tag),hidden:false};
// Mirror the real form hierarchy used by configuration.js.
element('configForm').append(element('fields'));
element('savePresetInline').hidden=true;
element('savePresetAs').setAttribute('aria-expanded','false');
let nextPoll=null,timerSeq=0;
const activeTimers=new Map();
globalThis.window={addEventListener(){}};globalThis.confirm=()=>true;
globalThis.setTimeout=(fn,delay=0)=>{const id=++timerSeq;activeTimers.set(id,{fn,delay});nextPoll=()=>{activeTimers.delete(id);return fn();};return id;};
globalThis.clearTimeout=id=>{activeTimers.delete(id);};
let saves=0,liveApplies=0,presetActivations=0,sessionState=null,activeConfigurationRevision=null,pendingConfigurationRevision=null,dspReloadError=null,liveApplyMode='applied',presetActivateMode='applied',currentRevision='fixture-revision';
let nextPutError=null,nextGetValidationDetail=null,holdNextActivation=null,holdNextLiveApply=null;
let mockEndpoints=[
 {id:'{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}',name:'Speakers (Realtek High Definition Audio)',isDefault:true},
 {id:'{0.0.0.00000000}.{aae198db-ab16-4130-aa7d-095c64105833}',name:'VB-Audio Virtual Cable',isDefault:false},
 {id:'{0.0.0.00000000}.{33333333-4444-5555-6666-777777777777}',name:'Headphones (USB DAC)',isDefault:false}
];
let endpointsFetchCount=0;
const presetStore=new Map();
let presetSeq=0;
let playback={renderer:'roar',bridgeDll:'D:/bridge.dll',asioDll:'D:/asio.dll',rendererDll:'D:/lira.dll',driver:'asio:{fixture}',master:1};
const formDefaults={pcmCapture:{captureDll:'D:/capture.dll',ingressDll:'D:/ingress.dll',inputEndpointId:'{0.0.0.00000000}.{aae198db-ab16-4130-aa7d-095c64105833}'},
 wasapiUpmix:{dllPath:'D:/joint.dll',modelPath:'D:/vocals.onnx',freeSurroundDll:'D:/fs.dll',cpuFallbackDll:'D:/cpu.dll'}};
globalThis.fetch=async(url,options={})=>{
 let body;
 if(url.endsWith('/bootstrap'))body={token:'fixture'};
 else if(url.endsWith('/drivers'))body={drivers:[{name:'Fixture driver',driver:'asio:{fixture}'}]};
 else if(url.endsWith('/endpoints')){endpointsFetchCount++;body={endpoints:structuredClone(mockEndpoints)};}
 else if(url.endsWith('/status'))body={fsa:{known:true,stale:false,message:'fixture',endpoint:'fixture'},backend:sessionState?{sessionState,config:{version:1,spatialFormat:'WindowsSonic',fullTiming:false},session:{endpoint:'fixture',playback:structuredClone(playback)}}:null,activeConfigurationRevision,pendingConfigurationRevision,dspReloadError};
 else if(url.endsWith('/dsp/apply')){
  const request=JSON.parse(options.body);
  if(holdNextLiveApply){const gate=holdNextLiveApply;holdNextLiveApply=null;await gate;}
  if(request.revision!==currentRevision)return {ok:false,status:409,json:async()=>({error:'RevisionConflict'})};
  liveApplies++;
  playback=request.config;
  currentRevision='fixture-revision-live-'+liveApplies;
  const running=sessionState==='running';
  let appliedLive=false,pendingLive=false;
  if(running&&liveApplyMode==='applied'){appliedLive=true;activeConfigurationRevision=currentRevision;pendingConfigurationRevision=null;dspReloadError=null;}
  else if(running&&liveApplyMode==='pending'){pendingLive=true;pendingConfigurationRevision=currentRevision;dspReloadError=null;}
  else if(running&&liveApplyMode==='failed'){pendingConfigurationRevision=null;dspReloadError='NoDspPipelineAvailable';}
  body={id:'playback',exists:true,path:'D:/fixture.json',revision:currentRevision,config:structuredClone(playback),formDefaults,appliedLive,pendingLive,activeConfigurationRevision,pendingConfigurationRevision,dspReloadError};
 }
 else if(url.endsWith('/config/playback')){
  if(options.method==='PUT'){
   if(nextPutError){const err=nextPutError;nextPutError=null;return {ok:false,status:400,json:async()=>err};}
   const request=JSON.parse(options.body);
   if(request.revision!==currentRevision)return {ok:false,status:409,json:async()=>({error:'RevisionConflict'})};
   saves++;playback=request.config;
  }
  const detail=nextGetValidationDetail;nextGetValidationDetail=null;
  body={id:'playback',exists:true,path:'D:/fixture.json',revision:currentRevision,config:structuredClone(playback),formDefaults,validationError:detail?.code??null,validationErrorDetail:detail??null};
 }
 else if(url.endsWith('/config/backend'))body={id:'backend',exists:true,path:'D:/backend.json',revision:'fixture-revision',config:{version:1,spatialFormat:'WindowsSonic',fullTiming:false}};
 else if(url.endsWith('/presets')){
  const running=sessionState==='running';
  const list=[...presetStore.entries()].sort((a,b)=>a[0].localeCompare(b[0])).map(([name,entry])=>({
   name,
   revision:entry.revision,
   modifiedMs:entry.modifiedMs,
   active:(running?activeConfigurationRevision:currentRevision)===entry.revision,
   liveCompatible:running?!hasStructuralChanges(playback,entry.config):null,
   valid:true
  }));
  body={presets:list,sessionRunning:running,activeRevision:running?activeConfigurationRevision:currentRevision};
 }
 else if(url.includes('/presets/')){
  const after=url.slice(url.indexOf('/presets/')+'/presets/'.length);
  const isActivate=after.endsWith('/activate');
  const rawName=isActivate?after.slice(0,-'/activate'.length):after;
  const name=decodeURIComponent(rawName);
  if(name.includes('..')||name.includes('/')||name.includes('\\')||/^con$/i.test(name)){
   return {ok:false,status:400,json:async()=>({error:'InvalidPresetName',field:'name',expected:'Safe preset name'})};
  }
  if(isActivate&&options.method==='POST'){
   const request=JSON.parse(options.body||'{}');
   if(holdNextActivation){const gate=holdNextActivation;holdNextActivation=null;await gate;}
   if(request.revision!==currentRevision)return {ok:false,status:409,json:async()=>({error:'RevisionConflict'})};
   const entry=presetStore.get(name);
   if(!entry)return {ok:false,status:404,json:async()=>({error:'PresetNotFound',field:'name',expected:'Existing preset name'})};
   presetActivations++;
   const running=sessionState==='running';
   const liveCompatible=running?!hasStructuralChanges(playback,entry.config):null;
   playback=structuredClone(entry.config);
   currentRevision=entry.revision;
   if(running&&liveCompatible){
    if(presetActivateMode==='pending'){
     pendingConfigurationRevision=currentRevision;
     dspReloadError=null;
     body={id:'playback',preset:name,exists:true,path:'D:/fixture.json',revision:currentRevision,config:structuredClone(playback),formDefaults,apply:'live-pending',appliedLive:false,pendingLive:true,requiresRestart:false,liveCompatible:true,activeConfigurationRevision,pendingConfigurationRevision,dspReloadError};
    }else if(presetActivateMode==='failed'){
     pendingConfigurationRevision=null;
     dspReloadError='NoDspPipelineAvailable';
     body={id:'playback',preset:name,exists:true,path:'D:/fixture.json',revision:currentRevision,config:structuredClone(playback),formDefaults,apply:'live-failed',appliedLive:false,pendingLive:false,requiresRestart:false,liveCompatible:true,activeConfigurationRevision,pendingConfigurationRevision,dspReloadError};
    }else{
     activeConfigurationRevision=currentRevision;
     pendingConfigurationRevision=null;
     dspReloadError=null;
     body={id:'playback',preset:name,exists:true,path:'D:/fixture.json',revision:currentRevision,config:structuredClone(playback),formDefaults,apply:'live-applied',appliedLive:true,pendingLive:false,requiresRestart:false,liveCompatible:true,activeConfigurationRevision,pendingConfigurationRevision,dspReloadError};
    }
   }else if(running){
    body={id:'playback',preset:name,exists:true,path:'D:/fixture.json',revision:currentRevision,config:structuredClone(playback),formDefaults,apply:'restart-required',appliedLive:false,pendingLive:false,requiresRestart:true,liveCompatible:false,activeConfigurationRevision,pendingConfigurationRevision:null,dspReloadError:null};
   }else{
    body={id:'playback',preset:name,exists:true,path:'D:/fixture.json',revision:currentRevision,config:structuredClone(playback),formDefaults,apply:'next-session',appliedLive:false,pendingLive:false,requiresRestart:false,liveCompatible:null,activeConfigurationRevision:null,pendingConfigurationRevision:null,dspReloadError:null};
   }
  }else if(options.method==='PUT'){
   const request=JSON.parse(options.body);
   const existingKey=[...presetStore.keys()].find(k=>k.toLowerCase()===name.toLowerCase());
   if(existingKey&&request.overwrite!==true){
    return {ok:false,status:409,json:async()=>({error:'PresetAlreadyExists',field:'name',expected:'Unique preset name or explicit overwrite=true'})};
   }
   const targetKey=existingKey??name;
   presetSeq++;
   const rev='preset-rev-'+presetSeq;
   presetStore.set(targetKey,{config:structuredClone(request.config),revision:rev,modifiedMs:1700000000000+presetSeq});
   body={name:targetKey,path:`D:/presets/${targetKey}.json`,revision:rev,modifiedMs:1700000000000+presetSeq,config:structuredClone(request.config)};
  }else if(options.method==='DELETE'){
   if(!presetStore.has(name))return {ok:false,status:404,json:async()=>({error:'PresetNotFound',field:'name',expected:'Existing preset name'})};
   presetStore.delete(name);
   body={deleted:true,name};
  }else{
   const entry=presetStore.get(name);
   if(!entry)return {ok:false,status:404,json:async()=>({error:'PresetNotFound',field:'name',expected:'Existing preset name'})};
   body={name,path:`D:/presets/${name}.json`,revision:entry.revision,modifiedMs:entry.modifiedMs,config:structuredClone(entry.config),validationError:null,validationErrorDetail:null};
  }
 }
 else throw Error('Unexpected API '+url);
 return {ok:true,json:async()=>body};
};
try{
 await import(new URL('./configuration.js',import.meta.url).href+'?fixture='+Date.now());
 const input=path=>element('fields').querySelectorAll('[data-path]').find(item=>item.dataset.path===path);
 const unitToggle=(kind,val)=>element('fields').querySelectorAll('button').find(b=>b.dataset.unitToggle===kind&&b.dataset.unitValue===val);
 const unitReadout=path=>element('fields').querySelectorAll('small').find(s=>s.dataset.unitReadoutFor===path);
 // Verify default dB and ms calibration unit rendering, readouts, mute handling, untouched precision, validation, and JSON round-trip.
 assert.equal(unitToggle('gain','db').attrs['aria-pressed'],'true');
 assert.equal(unitToggle('gain','linear').attrs['aria-pressed'],'false');
 assert.equal(unitToggle('delay','ms').attrs['aria-pressed'],'true');
 assert.equal(unitToggle('delay','frames').attrs['aria-pressed'],'false');
 assert.equal(input('master').type,'text');
 assert.equal(input('master').value,'0');
 assert.equal(unitReadout('master').textContent,'≈ 1× linear');
 assert.equal(input('outputProcessing.trim.0').value,'0');
 assert.equal(input('outputProcessing.delayFrames.0').value,'0');
 assert.equal(unitReadout('outputProcessing.delayFrames.0').textContent,'0 frames');
 // Load precise linear trim & delay values via JSON; verify untouched channels keep exact linear values on save (no rounding drift).
 const preciseTrim=0.731234;
 element('rawConfig').value=JSON.stringify({...playback,master:0.5,outputProcessing:{bypass:false,trim:[preciseTrim,1,0,1,1,1,1,1,1,1,1,1],delayFrames:[7,48,0,0,0,0,0,0,0,0,0,0],limiter:{enabled:true,ceiling:0.99,releaseMs:50,lookaheadFrames:48}}});
 element('rawConfig').listeners.input();
 element('fromJson').onclick();
 assert.equal(input('master').value,'-6.02');
 assert.equal(unitReadout('master').textContent,'≈ 0.5× linear');
 assert.equal(input('outputProcessing.trim.2').value,'-inf');
 assert.equal(unitReadout('outputProcessing.trim.2').textContent,'0× linear (mute)');
 assert.equal(input('outputProcessing.delayFrames.1').value,'1');
 assert.equal(unitReadout('outputProcessing.delayFrames.1').textContent,'48 frames');
 // Edit only trim[1] in dB (-6 dB), delayFrames[2] in ms (1.5 ms -> 72 frames), and trim[3] to -inf (mute -> 0 linear).
 input('outputProcessing.trim.1').value='-6';input('outputProcessing.trim.1').listeners.input();
 assert.equal(unitReadout('outputProcessing.trim.1').textContent,'≈ 0.501× linear');
 input('outputProcessing.trim.3').value='-inf';input('outputProcessing.trim.3').listeners.input();
 assert.equal(unitReadout('outputProcessing.trim.3').textContent,'0× linear (mute)');
 input('outputProcessing.delayFrames.2').value='1.5';input('outputProcessing.delayFrames.2').listeners.input();
 assert.equal(unitReadout('outputProcessing.delayFrames.2').textContent,'72 frames');
 // Out-of-range dB value (+30 dB > +24.08 dB) is rejected on save AND blocks switching to Linear.
 input('master').value='30';input('master').listeners.input();
 const savesBeforeInvalidDb=saves;
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(saves,savesBeforeInvalidDb);
 assert.equal(input('master').attrs['aria-invalid'],'true');
 assert.ok(input('master').parentElement.querySelector('.field-error'));
 unitToggle('gain','linear').onclick();
 assert.equal(unitToggle('gain','db').attrs['aria-pressed'],'true');
 assert.equal(unitToggle('gain','linear').attrs['aria-pressed'],'false');
 assert.equal(storageMap.get('nsp.config.gainUnit'),undefined);
 assert.equal(input('master').value,'30');
 assert.equal(input('master').attrs['aria-invalid'],'true');
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(saves,savesBeforeInvalidDb);
 // Restore valid master in dB (0 dB -> 1 linear).
 input('master').value='0';input('master').listeners.input();
 assert.equal(input('master').attrs['aria-invalid'],undefined);
 // Out-of-range delay (1100 ms > 1000 ms) is rejected on save AND blocks switching to Frames so 1100 cannot become 1100 frames.
 input('outputProcessing.delayFrames.2').value='1100';input('outputProcessing.delayFrames.2').listeners.input();
 const savesBeforeInvalidDelay=saves;
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(saves,savesBeforeInvalidDelay);
 assert.equal(input('outputProcessing.delayFrames.2').attrs['aria-invalid'],'true');
 assert.ok(input('outputProcessing.delayFrames.2').parentElement.querySelector('.field-error'));
 unitToggle('delay','frames').onclick();
 assert.equal(unitToggle('delay','ms').attrs['aria-pressed'],'true');
 assert.equal(unitToggle('delay','frames').attrs['aria-pressed'],'false');
 assert.equal(storageMap.get('nsp.config.delayUnit'),undefined);
 assert.equal(input('outputProcessing.delayFrames.2').value,'1100');
 assert.equal(input('outputProcessing.delayFrames.2').attrs['aria-invalid'],'true');
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(saves,savesBeforeInvalidDelay);
 // Restore valid delay (1.5 ms -> 72 frames) and verify JSON sync + save round-trip.
 input('outputProcessing.delayFrames.2').value='1.5';input('outputProcessing.delayFrames.2').listeners.input();
 assert.equal(input('outputProcessing.delayFrames.2').attrs['aria-invalid'],undefined);
 const calDisclosure=element('fields').children.find(c=>c.tag==='details'&&c.dataset.section==='calibration');
 assert.equal(calDisclosure.open,true,'Invalid calibration delay auto-expands calibration disclosure');
 calDisclosure.open=false;calDisclosure.listeners.toggle();
 element('toJson').onclick();
 const syncedJson=JSON.parse(element('rawConfig').value);
 assert.equal(syncedJson.master,1);
 assert.equal(syncedJson.outputProcessing.trim[0],preciseTrim,'Untouched channel must preserve exact linear value');
 assert.ok(Math.abs(syncedJson.outputProcessing.trim[1]-10**(-6/20))<1e-12);
 assert.equal(syncedJson.outputProcessing.trim[2],0,'Untouched mute channel must stay exact 0');
 assert.equal(syncedJson.outputProcessing.trim[3],0,'Edited -inf mute must serialize to 0');
 assert.equal(syncedJson.outputProcessing.delayFrames[0],7,'Untouched delay must preserve exact integer frames');
 assert.equal(syncedJson.outputProcessing.delayFrames[1],48);
 assert.equal(syncedJson.outputProcessing.delayFrames[2],72,'1.5 ms at 48 kHz must serialize to 72 frames');
 // Toggle display units to Linear and Frames without marking dirty; verify localStorage persistence and readouts.
 unitToggle('gain','linear').onclick();
 unitToggle('delay','frames').onclick();
 assert.equal(storageMap.get('nsp.config.gainUnit'),'linear');
 assert.equal(storageMap.get('nsp.config.delayUnit'),'frames');
 assert.equal(unitToggle('gain','linear').attrs['aria-pressed'],'true');
 assert.equal(unitToggle('delay','frames').attrs['aria-pressed'],'true');
 assert.equal(input('master').type,'number');
 assert.equal(input('outputProcessing.trim.0').value,String(preciseTrim));
 assert.equal(input('outputProcessing.trim.2').value,'0');
 assert.equal(unitReadout('outputProcessing.trim.2').textContent,'-inf dB (mute)');
 assert.equal(input('outputProcessing.delayFrames.1').value,'48');
 assert.equal(unitReadout('outputProcessing.delayFrames.1').textContent,'1 ms');
 assert.equal(input('outputProcessing.delayFrames.2').value,'72');
 // Entering linear master 0.731234 then switching to dB (-2.72) before saving must preserve canonical 0.731234 until edited.
 input('master').value='0.731234';input('master').listeners.input();
 unitToggle('gain','db').onclick();
 assert.equal(input('master').value,'-2.72');
 assert.equal(unitReadout('master').textContent,'≈ 0.731× linear');
 element('toJson').onclick();
 assert.equal(JSON.parse(element('rawConfig').value).master,0.731234,'Switching linear->dB must preserve canonical value before save');
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.master,0.731234,'Saving after linear->dB conversion must not round canonical master');
 unitToggle('gain','linear').onclick();
 assert.equal(input('master').value,'0.731234');
 // Editing after a unit switch uses the newly edited value rather than the prior canonical value.
 unitToggle('gain','db').onclick();
 input('master').value='-6';input('master').listeners.input();
 element('toJson').onclick();
 assert.ok(Math.abs(JSON.parse(element('rawConfig').value).master-10**(-6/20))<1e-12);
 unitToggle('gain','linear').onclick();
 // Reset fixture back to clean initial state in Linear/Frames mode for existing regression checks.
 playback={renderer:'roar',bridgeDll:'D:/bridge.dll',asioDll:'D:/asio.dll',rendererDll:'D:/lira.dll',driver:'asio:{fixture}',master:1};
 saves=0;
 await element('reload').onclick();
 assert.ok(input('outputProcessing.bypass'));
 assert.equal(input('pcmCapture.captureDll').value,formDefaults.pcmCapture.captureDll);
 assert.equal(input('pcmCapture.captureDll').disabled,true);
 assert.equal(input('wasapiUpmix.enabled').disabled,true);
 assert.equal(input('recording.pcm').checked,false);assert.equal(input('recording.telemetrySnapshots').checked,false);
 input('recording.pcm').checked=true;
 assert.equal(element('asioDrivers').children.length,1);
 const preview=()=>element('fields').querySelectorAll('p').find(item=>item.dataset.routePreview==='true');
 assert.equal(input('routing.physicalChannels.0').value,'1');
 const labelSpan=path=>input(path)?.parentElement?.querySelector('span');
 assert.equal(labelSpan('outputProcessing.trim.0').hidden,false);
 assert.ok(String(labelSpan('outputProcessing.trim.0').className).split(/\s+/).includes('sr-only'));
 assert.equal(labelSpan('outputProcessing.delayFrames.0').hidden,false);
 assert.ok(String(labelSpan('outputProcessing.delayFrames.0').className).split(/\s+/).includes('sr-only'));
 assert.equal(labelSpan('routing.physicalChannels.0').hidden,false);
 assert.ok(String(labelSpan('routing.physicalChannels.0').className).split(/\s+/).includes('sr-only'));
 assert.equal(element('playbackTab').attrs['aria-pressed'],'true');
 assert.equal(element('backendTab').attrs['aria-pressed'],'false');
 assert.equal(element('dirtyState').attrs.role,'status');
 assert.equal(element('dirtyState').attrs['aria-live'],'polite');
 assert.equal(element('dirtyState').textContent,'');
 assert.ok(preview().textContent.startsWith('Channel order: L → R → C → LFE'));
 input('master').value='0.75';input('master').listeners.input();
 assert.equal(element('dirtyState').textContent,'Unsaved changes');
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(element('dirtyState').textContent,'Saved. Restart the session to apply.');
 assert.equal(saves,1);assert.equal(playback.master,.75);
 assert.equal(playback.pcmCapture,undefined);
 assert.equal(playback.wasapiUpmix,undefined);
 assert.equal(playback.recording.pcm,true);assert.equal(playback.recording.telemetrySnapshots,false);
 assert.equal(playback.outputProcessing.trim.length,12);
 assert.deepEqual(playback.outputProcessing.limiter,{enabled:true,ceiling:0.99,releaseMs:50,lookaheadFrames:48});
 assert.equal(playback.routing.physicalChannels[0],0);
 input('outputProcessing.limiter.enabled').checked=false;
 input('outputProcessing.limiter.ceiling').value='0.85';
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.deepEqual(playback.outputProcessing.limiter,{enabled:false,ceiling:0.85,releaseMs:50,lookaheadFrames:48});
 input('master').value='0.8';input('master').listeners.input();
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.master,0.8);
 assert.deepEqual(playback.outputProcessing.limiter,{enabled:false,ceiling:0.85,releaseMs:50,lookaheadFrames:48});
 input('outputProcessing.limiter.lookaheadFrames').value='0';
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.deepEqual(playback.outputProcessing.limiter,{enabled:false,ceiling:0.85,releaseMs:50,lookaheadFrames:0});
 input('channelOrder').value='dvs-speakers';input('channelOrder').listeners.change();
 assert.ok(preview().textContent.startsWith('Channel order: L → C → R → Rs → Ls → Rrs → Lrs → LFE → Ltr → Ltf → Rtf → Rtr'));
 assert.ok(preview().textContent.includes('C → Channel 2'));
 input('routing.physicalChannels.1').value='5';input('routing.physicalChannels.1').listeners.input();
 assert.ok(preview().textContent.includes('C → Channel 5'));
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.channelOrder,'dvs-speakers');assert.equal(playback.routing.physicalChannels[1],4);
 assert.equal(playback.outputProcessing.trim[2],1);
 input('renderer').value='lira';input('renderer').listeners.change();
 assert.equal(input('positionMapping.reference'),undefined);
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.renderer,'lira');assert.equal(playback.mode,null);assert.equal(playback.positionMapping,undefined);
 input('channelOrder').value='custom';input('channelOrder').listeners.change();
 assert.ok(input('routing.sourceChannelIndices.11'));
 input('routing.sourceChannelIndices.0').value='2';input('routing.sourceChannelIndices.0').listeners.change();
 assert.ok(preview().textContent.startsWith('Channel order: C →'));
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.routing.sourceChannelIndices.length,12);
 assert.equal(playback.routing.sourceChannelIndices[0],2);
 element('rawConfig').value='{broken';element('rawConfig').listeners.input();
 const before=saves;await element('configForm').listeners.submit({preventDefault(){}});assert.equal(saves,before);
 element('rawConfig').value=JSON.stringify({...playback,master:.5});element('fromJson').onclick();
 await element('configForm').listeners.submit({preventDefault(){}});assert.equal(playback.master,.5);
 for(const [layout,count] of [['5.1.2',8],['5.1.4',10],['7.1.2',10],['7.1.4',12],['7.1.6',14],['9.1.4',14],['9.1.6',16]]){
  input('outputLayout').value=layout;input('outputLayout').listeners.change();
  assert.ok(input(`outputProcessing.trim.${count-1}`));
  assert.equal(input(`outputProcessing.trim.${count}`),undefined);
  assert.ok(input(`routing.physicalChannels.${count-1}`));
  for(let i=0;i<count;i++){
   for(const path of [`outputProcessing.trim.${i}`,`outputProcessing.delayFrames.${i}`,`routing.physicalChannels.${i}`]){
    const span=labelSpan(path);
    assert.equal(span.hidden,false);
    assert.ok(String(span.className).split(/\s+/).includes('sr-only'));
   }
  }
  await element('configForm').listeners.submit({preventDefault(){}});
  assert.equal(playback.outputLayout,layout);
  assert.equal(playback.outputProcessing.trim.length,count);
 }
 input('renderer').value='roar';input('renderer').listeners.change();
 assert.equal(input('roarCustomLayout.measurementFile'),undefined);
 assert.ok(!input('outputLayout').children.some(o=>o.value==='roar-custom-6dof'));
 const asioBefore=structuredClone(playback);
 input('outputBackend').value='aoip';input('outputBackend').listeners.change();
 assert.equal(input('driver'),undefined);assert.equal(input('routing.physicalChannels.0'),undefined);
 assert.equal(input('aoip.txLatencyUs').value,'4000');assert.equal(input('aoip.framesPerPacket').value,'32');
 input('aoip.interfaceIp').value='192.168.50.1';input('aoip.masterIp').value='192.168.50.2';input('aoip.mac').value='f0d7afd04b1d';
 input('aoip.txLatencyUs').value='1200';input('aoip.framesPerPacket').value='0';input('sourcePolicy').value='active';
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.outputBackend,'aoip');assert.equal(playback.aoip.txLatencyUs,1200);assert.equal(playback.aoip.framesPerPacket,0);
 assert.equal(playback.driver,asioBefore.driver);assert.equal(JSON.stringify(playback.routing),JSON.stringify(asioBefore.routing));
 input('outputBackend').value='asio';input('outputBackend').listeners.change();
 assert.equal(input('aoip.interfaceIp'),undefined);assert.equal(input('driver').value,asioBefore.driver);
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.outputBackend,'asio');assert.equal(playback.aoip.txLatencyUs,1200);assert.equal(playback.sourcePolicy,'fixed');
 input('sourcePolicy').value='unified';input('sourcePolicy').listeners.change();
 assert.equal(input('sourceStream'),undefined);
 assert.equal(input('unifiedSlotProfile').value,'standard');
 input('unifiedSlotProfile').value='dtsxHtCompact';
 assert.equal(input('unifiedPrimaryPolicy').value,'legacy');
 input('unifiedPrimaryPolicy').value='objectCount';
 input('outputBackend').value='aoip';input('outputBackend').listeners.change();
 assert.equal(input('sourcePolicy').value,'unified');
 assert.equal(input('sourceStream'),undefined);
 input('outputLayout').value='7.1.4';input('outputLayout').listeners.change();
 input('pcmCapture.enabled').checked=true;input('pcmCapture.enabled').listeners.change();
 assert.equal(input('pcmCapture.inputEndpointId').value,'');
 assert.equal(input('pcmCapture.inputEndpointId').disabled,true);
 input('pcmCapture.captureDll').value='D:/custom-capture.dll';
 input('wasapiUpmix.enabled').checked=true;input('wasapiUpmix.enabled').listeners.change();
 assert.equal(input('wasapiUpmix.modelPath').value,formDefaults.wasapiUpmix.modelPath);
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.outputBackend,'aoip');assert.equal(playback.sourcePolicy,'unified');assert.equal(playback.sourceStream,0);
 assert.equal(playback.unifiedSlotProfile,'dtsxHtCompact');
 assert.equal(playback.unifiedPrimaryPolicy,'objectCount');
 assert.equal(playback.pcmCapture.inputEndpointId,undefined);
 assert.equal(playback.pcmCapture.captureDll,'D:/custom-capture.dll');
 assert.equal(playback.pcmCapture.ingressDll,formDefaults.pcmCapture.ingressDll);
 assert.equal(playback.wasapiUpmix.modelPath,formDefaults.wasapiUpmix.modelPath);
 input('outputBackend').value='wasapi';input('outputBackend').listeners.change();
 assert.equal(input('driver'),undefined);assert.equal(input('asioDll'),undefined);
 assert.equal(input('outputLayout').value,'7.1.4');
 assert.ok(input('wasapi.endpointId'));assert.ok(input('wasapi.dllPath'));
 input('wasapi.endpointId').value='{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}';
 input('wasapi.dllPath').value='D:/NSP.WasapiOutput.dll';
 input('lsac.filterFile').value='D:/filters/notebook.nbf';
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.outputBackend,'wasapi');assert.equal(playback.sourcePolicy,'unified');
 assert.equal(playback.outputProcessing.trim.length,12);assert.equal(playback.lsac.trim.length,2);assert.equal(playback.sampleRate,48000);
 assert.ok(input('lsac.trim.0'));assert.ok(input('lsac.delayFrames.1'));assert.equal(input('outputProcessing.trim.0'),undefined);
 element('rawConfig').value=JSON.stringify({...playback,outputLayout:'2.0',lsac:null,notebookFilterFile:'D:/filters/notebook.nbf',outputProcessing:{trim:[0.82,0.91],delayFrames:[4,7]}});
 element('rawConfig').listeners.input();await element('fromJson').onclick();
 assert.equal(input('lsac.trim.0').value,'0.82');assert.equal(input('lsac.trim.1').value,'0.91');
 assert.equal(input('lsac.delayFrames.0').value,'4');assert.equal(input('lsac.delayFrames.1').value,'7');
 assert.ok(input('lsac.virtualBass.enabled'));assert.equal(input('lsac.virtualBass.amount').value,'0.18');
 input('lsac.virtualBass.enabled').checked=true;input('lsac.virtualBass.amount').value='0.2';
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.lsac.virtualBass.enabled,true);assert.equal(playback.lsac.virtualBass.amount,0.2);assert.equal(playback.lsac.virtualBass.highpassHz,130);
 // Disposable 7.1.4 ASIO calibration + reversed routing: in-memory toggle and save/reload roundtrip.
 const trims12=Array.from({length:12},(_,i)=>Number((0.75+i*0.02).toFixed(2)));
 const delays12=Array.from({length:12},(_,i)=>i*3+1);
 const reversed12=Array.from({length:12},(_,i)=>11-i);
 element('rawConfig').value=JSON.stringify({
  renderer:'roar',mode:'olr',outputBackend:'asio',outputLayout:'7.1.4',
  bridgeDll:'D:/bridge.dll',asioDll:'D:/asio.dll',rendererDll:'D:/lira.dll',driver:'asio:{fixture}',
  channelOrder:'dvs-speakers',sampleRate:48000,master:1,
  outputProcessing:{bypass:false,trim:trims12,delayFrames:delays12,limiter:{enabled:false,ceiling:1,releaseMs:50,lookaheadFrames:0}},
  routing:{physicalChannels:reversed12},
  positionMapping:{mode:'scaled',reference:2.5},
  roarCustomLayout:{version:1,measurementFile:'D:/measure.json'},
  wasapi:{dllPath:'D:/NSP.WasapiOutput.dll',endpointId:'{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}',mode:'shared',periodFrames:480},
  lsac:{enabled:false,filterFile:'D:/filters/notebook.nbf'}
 });
 element('rawConfig').listeners.input();await element('fromJson').onclick();
 // In-memory toggle: asio -> wasapi -> asio without saving.
 input('outputBackend').value='wasapi';input('outputBackend').listeners.change();
 assert.ok(input('lsac.trim.0'));assert.equal(input('lsac.trim.0').value,'1');
 assert.equal(input('outputProcessing.trim.0'),undefined);
 input('outputBackend').value='asio';input('outputBackend').listeners.change();
 for(let i=0;i<12;i++){
  assert.equal(Number(input(`outputProcessing.trim.${i}`).value),trims12[i]);
  assert.equal(Number(input(`outputProcessing.delayFrames.${i}`).value),delays12[i]);
  assert.equal(Number(input(`routing.physicalChannels.${i}`).value),reversed12[i]+1);
 }
 assert.equal(input('channelOrder').value,'dvs-speakers');
 // Renderer toggle: roar -> lira -> roar without saving preserves positionMapping and roarCustomLayout (in model JSON without rendering 6DoF fieldset).
 input('renderer').value='lira';input('renderer').listeners.change();
 assert.equal(input('positionMapping.reference'),undefined);
 assert.equal(input('roarCustomLayout.measurementFile'),undefined);
 input('renderer').value='roar';input('renderer').listeners.change();
 assert.equal(input('positionMapping.reference').value,'2.5');
 assert.equal(input('roarCustomLayout.measurementFile'),undefined);
 // Save + reload roundtrip: asio -> wasapi (save + reload) -> asio (save + reload).
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.deepEqual(playback.roarCustomLayout,{version:1,measurementFile:'D:/measure.json'});
 input('outputBackend').value='wasapi';input('outputBackend').listeners.change();
 input('lsac.trim.0').value='0.65';input('lsac.delayFrames.1').value='9';
 await element('configForm').listeners.submit({preventDefault(){}});
 await element('reload').onclick();
 assert.equal(input('lsac.trim.0').value,'0.65');assert.equal(input('lsac.delayFrames.1').value,'9');
 assert.deepEqual(playback.outputProcessing.trim,trims12);
 assert.deepEqual(playback.outputProcessing.delayFrames,delays12);
 assert.deepEqual(playback.routing.physicalChannels,reversed12);
 input('outputBackend').value='asio';input('outputBackend').listeners.change();
 await element('configForm').listeners.submit({preventDefault(){}});
 await element('reload').onclick();
 assert.deepEqual(playback.outputProcessing.trim,trims12);
 assert.deepEqual(playback.outputProcessing.delayFrames,delays12);
 assert.deepEqual(playback.routing.physicalChannels,reversed12);
 assert.equal(playback.channelOrder,'dvs-speakers');
 assert.deepEqual(playback.lsac.trim,[0.65,1]);
 assert.deepEqual(playback.lsac.delayFrames,[0,9]);
 // Non-7.1.4 layouts (5.1.2 and 9.1.6): preserve original layout, calibration, and routing across WASAPI save/reload roundtrip.
 for(const [layout,count,editedIndex] of [['5.1.2',8,7],['9.1.6',16,14]]){
  const trims=Array.from({length:count},(_,i)=>Number((0.72+i*0.015).toFixed(3)));
  const delays=Array.from({length:count},(_,i)=>i*2+3);
  const routing=Array.from({length:count},(_,i)=>count-1-i);
  element('rawConfig').value=JSON.stringify({
   renderer:'roar',mode:'olr',outputBackend:'asio',outputLayout:layout,
   driver:'asio:{fixture}',
   channelOrder:'olr',sampleRate:48000,master:1,
   outputProcessing:{bypass:false,trim:trims,delayFrames:delays,limiter:{enabled:false,ceiling:1,releaseMs:50,lookaheadFrames:0}},
   routing:{physicalChannels:routing},
   wasapi:{endpointId:'{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}',mode:'shared',periodFrames:480},
   lsac:{enabled:false,filterFile:'D:/filters/notebook.nbf'}
  });
  element('rawConfig').listeners.input();await element('fromJson').onclick();
  assert.equal(input('outputLayout').value,layout);
  assert.ok(input(`outputProcessing.trim.${count-1}`));
  assert.equal(input(`outputProcessing.trim.${count}`),undefined);
  trims[editedIndex]=0.68;
  input(`outputProcessing.trim.${editedIndex}`).value='0.68';
  input(`outputProcessing.trim.${editedIndex}`).listeners.input();
  await element('configForm').listeners.submit({preventDefault(){}});
  assert.equal(playback.outputLayout,layout);
  assert.equal(playback.outputProcessing.trim[editedIndex],0.68);
  // Switch to WASAPI, edit stereo calibration, save, and reload.
  input('outputBackend').value='wasapi';input('outputBackend').listeners.change();
  assert.equal(input('outputLayout').value,'7.1.4');
  assert.ok(input('lsac.trim.0'));assert.equal(input('outputProcessing.trim.0'),undefined);
  input('lsac.trim.0').value='0.77';input('lsac.delayFrames.1').value='6';
  await element('configForm').listeners.submit({preventDefault(){}});
  assert.equal(playback.outputBackend,'wasapi');
  assert.equal(playback.outputLayout,'7.1.4');
  assert.equal(playback.preservedOutputLayout,layout);
  assert.deepEqual(playback.outputProcessing.trim,trims);
  assert.deepEqual(playback.outputProcessing.delayFrames,delays);
  assert.deepEqual(playback.routing.physicalChannels,routing);
  const wasapiValidated=validatePlayback(playback);
  if(wasapiValidated){
   assert.equal(wasapiValidated.outputLayout,'7.1.4');
   assert.equal(wasapiValidated.deviceOutputLayout,'2.0');
   assert.equal(wasapiValidated.sourceChannels,2);
   assertResolvedInstallModule(wasapiValidated.playback.bridgeDll,'build/nsp-product/runtime/release/nsp_croksor.dll');
   assertResolvedInstallModule(wasapiValidated.playback.wasapi.dllPath,'build/audio-backends/wasapi-exclusive-v1/NSP.WasapiOutput.dll');
   assert.equal(wasapiValidated.playback.asioDll,'');
   assert.equal(wasapiValidated.playback.rendererDll,'');
  }
  await element('reload').onclick();
  assert.equal(input('lsac.trim.0').value,'0.77');assert.equal(input('lsac.delayFrames.1').value,'6');
  // Switch back to ASIO, verify restored layout & form rows, save, reload, and run validate-playback.
  input('outputBackend').value='asio';input('outputBackend').listeners.change();
  assert.equal(input('outputLayout').value,layout);
  assert.ok(input(`outputProcessing.trim.${count-1}`));
  assert.equal(input(`outputProcessing.trim.${count}`),undefined);
  for(let i=0;i<count;i++){
   assert.equal(Number(input(`outputProcessing.trim.${i}`).value),trims[i]);
   assert.equal(Number(input(`outputProcessing.delayFrames.${i}`).value),delays[i]);
   assert.equal(Number(input(`routing.physicalChannels.${i}`).value),routing[i]+1);
  }
  await element('configForm').listeners.submit({preventDefault(){}});
  assert.equal(playback.outputBackend,'asio');
  assert.equal(playback.outputLayout,layout);
  assert.equal(playback.preservedOutputLayout,undefined);
  assert.deepEqual(playback.outputProcessing.trim,trims);
  assert.deepEqual(playback.outputProcessing.delayFrames,delays);
  assert.deepEqual(playback.routing.physicalChannels,routing);
  assert.deepEqual(playback.lsac.trim,[0.77,1]);
  assert.deepEqual(playback.lsac.delayFrames,[0,6]);
  const asioValidated=validatePlayback(playback);
  if(asioValidated){
   assert.equal(asioValidated.outputLayout,layout);
   assert.equal(asioValidated.deviceOutputLayout,layout);
   assert.equal(asioValidated.sourceChannels,count);
   assert.deepEqual(asioValidated.effectiveOutputProcessing.trim,trims);
   assert.deepEqual(asioValidated.effectiveOutputProcessing.delayFrames,delays);
   assert.deepEqual(asioValidated.physicalChannelIndices,routing);
   assertResolvedInstallModule(asioValidated.playback.bridgeDll,'build/nsp-product/runtime/release/nsp_croksor.dll');
   assertResolvedInstallModule(asioValidated.playback.asioDll,'build/backend-relocation-20261022/asio/NSP.AsioOutput.dll');
   assert.equal(asioValidated.playback.wasapi.dllPath,'');
   assert.equal(asioValidated.playback.rendererDll,'');
  }
  await element('reload').onclick();
  assert.equal(input('outputLayout').value,layout);
  assert.equal(Number(input(`outputProcessing.trim.${editedIndex}`).value),0.68);
 }
 // Offline Save & Apply Live falls back to saving playback.json cleanly.
 assert.equal(element('saveApply').hidden,false);
 input('master').value='0.82';input('master').listeners.input();
 await element('saveApply').onclick();
 assert.equal(liveApplies,1);assert.equal(playback.master,0.82);
 assert.equal(element('dirtyState').textContent,'Saved; applies on next session start');
 // Switch to backend tab: Save & Apply Live must be hidden.
 await element('backendTab').onclick();assert.ok(input('fullTiming'));assert.equal(input('master'),undefined);
 assert.equal(element('saveApply').hidden,true);
 assert.equal(element('playbackTab').attrs['aria-pressed'],'false');
 assert.equal(element('backendTab').attrs['aria-pressed'],'true');
 // Switch back to playback tab with a running session and test pending, consecutive, failed, and confirmed live apply.
 sessionState='running';activeConfigurationRevision=currentRevision;pendingConfigurationRevision=null;dspReloadError=null;
 await element('playbackTab').onclick();
 assert.equal(element('saveApply').hidden,false);
 assert.equal(element('saveApply').disabled,false);
 const priorActiveRev=activeConfigurationRevision;
 // Pending live apply must NOT mark the unconfirmed revision as synced/active.
 liveApplyMode='pending';
 input('master').value='0.88';input('master').listeners.input();
 await element('saveApply').onclick();
 assert.equal(liveApplies,2);assert.equal(playback.master,0.88);
 assert.equal(activeConfigurationRevision,priorActiveRev);
 const firstPendingRev=pendingConfigurationRevision;
 assert.equal(firstPendingRev,currentRevision);
 assert.equal(element('dirtyState').dataset.tone,'pending');
 assert.equal(element('sessionRevision').dataset.state,'pending');
 // Consecutive pending save advances pendingConfigurationRevision without promoting priorActiveRev.
 input('master').value='0.86';input('master').listeners.input();
 await element('saveApply').onclick();
 assert.equal(liveApplies,3);assert.equal(playback.master,0.86);
 assert.equal(activeConfigurationRevision,priorActiveRev);
 assert.notEqual(pendingConfigurationRevision,firstPendingRev);
 assert.equal(pendingConfigurationRevision,currentRevision);
 assert.equal(element('dirtyState').dataset.tone,'pending');
 assert.equal(element('sessionRevision').dataset.state,'pending');
 // Failed live apply must surface error and keep prior active revision.
 liveApplyMode='failed';
 input('master').value='0.85';input('master').listeners.input();
 await element('saveApply').onclick();
 assert.equal(liveApplies,4);assert.equal(activeConfigurationRevision,priorActiveRev);
 assert.equal(element('dirtyState').dataset.tone,'warn');
 assert.equal(element('sessionRevision').dataset.state,'drift');
 assert.equal(element('result').dataset.error,'true');
 // Confirmed live apply updates activeConfigurationRevision and transitions to synced.
 liveApplyMode='applied';
 input('master').value='0.91';input('master').listeners.input();
 await element('saveApply').onclick();
 assert.equal(liveApplies,5);assert.equal(playback.master,0.91);
 assert.equal(element('dirtyState').textContent,'Applied live to active session (0 dropouts)');
 assert.equal(element('sessionRevision').dataset.state,'synced');
 // Structural edit while running: switching ASIO (9.1.6) -> WASAPI (sets preservedOutputLayout) disables Save & Apply Live.
 input('outputBackend').value='wasapi';input('outputBackend').listeners.change();
 assert.equal(element('saveApply').dataset.structural,'true');
 assert.equal(element('saveApply').disabled,true);
 assert.equal(element('dirtyState').dataset.tone,'warn');
 // Switching to AoIP while running also disables Save & Apply Live.
 input('outputBackend').value='aoip';input('outputBackend').listeners.change();
 assert.equal(element('saveApply').dataset.structural,'true');
 assert.equal(element('saveApply').disabled,true);
 // Running WASAPI session with preservedOutputLayout ('5.1.2'): switching back to ASIO is still a structural change.
 playback={...playback,outputBackend:'wasapi',outputLayout:'7.1.4',preservedOutputLayout:'5.1.2',outputProcessing:{bypass:false,trim:Array(8).fill(1),delayFrames:Array(8).fill(0),limiter:{enabled:false,ceiling:1,releaseMs:50,lookaheadFrames:0}},routing:{physicalChannels:Array.from({length:8},(_,i)=>i)},lsac:{enabled:true,filterFile:'D:/filters/notebook.nbf',trim:[1,1],delayFrames:[0,0]}};
 currentRevision='fixture-revision-wasapi-preserved';
 activeConfigurationRevision=currentRevision;pendingConfigurationRevision=null;dspReloadError=null;
 await nextPoll();
 await element('reload').onclick();
 assert.equal(element('saveApply').disabled,false);
 assert.equal(element('saveApply').dataset.structural,'false');
 input('outputBackend').value='asio';input('outputBackend').listeners.change();
 assert.equal(input('outputLayout').value,'5.1.2');
 assert.equal(element('saveApply').dataset.structural,'true');
 assert.equal(element('saveApply').disabled,true);
 assert.equal(element('dirtyState').dataset.tone,'warn');
 // Verify progressive disclosure structure, ASIO driver display names, runtime summary, and structured error handling.
 const topChildren=element('fields').children;
 const firstDetailsIdx=topChildren.findIndex(c=>c.tag==='details');
 assert.ok(firstDetailsIdx>=3,'Essential Output & Device, Speaker Layout, and Master Volume groups must precede all <details>');
 const topLevelFieldsets=topChildren.slice(0,firstDetailsIdx).filter(c=>c.tag==='fieldset');
 const topLevelPaths=topLevelFieldsets.flatMap(fs=>fs.querySelectorAll('[data-path]').map(el=>el.dataset.path));
 assert.ok(topLevelPaths.includes('outputBackend'));
 assert.ok(topLevelPaths.includes('driver'));
 assert.ok(topLevelPaths.includes('outputLayout'));
 assert.ok(topLevelPaths.includes('master'));
 for(const hiddenPath of ['bridgeDll','asioDll','rendererDll','recording.pcm','recording.rawStreamStats','recording.telemetrySnapshots','unifiedSlotProfile','unifiedPrimaryPolicy','roarCustomLayout.measurementFile']){
  assert.ok(!topLevelPaths.includes(hiddenPath),`${hiddenPath} must not appear outside collapsed disclosures`);
 }
 const disclosures=topChildren.filter(c=>c.tag==='details');
 assert.ok(disclosures.length>=3);
 assert.ok(disclosures.every(d=>d.open===false),'All advanced disclosures start collapsed');
 // Human-readable ASIO driver name in <select> while keeping asio:{CLSID} value.
 const driverSelect=input('driver');
 assert.equal(driverSelect.tag,'select');
 const driverOpt=driverSelect.children.find(o=>o.value==='asio:{fixture}');
 assert.ok(driverOpt);
 assert.equal(driverOpt.textContent,'Fixture driver');
 // Structured runtime summary instead of raw JSON dump in #runtimeConfig.
 const runtimeItems=element('runtimeConfig').querySelectorAll('.runtime-item');
 assert.ok(runtimeItems.length>=4,'#runtimeConfig renders structured key-value items');
 assert.ok(!runtimeItems.some(item=>String(item.textContent||'').includes('{"')));
 assert.ok(element('runtimeRawJson').textContent.includes('"spatialFormat"'));
 // Structured validation error inside a collapsed disclosure auto-expands parent <details>, sets aria-invalid, renders .field-error, and focuses input.
 focusedElement=null;
 nextPutError={error:'DuplicatePhysicalChannel',field:'routing.physicalChannels.1',expected:'Unique 1-based physical channel per output slot'};
 await element('configForm').listeners.submit({preventDefault(){}});
 const badChannel=input('routing.physicalChannels.1');
 assert.equal(badChannel.attrs['aria-invalid'],'true');
 assert.ok(badChannel.parentElement.querySelector('.field-error'));
 assert.equal(focusedElement,badChannel);
 const routingDisclosure=disclosures.find(d=>d.dataset.section==='routing');
 assert.equal(routingDisclosure.open,true,'Parent disclosure auto-expands on validation error');
 // Editing the invalid field clears aria-invalid and inline error.
 badChannel.value='2';badChannel.listeners.input();
 assert.equal(badChannel.attrs['aria-invalid'],undefined);
 assert.equal(badChannel.parentElement.querySelector('.field-error'),null);
 // Load-time structured validationErrorDetail highlights and focuses the target field.
 focusedElement=null;
 nextGetValidationDetail={code:'AoipRequires48000',field:'sampleRate',expected:'48000'};
 await element('reload').onclick();
 const sampleRateInput=input('sampleRate');
 assert.equal(sampleRateInput.attrs['aria-invalid'],'true');
 assert.ok(sampleRateInput.parentElement.querySelector('.field-error'));
 assert.equal(focusedElement,sampleRateInput);
 // WASAPI exclusive periodFrames boundary contract: 127/1921 rejected with 128..1920 guidance; 128 and 143 accepted.
 input('outputBackend').value='wasapi';input('outputBackend').listeners.change();
 input('wasapi.mode').value='exclusive';input('wasapi.mode').listeners.change();
 const periodInput=input('wasapi.periodFrames');
 const periodHint=periodInput.parentElement.querySelector('small');
 assert.ok(periodHint&&periodHint.textContent.includes('128–1920')&&!periodHint.textContent.includes('144'));
 for(const badPeriod of [127,1921]){
  focusedElement=null;
  periodInput.value=String(badPeriod);periodInput.listeners.input();
  nextPutError={error:'InvalidWasapiPeriod',field:'wasapi.periodFrames',expected:'128..1920'};
  await element('configForm').listeners.submit({preventDefault(){}});
  assert.equal(periodInput.attrs['aria-invalid'],'true');
  const periodErr=periodInput.parentElement.querySelector('.field-error');
  assert.ok(periodErr&&periodErr.textContent.includes('128')&&periodErr.textContent.includes('1920')&&periodErr.textContent.includes('128..1920')&&!periodErr.textContent.includes('144'));
  assert.equal(focusedElement,periodInput);
  if(process.env.NSP_SCHEDULER_TEST_EXE){
   assertValidatePlaybackError(
    {...playback,outputBackend:'wasapi',outputLayout:'7.1.4',sampleRate:48000,lsac:{enabled:true,filterFile:'D:/filters/notebook.nbf'},wasapi:{endpointId:'{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}',mode:'exclusive',periodFrames:badPeriod}},
    'InvalidWasapiPeriod'
   );
  }
 }
 for(const goodPeriod of [128,143]){
  periodInput.value=String(goodPeriod);periodInput.listeners.input();
  assert.equal(periodInput.attrs['aria-invalid'],undefined);
  assert.equal(periodInput.parentElement.querySelector('.field-error'),null);
  await element('configForm').listeners.submit({preventDefault(){}});
  assert.equal(playback.wasapi.periodFrames,goodPeriod);
  const checked=validatePlayback(playback);
  if(checked){
   assert.equal(checked.valid,true);
   assertResolvedInstallModule(checked.playback.bridgeDll,'build/nsp-product/runtime/release/nsp_croksor.dll');
   assertResolvedInstallModule(checked.playback.wasapi.dllPath,'build/audio-backends/wasapi-exclusive-v1/NSP.WasapiOutput.dll');
   assert.equal(checked.playback.wasapi.periodFrames,goodPeriod);
  }
 }
 if(process.env.NSP_SCHEDULER_TEST_EXE){
  assertValidatePlaybackError({...playback,bridgeDll:'D:/bridge.dll'},'UntrustedModulePath');
  assertValidatePlaybackError({...playback,asioDll:'D:/asio.dll'},'UntrustedModulePath');
  assertValidatePlaybackError({...playback,wasapi:{...playback.wasapi,dllPath:'D:/NSP.WasapiOutput.dll'}},'UntrustedModulePath');
 }
 // Preset Switcher Bar contract: Save As, Overwrite, live-compatible apply, A/B toggle, structural restart-required apply, Import, Export, Delete, and backend tab hiding.
 playback={renderer:'roar',mode:'olr',outputBackend:'asio',outputLayout:'7.1.4',bridgeDll:'D:/bridge.dll',asioDll:'D:/asio.dll',rendererDll:'D:/lira.dll',driver:'asio:{fixture}',channelOrder:'olr',sampleRate:48000,master:1,positionMapping:{mode:'scaled',reference:1},outputProcessing:{bypass:false,trim:Array(12).fill(1),delayFrames:Array(12).fill(0),limiter:{enabled:true,ceiling:0.99,releaseMs:50,lookaheadFrames:0}},routing:{physicalChannels:Array.from({length:12},(_,i)=>i)}};
 sessionState='running';currentRevision='fixture-preset-base';activeConfigurationRevision=currentRevision;pendingConfigurationRevision=null;dspReloadError=null;
 await element('reload').onclick();
 await element('configForm').listeners.submit({preventDefault(){}});
 await nextPoll();
 await element('reload').onclick();
 assert.equal(element('presetBar').hidden,false);
 assert.equal(element('applyPreset').disabled,true);
 assert.equal(element('abTogglePreset').disabled,true);
 // Save As disclosure: Cancel, Escape, and Save restore focus and aria-expanded="false" on #savePresetAs.
 element('savePresetAs').onclick();
 assert.equal(element('savePresetInline').hidden,false);
 assert.equal(element('savePresetAs').attrs['aria-expanded'],'true');
 assert.equal(focusedElement,element('presetNameInput'));
 element('cancelSavePreset').onclick();
 assert.equal(element('savePresetInline').hidden,true);
 assert.equal(element('savePresetAs').attrs['aria-expanded'],'false');
 assert.equal(focusedElement,element('savePresetAs'));
 // Closing when already hidden does not steal focus.
 focusedElement=element('applyPreset');
 element('cancelSavePreset').onclick();
 assert.equal(focusedElement,element('applyPreset'));
 // Escape closes the inline form and restores focus and aria-expanded="false".
 element('savePresetAs').onclick();
 assert.equal(element('savePresetAs').attrs['aria-expanded'],'true');
 assert.equal(focusedElement,element('presetNameInput'));
 element('presetNameInput').listeners.keydown({key:'Escape'});
 assert.equal(element('savePresetInline').hidden,true);
 assert.equal(element('savePresetAs').attrs['aria-expanded'],'false');
 assert.equal(focusedElement,element('savePresetAs'));
 // Closing while #savePresetAs is disabled skips focus restoration.
 element('savePresetAs').onclick();
 element('savePresetAs').disabled=true;
 focusedElement=element('presetNameInput');
 element('cancelSavePreset').onclick();
 assert.equal(element('savePresetInline').hidden,true);
 assert.equal(element('savePresetAs').attrs['aria-expanded'],'false');
 assert.equal(focusedElement,element('presetNameInput'));
 element('savePresetAs').disabled=false;
 // Save As "Daytime 7.1.4" (input must start empty, never pre-filled with selected preset)
 element('savePresetAs').onclick();
 assert.equal(element('savePresetInline').hidden,false);
 assert.equal(element('savePresetAs').attrs['aria-expanded'],'true');
 assert.equal(element('presetNameInput').value,'');
 element('presetNameInput').value='Daytime 7.1.4';
 await element('confirmSavePreset').onclick();
 assert.equal(element('savePresetInline').hidden,true);
 assert.equal(element('savePresetAs').attrs['aria-expanded'],'false');
 assert.equal(focusedElement,element('savePresetAs'));
 assert.equal(presetStore.has('Daytime 7.1.4'),true);
 assert.equal(element('presetSelect').value,'Daytime 7.1.4');
 assert.equal(element('applyPreset').disabled,false);
 // Unchanged status polls must not rebuild #presetSelect option elements.
 const presetSelectEl=element('presetSelect');
 const originalReplaceChildren=presetSelectEl.replaceChildren.bind(presetSelectEl);
 let presetSelectRebuilds=0;
 presetSelectEl.replaceChildren=(...args)=>{presetSelectRebuilds++;return originalReplaceChildren(...args);};
 const optionsBeforePoll=presetSelectEl.children.slice();
 await nextPoll();
 assert.equal(presetSelectRebuilds,0,'Unchanged poll must not call replaceChildren() on #presetSelect');
 assert.equal(presetSelectEl.children.length,optionsBeforePoll.length);
 for(let i=0;i<optionsBeforePoll.length;i++)assert.equal(presetSelectEl.children[i],optionsBeforePoll[i]);
 // Session state transitions must refresh #presetSelect option labels.
 sessionState='stopped';
 await nextPoll();
 assert.ok(presetSelectRebuilds>0,'Session stop must refresh #presetSelect option labels');
 assert.equal(presetSelectEl.children.find(o=>o.value==='Daytime 7.1.4').textContent,'Daytime 7.1.4');
 presetSelectRebuilds=0;
 await nextPoll();
 assert.equal(presetSelectRebuilds,0,'Unchanged stopped poll must not rebuild #presetSelect');
 sessionState='running';
 await nextPoll();
 assert.ok(presetSelectRebuilds>0,'Session start must refresh #presetSelect option labels');
 assert.equal(presetSelectEl.children.find(o=>o.value==='Daytime 7.1.4').textContent,'Daytime 7.1.4 (Live DSP · 0 dropouts)');
 // Language switches must refresh #presetSelect option labels without breaking poll stability.
 presetSelectRebuilds=0;
 setLanguage('zh');
 await nextPoll();
 assert.ok(presetSelectRebuilds>0,'Language change must refresh #presetSelect option labels');
 assert.equal(presetSelectEl.children.find(o=>o.value==='Daytime 7.1.4').textContent,'Daytime 7.1.4（实时 DSP · 0 丢帧）');
 presetSelectRebuilds=0;
 await nextPoll();
 assert.equal(presetSelectRebuilds,0,'Unchanged zh poll must not rebuild #presetSelect');
 setLanguage('en');
 await nextPoll();
 assert.equal(presetSelectEl.children.find(o=>o.value==='Daytime 7.1.4').textContent,'Daytime 7.1.4 (Live DSP · 0 dropouts)');
 presetSelectEl.replaceChildren=originalReplaceChildren;
 // Opening Save As again while "Daytime 7.1.4" is selected must still start empty.
 element('savePresetAs').onclick();
 assert.equal(element('presetNameInput').value,'');
 // Duplicate & case-only Save As collision must reject without overwriting when confirm is cancelled.
 input('master').value='0.65';input('master').listeners.input();
 input('outputProcessing.limiter.ceiling').value='0.85';input('outputProcessing.limiter.ceiling').listeners.input();
 globalThis.confirm=()=>false;
 element('presetNameInput').value='daytime 7.1.4';
 await element('confirmSavePreset').onclick();
 assert.equal(presetStore.get('Daytime 7.1.4').config.master,1);
 assert.equal(element('savePresetInline').hidden,false);
 assert.equal(element('result').dataset.error,'true');
 globalThis.confirm=()=>true;
 // Save As with a new unique name "Late-Night Limiter" succeeds.
 element('presetNameInput').value='Late-Night Limiter';
 await element('confirmSavePreset').onclick();
 assert.equal(presetStore.has('Late-Night Limiter'),true);
 // Cancellation when dirty or rawDirty: Apply and A/B must prompt and preserve unsaved edits when cancelled.
 const activationsBeforeCancel=presetActivations;
 globalThis.confirm=()=>false;
 element('presetSelect').value='Daytime 7.1.4';element('presetSelect').listeners.change();
 await element('applyPreset').onclick();
 assert.equal(presetActivations,activationsBeforeCancel);
 assert.equal(input('master').value,'0.65');
 assert.equal(element('dirtyState').dataset.tone,'dirty');
 element('rawConfig').value='{"unsaved":true}';element('rawConfig').listeners.input();
 await element('applyPreset').onclick();
 assert.equal(presetActivations,activationsBeforeCancel);
 assert.equal(element('rawConfig').value,'{"unsaved":true}');
 globalThis.confirm=()=>true;
 // Activate "Daytime 7.1.4" then "Late-Night Limiter" -> live-applied with 0 dropouts, enables A/B Toggle.
 element('presetSelect').value='Daytime 7.1.4';element('presetSelect').listeners.change();
 assert.equal(element('applyPreset').dataset.restartRequired,'false');
 await element('applyPreset').onclick();
 assert.equal(playback.master,1);
 assert.equal(element('dirtyState').dataset.tone,'live');
 element('presetSelect').value='Late-Night Limiter';element('presetSelect').listeners.change();
 await element('applyPreset').onclick();
 assert.equal(playback.master,0.65);
 assert.equal(element('abTogglePreset').disabled,false);
 assert.ok(element('abTogglePreset').textContent.includes('Daytime 7.1.4'));
 // A/B Toggle cancellation when dirty preserves edits and does not activate.
 input('master').value='0.55';input('master').listeners.input();
 const activationsBeforeAbCancel=presetActivations;
 globalThis.confirm=()=>false;
 await element('abTogglePreset').onclick();
 assert.equal(presetActivations,activationsBeforeAbCancel);
 assert.equal(input('master').value,'0.55');
 assert.equal(element('dirtyState').dataset.tone,'dirty');
 globalThis.confirm=()=>true;
 // A/B Toggle swaps back to "Daytime 7.1.4" and then back to "Late-Night Limiter" in one click each.
 await element('abTogglePreset').onclick();
 assert.equal(playback.master,1);
 assert.ok(element('abTogglePreset').textContent.includes('Late-Night Limiter'));
 await element('abTogglePreset').onclick();
 assert.equal(playback.master,0.65);
 // Stale revision on activation returns 409 RevisionConflict without clobbering working state.
 const savedRevBeforeStale=currentRevision;
 currentRevision='external-stale-revision';
 element('presetSelect').value='Daytime 7.1.4';element('presetSelect').listeners.change();
 await element('applyPreset').onclick();
 assert.equal(element('result').dataset.error,'true');
 assert.equal(input('master').value,'0.65');
 currentRevision=savedRevBeforeStale;
 // Delayed activation must not clobber newer edits made while the request is in flight,
 // and must advance the server revision baseline so an immediate Save succeeds.
 let releaseEditGate;
 holdNextActivation=new Promise(resolve=>{releaseEditGate=resolve;});
 element('presetSelect').value='Daytime 7.1.4';element('presetSelect').listeners.change();
 const delayedEditPromise=element('applyPreset').onclick();
 input('master').value='0.42';input('master').listeners.input();
 releaseEditGate();
 await delayedEditPromise;
 assert.equal(input('master').value,'0.42');
 assert.equal(element('dirtyState').dataset.tone,'dirty');
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.master,0.42);
 assert.equal(element('dirtyState').dataset.tone,'saved');
 // An unrelated external revision change after a delayed activation must still produce 409 on Save.
 let releaseConflictGate;
 holdNextActivation=new Promise(resolve=>{releaseConflictGate=resolve;});
 element('presetSelect').value='Late-Night Limiter';element('presetSelect').listeners.change();
 const delayedConflictPromise=element('applyPreset').onclick();
 input('master').value='0.39';input('master').listeners.input();
 releaseConflictGate();
 await delayedConflictPromise;
 assert.equal(input('master').value,'0.39');
 assert.equal(element('dirtyState').dataset.tone,'dirty');
 const revAfterDelayedActivation=currentRevision;
 currentRevision='unrelated-external-revision';
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(element('result').dataset.error,'true');
 assert.equal(playback.master,0.65);
 assert.equal(input('master').value,'0.39');
 assert.equal(element('dirtyState').dataset.tone,'dirty');
 currentRevision=revAfterDelayedActivation;
 // Delayed applyLive must also preserve newer edits while advancing the server baseline so immediate Save succeeds.
 await element('reload').onclick();
 let releaseLiveEditGate;
 holdNextLiveApply=new Promise(resolve=>{releaseLiveEditGate=resolve;});
 input('master').value='0.77';input('master').listeners.input();
 const delayedLivePromise=element('saveApply').onclick();
 input('master').value='0.38';input('master').listeners.input();
 releaseLiveEditGate();
 await delayedLivePromise;
 assert.equal(playback.master,0.77);
 assert.equal(input('master').value,'0.38');
 assert.equal(element('dirtyState').dataset.tone,'dirty');
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.master,0.38);
 assert.equal(element('dirtyState').dataset.tone,'saved');
 // Delayed applyLive must not clobber the Backend tab or its revision baseline if the user switches tabs while in flight.
 let releaseLiveTabGate;
 holdNextLiveApply=new Promise(resolve=>{releaseLiveTabGate=resolve;});
 input('master').value='0.73';input('master').listeners.input();
 const delayedLiveTabPromise=element('saveApply').onclick();
 await element('backendTab').onclick();
 releaseLiveTabGate();
 await delayedLiveTabPromise;
 assert.equal(element('presetBar').hidden,true);
 assert.equal(element('saveApply').hidden,true);
 assert.ok(input('fullTiming'));
 assert.equal(input('master'),undefined);
 assert.ok(element('revisionInfo').textContent.includes('fixture-revision'));
 // Delayed activation must not clobber the Backend tab or its revision baseline if the user switches tabs while it is in flight.
 await element('playbackTab').onclick();
 let releaseTabGate;
 holdNextActivation=new Promise(resolve=>{releaseTabGate=resolve;});
 element('presetSelect').value='Late-Night Limiter';element('presetSelect').listeners.change();
 const delayedTabPromise=element('applyPreset').onclick();
 await element('backendTab').onclick();
 releaseTabGate();
 await delayedTabPromise;
 assert.equal(element('presetBar').hidden,true);
 assert.equal(element('saveApply').hidden,true);
 assert.ok(input('fullTiming'));
 assert.equal(input('master'),undefined);
 assert.ok(element('revisionInfo').textContent.includes('fixture-revision'));
 // Return to playback tab and verify single polling chain across consecutive pending activations.
 await element('playbackTab').onclick();
 presetActivateMode='pending';
 element('presetSelect').value='Daytime 7.1.4';element('presetSelect').listeners.change();
 await element('applyPreset').onclick();
 assert.equal(element('dirtyState').dataset.tone,'pending');
 assert.equal(activeTimers.size,1,'Pending activation must reuse a single polling timer');
 element('presetSelect').value='Late-Night Limiter';element('presetSelect').listeners.change();
 await element('applyPreset').onclick();
 assert.equal(element('dirtyState').dataset.tone,'pending');
 assert.equal(activeTimers.size,1,'Consecutive pending activations must not spawn additional polling chains');
 presetActivateMode='applied';
 // Overwrite selected preset updates stored config without stealing focus when inline form is closed.
 focusedElement=element('overwritePreset');
 input('master').value='0.6';input('master').listeners.input();
 await element('overwritePreset').onclick();
 assert.equal(presetStore.get('Late-Night Limiter').config.master,0.6);
 assert.equal(focusedElement,element('overwritePreset'));
 // Duplicate/case-only Import must require explicit overwrite confirmation.
 globalThis.confirm=()=>false;
 element('importPresetFile').files=[{name:'daytime 7.1.4.json',text:async()=>JSON.stringify({...playback,master:0.33})}];
 await element('importPresetFile').listeners.change({target:element('importPresetFile')});
 assert.equal(presetStore.get('Daytime 7.1.4').config.master,1);
 assert.equal(element('result').dataset.error,'true');
 globalThis.confirm=()=>true;
 element('importPresetFile').files=[{name:'daytime 7.1.4.json',text:async()=>JSON.stringify({...playback,master:0.95})}];
 await element('importPresetFile').listeners.change({target:element('importPresetFile')});
 assert.equal(presetStore.get('Daytime 7.1.4').config.master,0.95);
 // Import a structurally different preset (different driver) -> marked as requiring session restart.
 const structuralJson=JSON.stringify({...playback,driver:'asio:{other-driver}',master:0.8});
 element('importPresetFile').files=[{name:'Studio Headphone.json',text:async()=>structuralJson}];
 await element('importPresetFile').listeners.change({target:element('importPresetFile')});
 assert.equal(presetStore.has('Studio Headphone'),true);
 assert.equal(element('presetSelect').value,'Studio Headphone');
 assert.equal(element('presetSelect').children.find(o=>o.value==='Daytime 7.1.4').textContent,'Daytime 7.1.4 (Live DSP · 0 dropouts)');
 assert.equal(element('presetSelect').children.find(o=>o.value==='Studio Headphone').textContent,'Studio Headphone (Requires session restart)');
 assert.equal(element('applyPreset').dataset.restartRequired,'true');
 assert.equal(element('applyPreset').textContent,'Save for Next Session');
 assert.equal(element('presetHint').dataset.tone,'warn');
 // Live reload failure preserves dynamic {error} parameter in EN.
 presetActivateMode='failed';
 element('presetSelect').value='Daytime 7.1.4';element('presetSelect').listeners.change();
 await element('applyPreset').onclick();
 assert.equal(element('result').dataset.error,'true');
 assert.equal(element('result').textContent,'Preset saved to playback.json, but live DSP reload failed: NoDspPipelineAvailable.');
 presetActivateMode='applied';
 // Activating structural preset writes playback.json and informs user to restart via FSA.
 element('presetSelect').value='Studio Headphone';element('presetSelect').listeners.change();
 await element('applyPreset').onclick();
 assert.equal(playback.driver,'asio:{other-driver}');
 assert.equal(element('dirtyState').dataset.tone,'warn');
 assert.ok(element('result').textContent.includes('FSA'));
 // Export & Delete preset.
 await element('exportPreset').onclick();
 assert.equal(element('result').dataset.error,'false');
 await element('deletePreset').onclick();
 assert.equal(presetStore.has('Studio Headphone'),false);
 // Backend tab hides Preset Switcher Bar.
 await element('backendTab').onclick();
 assert.equal(element('presetBar').hidden,true);
 // Verify Chinese (zh) language setting across configuration form and Preset Switcher Bar.
 setLanguage('zh');
 playback={renderer:'roar',mode:'olr',outputBackend:'asio',outputLayout:'7.1.4',bridgeDll:'D:/bridge.dll',asioDll:'D:/asio.dll',rendererDll:'D:/lira.dll',driver:'asio:{fixture}',channelOrder:'olr',sampleRate:48000,master:1,positionMapping:{mode:'scaled',reference:1},outputProcessing:{bypass:false,trim:Array(12).fill(1),delayFrames:Array(12).fill(0),limiter:{enabled:true,ceiling:0.99,releaseMs:50,lookaheadFrames:48}},routing:{physicalChannels:Array.from({length:12},(_,i)=>i)}};
 currentRevision='fixture-zh-base';activeConfigurationRevision=currentRevision;pendingConfigurationRevision=null;dspReloadError=null;
 await element('playbackTab').onclick();
 assert.ok(preview().textContent.startsWith('声道排列：L → R → C → LFE'));
 assert.ok(preview().textContent.includes('L → 第 1 路'));
 input('master').value='0.85';input('master').listeners.input();
 assert.equal(element('dirtyState').textContent,'有未保存修改');
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(element('dirtyState').textContent,'已保存，未自动应用');
 // Re-import structural preset under zh and verify parameterized option labels, buttons, hints, A/B target, and status messages.
 element('importPresetFile').files=[{name:'Studio Headphone.json',text:async()=>structuralJson}];
 await element('importPresetFile').listeners.change({target:element('importPresetFile')});
 assert.equal(element('result').textContent,'预设已导入并保存。');
 assert.equal(element('presetSelect').children.find(o=>o.value==='Daytime 7.1.4').textContent,'Daytime 7.1.4（实时 DSP · 0 丢帧）');
 assert.equal(element('presetSelect').children.find(o=>o.value==='Studio Headphone').textContent,'Studio Headphone（需重启会话）');
 assert.equal(element('applyPreset').textContent,'保存供下次会话');
 assert.equal(element('presetHint').textContent,'所选预设包含结构性变更，将保存至 playback.json 供下次会话通过 FSA 重启生效。');
 element('presetSelect').value='Daytime 7.1.4';element('presetSelect').listeners.change();
 assert.equal(element('applyPreset').textContent,'应用预设');
 assert.equal(element('presetHint').textContent,'所选预设与当前运行会话兼容，可实时切换且不中断音频。');
 await element('applyPreset').onclick();
 assert.equal(element('dirtyState').textContent,'已实时应用到当前会话（0 丢帧）');
 assert.equal(element('result').textContent,'预设已实时应用到当前会话（0 丢帧）。');
 element('presetSelect').value='Late-Night Limiter';element('presetSelect').listeners.change();
 await element('applyPreset').onclick();
 assert.equal(element('abTogglePreset').textContent,'A/B 切换 (Daytime 7.1.4)');
 // Confirm prompt and live-reload failure preserve Chinese copy and dynamic {error} parameter.
 let lastConfirmPrompt='';
 globalThis.confirm=msg=>{lastConfirmPrompt=msg;return false;};
 input('master').value='0.52';input('master').listeners.input();
 await element('abTogglePreset').onclick();
 assert.equal(lastConfirmPrompt,'放弃未保存的修改并应用所选预设？');
 globalThis.confirm=()=>true;
 presetActivateMode='failed';
 await element('abTogglePreset').onclick();
 assert.equal(element('result').dataset.error,'true');
 assert.equal(element('result').textContent,'预设已保存至 playback.json，但实时 DSP 应用失败：NoDspPipelineAvailable。');
 presetActivateMode='applied';
 element('presetSelect').value='Studio Headphone';element('presetSelect').listeners.change();
 await element('applyPreset').onclick();
 assert.equal(element('dirtyState').textContent,'预设已保存，需通过 FSA 重启会话生效');
 assert.equal(element('result').textContent,'所选预设包含结构性变更，已保存至 playback.json，请通过 FSA 重启会话后生效。');

 // WASAPI live calibration & native endpoint picker (EN + ZH).
 setLanguage('en');
 const speakerId='{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}';
 const cableId='{0.0.0.00000000}.{aae198db-ab16-4130-aa7d-095c64105833}';
 const usbDacId='{0.0.0.00000000}.{33333333-4444-5555-6666-777777777777}';
 const disconnectedId='{0.0.0.00000000}.{99999999-8888-7777-6666-555555555555}';
 sessionState='stopped';
 await nextPoll();
 sessionState='running';
 playback={
  renderer:'roar',mode:'olr',outputBackend:'wasapi',outputLayout:'7.1.4',sourcePolicy:'fixed',sourceStream:0,
  bridgeDll:'D:/bridge.dll',rendererDll:'D:/lira.dll',sampleRate:48000,master:1,drainTimeoutMs:200,
  mediaFoundation:{enabled:false},positionMapping:{mode:'scaled',reference:1},
  recording:{rawStreamStats:false,pcm:false,telemetrySnapshots:false},
  wasapi:{dllPath:'D:/NSP.WasapiOutput.dll',endpointId:speakerId,mode:'shared',periodFrames:480},
  lsac:{enabled:true,filterFile:'D:/filters/notebook.nbf',gain:1,trim:[1,1],delayFrames:[0,0],limiter:{enabled:true,ceiling:0.99,releaseMs:50,lookaheadFrames:48},virtualBass:{enabled:false,amount:0.18,highpassHz:130}},
  pcmCapture:{enabled:true,inputEndpointId:cableId,sourcePid:0,captureDll:'D:/capture.dll',ingressDll:'D:/ingress.dll'}
 };
 currentRevision='wasapi-live-base';activeConfigurationRevision=currentRevision;pendingConfigurationRevision=null;dspReloadError=null;
 await nextPoll();
 await element('playbackTab').onclick();
 const endpointSelect=path=>element('fields').querySelectorAll('select').find(s=>s.dataset.endpointSelect===path);
 const endpointRefresh=path=>element('fields').querySelectorAll('button').find(b=>b.dataset.endpointRefresh===path);
 const endpointWarning=path=>input(path)?.parentElement?.querySelector('.field-warning');
 assert.equal(endpointSelect('wasapi.endpointId').value,speakerId);
 assert.equal(endpointSelect('wasapi.endpointId').children.find(o=>o.value===speakerId).textContent,'Speakers (Realtek High Definition Audio) — Default');
 assert.equal(input('wasapi.endpointId').hidden,true);
 // Live WASAPI calibration edits keep Save & Apply Live enabled and apply via POST /api/web/dsp/apply.
 input('lsac.trim.0').value='0.85';input('lsac.trim.0').listeners.input();
 input('lsac.delayFrames.0').value='12';input('lsac.delayFrames.0').listeners.input();
 assert.equal(input('lsac.trim.0').dataset.modified,'true');
 assert.equal(input('lsac.delayFrames.0').dataset.modified,'true');
 assert.equal(element('saveApply').dataset.structural,'false');
 assert.equal(element('saveApply').disabled,false);
 const liveAppliesBeforeWasapi=liveApplies;
 await element('saveApply').onclick();
 assert.equal(liveApplies,liveAppliesBeforeWasapi+1);
 assert.deepEqual(playback.lsac.trim,[0.85,1]);
 assert.deepEqual(playback.lsac.delayFrames,[12,0]);
 assert.equal(input('lsac.trim.0').dataset.modified,undefined);
 // Structural WASAPI edits disable Save & Apply Live while session is running.
 endpointSelect('wasapi.endpointId').value=usbDacId;endpointSelect('wasapi.endpointId').listeners.change();
 assert.equal(input('wasapi.endpointId').value,usbDacId);
 assert.equal(element('saveApply').dataset.structural,'true');
 assert.equal(element('saveApply').disabled,true);
 // Revert endpoint and verify Refresh updates device list without clobbering dirty edits.
 endpointSelect('wasapi.endpointId').value=speakerId;endpointSelect('wasapi.endpointId').listeners.change();
 input('lsac.trim.1').value='0.91';input('lsac.trim.1').listeners.input();
 assert.equal(element('dirtyState').textContent,'Unsaved changes');
 const prevFetchCount=endpointsFetchCount;
 const addedId='{0.0.0.00000000}.{44444444-5555-6666-7777-888888888888}';
 mockEndpoints.push({id:addedId,name:'Studio Monitor DAC',isDefault:false});
 await endpointRefresh('wasapi.endpointId').onclick();
 assert.equal(endpointsFetchCount,prevFetchCount+1);
 assert.ok(endpointSelect('wasapi.endpointId').children.some(o=>o.value===addedId&&o.textContent==='Studio Monitor DAC'));
 assert.equal(input('lsac.trim.1').value,'0.91');
 assert.equal(element('dirtyState').textContent,'Unsaved changes');
 // PCM capture picker disables option matching WASAPI output and warns on collision.
 const pcmSelect=endpointSelect('pcmCapture.inputEndpointId');
 const pcmSpeakerOpt=pcmSelect.children.find(o=>o.value===speakerId);
 assert.equal(pcmSpeakerOpt.disabled,true);
 assert.ok(pcmSpeakerOpt.textContent.includes('In use by WASAPI output'));
 assert.equal(endpointWarning('pcmCapture.inputEndpointId').hidden,true);
 // Switch PCM to Custom ID and enter the colliding WASAPI endpoint ID -> shows inline warning.
 pcmSelect.value='__custom__';pcmSelect.listeners.change();
 assert.equal(input('pcmCapture.inputEndpointId').hidden,false);
 input('pcmCapture.inputEndpointId').value=speakerId;input('pcmCapture.inputEndpointId').listeners.input();
 assert.equal(endpointWarning('pcmCapture.inputEndpointId').hidden,false);
 assert.ok(endpointWarning('pcmCapture.inputEndpointId').textContent.includes('WASAPI output'));
 // Disconnected saved endpoint ID is preserved in dropdown.
 playback.wasapi.endpointId=disconnectedId;
 playback.pcmCapture.inputEndpointId=cableId;
 await element('reload').onclick();
 assert.equal(endpointSelect('wasapi.endpointId').value,disconnectedId);
 assert.ok(endpointSelect('wasapi.endpointId').children.find(o=>o.value===disconnectedId).textContent.includes('Saved / disconnected'));
 assert.equal(input('wasapi.endpointId').hidden,true);
 // Empty endpoint list falls back cleanly to Custom ID input with guidance.
 const savedMockEndpoints=structuredClone(mockEndpoints);
 mockEndpoints=[];
 playback.wasapi.endpointId='';
 await element('reload').onclick();
 await endpointRefresh('wasapi.endpointId').onclick();
 assert.equal(endpointSelect('wasapi.endpointId').value,'__custom__');
 assert.equal(input('wasapi.endpointId').hidden,false);
 assert.equal(endpointWarning('wasapi.endpointId').hidden,false);
 // Chinese (zh) localization for endpoint picker badges and collision warning.
 mockEndpoints=savedMockEndpoints;
 setLanguage('zh');
 playback.wasapi.endpointId=speakerId;
 playback.pcmCapture.inputEndpointId=speakerId;
 await element('reload').onclick();
 await endpointRefresh('wasapi.endpointId').onclick();
 assert.equal(endpointSelect('wasapi.endpointId').children.find(o=>o.value===speakerId).textContent,'Speakers (Realtek High Definition Audio) — 默认');
 assert.equal(endpointWarning('pcmCapture.inputEndpointId').hidden,false);
 assert.ok(endpointWarning('pcmCapture.inputEndpointId').textContent.includes('WASAPI'));
 // Parametric EQ live-apply UI: scope switching, band add/edit/delete, REW/APO import, live apply, and preset preservation.
 setLanguage('en');
 sessionState='stopped';
 await nextPoll();
 playback={
  renderer:'roar',mode:'olr',outputBackend:'asio',outputLayout:'7.1.4',sourcePolicy:'fixed',sourceStream:0,
  bridgeDll:'D:/bridge.dll',asioDll:'D:/asio.dll',rendererDll:'D:/lira.dll',driver:'asio:{fixture}',
  bufferFrames:256,clockSync:false,prebufferFrames:512,drainTimeoutMs:200,master:1,
  mediaFoundation:{enabled:false},positionMapping:{mode:'scaled',reference:1},
  recording:{rawStreamStats:false,pcm:false,telemetrySnapshots:false}
 };
 sessionState='running';
 currentRevision='eq-live-base';activeConfigurationRevision=currentRevision;pendingConfigurationRevision=null;dspReloadError=null;
 await nextPoll();
 await element('reload').onclick();
 const eqToggle=()=>element('fields').querySelectorAll('button').find(b=>b.dataset.eqToggle==='true');
 const eqPreamp=()=>element('fields').querySelectorAll('input').find(i=>i.dataset.eqPreamp==='true');
 const eqAdd=()=>element('fields').querySelectorAll('button').find(b=>b.dataset.eqAddBand==='true');
 const eqImport=()=>element('fields').querySelectorAll('input').find(i=>i.id==='eqImportFile');
 const eqScopeBtn=scope=>element('fields').querySelectorAll('button').find(b=>b.dataset.eqScope===scope);
 assert.ok(eqToggle()&&eqPreamp()&&eqAdd()&&eqImport(),'Parametric EQ controls render');
 assert.equal(eqToggle().attrs['aria-checked'],'false');
 assert.ok(eqScopeBtn('Global')&&eqScopeBtn('L')&&eqScopeBtn('R'),'Global and channel scope pills render');
 // Toggle EQ enabled, set preamp, add a Global band.
 eqToggle().listeners.click();
 assert.equal(eqToggle().attrs['aria-checked'],'true');
 eqPreamp().value='-2.5';eqPreamp().listeners.input();
 eqAdd().listeners.click();
 assert.equal(element('fields').querySelectorAll('input').filter(i=>i.dataset.eqProp==='frequencyHz').length,1);
 // Switch scope to L and import REW / Equalizer APO text.
 eqScopeBtn('L').listeners.click();
 assert.equal(eqScopeBtn('L').attrs['aria-pressed'],'true');
 eqImport().files=[{text:async()=>'Preamp: -3.5 dB\nFilter 1: ON PK Fc 63 Hz Gain -6.2 dB Q 4.5\nFilter 2: ON HS Fc 8000 Hz Gain -1.5 dB Q 0.71\n'}];
 await eqImport().listeners.change();
 const eqFreqInputs=element('fields').querySelectorAll('input').filter(i=>i.dataset.eqProp==='frequencyHz');
 assert.equal(eqFreqInputs.length,2,'Imported 2 bands into L scope');
 assert.equal(eqFreqInputs[0].value,'63');
 assert.equal(eqFreqInputs[1].value,'8000');
 assert.equal(eqPreamp().value,'-3.5');
 assert.equal(element('saveApply').dataset.structural,'false','EQ edits are live-reloadable without restart');
 assert.equal(element('saveApply').disabled,false);
 const liveAppliesBeforeEq=liveApplies;
 await element('saveApply').onclick();
 assert.equal(liveApplies,liveAppliesBeforeEq+1,'Save & Apply Live posts EQ via /api/web/dsp/apply');
 assert.equal(playback.outputProcessing.eq.enabled,true);
 assert.equal(playback.outputProcessing.eq.preampDb,-3.5);
 assert.equal(playback.outputProcessing.eq.globalBands.length,1);
 assert.equal(playback.outputProcessing.eq.channelBands.L.length,2);
 // Save EQ preset, disable EQ, then activate EQ preset (A/B) and confirm EQ is preserved.
 element('savePresetAs').onclick();
 element('presetNameInput').value='RoomEQ';
 await element('confirmSavePreset').onclick();
 assert.equal(presetStore.get('RoomEQ').config.outputProcessing.eq.channelBands.L.length,2);
 eqToggle().listeners.click();
 await element('saveApply').onclick();
 assert.equal(playback.outputProcessing.eq.enabled,false);
 element('presetSelect').value='RoomEQ';element('presetSelect').listeners.change();
 await element('applyPreset').onclick();
 assert.equal(playback.outputProcessing.eq.enabled,true,'Preset activation restores EQ enabled state');
 assert.equal(playback.outputProcessing.eq.preampDb,-3.5,'Preset activation restores EQ preampDb');
 assert.equal(playback.outputProcessing.eq.channelBands.L.length,2,'Preset activation restores per-channel EQ bands');
 // Regression: explicit Channel: L / Channel: R import while on Global scope must preserve L and R scopes without clobbering Global.
 eqScopeBtn('Global').listeners.click();
 assert.equal(eqScopeBtn('Global').attrs['aria-pressed'],'true');
 eqImport().files=[{text:async()=>'Channel: L\nFilter 1: ON PK Fc 200 Hz Gain -4 dB Q 1\nChannel: R\nFilter 2: ON PK Fc 400 Hz Gain 3 dB Q 1\n'}];
 await eqImport().listeners.change();
 assert.equal(element('result').dataset.error,'false');
 await element('saveApply').onclick();
 assert.equal(playback.outputProcessing.eq.globalBands.length,1,'Global bands preserved when importing explicit L/R channel scopes');
 assert.deepEqual(playback.outputProcessing.eq.channelBands.L,[{enabled:true,type:'PK',frequencyHz:200,gainDb:-4,q:1}]);
 assert.deepEqual(playback.outputProcessing.eq.channelBands.R,[{enabled:true,type:'PK',frequencyHz:400,gainDb:3,q:1}]);
 // Regression: unsupported directives and malformed numeric tokens reject before mutating existing EQ state.
 const eqBeforeRejectedImport=structuredClone(playback.outputProcessing.eq);
 eqImport().files=[{text:async()=>'Include: extra.txt\nFilter 1: ON PK Fc 250 Hz Gain -2 dB Q 1\n'}];
 await eqImport().listeners.change();
 assert.equal(element('result').dataset.error,'true','Unsupported directive is rejected');
 eqImport().files=[{text:async()=>'Filter 1: ON PK Fc 1,000 Hz Gain -4 dB Q 1\n'}];
 await eqImport().listeners.change();
 assert.equal(element('result').dataset.error,'true','Malformed 1,000 Hz token is rejected without becoming 10 Hz');
 assert.ok(element('result').textContent.includes('1'),'Rejected malformed import reports skipped count');
 // Confirm existing EQ settings were not mutated by either rejected import.
 assert.equal(element('dirtyState').dataset.tone,'live','Rejected imports do not mark form dirty');
 assert.deepEqual(playback.outputProcessing.eq,eqBeforeRejectedImport);
 // Regression: partial import with skipped and truncated filters reports both counts.
 eqScopeBtn('Global').listeners.click();
 const partialWithOverflow=[
  'Filter 1: ON PK Fc 1,000 Hz Gain -4 dB Q 1',
  ...Array.from({length:18},(_,i)=>`Filter ${i+2}: ON PK Fc ${100+i*100} Hz Gain -1 dB Q 2`)
 ].join('\n');
 eqImport().files=[{text:async()=>partialWithOverflow}];
 await eqImport().listeners.change();
 assert.equal(element('result').dataset.error,'false');
 assert.ok(element('result').textContent.includes('1 skipped')&&element('result').textContent.includes('2 truncated'),`Expected skipped and truncated counts in result: ${element('result').textContent}`);
 // Regression: stacked global Preamp directives sum in dB, omitted-Q NO notch defaults to Q=30, and out-of-range cumulative Preamp rejects cleanly.
 eqScopeBtn('Global').listeners.click();
 eqImport().files=[{text:async()=>'Preamp: -4.0 dB\nPreamp: -2.5 dB\nFilter 1: ON NO Fc 60 Hz\n'}];
 await eqImport().listeners.change();
 assert.equal(element('result').dataset.error,'false','Stacked global Preamp + omitted-Q NO import succeeds');
 assert.equal(eqPreamp().value,'-6.5','Stacked global Preamp displays summed -6.5 dB');
 const importedNotchQInputs=element('fields').querySelectorAll('input').filter(i=>i.dataset.eqProp==='q');
 assert.equal(importedNotchQInputs.length,1,'Imported 1 notch band into Global scope');
 assert.equal(importedNotchQInputs[0].value,'30','Omitted-Q NO filter defaults to Q=30 in UI');
 await element('saveApply').onclick();
 assert.equal(playback.outputProcessing.eq.preampDb,-6.5,'Saved EQ preampDb preserves summed -6.5 dB');
 assert.deepEqual(playback.outputProcessing.eq.globalBands,[{enabled:true,type:'NO',frequencyHz:60,gainDb:0,q:30}]);
 const eqBeforePreampOverflow=structuredClone(playback.outputProcessing.eq);
 eqImport().files=[{text:async()=>'Preamp: -15 dB\nPreamp: -12 dB\nFilter 1: ON NO Fc 60 Hz\n'}];
 await eqImport().listeners.change();
 assert.equal(element('result').dataset.error,'true','Out-of-range cumulative Preamp is rejected');
 assert.equal(element('dirtyState').dataset.tone,'live','Rejected cumulative Preamp import does not mark form dirty');
 assert.deepEqual(playback.outputProcessing.eq,eqBeforePreampOverflow);
 // Regression: blank EQ numeric fields must show invalid state and prevent Save and Save & Apply Live instead of silently submitting stale values.
 playback={
  renderer:'roar',mode:'olr',outputBackend:'asio',outputLayout:'7.1.4',sourcePolicy:'fixed',sourceStream:0,
  bridgeDll:'D:/bridge.dll',asioDll:'D:/asio.dll',rendererDll:'D:/lira.dll',driver:'asio:{fixture}',
  sampleRate:48000,bufferFrames:256,clockSync:false,prebufferFrames:512,drainTimeoutMs:200,master:1,
  mediaFoundation:{enabled:false},positionMapping:{mode:'scaled',reference:1},
  recording:{rawStreamStats:false,pcm:false,telemetrySnapshots:false},
  outputProcessing:{eq:{enabled:true,preampDb:-3.5,globalBands:[{enabled:true,type:'PK',frequencyHz:63,gainDb:-6.2,q:4.5}],channelBands:{}}}
 };
 currentRevision='eq-blank-validation-base';activeConfigurationRevision=currentRevision;pendingConfigurationRevision=null;dspReloadError=null;
 await nextPoll();
 await element('reload').onclick();
 eqScopeBtn('Global').listeners.click();
 const blankEqFreqInputs=element('fields').querySelectorAll('input').filter(i=>i.dataset.eqProp==='frequencyHz');
 assert.equal(blankEqFreqInputs[0].value,'63');
 assert.equal(eqPreamp().value,'-3.5');
 blankEqFreqInputs[0].value='';blankEqFreqInputs[0].listeners.input();
 eqPreamp().value='';eqPreamp().listeners.input();
 assert.equal(blankEqFreqInputs[0].attrs['aria-invalid'],'true','Cleared EQ frequency input shows aria-invalid');
 assert.equal(eqPreamp().attrs['aria-invalid'],'true','Cleared EQ preamp input shows aria-invalid');
 const savesBeforeBlank=saves;
 const liveAppliesBeforeBlank=liveApplies;
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(saves,savesBeforeBlank,'Save is prevented when EQ numeric fields are blank');
 assert.equal(element('result').dataset.error,'true','Save reports validation error for blank EQ numeric fields');
 assert.equal(eqPreamp().attrs['aria-invalid'],'true','Preamp remains aria-invalid after rejected Save');
 assert.equal(blankEqFreqInputs[0].attrs['aria-invalid'],'true','Band frequency remains aria-invalid after rejected Save');
 await element('saveApply').onclick();
 assert.equal(liveApplies,liveAppliesBeforeBlank,'Save & Apply Live is prevented when EQ numeric fields are blank');
 assert.equal(element('result').dataset.error,'true','Save & Apply Live reports validation error for blank EQ numeric fields');
 assert.equal(playback.outputProcessing.eq.preampDb,-3.5);
 assert.equal(playback.outputProcessing.eq.globalBands[0].frequencyHz,63);
 // Restoring valid numbers clears invalid state and allows Save & Apply Live.
 eqPreamp().value='-2.0';eqPreamp().listeners.input();
 blankEqFreqInputs[0].value='80';blankEqFreqInputs[0].listeners.input();
 assert.equal(eqPreamp().attrs['aria-invalid'],undefined);
 assert.equal(blankEqFreqInputs[0].attrs['aria-invalid'],undefined);
 await element('saveApply').onclick();
 assert.equal(liveApplies,liveAppliesBeforeBlank+1,'Save & Apply Live succeeds after restoring valid EQ numbers');
 assert.equal(playback.outputProcessing.eq.preampDb,-2.0);
 assert.equal(playback.outputProcessing.eq.globalBands[0].frequencyHz,80);
 // Regression: 96 kHz ASIO device still plots EQ response at the fixed 48 kHz DSP sample rate (15 kHz LP Q=0.7 -> -16.01 dB at 20 kHz, y=212.0, not -7.27 dB / y~161.5).
 playback={
  renderer:'roar',mode:'olr',outputBackend:'asio',outputLayout:'7.1.4',sourcePolicy:'fixed',sourceStream:0,
  bridgeDll:'D:/bridge.dll',asioDll:'D:/asio.dll',rendererDll:'D:/lira.dll',driver:'asio:{fixture}',
  sampleRate:96000,bufferFrames:256,clockSync:false,prebufferFrames:512,drainTimeoutMs:200,master:1,
  mediaFoundation:{enabled:false},positionMapping:{mode:'scaled',reference:1},
  recording:{rawStreamStats:false,pcm:false,telemetrySnapshots:false},
  outputProcessing:{eq:{enabled:true,preampDb:0,globalBands:[{enabled:true,type:'LP',frequencyHz:15000,gainDb:0,q:0.7}],channelBands:{}}}
 };
 currentRevision='eq-96k-dsp-rate-base';activeConfigurationRevision=currentRevision;pendingConfigurationRevision=null;dspReloadError=null;
 await nextPoll();
 await element('reload').onclick();
 const eqSvg=element('fields').querySelector('svg');
 assert.ok(eqSvg,'EQ SVG graph renders for 96 kHz ASIO device');
 const curvePath=eqSvg.querySelectorAll('path').find(p=>p.attrs.fill==='none');
 assert.ok(curvePath,'EQ composite curve path renders');
 const curveSegments=curvePath.attrs.d.trim().split(/\s+/);
 const lastCoord=curveSegments[curveSegments.length-1];
 const [lastX,lastY]=lastCoord.split(',').map(Number);
 assert.equal(lastX,900,'Last curve point is at 20 kHz right edge (x=900)');
 assert.equal(lastY,212,'20 kHz magnitude for 15 kHz LP Q=0.7 on 96 kHz ASIO device plots at 48 kHz DSP rate (-16.01 dB clamped to y=212, not 96 kHz y~161.5)');
 // Regression: manual and automatic EQ scope switches must preserve unsaved form drafts (e.g. master) and block leaving a scope with a blank EQ field instead of silently reverting it.
 playback={
  renderer:'roar',mode:'olr',outputBackend:'asio',outputLayout:'7.1.4',sourcePolicy:'fixed',sourceStream:0,
  bridgeDll:'D:/bridge.dll',asioDll:'D:/asio.dll',rendererDll:'D:/lira.dll',driver:'asio:{fixture}',
  sampleRate:48000,bufferFrames:256,clockSync:false,prebufferFrames:512,drainTimeoutMs:200,master:1,
  mediaFoundation:{enabled:false},positionMapping:{mode:'scaled',reference:1},
  recording:{rawStreamStats:false,pcm:false,telemetrySnapshots:false},
  outputProcessing:{eq:{enabled:true,preampDb:-3.5,globalBands:[],channelBands:{L:[{enabled:true,type:'PK',frequencyHz:63,gainDb:-6.2,q:4.5}]}}}
 };
 currentRevision='eq-scope-draft-base';activeConfigurationRevision=currentRevision;pendingConfigurationRevision=null;dspReloadError=null;
 await nextPoll();
 await element('reload').onclick();
 eqScopeBtn('L').listeners.click();
 assert.equal(eqScopeBtn('L').attrs['aria-pressed'],'true');
 // Path 1: edit master to 0.734, fire input + change, then manually switch scope L -> R.
 input('master').value='0.734';
 input('master').listeners.input();
 input('master').listeners.change();
 eqScopeBtn('R').listeners.click();
 assert.equal(eqScopeBtn('R').attrs['aria-pressed'],'true','Manual scope switch activates R');
 assert.equal(input('master').value,'0.734','Manual EQ scope switch preserves unsaved master draft');
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.master,0.734,'Save after manual EQ scope switch writes 0.734 instead of reverting to 1');
 // Path 2: reset master to 1 on server, edit master to 0.734, then import Channel: R while on L (automatic scope switch).
 playback.master=1;
 currentRevision='eq-scope-auto-import-base';activeConfigurationRevision=currentRevision;pendingConfigurationRevision=null;dspReloadError=null;
 await nextPoll();
 await element('reload').onclick();
 eqScopeBtn('L').listeners.click();
 input('master').value='0.734';
 input('master').listeners.input();
 input('master').listeners.change();
 eqImport().files=[{text:async()=>'Channel: R\nFilter 1: ON PK Fc 400 Hz Gain 3 dB Q 1\n'}];
 await eqImport().listeners.change();
 assert.equal(element('result').dataset.error,'false');
 assert.equal(eqScopeBtn('R').attrs['aria-pressed'],'true','Automatic Channel: R import switches active scope to R');
 assert.equal(input('master').value,'0.734','Automatic EQ scope switch on import preserves unsaved master draft');
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(playback.master,0.734,'Save after automatic Channel: R import writes 0.734 instead of reverting to 1');
 assert.deepEqual(playback.outputProcessing.eq.channelBands.R,[{enabled:true,type:'PK',frequencyHz:400,gainDb:3,q:1}]);
 // Path 3: blank EQ band field on R must not silently revert to 400 when attempting R -> L (manual or automatic import).
 const rFreqInputs=element('fields').querySelectorAll('input').filter(i=>i.dataset.eqProp==='frequencyHz');
 assert.equal(rFreqInputs.length,1);
 assert.equal(rFreqInputs[0].value,'400');
 rFreqInputs[0].value='';
 rFreqInputs[0].listeners.input();
 assert.equal(rFreqInputs[0].attrs['aria-invalid'],'true');
 eqScopeBtn('L').listeners.click();
 assert.equal(eqScopeBtn('R').attrs['aria-pressed'],'true','Manual R -> L is blocked while R has a blank EQ field');
 assert.equal(eqScopeBtn('L').attrs['aria-pressed'],'false');
 assert.equal(element('result').dataset.error,'true');
 assert.equal(element('fields').querySelectorAll('input').filter(i=>i.dataset.eqProp==='frequencyHz')[0].value,'','Blank EQ field on R is preserved instead of reverting to 400');
 // Automatic import targeting L while R has a blank field is also blocked before mutating L.
 eqImport().files=[{text:async()=>'Channel: L\nFilter 1: ON PK Fc 250 Hz Gain -2 dB Q 1\n'}];
 await eqImport().listeners.change();
 assert.equal(eqScopeBtn('R').attrs['aria-pressed'],'true','Automatic Channel: L import does not leave R while R has a blank EQ field');
 assert.equal(element('result').dataset.error,'true');
 assert.equal(element('fields').querySelectorAll('input').filter(i=>i.dataset.eqProp==='frequencyHz')[0].value,'');
 assert.equal(playback.outputProcessing.eq.channelBands.L[0].frequencyHz,63);
 // Restoring a valid value on R allows switching R -> L cleanly.
 rFreqInputs[0].value='420';
 rFreqInputs[0].listeners.input();
 eqScopeBtn('L').listeners.click();
 assert.equal(eqScopeBtn('L').attrs['aria-pressed'],'true','R -> L succeeds after restoring valid frequency on R');
 assert.equal(element('fields').querySelectorAll('input').filter(i=>i.dataset.eqProp==='frequencyHz')[0].value,'63');
 // Regression: an invalid EQ field and an invalid calibration value together must both stay invalid and block Save / Save & Apply Live until both are fixed.
 unitToggle('gain','db').onclick();
 unitToggle('delay','ms').onclick();
 assert.equal(unitToggle('gain','db').attrs['aria-pressed'],'true');
 assert.equal(unitToggle('delay','ms').attrs['aria-pressed'],'true');
 const combinedEqFreq=element('fields').querySelectorAll('input').filter(i=>i.dataset.eqProp==='frequencyHz')[0];
 const combinedDelay=input('outputProcessing.delayFrames.0');
 combinedDelay.value='1100';combinedDelay.listeners.input();
 combinedEqFreq.value='';combinedEqFreq.listeners.input();
 const savesBeforeCombined=saves;
 const liveAppliesBeforeCombined=liveApplies;
 await element('configForm').listeners.submit({preventDefault(){}});
 assert.equal(saves,savesBeforeCombined,'Save is blocked when both a calibration value and an EQ field are invalid');
 assert.equal(element('result').dataset.error,'true');
 assert.equal(combinedDelay.attrs['aria-invalid'],'true','Invalid calibration delay remains aria-invalid when submitted with an invalid EQ field');
 assert.equal(combinedEqFreq.attrs['aria-invalid'],'true','Invalid EQ frequency remains aria-invalid when submitted with an invalid calibration value');
 await element('saveApply').onclick();
 assert.equal(liveApplies,liveAppliesBeforeCombined,'Save & Apply Live is blocked when both a calibration value and an EQ field are invalid');
 assert.equal(combinedDelay.attrs['aria-invalid'],'true');
 assert.equal(combinedEqFreq.attrs['aria-invalid'],'true');
 // Fixing only the calibration value still blocks Save & Apply Live while the EQ field is invalid.
 combinedDelay.value='2';combinedDelay.listeners.input();
 await element('saveApply').onclick();
 assert.equal(liveApplies,liveAppliesBeforeCombined,'Save & Apply Live remains blocked until the invalid EQ field is also fixed');
 assert.equal(combinedEqFreq.attrs['aria-invalid'],'true');
 // Re-breaking the calibration value and fixing only the EQ field still blocks Save & Apply Live.
 combinedDelay.value='1100';combinedDelay.listeners.input();
 combinedEqFreq.value='90';combinedEqFreq.listeners.input();
 await element('saveApply').onclick();
 assert.equal(liveApplies,liveAppliesBeforeCombined,'Save & Apply Live remains blocked until the invalid calibration value is also fixed');
 assert.equal(combinedDelay.attrs['aria-invalid'],'true');
 // Fixing both persists the converted calibration delay (2 ms -> 96 frames) and updated EQ frequency (90 Hz).
 combinedDelay.value='2';combinedDelay.listeners.input();
 await element('saveApply').onclick();
 assert.equal(liveApplies,liveAppliesBeforeCombined+1,'Save & Apply Live succeeds once both calibration and EQ fields are valid');
 assert.equal(playback.outputProcessing.delayFrames[0],96);
 assert.equal(playback.outputProcessing.eq.channelBands.L[0].frequencyHz,90);
 console.log('PASS configuration page renders progressive disclosure, ASIO driver names, WASAPI endpoint picker, live WASAPI calibration, runtime summary, structured errors, live DSP, preset switcher bar, backend tab, and EN/ZH localization');
}finally{setLanguage('en');for(const [key,value]of Object.entries(prior))globalThis[key]=value;}

// Offline non-JSON 404 bootstrap recovery contract (e.g. serve.py without Web API Host) in both en and zh.
for(const expected of [
 {locale:'en',hostOffline:'Web API Host offline',retryLabel:'Retry connection'},
 {locale:'zh',hostOffline:'Web API Host 离线',retryLabel:'重试连接'},
]){
 const previousLanguage=getLanguage();
 setLanguage(expected.locale);
 const offlineElements=new Map();
 const offlineEl=id=>{if(!offlineElements.has(id))offlineElements.set(id,new Element());return offlineElements.get(id);};
 offlineEl('configForm').append(offlineEl('fields'));
 offlineEl('runtime').textContent='Reading';
 let offlineHostUp=false;
 let offlineNextPoll=null;
 let statusPolls=0;
 globalThis.document={getElementById:offlineEl,createElement:tag=>new Element(tag),hidden:false};
 globalThis.window={addEventListener(){}};
 globalThis.confirm=()=>true;
 globalThis.setTimeout=fn=>{offlineNextPoll=fn;return 0;};
 globalThis.clearTimeout=()=>{};
 globalThis.fetch=async(url)=>{
  if(!offlineHostUp){
   return {
    ok:false,
    status:404,
    headers:{get:name=>name.toLowerCase()==='content-type'?'text/html; charset=utf-8':null},
    json:async()=>{throw new SyntaxError('Unexpected token <');},
   };
  }
  const jsonHeaders={get:name=>name.toLowerCase()==='content-type'?'application/json; charset=utf-8':null};
  if(url.endsWith('/bootstrap'))return {ok:true,status:200,headers:jsonHeaders,json:async()=>({token:'recovered-token'})};
  if(url.endsWith('/drivers'))return {ok:true,status:200,headers:jsonHeaders,json:async()=>({drivers:[{name:'Recovered driver',driver:'asio:{recovered}'}]})};
  if(url.endsWith('/endpoints'))return {ok:true,status:200,headers:jsonHeaders,json:async()=>({endpoints:[]})};
  if(url.endsWith('/config/playback'))return {ok:true,status:200,headers:jsonHeaders,json:async()=>({id:'playback',exists:true,path:'D:/fixture.json',revision:'rev-1',config:structuredClone(playback),formDefaults})};
  if(url.endsWith('/presets'))return {ok:true,status:200,headers:jsonHeaders,json:async()=>({presets:[]})};
  if(url.endsWith('/status')){statusPolls++;return {ok:true,status:200,headers:jsonHeaders,json:async()=>({fsa:{known:true,stale:false,message:'ok',endpoint:'ep'},backend:null})};}
  throw Error('Unexpected offline-recovery API '+url);
 };
 try{
  await import(new URL('./configuration.js',import.meta.url).href+`?offline-fixture=${expected.locale}-${Date.now()}`);
  assert.equal(offlineEl('statusDot').dataset.state,'offline',`[${expected.locale}] #statusDot switches to offline on non-JSON 404 bootstrap`);
  assert.equal(offlineEl('runtime').textContent,expected.hostOffline,`[${expected.locale}] #runtime leaves Reading and shows localized host offline text`);
  assert.ok(!offlineEl('result').textContent.includes('SyntaxError'),`[${expected.locale}] #result does not surface raw SyntaxError`);
  const retryBtn=offlineEl('fields').querySelectorAll('button').find(b=>b.id==='retryBootstrap');
  assert.ok(retryBtn,`[${expected.locale}] #fields renders inline Retry connection button`);
  assert.equal(retryBtn.textContent,expected.retryLabel,`[${expected.locale}] retry button uses localized label`);
  assert.equal(offlineNextPoll,null,`[${expected.locale}] poll() does not run while bootstrap is offline`);
  // Offline startup must hide unloaded editor chrome and disable interactive controls.
  assert.equal(offlineEl('configTabs').hidden,true,`[${expected.locale}] #configTabs hidden while offline`);
  assert.equal(offlineEl('presetBar').hidden,true,`[${expected.locale}] #presetBar hidden while offline`);
  assert.equal(offlineEl('configActions').hidden,true,`[${expected.locale}] #configActions hidden while offline`);
  assert.equal(offlineEl('fullJsonDetails').hidden,true,`[${expected.locale}] #fullJsonDetails hidden while offline`);
  assert.equal(offlineEl('editorHeader').hidden,true,`[${expected.locale}] #editorHeader hidden while offline`);
  assert.equal(offlineEl('configEditor').dataset.offline,'true',`[${expected.locale}] #configEditor marked offline`);
  assert.equal(offlineEl('playbackTab').disabled,true,`[${expected.locale}] #playbackTab disabled while offline`);
  assert.equal(offlineEl('backendTab').disabled,true,`[${expected.locale}] #backendTab disabled while offline`);
  assert.equal(offlineEl('toJson').disabled,true,`[${expected.locale}] #toJson disabled while offline`);
  assert.equal(offlineEl('fromJson').disabled,true,`[${expected.locale}] #fromJson disabled while offline`);
  // Programmatic clicks on unloaded controls while offline must be safe no-ops and preserve the offline card.
  offlineEl('rawConfig').value='{"master":0.5}';
  offlineEl('playbackTab').onclick();
  offlineEl('backendTab').onclick();
  offlineEl('savePresetAs').onclick();
  offlineEl('importPreset').onclick();
  await offlineEl('exportPreset').onclick();
  offlineEl('toJson').onclick();
  offlineEl('fromJson').onclick();
  assert.ok(offlineEl('fields').querySelectorAll('button').some(b=>b.id==='retryBootstrap'),`[${expected.locale}] unloaded clicks must not overwrite offline recovery card`);

  // Bring host online and click Retry connection.
  offlineHostUp=true;
  await retryBtn.onclick();
  assert.ok(offlineEl('fields').querySelectorAll('[data-path]').some(el=>el.dataset.path==='outputBackend'),`[${expected.locale}] Retry connection reloads configuration form`);
  assert.notEqual(offlineEl('statusDot').dataset.state,'offline',`[${expected.locale}] #statusDot recovers after Retry connection`);
  assert.ok(statusPolls>=1&&offlineNextPoll!==null,`[${expected.locale}] Retry connection starts status polling`);
  assert.equal(offlineEl('configTabs').hidden,false,`[${expected.locale}] #configTabs restored after Retry connection`);
  assert.equal(offlineEl('presetBar').hidden,false,`[${expected.locale}] #presetBar restored after Retry connection`);
  assert.equal(offlineEl('configActions').hidden,false,`[${expected.locale}] #configActions restored after Retry connection`);
  assert.equal(offlineEl('fullJsonDetails').hidden,false,`[${expected.locale}] #fullJsonDetails restored after Retry connection`);
  assert.equal(offlineEl('editorHeader').hidden,false,`[${expected.locale}] #editorHeader restored after Retry connection`);
  assert.equal(offlineEl('configEditor').dataset.offline,undefined,`[${expected.locale}] #configEditor offline marker cleared`);
  assert.equal(offlineEl('playbackTab').disabled,false,`[${expected.locale}] #playbackTab enabled after Retry connection`);
  assert.equal(offlineEl('backendTab').disabled,false,`[${expected.locale}] #backendTab enabled after Retry connection`);
  assert.equal(offlineEl('toJson').disabled,false,`[${expected.locale}] #toJson enabled after Retry connection`);
  assert.equal(offlineEl('fromJson').disabled,false,`[${expected.locale}] #fromJson enabled after Retry connection`);
 }finally{
  setLanguage(previousLanguage);
  for(const [key,value]of Object.entries(prior))globalThis[key]=value;
 }
}
console.log('PASS configuration page offline non-JSON 404 bootstrap and Retry connection recovery (en & zh)');

// Mid-session host restart token rotation: poll() background refresh, single retry on all 5 write routes,
// RevisionConflict preservation, and localized EN/ZH guidance on persistent 403 WriteAuthorizationRequired.
{
 const previousLanguage=getLanguage();
 setLanguage('en');
 const restartElements=new Map();
 const el=id=>{if(!restartElements.has(id))restartElements.set(id,new Element());return restartElements.get(id);};
 el('configForm').append(el('fields'));
 let restartNextPoll=null;
 let hostOnline=true;
 let serverToken='tok-1';
 let rejectAllWrites=false;
 let bootstrapCalls=0;
 let writeCalls=0;
 let rev='restart-rev-1';
 let cfg={
  renderer:'roar',mode:'olr',outputBackend:'asio',outputLayout:'7.1.4',sourcePolicy:'fixed',sourceStream:0,
  bridgeDll:'D:/bridge.dll',asioDll:'D:/asio.dll',rendererDll:'D:/lira.dll',driver:'asio:{fixture}',
  channelOrder:'olr',sampleRate:48000,master:1,bufferFrames:128,clockSync:true,prebufferFrames:384,drainTimeoutMs:200,
  mediaFoundation:{enabled:false},positionMapping:{mode:'scaled',reference:1},
  recording:{rawStreamStats:false,pcm:false,telemetrySnapshots:false},
  outputProcessing:{bypass:false,trim:Array(12).fill(1),delayFrames:Array(12).fill(0),limiter:{enabled:true,ceiling:0.99,releaseMs:50,lookaheadFrames:48}},
  routing:{physicalChannels:Array.from({length:12},(_,i)=>i)}
 };
 const store=new Map();
 const jsonHeaders={get:name=>name.toLowerCase()==='content-type'?'application/json; charset=utf-8':null};
 globalThis.document={getElementById:el,createElement:tag=>new Element(tag),hidden:false};
 globalThis.window={addEventListener(){}};
 globalThis.confirm=()=>true;
 globalThis.setTimeout=fn=>{restartNextPoll=fn;return 1;};
 globalThis.clearTimeout=()=>{};
 globalThis.fetch=async(url,options={})=>{
  if(!hostOnline){
   throw new TypeError('Failed to fetch');
  }
  const method=options.method??'GET';
  const hdrs=options.headers??{};
  const reqToken=hdrs['X-NSP-Token']??'';
  if(url.endsWith('/bootstrap')){
   bootstrapCalls++;
   return {ok:true,status:200,headers:jsonHeaders,json:async()=>({token:serverToken})};
  }
  if(url.endsWith('/drivers'))return {ok:true,status:200,headers:jsonHeaders,json:async()=>({drivers:[{name:'Fixture driver',driver:'asio:{fixture}'}]})};
  if(url.endsWith('/endpoints'))return {ok:true,status:200,headers:jsonHeaders,json:async()=>({endpoints:[]})};
  if(url.endsWith('/status'))return {ok:true,status:200,headers:jsonHeaders,json:async()=>({fsa:{known:true,stale:false,message:'ok',endpoint:'ep'},backend:{sessionState:'running',config:{version:1,spatialFormat:'WindowsSonic',fullTiming:false},session:{endpoint:'ep',playback:structuredClone(cfg)}},activeConfigurationRevision:rev,pendingConfigurationRevision:null,dspReloadError:null})};
  if(url.endsWith('/presets')&&method==='GET'){
   const list=[...store.entries()].map(([name,entry])=>({name,revision:entry.revision,modifiedMs:1,active:entry.revision===rev,liveCompatible:true,valid:true}));
   return {ok:true,status:200,headers:jsonHeaders,json:async()=>({presets:list,sessionRunning:true,activeRevision:rev})};
  }
  if(url.endsWith('/config/playback')&&method==='GET'){
   return {ok:true,status:200,headers:jsonHeaders,json:async()=>({id:'playback',exists:true,path:'D:/fixture.json',revision:rev,config:structuredClone(cfg),formDefaults})};
  }
  // Enforce X-NSP-Token on all 5 write routes.
  writeCalls++;
  if(rejectAllWrites||reqToken!==serverToken){
   return {ok:false,status:403,headers:jsonHeaders,json:async()=>({error:'WriteAuthorizationRequired'})};
  }
  if(url.endsWith('/config/playback')&&method==='PUT'){
   const body=JSON.parse(options.body);
   if(body.revision!==rev)return {ok:false,status:409,headers:jsonHeaders,json:async()=>({error:'RevisionConflict'})};
   cfg=body.config;
   rev='restart-rev-put-'+writeCalls;
   return {ok:true,status:200,headers:jsonHeaders,json:async()=>({id:'playback',exists:true,path:'D:/fixture.json',revision:rev,config:structuredClone(cfg),formDefaults})};
  }
  if(url.endsWith('/dsp/apply')&&method==='POST'){
   const body=JSON.parse(options.body);
   if(body.revision!==rev)return {ok:false,status:409,headers:jsonHeaders,json:async()=>({error:'RevisionConflict'})};
   cfg=body.config;
   rev='restart-rev-live-'+writeCalls;
   return {ok:true,status:200,headers:jsonHeaders,json:async()=>({id:'playback',exists:true,path:'D:/fixture.json',revision:rev,config:structuredClone(cfg),formDefaults,appliedLive:true,pendingLive:false,activeConfigurationRevision:rev,pendingConfigurationRevision:null,dspReloadError:null})};
  }
  if(url.includes('/presets/')){
   const after=url.slice(url.indexOf('/presets/')+'/presets/'.length);
   const isActivate=after.endsWith('/activate');
   const name=decodeURIComponent(isActivate?after.slice(0,-'/activate'.length):after);
   if(isActivate&&method==='POST'){
    const body=JSON.parse(options.body);
    if(body.revision!==rev)return {ok:false,status:409,headers:jsonHeaders,json:async()=>({error:'RevisionConflict'})};
    const entry=store.get(name);
    cfg=structuredClone(entry.config);
    rev=entry.revision;
    return {ok:true,status:200,headers:jsonHeaders,json:async()=>({id:'playback',preset:name,exists:true,path:'D:/fixture.json',revision:rev,config:structuredClone(cfg),formDefaults,apply:'live-applied',appliedLive:true,pendingLive:false,requiresRestart:false,liveCompatible:true,activeConfigurationRevision:rev,pendingConfigurationRevision:null,dspReloadError:null})};
   }
   if(method==='PUT'){
    const body=JSON.parse(options.body);
    const presetRev='preset-rev-'+writeCalls;
    store.set(name,{config:structuredClone(body.config),revision:presetRev});
    return {ok:true,status:200,headers:jsonHeaders,json:async()=>({name,path:`D:/presets/${name}.json`,revision:presetRev,modifiedMs:1,config:structuredClone(body.config)})};
   }
   if(method==='DELETE'){
    store.delete(name);
    return {ok:true,status:200,headers:jsonHeaders,json:async()=>({deleted:true,name})};
   }
  }
  throw Error(`Unexpected restart-fixture API ${method} ${url}`);
 };
 try{
  await import(new URL('./configuration.js',import.meta.url).href+`?restart-fixture=${Date.now()}`);
  const find=path=>el('fields').querySelectorAll('[data-path]').find(item=>item.dataset.path===path);
  assert.equal(bootstrapCalls,1,'Initial bootstrap called once');
  // Switch gain unit from default dB to linear for exact raw master value assertions below.
  el('fields').querySelectorAll('button').find(item=>item.dataset.unitToggle==='gain'&&item.dataset.unitValue==='linear').onclick();

  // 1. poll() offline-to-online recovery refreshes token in background without resetting working, dirty, or rawDirty.
  find('master').value='0.77';find('master').listeners.input();
  el('rawConfig').value='{"unsaved":true}';el('rawConfig').listeners.input();
  assert.equal(el('dirtyState').dataset.tone,'dirty');
  hostOnline=false;
  await restartNextPoll();
  assert.equal(el('statusDot').dataset.state,'offline');
  // Host restarts with a rotated token.
  serverToken='tok-2';
  hostOnline=true;
  await restartNextPoll();
  assert.equal(bootstrapCalls,2,'poll() refreshes token from /api/web/bootstrap on offline-to-online recovery');
  assert.equal(find('master').value,'0.77','Background token refresh preserves unsaved form input');
  assert.equal(el('dirtyState').dataset.tone,'dirty','Background token refresh preserves dirty state');
  // rawDirty must also still be preserved (submitting fails with applyRawFirst rather than silently saving).
  const writesBeforeRawCheck=writeCalls;
  await el('configForm').listeners.submit({preventDefault(){}});
  assert.equal(writeCalls,writesBeforeRawCheck,'rawDirty remained set across background token refresh');
  // Sync form to JSON to clear rawDirty, then save succeeds on first attempt with tok-2.
  el('toJson').onclick();
  const writesBeforePollSave=writeCalls;
  await el('configForm').listeners.submit({preventDefault(){}});
  assert.equal(writeCalls,writesBeforePollSave+1,'Save succeeded immediately with background-refreshed token');
  assert.equal(cfg.master,0.77);

  // 2. Silent mid-session token rotation (before poll notices): all 5 write routes auto-refresh once and succeed.
  // 2a. PUT /api/web/config/playback (Save Only)
  serverToken='tok-3';
  find('master').value='0.64';find('master').listeners.input();
  const bsBeforePut=bootstrapCalls,wBeforePut=writeCalls;
  await el('configForm').listeners.submit({preventDefault(){}});
  assert.equal(bootstrapCalls,bsBeforePut+1,'Save Only refreshed token once on 403');
  assert.equal(writeCalls,wBeforePut+2,'Save Only retried exact write once');
  assert.equal(cfg.master,0.64,'Save Only preserved unsaved edit across retry');
  assert.equal(el('result').dataset.error,'false');

  // 2b. POST /api/web/dsp/apply (Save & Apply Live)
  serverToken='tok-4';
  find('master').value='0.68';find('master').listeners.input();
  const bsBeforeLive=bootstrapCalls,wBeforeLive=writeCalls;
  await el('saveApply').onclick();
  assert.equal(bootstrapCalls,bsBeforeLive+1,'Save & Apply Live refreshed token once on 403');
  assert.equal(writeCalls,wBeforeLive+2,'Save & Apply Live retried exact write once');
  assert.equal(cfg.master,0.68,'Save & Apply Live preserved unsaved edit across retry');
  assert.equal(el('result').dataset.error,'false');

  // 2c. PUT /api/web/presets/* (Save Preset As)
  serverToken='tok-5';
  el('savePresetAs').onclick();
  el('presetNameInput').value='Rotated Preset';
  const bsBeforePresetPut=bootstrapCalls,wBeforePresetPut=writeCalls;
  await el('confirmSavePreset').onclick();
  assert.equal(bootstrapCalls,bsBeforePresetPut+1,'Preset PUT refreshed token once on 403');
  assert.equal(writeCalls,wBeforePresetPut+2,'Preset PUT retried once');
  assert.equal(store.has('Rotated Preset'),true);

  // 2d. POST /api/web/presets/*/activate (Apply Preset)
  serverToken='tok-6';
  el('presetSelect').value='Rotated Preset';el('presetSelect').listeners.change();
  const bsBeforeActivate=bootstrapCalls,wBeforeActivate=writeCalls;
  await el('applyPreset').onclick();
  assert.equal(bootstrapCalls,bsBeforeActivate+1,'Preset activate refreshed token once on 403');
  assert.equal(writeCalls,wBeforeActivate+2,'Preset activate retried once');
  assert.equal(el('result').dataset.error,'false');

  // 2e. DELETE /api/web/presets/* (Delete Preset)
  serverToken='tok-7';
  const bsBeforeDelete=bootstrapCalls,wBeforeDelete=writeCalls;
  await el('deletePreset').onclick();
  assert.equal(bootstrapCalls,bsBeforeDelete+1,'Preset DELETE refreshed token once on 403');
  assert.equal(writeCalls,wBeforeDelete+2,'Preset DELETE retried once');
  assert.equal(store.has('Rotated Preset'),false);

  // 3. RevisionConflict is preserved when both token rotated and disk revision changed.
  serverToken='tok-8';
  rev='external-disk-change-rev';
  find('master').value='0.55';find('master').listeners.input();
  const bsBeforeConflict=bootstrapCalls,wBeforeConflict=writeCalls;
  await el('configForm').listeners.submit({preventDefault(){}});
  assert.equal(bootstrapCalls,bsBeforeConflict+1,'Token refreshed once before hitting RevisionConflict');
  assert.equal(writeCalls,wBeforeConflict+2,'Retry ran once and surfaced 409 RevisionConflict');
  assert.equal(el('result').dataset.error,'true');
  assert.ok(!el('result').textContent.includes('RevisionConflict'),'Localized RevisionConflict guidance shown');
  assert.ok(el('result').textContent.toLowerCase().includes('reload'),'RevisionConflict prompts user to reload');

  // 4. Persistent 403 WriteAuthorizationRequired stops after one retry and shows localized EN & ZH guidance.
  rejectAllWrites=true;
  for(const [locale,expectedSubstr] of [['en','FSA'],['zh','FSA']]){
   setLanguage(locale);
   const bsBeforeFail=bootstrapCalls,wBeforeFail=writeCalls;
   await el('configForm').listeners.submit({preventDefault(){}});
   assert.equal(bootstrapCalls,bsBeforeFail+1,`[${locale}] Only one bootstrap refresh attempted per write action`);
   assert.equal(writeCalls,wBeforeFail+2,`[${locale}] Only one write retry attempted (no infinite loop)`);
   assert.equal(el('result').dataset.error,'true',`[${locale}] #result marked as error`);
   assert.ok(!el('result').textContent.includes('WriteAuthorizationRequired'),`[${locale}] #result must not show raw WriteAuthorizationRequired`);
   assert.ok(el('result').textContent.includes(expectedSubstr),`[${locale}] #result shows localized FSA recovery guidance`);
  }
 }finally{
  setLanguage(previousLanguage);
  for(const [key,value]of Object.entries(prior))globalThis[key]=value;
 }
}
console.log('PASS configuration page mid-session host restart token refresh, single retry on all 5 write routes, RevisionConflict preservation, and EN/ZH WriteAuthorizationRequired guidance');

// Per-channel Mute (M), Polarity Invert (Ø), and ephemeral Solo (S) auditioning contract tests.
{
 const previousLanguage=getLanguage();
 setLanguage('en');
 const calElements=new Map();
 const el=id=>{if(!calElements.has(id))calElements.set(id,new Element());return calElements.get(id);};
 el('configForm').append(el('fields'));
 el('savePresetInline').hidden=true;
 el('savePresetAs').setAttribute('aria-expanded','false');
 let calRev='cal-rev-1';
 let calActiveRev=calRev;
 let calPendingRev=null;
 let calPendingSlot=null;
 let calDspReloadError=null;
 let calLiveApplyMode='applied';
 let calRunning=true;
 let calNextPoll=null;
 let holdNextCalDsp=null;
 let nextCalDspHttpError=null;
 let nextCalDspReloadError=null;
 const applySoloMaskToPlayback=(cfg,solo)=>{
  const live=structuredClone(cfg);
  if(Array.isArray(solo)&&solo.some(Boolean)){
   if(live.outputBackend==='wasapi'||live.lsac?.enabled){
    live.lsac??={};
    live.lsac.mute=solo.map(flag=>!flag);
   }else{
    live.outputProcessing??={};
    live.outputProcessing.mute=solo.map(flag=>!flag);
   }
  }
  return live;
 };
 const ackCalPendingSlot=()=>{
  if(!calPendingSlot)return;
  activeCalCfg=structuredClone(calPendingSlot.playback);
  calActiveRev=calPendingSlot.revision;
  calPendingSlot=null;
  calPendingRev=null;
  calDspReloadError=null;
 };
 const failCalPendingSlot=(err='NoDspPipelineAvailable')=>{
  calPendingSlot=null;
  calPendingRev=null;
  calDspReloadError=err;
 };
 const dspRequests=[];
 const savedPuts=[];
 const savedPresets=new Map();
 let calCfg={
  renderer:'roar',mode:'olr',outputBackend:'asio',outputLayout:'7.1.4',sourcePolicy:'fixed',sourceStream:0,
  bridgeDll:'D:/bridge.dll',asioDll:'D:/asio.dll',rendererDll:'D:/lira.dll',driver:'asio:{fixture}',
  channelOrder:'olr',sampleRate:48000,master:1,bufferFrames:128,clockSync:true,prebufferFrames:384,drainTimeoutMs:200,
  mediaFoundation:{enabled:false},positionMapping:{mode:'scaled',reference:1},
  recording:{rawStreamStats:false,pcm:false,telemetrySnapshots:false},
  outputProcessing:{
   bypass:false,
   trim:[1,1,0.912,1,1,1,1,1,1,1,1,1],
   delayFrames:Array(12).fill(0),
   mute:Array(12).fill(false),
   invert:Array(12).fill(false),
   limiter:{enabled:true,ceiling:0.99,releaseMs:50,lookaheadFrames:48}
  },
  routing:{physicalChannels:Array.from({length:12},(_,i)=>i)}
 };
 let activeCalCfg=structuredClone(calCfg);
 globalThis.document={getElementById:el,createElement:tag=>new Element(tag),hidden:false};
 globalThis.window={addEventListener(){}};
 globalThis.confirm=()=>true;
 globalThis.setTimeout=fn=>{calNextPoll=fn;return 1;};
 globalThis.clearTimeout=()=>{};
 globalThis.fetch=async(url,options={})=>{
  if(url.endsWith('/bootstrap'))return {ok:true,json:async()=>({token:'cal-tok'})};
  if(url.endsWith('/drivers'))return {ok:true,json:async()=>({drivers:[{name:'Fixture driver',driver:'asio:{fixture}'}]})};
  if(url.endsWith('/endpoints'))return {ok:true,json:async()=>({endpoints:structuredClone(mockEndpoints)})};
  if(url.endsWith('/status'))return {ok:true,json:async()=>({fsa:{known:true,stale:false,message:'ok',endpoint:'fixture'},backend:calRunning?{sessionState:'running',config:{version:1,spatialFormat:'WindowsSonic',fullTiming:false},session:{endpoint:'fixture',playback:structuredClone(activeCalCfg)}}:null,activeConfigurationRevision:calActiveRev,pendingConfigurationRevision:calPendingRev,dspReloadError:calDspReloadError})};
  if(url.endsWith('/config/playback')){
   if(options.method==='PUT'){
    const req=JSON.parse(options.body);
    savedPuts.push(structuredClone(req));
    calCfg=structuredClone(req.config);
    calRev='cal-rev-put-'+savedPuts.length;
   }
   return {ok:true,json:async()=>({id:'playback',exists:true,path:'D:/fixture.json',revision:calRev,config:structuredClone(calCfg),formDefaults})};
  }
  if(url.endsWith('/config/backend')){
   return {ok:true,json:async()=>({id:'backend',exists:true,path:'D:/backend.json',revision:'cal-backend-rev',config:{version:1,spatialFormat:'WindowsSonic',fullTiming:false}})};
  }
  if(url.endsWith('/dsp/apply')){
   const req=JSON.parse(options.body);
   dspRequests.push(structuredClone(req));
   if(holdNextCalDsp){const gate=holdNextCalDsp;holdNextCalDsp=null;await gate;}
   if(nextCalDspHttpError){
    const err=nextCalDspHttpError;nextCalDspHttpError=null;
    return {ok:false,status:err.status??500,json:async()=>({error:err.code??'DspReloadFailed'})};
   }
   if(nextCalDspReloadError){
    const reloadErr=nextCalDspReloadError;nextCalDspReloadError=null;
    return {ok:true,json:async()=>({id:'playback',exists:true,path:'D:/fixture.json',revision:calRev,config:structuredClone(calCfg),formDefaults,appliedLive:false,pendingLive:false,activeConfigurationRevision:calActiveRev,pendingConfigurationRevision:null,dspReloadError:reloadErr})};
   }
   const livePlayback=applySoloMaskToPlayback(req.config,req.solo);
   if(req.persist!==false){
    calCfg=structuredClone(req.config);
    calRev='cal-rev-live-'+dspRequests.length;
    if(calRunning&&calLiveApplyMode==='pending'){
     calPendingSlot={revision:calRev,playback:livePlayback};
     calPendingRev=calRev;
     calDspReloadError=null;
     return {ok:true,json:async()=>({id:'playback',exists:true,path:'D:/fixture.json',revision:calRev,config:structuredClone(calCfg),formDefaults,appliedLive:false,pendingLive:true,activeConfigurationRevision:calActiveRev,pendingConfigurationRevision:calPendingRev,dspReloadError:null})};
    }
    activeCalCfg=livePlayback;
    calActiveRev=calRev;
    calPendingSlot=null;
    calPendingRev=null;
    calDspReloadError=null;
   }else if(calRunning){
    const liveRev=calActiveRev??req.revision;
    if(calLiveApplyMode==='pending'){
     // Real single pending slot semantics: any reload-dsp replaces pending_playback_owner.
     calPendingSlot={revision:liveRev,playback:livePlayback};
     calPendingRev=liveRev;
     calDspReloadError=null;
     return {ok:true,json:async()=>({id:'playback',exists:true,path:'D:/fixture.json',revision:calRev,config:structuredClone(calCfg),formDefaults,appliedLive:false,pendingLive:true,activeConfigurationRevision:calActiveRev,pendingConfigurationRevision:calPendingRev,dspReloadError:null})};
    }
    activeCalCfg=livePlayback;
    calPendingSlot=null;
    calPendingRev=null;
    calDspReloadError=null;
   }
   return {ok:true,json:async()=>({id:'playback',exists:true,path:'D:/fixture.json',revision:calRev,config:structuredClone(calCfg),formDefaults,appliedLive:calRunning,pendingLive:false,activeConfigurationRevision:calActiveRev,pendingConfigurationRevision:calPendingRev,dspReloadError:calDspReloadError})};
  }
  if(url.endsWith('/presets'))return {ok:true,json:async()=>({presets:[...savedPresets.keys()].map(name=>({name,revision:'p-1',modifiedMs:1,active:false,liveCompatible:true,valid:true})),sessionRunning:calRunning,activeRevision:calRev})};
  if(url.includes('/presets/')&&options.method==='PUT'){
   const name=decodeURIComponent(url.slice(url.indexOf('/presets/')+'/presets/'.length));
   const req=JSON.parse(options.body);
   savedPresets.set(name,structuredClone(req.config));
   return {ok:true,json:async()=>({name,path:`D:/presets/${name}.json`,revision:'p-1',modifiedMs:1,config:structuredClone(req.config)})};
  }
  throw Error('Unexpected cal API '+url);
 };
 try{
  await import(new URL('./configuration.js',import.meta.url).href+'?cal-controls='+Date.now());
  const byPath=path=>el('fields').querySelectorAll('[data-path]').find(n=>n.dataset.path===path);
  const soloBtn=index=>el('fields').querySelectorAll('button').find(b=>b.dataset.calToggle==='solo'&&b.dataset.channelIndex===String(index));
  const clearSoloBtn=()=>el('fields').querySelectorAll('button').find(b=>b.dataset.clearSolo==='true');
  const eqToggle=()=>el('fields').querySelectorAll('button').find(b=>b.dataset.eqToggle==='true');
  const eqPreamp=()=>el('fields').querySelectorAll('input').find(i=>i.dataset.eqPreamp==='true');
  const eqAdd=()=>el('fields').querySelectorAll('button').find(b=>b.dataset.eqAddBand==='true');
  const flushAsync=async()=>{for(let k=0;k<12;k++)await Promise.resolve();};
  const trimC=byPath('outputProcessing.trim.2');
  const muteC=byPath('outputProcessing.mute.2');
  const invLfe=byPath('outputProcessing.invert.3');
  assert.ok(muteC,'Mute button rendered for C channel');
  assert.ok(invLfe,'Polarity Invert button rendered for LFE channel');
  assert.ok(soloBtn(3),'Solo button rendered for LFE channel');
  assert.equal(clearSoloBtn().hidden,true,'Clear Solo pill hidden when no solo active');

  // 1. Non-destructive Mute on C preserves exact trim[2] (0.912) and persists mute[2] = true.
  const trimValueBeforeMute=trimC.value;
  muteC.onclick();
  assert.equal(muteC.attrs['aria-pressed'],'true');
  assert.equal(trimC.value,trimValueBeforeMute,'Muting C preserves displayed trim value');
  invLfe.onclick();
  assert.equal(invLfe.attrs['aria-pressed'],'true');
  await el('configForm').listeners.submit({preventDefault(){}});
  assert.equal(savedPuts.length,1);
  assert.equal(calCfg.outputProcessing.mute[2],true,'Saved mute[2] is true');
  assert.equal(calCfg.outputProcessing.trim[2],0.912,'Saved trim[2] is preserved losslessly');
  assert.equal(calCfg.outputProcessing.invert[3],true,'Saved invert[3] is true');
  assert.equal(calCfg.outputProcessing.trim[3],1,'Saved trim[3] remains positive');
  assert.equal(calCfg.solo,undefined,'solo is never persisted to playback.json');

  // 2. Ephemeral Solo on LFE sends live-only persist:false without mutating saved mute or marking dirty.
  const revBeforeSolo=calRev;
  soloBtn(3).onclick();
  await flushAsync();
  assert.equal(soloBtn(3).attrs['aria-pressed'],'true');
  assert.equal(clearSoloBtn().hidden,false,'Clear Solo pill visible when solo is active');
  assert.ok(clearSoloBtn().textContent.includes('1'),'Clear Solo pill shows active count');
  assert.equal(soloBtn(3).parentElement.parentElement.dataset.solo,'true','Soloed row marked data-solo=true');
  assert.equal(soloBtn(0).parentElement.parentElement.dataset.soloDimmed,'true','Non-soloed row dimmed');
  assert.equal(dspRequests.length,1);
  assert.equal(dspRequests[0].persist,false,'Solo uses ephemeral persist:false live reload');
  assert.equal(dspRequests[0].solo[3],true,'Solo mask marks LFE active');
  assert.equal(dspRequests[0].solo[0],false,'Solo mask leaves L inactive');
  assert.equal(calRev,revBeforeSolo,'Ephemeral solo does not bump persisted revision');
  assert.deepEqual(calCfg.outputProcessing.mute,[false,false,true,false,false,false,false,false,false,false,false,false],'Ephemeral solo does not overwrite saved mute flags');

  // 3. Saving a preset while Solo is active must NOT persist solo into the preset.
  el('savePresetAs').onclick();
  el('presetNameInput').value='CalPreset';
  await el('confirmSavePreset').onclick();
  const presetCfg=savedPresets.get('CalPreset');
  assert.ok(presetCfg,'Preset saved');
  assert.equal(presetCfg.outputProcessing.mute[2],true,'Preset preserves saved mute');
  assert.equal(presetCfg.outputProcessing.invert[3],true,'Preset preserves saved invert');
  assert.equal(presetCfg.outputProcessing.solo,undefined,'Preset never contains solo');
  assert.equal(presetCfg.solo,undefined,'Preset top-level never contains solo');

  // 4. Clear Solo restores normal auditioning via persist:false and hides the pill.
  clearSoloBtn().onclick();
  await flushAsync();
  assert.equal(clearSoloBtn().hidden,true,'Clear Solo pill hidden after clearing');
  assert.equal(soloBtn(3).attrs['aria-pressed'],'false');
  assert.equal(soloBtn(0).parentElement.parentElement.dataset.soloDimmed,undefined);
  assert.equal(dspRequests.length,2);
  assert.equal(dspRequests[1].persist,false);
  assert.equal(dspRequests[1].solo,null);

  // 5. Rapid toggle/clear before awaiting first request serializes and delivers the final cleared mask.
  let releaseRapidGate;
  holdNextCalDsp=new Promise(resolve=>{releaseRapidGate=resolve;});
  const reqsBeforeRapid=dspRequests.length;
  soloBtn(3).onclick();
  clearSoloBtn().onclick();
  releaseRapidGate();
  await flushAsync();
  assert.equal(dspRequests.length,reqsBeforeRapid+2,'Rapid solo + immediate clear sends both first mask and final cleared mask');
  assert.equal(dspRequests[reqsBeforeRapid].persist,false);
  assert.equal(dspRequests[reqsBeforeRapid].solo[3],true);
  assert.equal(dspRequests[reqsBeforeRapid+1].persist,false);
  assert.equal(dspRequests[reqsBeforeRapid+1].solo,null);
  assert.equal(clearSoloBtn().hidden,true);
  assert.equal(soloBtn(3).attrs['aria-pressed'],'false');

  // 5b. Multiple rapid toggles while a request is in flight coalesce to the latest requested mask.
  let releaseCoalesceGate;
  holdNextCalDsp=new Promise(resolve=>{releaseCoalesceGate=resolve;});
  const reqsBeforeCoalesce=dspRequests.length;
  soloBtn(3).onclick();
  soloBtn(4).onclick();
  soloBtn(5).onclick();
  soloBtn(4).onclick();
  releaseCoalesceGate();
  await flushAsync();
  assert.equal(dspRequests.length,reqsBeforeCoalesce+2,'Rapid toggles coalesce intermediate states into a single follow-up request');
  assert.equal(dspRequests[reqsBeforeCoalesce+1].solo[3],true);
  assert.equal(dspRequests[reqsBeforeCoalesce+1].solo[4],false);
  assert.equal(dspRequests[reqsBeforeCoalesce+1].solo[5],true);
  clearSoloBtn().onclick();
  await flushAsync();
  assert.equal(clearSoloBtn().hidden,true);

  // 6. Failed Solo request (HTTP error) reconciles UI back to confirmed (cleared) DSP state.
  nextCalDspHttpError={status:500,code:'DspReloadFailed'};
  soloBtn(3).onclick();
  await flushAsync();
  assert.equal(el('result').dataset.error,'true','Failed solo request reports error');
  assert.equal(soloBtn(3).attrs['aria-pressed'],'false','Failed solo reverts button pressed state');
  assert.equal(clearSoloBtn().hidden,true,'Failed solo keeps Clear Solo hidden');
  assert.equal(soloBtn(0).parentElement.parentElement.dataset.soloDimmed,undefined,'Failed solo does not leave rows dimmed');

  // 6b. Failed Clear Solo request (dspReloadError) reconciles UI back to confirmed soloed state.
  soloBtn(3).onclick();
  await flushAsync();
  assert.equal(soloBtn(3).attrs['aria-pressed'],'true');
  assert.equal(clearSoloBtn().hidden,false);
  nextCalDspReloadError='NoDspPipelineAvailable';
  clearSoloBtn().onclick();
  await flushAsync();
  assert.equal(el('result').dataset.error,'true','Failed Clear Solo reports dspReloadError');
  assert.equal(soloBtn(3).attrs['aria-pressed'],'true','Failed Clear Solo keeps LFE shown as soloed');
  assert.equal(clearSoloBtn().hidden,false,'Failed Clear Solo keeps Clear Solo pill visible');
  assert.equal(soloBtn(0).parentElement.parentElement.dataset.soloDimmed,'true','Failed Clear Solo keeps non-solo rows dimmed');
  // Retry Clear Solo succeeds once backend recovers.
  clearSoloBtn().onclick();
  await flushAsync();
  assert.equal(clearSoloBtn().hidden,true);
  assert.equal(soloBtn(3).attrs['aria-pressed'],'false');

  // 7. Dirty-config isolation: Solo sends active configuration, never unsaved gain/trim/EQ edits from collect().
  const reqsBeforeDirty=dspRequests.length;
  byPath('master').value='-6';byPath('master').listeners.input();
  byPath('outputProcessing.trim.0').value='-3';byPath('outputProcessing.trim.0').listeners.input();
  eqToggle().listeners.click();
  eqPreamp().value='-4';eqPreamp().listeners.input();
  eqAdd().listeners.click();
  assert.equal(el('dirtyState').dataset.tone,'dirty','Form has unsaved gain and EQ edits');
  soloBtn(3).onclick();
  await flushAsync();
  assert.equal(dspRequests.length,reqsBeforeDirty+1);
  assert.equal(dspRequests[reqsBeforeDirty].persist,false);
  assert.equal(dspRequests[reqsBeforeDirty].solo[3],true);
  assert.equal(dspRequests[reqsBeforeDirty].config.master,1,'Solo does not apply unsaved master gain edit');
  assert.equal(dspRequests[reqsBeforeDirty].config.outputProcessing.trim[0],1,'Solo does not apply unsaved trim edit');
  assert.equal(dspRequests[reqsBeforeDirty].config.outputProcessing.eq,undefined,'Solo does not apply unsaved EQ edits');
  assert.equal(byPath('master').value,'-6','Unsaved master edit remains intact in form');
  assert.equal(el('dirtyState').dataset.tone,'dirty','Dirty state remains unsaved after transient solo');
  // Even with an invalid unsaved EQ band field (which would make collect() throw), Clear Solo still succeeds against active config.
  const dirtyEqFreq=el('fields').querySelectorAll('input').find(i=>i.dataset.eqProp==='frequencyHz');
  dirtyEqFreq.value='';dirtyEqFreq.listeners.input();
  clearSoloBtn().onclick();
  await flushAsync();
  assert.equal(dspRequests.length,reqsBeforeDirty+2);
  assert.equal(dspRequests[reqsBeforeDirty+1].solo,null);
  assert.equal(dspRequests[reqsBeforeDirty+1].config.master,1);
  assert.equal(clearSoloBtn().hidden,true);
  // Reload cleanly to discard dirty edits before tab-switch checks.
  await el('reload').onclick();

  // 8. Tab switch while Solo is active clears live mask on backend before/during switching tabs.
  soloBtn(3).onclick();
  await flushAsync();
  assert.equal(soloBtn(3).attrs['aria-pressed'],'true');
  const reqsBeforeTabSwitch=dspRequests.length;
  await el('backendTab').onclick();
  assert.equal(dspRequests.length,reqsBeforeTabSwitch+1,'Switching to Backend tab sends live solo clear');
  assert.equal(dspRequests[reqsBeforeTabSwitch].persist,false);
  assert.equal(dspRequests[reqsBeforeTabSwitch].solo,null);
  assert.equal(dspRequests[reqsBeforeTabSwitch].config.outputBackend,'asio','Tab-switch clear sends against active playback config');
  assert.ok(byPath('fullTiming'),'Backend tab rendered');
  await el('playbackTab').onclick();
  assert.equal(clearSoloBtn().hidden,true,'Returning to Playback tab reflects cleared solo');
  assert.equal(soloBtn(3).attrs['aria-pressed'],'false');

  // 8b. Tab switch while a Solo request is still in flight drains and clears the live mask.
  let releaseTabSoloGate;
  holdNextCalDsp=new Promise(resolve=>{releaseTabSoloGate=resolve;});
  const reqsBeforeInFlightTab=dspRequests.length;
  soloBtn(3).onclick();
  const tabSwitchPromise=el('backendTab').onclick();
  releaseTabSoloGate();
  await tabSwitchPromise;
  assert.equal(dspRequests.length,reqsBeforeInFlightTab+2,'In-flight solo + immediate tab switch sends solo then clear');
  assert.equal(dspRequests[reqsBeforeInFlightTab].solo[3],true);
  assert.equal(dspRequests[reqsBeforeInFlightTab+1].solo,null);
  await el('playbackTab').onclick();
  assert.equal(clearSoloBtn().hidden,true);

  // 8c. If clearing live solo fails during tab switch, returning to Playback tab reconciles UI to still-active DSP solo.
  soloBtn(3).onclick();
  await flushAsync();
  nextCalDspHttpError={status:500,code:'DspReloadFailed'};
  await el('backendTab').onclick();
  assert.ok(byPath('fullTiming'),'Backend tab still opens even if solo clear fails');
  await el('playbackTab').onclick();
  assert.equal(soloBtn(3).attrs['aria-pressed'],'true','Returning to Playback tab reconciles UI to still-active DSP solo');
  assert.equal(clearSoloBtn().hidden,false,'Clear Solo pill remains visible so user can retry');
  clearSoloBtn().onclick();
  await flushAsync();
  assert.equal(clearSoloBtn().hidden,true);

  // 8d. Real single pending slot semantics: defer/coalesce Solo while a persistent DSP apply is pending,
  // then apply the latest mask to the confirmed configuration (and on failed persistent apply, to the prior confirmed baseline).
  const expectedMinus6Linear=10**(-6/20);
  const expectedMinus3Linear=10**(-3/20);
  const persistedMuteBeforePending=[false,false,true,false,false,false,false,false,false,false,false,false];
  assert.equal(activeCalCfg.master,1,'Initial confirmed baseline starts at master=1');
  calLiveApplyMode='pending';
  byPath('master').value='-6';byPath('master').listeners.input();
  await el('saveApply').onclick();
  assert.equal(el('dirtyState').dataset.tone,'pending','Save & Apply returns pendingLive');
  assert.equal(el('sessionRevision').dataset.state,'pending');
  const pendingMinus6Rev=calPendingRev;
  assert.ok(pendingMinus6Rev&&pendingMinus6Rev!==calActiveRev);
  assert.ok(calPendingSlot&&Math.abs(calPendingSlot.playback.master-expectedMinus6Linear)<1e-6,'Pending slot holds -6 dB persistent apply');
  // While still pending, multiple Solo toggles must defer & coalesce without sending reload-dsp or replacing pending_playback_owner.
  await calNextPoll();
  assert.equal(el('sessionRevision').dataset.state,'pending');
  const reqsWhilePending=dspRequests.length;
  soloBtn(3).onclick();
  soloBtn(4).onclick();
  soloBtn(3).onclick();
  await flushAsync();
  assert.equal(dspRequests.length,reqsWhilePending,'Solo requests are deferred while persistent apply is pending');
  assert.ok(calPendingSlot&&Math.abs(calPendingSlot.playback.master-expectedMinus6Linear)<1e-6,'Single pending slot still holds -6 dB persistent apply untouched');
  assert.equal(soloBtn(4).attrs['aria-pressed'],'true','UI reflects latest requested Solo channel while deferred');
  assert.equal(soloBtn(3).attrs['aria-pressed'],'false');
  // Now backend acknowledges the pending -6 dB slot; /status confirms it and flushes the single coalesced Solo mask against -6 dB.
  ackCalPendingSlot();
  assert.equal(calActiveRev,pendingMinus6Rev);
  assert.ok(Math.abs(activeCalCfg.master-expectedMinus6Linear)<1e-6,'Acknowledged persistent apply activates -6 dB master');
  await calNextPoll();
  await flushAsync();
  assert.equal(dspRequests.length,reqsWhilePending+1,'Exactly one coalesced Solo request flushes after persistent confirmation');
  assert.equal(dspRequests[reqsWhilePending].persist,false);
  assert.equal(dspRequests[reqsWhilePending].solo[4],true,'Flushed Solo carries latest coalesced channel 4');
  assert.equal(dspRequests[reqsWhilePending].solo[3],false,'Intermediate channel 3 toggle was coalesced away');
  assert.ok(Math.abs(dspRequests[reqsWhilePending].config.master-expectedMinus6Linear)<1e-6,'Flushed Solo applies against confirmed -6 dB master (~0.501187)');
  assert.deepEqual(dspRequests[reqsWhilePending].config.outputProcessing.mute,persistedMuteBeforePending,'Flushed Solo preserves persisted mute array');
  // Acknowledge the transient Solo pending slot and confirm via /status: master stays -6 dB and solo mask is active.
  ackCalPendingSlot();
  assert.equal(calActiveRev,pendingMinus6Rev,'Transient Solo keeps active revision at confirmed -6 dB revision');
  assert.ok(Math.abs(activeCalCfg.master-expectedMinus6Linear)<1e-6,'Active DSP master stays -6 dB after Solo ack');
  assert.equal(activeCalCfg.outputProcessing.mute[4],false,'Channel 4 is unmuted by Solo');
  assert.equal(activeCalCfg.outputProcessing.mute[0],true,'Non-solo channel 0 is muted by Solo');
  await calNextPoll();
  assert.equal(el('sessionRevision').dataset.state,'synced');
  // Pending -3 dB Save & Apply while Solo is active, followed by Clear Solo while pending:
  // Clear Solo defers until -3 dB confirms, then clears without folding the temporary Solo mask into persisted settings or baseline.
  byPath('master').value='-3';byPath('master').listeners.input();
  await el('saveApply').onclick();
  const pendingMinus3Rev=calPendingRev;
  assert.equal(el('sessionRevision').dataset.state,'pending');
  const reqsBeforeDeferredClear=dspRequests.length;
  clearSoloBtn().onclick();
  await flushAsync();
  assert.equal(dspRequests.length,reqsBeforeDeferredClear,'Clear Solo is deferred while -3 dB persistent apply is pending');
  assert.ok(calPendingSlot&&Math.abs(calPendingSlot.playback.master-expectedMinus3Linear)<1e-6,'Pending slot still holds -3 dB persistent apply');
  ackCalPendingSlot();
  assert.ok(Math.abs(activeCalCfg.master-expectedMinus3Linear)<1e-6);
  assert.equal(activeCalCfg.outputProcessing.mute[4],false,'Confirmed -3 dB initially carries active Solo mask');
  assert.equal(activeCalCfg.outputProcessing.mute[0],true);
  await calNextPoll();
  await flushAsync();
  assert.equal(dspRequests.length,reqsBeforeDeferredClear+1,'Deferred Clear Solo flushes once -3 dB confirms');
  assert.equal(dspRequests[reqsBeforeDeferredClear].persist,false);
  assert.equal(dspRequests[reqsBeforeDeferredClear].solo,null);
  assert.ok(Math.abs(dspRequests[reqsBeforeDeferredClear].config.master-expectedMinus3Linear)<1e-6,'Deferred Clear Solo keeps confirmed -3 dB master');
  assert.deepEqual(dspRequests[reqsBeforeDeferredClear].config.outputProcessing.mute,persistedMuteBeforePending,'Deferred Clear Solo restores persisted mute flags without folding temporary Solo mask');
  assert.deepEqual(calCfg.outputProcessing.mute,persistedMuteBeforePending,'Persisted playback.json mute flags remain unpolluted by Solo');
  assert.equal(calCfg.solo,undefined,'Persisted playback.json never stores solo');
  ackCalPendingSlot();
  assert.ok(Math.abs(activeCalCfg.master-expectedMinus3Linear)<1e-6);
  assert.deepEqual(activeCalCfg.outputProcessing.mute,persistedMuteBeforePending,'Active DSP restores persisted mute flags after Clear Solo ack');
  await calNextPoll();
  assert.equal(el('sessionRevision').dataset.state,'synced');
  // Failed persistent apply (-12 dB) with Solo toggled while pending:
  // Solo defers while -12 dB is pending; once -12 dB fails, Solo flushes against the prior confirmed -3 dB baseline
  // and never promotes the failed -12 dB revision to activeConfigurationRevision.
  byPath('master').value='-12';byPath('master').listeners.input();
  await el('saveApply').onclick();
  const pendingMinus12Rev=calPendingRev;
  assert.equal(el('sessionRevision').dataset.state,'pending');
  assert.notEqual(pendingMinus12Rev,calActiveRev);
  const reqsBeforeFailedPendingSolo=dspRequests.length;
  soloBtn(3).onclick();
  soloBtn(5).onclick();
  await flushAsync();
  assert.equal(dspRequests.length,reqsBeforeFailedPendingSolo,'Solo is deferred while -12 dB persistent apply is pending');
  failCalPendingSlot('NoDspPipelineAvailable');
  await calNextPoll();
  await flushAsync();
  assert.equal(dspRequests.length,reqsBeforeFailedPendingSolo+1,'Deferred Solo flushes after failed persistent apply settles');
  assert.equal(dspRequests[reqsBeforeFailedPendingSolo].persist,false);
  assert.equal(dspRequests[reqsBeforeFailedPendingSolo].solo[3],true);
  assert.equal(dspRequests[reqsBeforeFailedPendingSolo].solo[5],true);
  assert.ok(Math.abs(dspRequests[reqsBeforeFailedPendingSolo].config.master-expectedMinus3Linear)<1e-6,'Solo after failed persistent apply uses prior confirmed -3 dB baseline instead of failed -12 dB');
  ackCalPendingSlot();
  assert.equal(calActiveRev,pendingMinus3Rev,'Transient Solo after failed persistent apply does not promote failed -12 dB revision');
  assert.ok(Math.abs(activeCalCfg.master-expectedMinus3Linear)<1e-6,'Active DSP remains at -3 dB with Solo applied');
  await calNextPoll();
  assert.equal(el('sessionRevision').dataset.state,'drift','Session remains in drift state because failed -12 dB disk revision is not active');
  clearSoloBtn().onclick();
  await flushAsync();
  ackCalPendingSlot();
  await calNextPoll();
  assert.equal(clearSoloBtn().hidden,true);
  calLiveApplyMode='applied';
  calDspReloadError=null;

  // 9. ZH localization renders localized headers and Clear Solo label.
  setLanguage('zh');
  await el('playbackTab').onclick();
  const headers=el('fields').querySelectorAll('th').map(h=>h.textContent);
  assert.ok(headers.includes('静音'),'ZH Mute header rendered');
  assert.ok(headers.includes('独奏'),'ZH Solo header rendered');
  assert.ok(headers.includes('极性'),'ZH Polarity header rendered');
 }finally{
  setLanguage(previousLanguage);
  for(const [key,value]of Object.entries(prior))globalThis[key]=value;
 }
}
console.log('PASS configuration page per-channel Mute (M), Polarity Invert (Ø), ephemeral Solo (S), Clear Solo, preset isolation, and EN/ZH labels');
