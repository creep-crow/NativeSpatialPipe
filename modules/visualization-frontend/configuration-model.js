import {outputLayouts} from './layout-presets.js';
import {t} from './i18n.js';
export {outputLayouts};
export const layoutFor=id=>outputLayouts.find(p=>p.id===id)??outputLayouts.find(p=>p.id==='7.1.4');
export const deviceChannels=value=>value.outputBackend==='wasapi'?['L','R']:layoutFor(value.outputLayout).channels;
// Pure form model: preserve existing optional/legacy fields and avoid coercing
// empty/invalid numeric entries into valid zero values.
export const channelLabels=['L','R','C','LFE','Ls','Rs','Lrs','Rrs','Ltf','Rtf','Ltr','Rtr'];
export const orders={olr:[0,1,2,3,4,5,6,7,8,9,10,11],'dvs-speakers':[0,2,1,5,4,7,6,3,10,8,9,11]};
export function getPath(object,path){return path.split('.').reduce((value,key)=>value?.[key],object);}
export function setPath(object,path,value){const keys=path.split('.');let target=object;for(const key of keys.slice(0,-1)){target[key]??={};target=target[key];}target[keys.at(-1)]=value;}
export function updateSourceSelection(value,backendChanged=false){
 const backend=value.outputBackend;
 if(backendChanged&&value.sourcePolicy!=='unified')value.sourcePolicy=backend==='aoip'?'active':'fixed';
 if((value.sourcePolicy==='unified'&&value.renderer==='lira')||(backend!=='aoip'&&value.sourcePolicy==='active'))value.sourcePolicy='fixed';
 if(value.sourcePolicy==='unified')value.sourceStream=0;
 else{
  delete value.unifiedSlotProfile;
  delete value.unifiedPrimaryPolicy;
 }
 if(value.pcmCapture?.routeToOutput&&(backend!=='wasapi'||value.sourcePolicy==='unified'))
  value.pcmCapture.routeToOutput=false;
 if(value.wasapiUpmix?.enabled&&(value.sourcePolicy!=='unified'||value.outputLayout!=='7.1.4'))
  value.wasapiUpmix.enabled=false;
 return value;
}
export function prepare(config,id){
 const value=structuredClone(config);
 if(id==='playback'){
  value.outputBackend??='asio';value.sourcePolicy??='fixed';value.aoip??={interfaceIp:'',masterIp:'',mac:'',name:'NSP Native AoIP',prebufferFrames:960,txLatencyUs:4000,framesPerPacket:32};value.aoip.name??='NSP Native AoIP';value.aoip.prebufferFrames??=960;value.aoip.txLatencyUs??=4000;value.aoip.framesPerPacket??=32;
  value.recording??={};value.recording.pcm??=false;value.recording.telemetrySnapshots??=false;value.recording.rawStreamStats??=false;
  if(value.notebookFilterFile&&!value.lsac){
   value.lsac={enabled:true,filterFile:value.notebookFilterFile,virtualBass:value.notebookVirtualBass,loudness:value.outputProcessing?.loudness};
   delete value.notebookFilterFile;delete value.notebookVirtualBass;
   if(value.outputProcessing)delete value.outputProcessing.loudness;
   if(value.outputLayout==='2.0')value.outputLayout='7.1.4';
  }
  if(value.lsac?.enabled){
   value.lsac.virtualBass??={};
   const bass=value.lsac.virtualBass;bass.enabled??=false;bass.amount??=0.18;bass.highpassHz??=130;
  }
  value.outputLayout??='7.1.4';
  const inactiveLayout=value.outputBackend==='wasapi'&&value.preservedOutputLayout?value.preservedOutputLayout:value.outputLayout;
  const layoutCount=layoutFor(inactiveLayout).channels.length;
  if(value.outputBackend==='wasapi'||value.lsac?.enabled){
   value.lsac??={enabled:value.outputBackend==='wasapi',filterFile:''};
   value.lsac.trim??=(value.outputProcessing?.trim?.length===2?value.outputProcessing.trim.slice():[1,1]);
   value.lsac.delayFrames??=(value.outputProcessing?.delayFrames?.length===2?value.outputProcessing.delayFrames.slice():[0,0]);
  }
  if(value.renderer==='olr')value.renderer='roar';
  value.mode=value.renderer==='lira'?null:(value.mode??'olr');value.channelOrder??='olr';value.rendererDll??='';
  value.outputProcessing??={};value.outputProcessing.bypass??=false;
  value.outputProcessing.trim??=Array(layoutCount).fill(1);value.outputProcessing.delayFrames??=Array(layoutCount).fill(0);
  value.outputProcessing.limiter??={};
  for(const limiter of [value.outputProcessing.limiter,value.lsac?.limiter]){
   if(!limiter)continue;
   limiter.enabled??=true;limiter.ceiling??=0.99;limiter.releaseMs??=50;limiter.lookaheadFrames??=48;
  }
  value.routing??={};value.routing.physicalChannels??=Array.from({length:layoutCount},(_,i)=>i);
  value.sourceStream??=0;value.sampleRate??=48000;value.bufferFrames??=0;value.master??=1;value.clockSync??=true;value.prebufferFrames??=0;value.drainTimeoutMs??=5000;
 }
 if(value.roarCustomLayout?.measurementFile==='')value.roarCustomLayout.measurementFile=null;
 return value;
}
export const DSP_SAMPLE_RATE=48000;
export const MIN_LINEAR_GAIN=0;
export const MAX_LINEAR_GAIN=16;
export const MAX_GAIN_DB=20*Math.log10(MAX_LINEAR_GAIN);
export const MIN_DELAY_FRAMES=0;
export const MAX_DELAY_FRAMES=48000;
export const MAX_DELAY_MS=(MAX_DELAY_FRAMES*1000)/DSP_SAMPLE_RATE;
export const MUTE_DB_TOKEN='-inf';
export function linearToDb(linear){
 const value=Number(linear);
 if(!Number.isFinite(value)||value<0)return Number.NaN;
 if(value===0)return -Infinity;
 return 20*Math.log10(value);
}
export function dbToLinear(db){
 if(db===-Infinity)return 0;
 const value=Number(db);
 if(!Number.isFinite(value))return Number.NaN;
 const linear=10**(value/20);
 return linear===0?0:linear;
}
export function framesToMs(frames,sampleRate=DSP_SAMPLE_RATE){
 const value=Number(frames);
 if(!Number.isFinite(value)||!Number.isFinite(sampleRate)||sampleRate<=0)return Number.NaN;
 const ms=(value*1000)/sampleRate;
 return ms===0?0:ms;
}
export function msToFrames(ms,sampleRate=DSP_SAMPLE_RATE){
 const value=Number(ms);
 if(!Number.isFinite(value)||!Number.isFinite(sampleRate)||sampleRate<=0)return Number.NaN;
 const frames=Math.round((value*sampleRate)/1000);
 return frames===0?0:frames;
}
export function formatDbInput(linear){
 const value=Number(linear);
 if(!Number.isFinite(value)||value<0)return '';
 if(value===0)return MUTE_DB_TOKEN;
 const rounded=Math.round(linearToDb(value)*100)/100;
 return String(rounded===0?0:rounded);
}
export function formatMsInput(frames,sampleRate=DSP_SAMPLE_RATE){
 const value=Number(frames);
 if(!Number.isFinite(value))return '';
 const rounded=Math.round(framesToMs(value,sampleRate)*1000)/1000;
 return String(rounded===0?0:rounded);
}
export function isMuteDbText(text){
 const normalized=String(text??'').trim().toLowerCase().replace(/\s*db$/,'').trim();
 return normalized==='-inf'||normalized==='-infinity'||normalized==='-∞';
}
export function parseGainInput(text,unit='db'){
 const trimmed=String(text??'').trim();
 if(trimmed==='')throw Error(t('model.error.emptyNumber'));
 if(unit==='db'){
  if(isMuteDbText(trimmed))return 0;
  const db=Number(trimmed);
  if(!Number.isFinite(db))throw Error(t('model.error.invalidDb'));
  if(db>MAX_GAIN_DB+1e-6)throw Error(t('model.error.gainOutOfRange'));
  const linear=dbToLinear(db);
  if(!Number.isFinite(linear)||linear<MIN_LINEAR_GAIN)throw Error(t('model.error.gainOutOfRange'));
  return Math.min(MAX_LINEAR_GAIN,linear);
 }
 const linear=numeric(trimmed,false);
 if(linear<MIN_LINEAR_GAIN||linear>MAX_LINEAR_GAIN)throw Error(t('model.error.gainOutOfRange'));
 return linear===0?0:linear;
}
export function parseDelayInput(text,unit='ms',sampleRate=DSP_SAMPLE_RATE){
 const trimmed=String(text??'').trim();
 if(trimmed==='')throw Error(t('model.error.emptyNumber'));
 if(unit==='ms'){
  const ms=numeric(trimmed,false);
  const maxMs=framesToMs(MAX_DELAY_FRAMES,sampleRate);
  if(ms<0||ms>maxMs+1e-9)throw Error(t('model.error.delayOutOfRange'));
  return Math.min(MAX_DELAY_FRAMES,Math.max(MIN_DELAY_FRAMES,msToFrames(ms,sampleRate)));
 }
 const frames=numeric(trimmed,true);
 if(frames<MIN_DELAY_FRAMES||frames>MAX_DELAY_FRAMES)throw Error(t('model.error.delayOutOfRange'));
 return frames===0?0:frames;
}
export function numeric(text,integer=false){if(text.trim()==='')throw Error(t('model.error.emptyNumber'));const number=Number(text);if(!Number.isFinite(number)||(integer&&!Number.isInteger(number)))throw Error(t(integer?'model.error.invalidInteger':'model.error.invalidNumber'));return number;}
export function finish(value,{preserveInactive=false}={}){
 if(value.sourcePolicy==='unified'&&value.pcmCapture)delete value.pcmCapture.inputEndpointId;
 if(value.outputBackend!=='aoip'&&!value.aoip?.interfaceIp&&!value.aoip?.masterIp&&!value.aoip?.mac)value.aoip=null;
 if(value.pcmCapture?.enabled===false){
  if(value.pcmCapture.routeToOutput)value.pcmCapture.routeToOutput=false;
  if(value.wasapiUpmix?.enabled)value.wasapiUpmix.enabled=false;
  if(value.browserIdentity?.enabled)value.browserIdentity.enabled=false;
  if(value.pcmCapture.browserIdentity?.enabled)value.pcmCapture.browserIdentity.enabled=false;
 }
 if(value.wasapiUpmix?.cpuFallbackDll==='')value.wasapiUpmix.cpuFallbackDll=null;
 if(value.renderer==='lira'){value.mode=null;if(!preserveInactive){delete value.positionMapping;delete value.roarCustomLayout;}}else value.mode='olr';
 if(!preserveInactive&&value.channelOrder!=='custom'&&value.routing)delete value.routing.sourceChannelIndices;
 if(!preserveInactive&&value.outputBackend!=='wasapi')delete value.preservedOutputLayout;
 if(value.roarCustomLayout?.measurementFile==='')value.roarCustomLayout.measurementFile=null;
 return value;
}

