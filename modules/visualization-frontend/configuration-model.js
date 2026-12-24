import {outputLayouts} from './layout-presets.js';
import {t} from './i18n.js';
export {outputLayouts};
export const layoutFor=id=>outputLayouts.find(p=>p.id===id)??outputLayouts.find(p=>p.id==='7.1.4');
export const deviceChannels=value=>value.outputBackend==='wasapi'?['L','R']:layoutFor(value.outputLayout).channels;
// Pure form model: preserve existing optional/legacy fields and avoid coercing
// empty/invalid numeric entries into valid zero values.
export const channelLabels=['L','R','C','LFE','Ls','Rs','Lrs','Rrs','Ltf','Rtf','Ltr','Rtr'];
export const EQ_FILTER_TYPES=['PK','LS','HS','LP','HP','NO','AP'];
export const EQ_MAX_BANDS=16;
export function defaultEqConfig(){return {enabled:false,preampDb:0,globalBands:[],channelBands:{}};}
export function normalizeEqBand(band={}){
 return {
  enabled:band.enabled!==false,
  type:EQ_FILTER_TYPES.includes(band.type)?band.type:'PK',
  frequencyHz:Number.isFinite(Number(band.frequencyHz))?Number(band.frequencyHz):1000,
  gainDb:Number.isFinite(Number(band.gainDb))?Number(band.gainDb):0,
  q:Number.isFinite(Number(band.q))?Number(band.q):1.41
 };
}
export function computeBiquadCoeffs(band,sampleRate=48000){
 const f0=Math.min(23900,Math.max(10,Number(band?.frequencyHz)||1000));
 const q=Math.min(30,Math.max(0.1,Number(band?.q)||1.41));
 const gainDb=Math.min(24,Math.max(-24,Number(band?.gainDb)||0));
 const omega=(2*Math.PI*f0)/sampleRate;
 const sinW=Math.sin(omega),cosW=Math.cos(omega);
 const alpha=sinW/(2*q);
 const A=10**(gainDb/40);
 const twoSqrtAAlpha=2*Math.sqrt(A)*alpha;
 let b0=1,b1=0,b2=0,a0=1,a1=0,a2=0;
 switch(band?.type){
  case 'PK':
   b0=1+alpha*A;b1=-2*cosW;b2=1-alpha*A;a0=1+alpha/A;a1=-2*cosW;a2=1-alpha/A;break;
  case 'LS':
   b0=A*((A+1)-(A-1)*cosW+twoSqrtAAlpha);
   b1=2*A*((A-1)-(A+1)*cosW);
   b2=A*((A+1)-(A-1)*cosW-twoSqrtAAlpha);
   a0=(A+1)+(A-1)*cosW+twoSqrtAAlpha;
   a1=-2*((A-1)+(A+1)*cosW);
   a2=(A+1)+(A-1)*cosW-twoSqrtAAlpha;break;
  case 'HS':
   b0=A*((A+1)+(A-1)*cosW+twoSqrtAAlpha);
   b1=-2*A*((A-1)+(A+1)*cosW);
   b2=A*((A+1)+(A-1)*cosW-twoSqrtAAlpha);
   a0=(A+1)-(A-1)*cosW+twoSqrtAAlpha;
   a1=2*((A-1)-(A+1)*cosW);
   a2=(A+1)-(A-1)*cosW-twoSqrtAAlpha;break;
  case 'LP':
   b0=(1-cosW)*0.5;b1=1-cosW;b2=(1-cosW)*0.5;a0=1+alpha;a1=-2*cosW;a2=1-alpha;break;
  case 'HP':
   b0=(1+cosW)*0.5;b1=-(1+cosW);b2=(1+cosW)*0.5;a0=1+alpha;a1=-2*cosW;a2=1-alpha;break;
  case 'NO':
   b0=1;b1=-2*cosW;b2=1;a0=1+alpha;a1=-2*cosW;a2=1-alpha;break;
  case 'AP':
   b0=1-alpha;b1=-2*cosW;b2=1+alpha;a0=1+alpha;a1=-2*cosW;a2=1-alpha;break;
 }
 const invA0=1/a0;
 return {b0:b0*invA0,b1:b1*invA0,b2:b2*invA0,a1:a1*invA0,a2:a2*invA0};
}
export function evaluateEqMagnitudeDb(bands,freqHz,preampDb=0,sampleRate=48000){
 const w=(2*Math.PI*freqHz)/sampleRate;
 const cosW=Math.cos(w),sinW=Math.sin(w),cos2W=Math.cos(2*w),sin2W=Math.sin(2*w);
 let totalDb=Number.isFinite(Number(preampDb))?Number(preampDb):0;
 for(const band of bands??[]){
  if(!band||band.enabled===false)continue;
  const {b0,b1,b2,a1,a2}=computeBiquadCoeffs(band,sampleRate);
  const numRe=b0+b1*cosW+b2*cos2W;
  const numIm=-(b1*sinW+b2*sin2W);
  const denRe=1+a1*cosW+a2*cos2W;
  const denIm=-(a1*sinW+a2*sin2W);
  const numMag=Math.hypot(numRe,numIm);
  const denMag=Math.hypot(denRe,denIm);
  totalDb+=20*Math.log10(Math.max(1e-12,numMag/Math.max(1e-12,denMag)));
 }
 return totalDb;
}
const EQ_TYPE_ALIASES={
 PK:'PK',PEQ:'PK',
 LS:'LS',LSC:'LS',LSQ:'LS',
 HS:'HS',HSC:'HS',HSQ:'HS',
 LP:'LP',LPQ:'LP',
 HP:'HP',HPQ:'HP',
 NO:'NO',NOTCH:'NO',
 AP:'AP',APQ:'AP'
};
export function parseEqFilterText(text){
 const bands=[];
 let preampDb=null;
 let skipped=0;
 const lines=String(text??'').split(/\r?\n/);
 for(const rawLine of lines){
  const line=rawLine.trim();
  if(!line||line.startsWith('#')||line.startsWith('*')||/^notes:/i.test(line))continue;
  const preampMatch=line.match(/^Preamp\s*:\s*([+-]?\d+(?:\.\d+)?)\s*dB\b/i);
  if(preampMatch){
   const val=Number(preampMatch[1]);
   if(Number.isFinite(val))preampDb=Math.min(24,Math.max(-24,val));
   continue;
  }
  const filterMatch=line.match(/^Filter(?:\s+\d+)?\s*:\s*(ON|OFF)\s+([A-Za-z0-9]+)\s+(.*)$/i);
  if(!filterMatch)continue;
  const enabled=filterMatch[1].toUpperCase()==='ON';
  const rawType=filterMatch[2].toUpperCase();
  if(rawType==='NONE')continue;
  const type=EQ_TYPE_ALIASES[rawType];
  if(!type){skipped++;continue;}
  const rest=filterMatch[3];
  const fcMatch=rest.match(/\bFc\s+([+-]?\d+(?:\.\d+)?)\s*(?:Hz)?\b/i);
  if(!fcMatch){skipped++;continue;}
  const frequencyHz=Number(fcMatch[1]);
  const gainMatch=rest.match(/\bGain\s+([+-]?\d+(?:\.\d+)?)\s*(?:dB)?\b/i);
  const gainDb=gainMatch?Number(gainMatch[1]):0;
  const qMatch=rest.match(/\bQ\s+([+-]?\d+(?:\.\d+)?)\b/i);
  const defaultQ=(type==='LS'||type==='HS'||type==='LP'||type==='HP')?0.707:1.41;
  const q=qMatch?Number(qMatch[1]):defaultQ;
  if(!Number.isFinite(frequencyHz)||!Number.isFinite(gainDb)||!Number.isFinite(q)){skipped++;continue;}
  if(bands.length>=EQ_MAX_BANDS){skipped++;continue;}
  bands.push({
   enabled,
   type,
   frequencyHz:Math.min(23900,Math.max(10,frequencyHz)),
   gainDb:Math.min(24,Math.max(-24,gainDb)),
   q:Math.min(30,Math.max(0.1,q))
  });
 }
 return {preampDb,bands,skipped};
}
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
  if(value.outputProcessing.eq&&typeof value.outputProcessing.eq==='object'){
   const eq=value.outputProcessing.eq;
   eq.enabled??=false;
   eq.preampDb??=0;
   eq.globalBands=Array.isArray(eq.globalBands)?eq.globalBands.map(normalizeEqBand):[];
   const nextChannelBands={};
   if(eq.channelBands&&typeof eq.channelBands==='object'){
    for(const [ch,list] of Object.entries(eq.channelBands)){
     if(Array.isArray(list))nextChannelBands[ch]=list.map(normalizeEqBand);
    }
   }
   eq.channelBands=nextChannelBands;
  }
  value.routing??={};value.routing.physicalChannels??=Array.from({length:layoutCount},(_,i)=>i);
  value.sourceStream??=0;value.sampleRate??=48000;value.bufferFrames??=0;value.master??=1;value.clockSync??=true;value.prebufferFrames??=0;value.drainTimeoutMs??=5000;
 }
 if(value.roarCustomLayout?.measurementFile==='')value.roarCustomLayout.measurementFile=null;
 return value;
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
 if(value.outputProcessing?.eq&&typeof value.outputProcessing.eq==='object'){
  const eq=value.outputProcessing.eq;
  const cleanedChannels={};
  if(eq.channelBands&&typeof eq.channelBands==='object'){
   for(const [ch,list] of Object.entries(eq.channelBands)){
    if(Array.isArray(list)&&list.length>0)cleanedChannels[ch]=list;
   }
  }
  eq.channelBands=cleanedChannels;
  eq.globalBands=Array.isArray(eq.globalBands)?eq.globalBands:[];
 }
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
  delete copy.outputProcessing.eq;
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