// Migrate only on an explicit layout choice; never silently reshape raw JSON.
export function migrateLayout(value,oldId,newId){
 const channels=id=>id==='2.0'?['L','R']:layoutFor(id).channels;
 const old=channels(oldId),next=channels(newId);
 const indices=value.channelOrder==='custom'?(value.routing?.sourceChannelIndices??old.map((_,i)=>i)):value.channelOrder==='dvs-speakers'?orders['dvs-speakers']:old.map((_,i)=>i);
 const devices=new Map(indices.map((source,slot)=>[old[source],value.routing?.physicalChannels?.[slot]??slot]));
 const used=new Set(next.filter(c=>devices.has(c)).map(c=>devices.get(c)));let available=0;
 const physical=next.map(c=>{if(devices.has(c))return devices.get(c);while(used.has(available))available++;used.add(available);return available++;});
 const trims=value.outputProcessing?.trim??old.map(()=>1),delays=value.outputProcessing?.delayFrames??old.map(()=>0);
 value.outputProcessing??={};value.outputProcessing.trim=next.map(c=>old.includes(c)?trims[old.indexOf(c)]:1);value.outputProcessing.delayFrames=next.map(c=>old.includes(c)?delays[old.indexOf(c)]:0);
 value.outputLayout=newId;value.channelOrder='olr';value.routing={physicalChannels:physical};return value;
}

function canonicalize(value){
 if(Array.isArray(value))return value.map(canonicalize);
 if(value&&typeof value==='object'){
  const sorted={};
  for(const key of Object.keys(value).sort()){
   if(value[key]!==undefined)sorted[key]=canonicalize(value[key]);
  }
  return sorted;
 }
 return value;
}

function stripLiveDspFields(config){
 const copy=finish(prepare(config,'playback'));
 delete copy.master;
 if(copy.outputProcessing){
  delete copy.outputProcessing.bypass;
  delete copy.outputProcessing.trim;
  delete copy.outputProcessing.delayFrames;
  delete copy.outputProcessing.limiter;
  if(Object.keys(copy.outputProcessing).length===0)delete copy.outputProcessing;
 }
 if(copy.lsac){
  delete copy.lsac.gain;
  delete copy.lsac.limiter;
  delete copy.lsac.trim;
  delete copy.lsac.delayFrames;
 }
 return canonicalize(copy);
}

export function hasStructuralChanges(savedConfig,nextConfig){
 if(!savedConfig||!nextConfig)return false;
 return JSON.stringify(stripLiveDspFields(savedConfig))!==JSON.stringify(stripLiveDspFields(nextConfig));
}
