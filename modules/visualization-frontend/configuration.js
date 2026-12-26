import {orders,getPath,setPath,prepare,numeric,finish,outputLayouts,layoutFor,deviceChannels,migrateLayout,updateSourceSelection,hasStructuralChanges,DSP_SAMPLE_RATE,EQ_FILTER_TYPES,EQ_MAX_BANDS,defaultEqConfig,evaluateEqMagnitudeDb,parseEqFilterText,linearToDb,formatDbInput,formatMsInput,parseGainInput,parseDelayInput,MAX_LINEAR_GAIN,MAX_DELAY_FRAMES,MAX_DELAY_MS} from './configuration-model.js';
import {t,uiReady} from './i18n.js';
import {visuallyHideLabel,syncToggleGroup,announceStatus} from './a11y.js';
await uiReady;
const $=id=>document.getElementById(id);
const GAIN_UNIT_STORAGE_KEY='nsp.config.gainUnit';
const DELAY_UNIT_STORAGE_KEY='nsp.config.delayUnit';
function readStoredUnit(key,allowed,fallback){
 try{const value=globalThis.localStorage?.getItem?.(key);return allowed.includes(value)?value:fallback;}catch{return fallback;}
}
function writeStoredUnit(key,value){
 try{globalThis.localStorage?.setItem?.(key,value);}catch{}
}
let gainUnit=readStoredUnit(GAIN_UNIT_STORAGE_KEY,['db','linear'],'db');
let delayUnit=readStoredUnit(DELAY_UNIT_STORAGE_KEY,['ms','frames'],'ms');
let gainUnitButtons=[],delayUnitButtons=[],unitFieldBindings=[];
let masterLabelEl=null,trimHeaderEl=null,delayHeaderEl=null;
let token='',id='playback',loaded=null,working=null,dirty=false,loading=false,rawDirty=false,routePreview=null,hostConnected=false,tokenRefreshPromise=null;
let activeSessionRevision=null,pendingSessionRevision=null,dspReloadError=null,sessionRunning=false,activePlaybackBaseline=null;
let registeredDrivers=[],registeredEndpoints=[],endpointPickers=[],endpointsRefreshing=false,lastStatus=null;
const CUSTOM_ENDPOINT_VALUE='__custom__';
let presets=[],selectedPresetName='',activePresetName=null,previousPresetName=null,presetBusy=false,writeBusy=false;
let editGeneration=0,tabGeneration=0,writeGeneration=0,pollTimer=null,pollInFlight=false,pollPendingDelay=null;
let eqScope='Global';
const TEST_SIGNAL_MIN_LEVEL=-60,TEST_SIGNAL_MAX_LEVEL=-6,TEST_SIGNAL_DEFAULT_LEVEL=-20;
const TEST_SIGNAL_MIN_FREQ=20,TEST_SIGNAL_MAX_FREQ=20000,TEST_SIGNAL_DEFAULT_FREQ=1000;
const TEST_SIGNAL_LEASE_SECONDS=60,TEST_SIGNAL_KEEPALIVE_MS=30000;
const testSignal={active:false,busy:false,stopPending:false,stopFailed:false,needsReconcile:false,waveform:'pink',channel:null,frequencyHz:TEST_SIGNAL_DEFAULT_FREQ,levelDbfs:TEST_SIGNAL_DEFAULT_LEVEL,remainingSeconds:0,expiresAtMs:0,lastLeaseRefreshMs:0};
let testSignalCountdownTimer=null;
let testSignalUi={waveButtons:[],freqWrap:null,freqInput:null,levelInput:null,indicator:null,indicatorLabel:null,countdownEl:null,stopBtn:null,hintEl:null,rowBindings:[]};
const openDisclosures=new Set();
const formats=['WindowsSonic','DTSXForHomeTheater','DolbyAtmosForHomeTheater','DolbyAtmosForHeadphones','DolbyAtmosForSpeakers','DTSHeadphoneX','DTSXUltra'];
const errorGuidance={
 RevisionConflict:{key:'config.err.RevisionConflict'},
 RestartRequiredForStructuralChange:{key:'config.err.RestartRequiredForStructuralChange'},
 DspReloadUnavailable:{key:'config.err.DspReloadUnavailable'},
 DspReloadFailed:{key:'config.err.DspReloadFailed'},
 ConfigurationBusy:{key:'config.err.ConfigurationBusy'},
 InvalidJson:{field:null,key:'config.err.InvalidJson'},
 SyntaxError:{field:null,key:'config.err.SyntaxError'},
 UnknownField:{field:null,key:'config.err.UnknownField'},
 AoipRequires48000:{field:'sampleRate',key:'config.err.AoipRequires48000'},
 WasapiRequiresLsac48000:{field:'sampleRate',key:'config.err.WasapiRequiresLsac48000'},
 InvalidWasapiPeriod:{field:'wasapi.periodFrames',key:'config.err.InvalidWasapiPeriod'},
 InvalidWasapiMode:{field:'wasapi.mode',key:'config.err.InvalidWasapiMode'},
 InvalidWasapiEndpoint:{field:'wasapi.endpointId',key:'config.err.InvalidWasapiEndpoint'},
 WasapiConfigRequired:{field:'wasapi.endpointId',key:'config.err.WasapiConfigRequired'},
 InvalidOutputBackend:{field:'outputBackend',key:'config.err.InvalidOutputBackend'},
 UnsupportedOutputLayout:{field:'outputLayout',key:'config.err.UnsupportedOutputLayout'},
 ReservedCustomLayoutNotReady:{field:'outputLayout',key:'config.err.ReservedCustomLayoutNotReady'},
 LsacRequires714Wasapi:{field:'outputLayout',key:'config.err.LsacRequires714Wasapi'},
 LsacFilterRequired:{field:'lsac.filterFile',key:'config.err.LsacFilterRequired'},
 LsacAdapterRequired:{field:'lsac.filterFile',key:'config.err.LsacAdapterRequired'},
 ConflictingLsacConfig:{field:'lsac.filterFile',key:'config.err.ConflictingLsacConfig'},
 InvalidVirtualBass:{field:'lsac.virtualBass.amount',key:'config.err.InvalidVirtualBass'},
 DuplicatePhysicalChannel:{field:'routing.physicalChannels.0',key:'config.err.DuplicatePhysicalChannel'},
 InvalidPhysicalChannel:{field:'routing.physicalChannels.0',key:'config.err.InvalidPhysicalChannel'},
 InvalidPhysicalChannelCount:{field:'routing.physicalChannels.0',key:'config.err.InvalidPhysicalChannelCount'},
 CustomRoutingRequired:{field:'channelOrder',key:'config.err.CustomRoutingRequired'},
 InvalidSourceChannelCount:{field:'channelOrder',key:'config.err.InvalidSourceChannelCount'},
 InvalidSourceChannel:{field:'channelOrder',key:'config.err.InvalidSourceChannel'},
 CustomRoutingNeedsCustomOrder:{field:'channelOrder',key:'config.err.CustomRoutingNeedsCustomOrder'},
 DvsOrderRequires714:{field:'channelOrder',key:'config.err.DvsOrderRequires714'},
 UnknownOutputOrder:{field:'channelOrder',key:'config.err.UnknownOutputOrder'},
 InvalidCalibrationChannelCount:{field:'outputProcessing.trim.0',key:'config.err.InvalidCalibrationChannelCount'},
 InvalidOutputConfig:{field:'master',key:'config.err.InvalidOutputConfig'},
 InvalidDesktopPlayback:{field:'driver',key:'config.err.InvalidDesktopPlayback'},
 InvalidDesktopPlaybackPath:{field:'bridgeDll',key:'config.err.InvalidDesktopPlaybackPath'},
 InvalidRendererMode:{field:'renderer',key:'config.err.InvalidRendererMode'},
 RoarOptionsWithLiraBackend:{field:'renderer',key:'config.err.RoarOptionsWithLiraBackend'},
 OlrOptionsWithLiraBackend:{field:'positionMapping.mode',key:'config.err.OlrOptionsWithLiraBackend'},
 InvalidPositionMapping:{field:'positionMapping.reference',key:'config.err.InvalidPositionMapping'},
 AoipConfigRequired:{field:'aoip.interfaceIp',key:'config.err.AoipConfigRequired'},
 InvalidAoipIp:{field:'aoip.interfaceIp',key:'config.err.InvalidAoipIp'},
 InvalidAoipConfig:{field:'aoip.txLatencyUs',key:'config.err.InvalidAoipConfig'},
 InvalidSourcePolicy:{field:'sourcePolicy',key:'config.err.InvalidSourcePolicy'},
 UnifiedInputRequired:{field:'sourcePolicy',key:'config.err.UnifiedInputRequired'},
 UnifiedInputRequiresRoarStreamZero:{field:'sourcePolicy',key:'config.err.UnifiedInputRequiresRoarStreamZero'},
 UnifiedInputConflictsWithDedicatedPcm:{field:'sourcePolicy',key:'config.err.UnifiedInputConflictsWithDedicatedPcm'},
 WasapiRequiresFixedSource:{field:'sourcePolicy',key:'config.err.WasapiRequiresFixedSource'},
 InvalidPcmInputEndpoint:{field:'pcmCapture.inputEndpointId',key:'config.err.InvalidPcmInputEndpoint'},
 PcmInputEqualsOutput:{field:'pcmCapture.inputEndpointId',key:'config.err.PcmInputEqualsOutput'},
 PcmCaptureDisabled:{field:'pcmCapture.enabled',key:'config.err.PcmCaptureDisabled'},
 PcmOutputRequiresWasapi:{field:'outputBackend',key:'config.err.PcmOutputRequiresWasapi'},
 BrowserIdentityRequiresPcm:{field:'pcmCapture.enabled',key:'config.err.BrowserIdentityRequiresPcm'},
 UpmixRequiresUnifiedPcm714:{field:'wasapiUpmix.enabled',key:'config.err.UpmixRequiresUnifiedPcm714'},
 UpmixPathRequired:{field:'wasapiUpmix.dllPath',key:'config.err.UpmixPathRequired'},
 InvalidConfig:{field:'version',key:'config.err.InvalidConfig'},
 InvalidConfigPath:{field:null,key:'config.err.InvalidConfigPath'},
 InvalidPresetName:{field:null,key:'config.err.InvalidPresetName'},
 PresetNotFound:{field:null,key:'config.err.PresetNotFound'},
 PresetAlreadyExists:{field:null,key:'config.err.PresetAlreadyExists'},
 WriteAuthorizationRequired:{field:null,key:'config.err.WriteAuthorizationRequired'},
 SessionNotRunning:{field:null,key:'config.err.SessionNotRunning'},
 TestSignalUnavailable:{field:null,key:'config.err.TestSignalUnavailable'},
 TestSignalStopFailed:{field:null,key:'config.err.TestSignalStopFailed'},
 InvalidTestSignalConfig:{field:null,key:'config.err.InvalidTestSignalConfig'},
 InvalidTestSignalWaveform:{field:null,key:'config.err.InvalidTestSignalWaveform'},
 InvalidTestSignalChannel:{field:null,key:'config.err.InvalidTestSignalChannel'},
 InvalidTestSignalFrequency:{field:null,key:'config.err.InvalidTestSignalFrequency'},
 InvalidTestSignalLevel:{field:null,key:'config.err.InvalidTestSignalLevel'}
};
function shortRev(rev){return rev?String(rev).slice(0,8):'';}
function message(text,error=false){$('result').textContent=text;$('result').dataset.error=String(error);}
function markDirty(){editGeneration++;dirty=true;$('dirtyState').dataset.tone='dirty';announceStatus($('dirtyState'),'config.dirty.unsaved');updateActionButtons();}
async function api(path,options={}){
 let response;
 try{
  response=await fetch('/api/web/'+path,{cache:'no-store',...options});
 }catch(cause){
  const error=Error(t('config.error.hostOffline'));
  error.code='WebApiHostOffline';
  error.offline=true;
  error.cause=cause;
  throw error;
 }
 const contentType=response.headers?.get?.('content-type')??null;
 const isJson=contentType===null?true:/\bjson\b/i.test(contentType);
 if(!response.ok){
  let data=null;
  if(isJson){
   try{data=await response.json();}catch{data=null;}
  }
  if(data&&typeof data==='object'&&data.error){
   const error=Error(data.error);
   error.status=response.status;error.code=data.error;error.field=data.field??null;error.expected=data.expected??null;
   throw error;
  }
  const error=Error(isJson?`HTTP ${response.status}`:t('config.error.hostApiUnavailable'));
  error.status=response.status;
  error.code=isJson?'HttpError':'WebApiHostOffline';
  error.offline=!isJson||response.status===502||response.status===503||response.status===504;
  throw error;
 }
 if(!isJson){
  const error=Error(t('config.error.hostApiUnavailable'));
  error.status=response.status;
  error.code='WebApiHostOffline';
  error.offline=true;
  throw error;
 }
 try{
  return await response.json();
 }catch(cause){
  const error=Error(t('config.error.invalidResponse'));
  error.status=response.status;
  error.code='InvalidResponse';
  error.offline=true;
  error.cause=cause;
  throw error;
 }
}
async function refreshWriteToken(){
 if(tokenRefreshPromise)return tokenRefreshPromise;
 tokenRefreshPromise=(async()=>{
  const bootstrapData=await api('bootstrap');
  if(bootstrapData&&typeof bootstrapData.token==='string'&&bootstrapData.token){
   token=bootstrapData.token;
  }
  return token;
 })();
 try{
  return await tokenRefreshPromise;
 }finally{
  tokenRefreshPromise=null;
 }
}
async function ensureAuthorizedWrite(path,options={}){
 const send=()=>{
  const headers={'Content-Type':'application/json',...(options.headers??{}),'X-NSP-Token':token};
  return api(path,{...options,headers});
 };
 try{
  return await send();
 }catch(error){
  if(error?.status===403&&error?.code==='WriteAuthorizationRequired'){
   try{
    await refreshWriteToken();
   }catch(refreshError){
    throw refreshError?.offline?refreshError:error;
   }
   return await send();
  }
  throw error;
 }
}
async function ensureAuthorizedGet(path){
 const send=()=>api(path,{headers:{'X-NSP-Token':token}});
 try{
  return await send();
 }catch(error){
  if(error?.status===403&&error?.code==='WriteAuthorizationRequired'){
   try{
    await refreshWriteToken();
   }catch(refreshError){
    throw refreshError?.offline?refreshError:error;
   }
   return await send();
  }
  throw error;
 }
}
function stopTestSignalCountdown(){
 if(testSignalCountdownTimer!=null){
  clearInterval(testSignalCountdownTimer);
  testSignalCountdownTimer=null;
 }
}
function clearTestSignalState(){
 testSignal.active=false;
 testSignal.channel=null;
 testSignal.remainingSeconds=0;
 testSignal.expiresAtMs=0;
 testSignal.stopPending=false;
 testSignal.stopFailed=false;
 testSignal.needsReconcile=false;
 stopTestSignalCountdown();
}
function startTestSignalCountdown(){
 stopTestSignalCountdown();
 if(!testSignal.active||typeof setInterval!=='function')return;
 testSignalCountdownTimer=setInterval(()=>{
  if(!testSignal.active){stopTestSignalCountdown();return;}
  const left=Math.max(0,Math.ceil((testSignal.expiresAtMs-Date.now())/1000));
  testSignal.remainingSeconds=left;
  if(left===0){
   stopTestSignalCountdown();
   if(testSignal.stopFailed||testSignal.stopPending||testSignal.needsReconcile){
    testSignal.needsReconcile=true;
    void reconcileTestSignalStatus();
   }else{
    clearTestSignalState();
   }
  }
  updateTestSignalUi();
 },1000);
 testSignalCountdownTimer?.unref?.();
}
function applyTestSignalServerState(data){
 if(!data||typeof data!=='object')return;
 const running=Boolean(data.running??sessionRunning);
 const active=Boolean(data.active)&&running;
 const stopPending=Boolean(data.stopPending)&&running;
 const serverError=typeof data.error==='string'&&data.error.length>0?data.error:null;
 const hadStopFailure=testSignal.stopFailed;
 testSignal.stopPending=stopPending;
 testSignal.active=active;
 if(active){
  const failedApply=Boolean(serverError);
  if(failedApply)testSignal.stopFailed=true;
  testSignal.needsReconcile=stopPending||failedApply;
  if(typeof data.waveform==='string'&&['pink','white','sine'].includes(data.waveform))testSignal.waveform=data.waveform;
  if(Number.isInteger(data.channel)&&data.channel>=0)testSignal.channel=data.channel;
  if(Number.isFinite(Number(data.frequencyHz)))testSignal.frequencyHz=Number(data.frequencyHz);
  if(Number.isFinite(Number(data.levelDbfs)))testSignal.levelDbfs=Number(data.levelDbfs);
  const rem=Number.isFinite(Number(data.remainingSeconds))?Math.max(0,Math.round(Number(data.remainingSeconds))):TEST_SIGNAL_LEASE_SECONDS;
  testSignal.remainingSeconds=rem;
  testSignal.expiresAtMs=Date.now()+rem*1000;
  startTestSignalCountdown();
  if(failedApply&&!hadStopFailure){
   applyValidationError({code:'TestSignalStopFailed'});
  }
 }else if(stopPending){
  testSignal.needsReconcile=true;
  stopTestSignalCountdown();
 }else{
  clearTestSignalState();
 }
 updateTestSignalUi();
}
async function reconcileTestSignalStatus(){
 try{
  const tsStatus=await ensureAuthorizedGet('test-signal/status');
  applyTestSignalServerState(tsStatus);
  return true;
 }catch{
  return false;
 }
}
function parsedTestSignalLevel(){
 const raw=Number(testSignalUi.levelInput?.value??testSignal.levelDbfs);
 if(!Number.isFinite(raw))return null;
 return Math.min(TEST_SIGNAL_MAX_LEVEL,Math.max(TEST_SIGNAL_MIN_LEVEL,raw));
}
function parsedTestSignalFreq(){
 const raw=Number(testSignalUi.freqInput?.value??testSignal.frequencyHz);
 if(!Number.isFinite(raw))return null;
 return Math.min(TEST_SIGNAL_MAX_FREQ,Math.max(TEST_SIGNAL_MIN_FREQ,raw));
}
function activeTestChannelLabel(){
 if(!testSignal.active||testSignal.channel==null)return '';
 const labels=working&&id==='playback'?deviceChannels(working):[];
 return labels[testSignal.channel]??`Ch ${testSignal.channel+1}`;
}
function updateTestSignalUi(){
 const canRun=Boolean(sessionRunning&&hostConnected&&id==='playback');
 syncToggleGroup(testSignalUi.waveButtons,btn=>btn.dataset.testWaveform===testSignal.waveform);
 if(testSignalUi.freqWrap)testSignalUi.freqWrap.hidden=testSignal.waveform!=='sine';
 if(testSignalUi.indicator){
  testSignalUi.indicator.dataset.active=String(testSignal.active);
 }
 if(testSignalUi.indicatorLabel){
  testSignalUi.indicatorLabel.textContent=testSignal.active
   ?t('config.testSignal.activeLabel',{channel:activeTestChannelLabel()})
   :t('config.testSignal.idleLabel');
 }
 if(testSignalUi.countdownEl){
  testSignalUi.countdownEl.hidden=!testSignal.active;
  if(testSignal.active){
   testSignalUi.countdownEl.textContent=t('config.testSignal.countdown',{seconds:testSignal.remainingSeconds});
  }
 }
 if(testSignalUi.stopBtn){
  testSignalUi.stopBtn.disabled=!(testSignal.active||testSignal.stopPending||testSignal.needsReconcile)||testSignal.busy;
 }
 if(testSignalUi.hintEl){
  testSignalUi.hintEl.hidden=canRun;
  testSignalUi.hintEl.textContent=canRun?'':t('config.testSignal.sessionRequiredHint');
 }
 for(const binding of testSignalUi.rowBindings){
  const chIndex=binding.getChannel();
  const isRowActive=testSignal.active&&testSignal.channel===chIndex;
  const label=binding.getLabel();
  binding.button.disabled=(isRowActive?false:!canRun)||testSignal.busy;
  binding.button.textContent=t(isRowActive?'config.testSignal.stop':'config.testSignal.test');
  binding.button.setAttribute('aria-pressed',String(isRowActive));
  binding.button.setAttribute('aria-label',t(isRowActive?'config.testSignal.stopChannelAria':'config.testSignal.testChannelAria',{channel:label}));
  if(binding.row?.dataset){
   if(isRowActive)binding.row.dataset.testing='true';
   else delete binding.row.dataset.testing;
  }
 }
}
async function startTestSignal(channelIndex,{silent=false}={}){
 if(!sessionRunning){updateTestSignalUi();return;}
 const level=parsedTestSignalLevel();
 if(level==null){message(t('config.err.InvalidTestSignalLevel'),true);return;}
 const freq=parsedTestSignalFreq();
 if(testSignal.waveform==='sine'&&freq==null){message(t('config.err.InvalidTestSignalFrequency'),true);return;}
 testSignal.levelDbfs=level;
 if(freq!=null)testSignal.frequencyHz=freq;
 if(testSignalUi.levelInput)testSignalUi.levelInput.value=level.toFixed(1);
 if(testSignalUi.freqInput&&freq!=null)testSignalUi.freqInput.value=String(Math.round(freq));
 testSignal.busy=true;
 updateTestSignalUi();
 try{
  const payload={
   waveform:testSignal.waveform,
   channel:channelIndex,
   frequencyHz:testSignal.frequencyHz,
   levelDbfs:testSignal.levelDbfs
  };
  const reply=await ensureAuthorizedWrite('test-signal/start',{method:'POST',body:JSON.stringify(payload)});
  testSignal.stopPending=false;
  testSignal.stopFailed=false;
  testSignal.needsReconcile=false;
  testSignal.lastLeaseRefreshMs=Date.now();
  applyTestSignalServerState({...reply,running:true,active:reply.active??true,channel:reply.channel??channelIndex});
 }catch(error){
  if(!silent)applyValidationError(error);
  if(error?.code==='SessionNotRunning'){
   clearTestSignalState();
  }else if(error?.offline||(typeof error?.status==='number'&&error.status>=500)){
   testSignal.needsReconcile=true;
   await reconcileTestSignalStatus();
  }
 }finally{
  testSignal.busy=false;
  updateTestSignalUi();
 }
}
async function stopTestSignal({silent=false}={}){
 testSignal.busy=true;
 updateTestSignalUi();
 try{
  const reply=await ensureAuthorizedWrite('test-signal/stop',{method:'POST',body:'{}'});
  const stopPending=Boolean(reply&&typeof reply==='object'&&reply.stopPending&&reply.running!==false);
  const confirmedSilent=Boolean(reply&&typeof reply==='object'&&!stopPending&&(reply.active===false||reply.running===false));
  if(confirmedSilent){
   applyTestSignalServerState(reply);
  }else if(stopPending&&!reply.error){
   testSignal.stopPending=true;
   testSignal.needsReconcile=true;
   applyTestSignalServerState(reply);
   schedulePoll(250);
  }else{
   testSignal.stopFailed=true;
   testSignal.needsReconcile=true;
   applyTestSignalServerState(reply);
   if(!silent)applyValidationError({code:'TestSignalStopFailed'});
  }
 }catch(error){
  if(error?.code==='SessionNotRunning'){
   clearTestSignalState();
  }else{
   testSignal.stopFailed=true;
   testSignal.needsReconcile=true;
   if(!silent)applyValidationError(error);
   await reconcileTestSignalStatus();
  }
 }finally{
  testSignal.busy=false;
  updateTestSignalUi();
 }
}
function renderTestSignalToolbar(container){
 testSignalUi={waveButtons:[],freqWrap:null,freqInput:null,levelInput:null,indicator:null,indicatorLabel:null,countdownEl:null,stopBtn:null,hintEl:null,rowBindings:[]};
 const bar=document.createElement('div');
 bar.className='test-signal-toolbar';
 bar.setAttribute('role','region');
 bar.setAttribute('aria-label',t('config.testSignal.toolbarAria'));

 const waveGroup=document.createElement('div');
 waveGroup.className='test-signal-group';
 const waveLabel=document.createElement('span');
 waveLabel.className='test-signal-label';
 waveLabel.textContent=t('config.testSignal.label');
 const seg=document.createElement('div');
 seg.className='test-signal-segmented';
 seg.setAttribute('role','group');
 seg.setAttribute('aria-label',t('config.testSignal.waveformAria'));
 for(const [value,key] of [['pink','config.testSignal.pink'],['white','config.testSignal.white'],['sine','config.testSignal.sine']]){
  const btn=document.createElement('button');
  btn.type='button';
  btn.className='test-signal-wave-btn';
  btn.dataset.value=value;
  btn.dataset.testWaveform=value;
  btn.textContent=t(key);
  btn.setAttribute('aria-pressed',String(testSignal.waveform===value));
  btn.onclick=()=>{
   if(testSignal.waveform===value)return;
   testSignal.waveform=value;
   updateTestSignalUi();
   if(testSignal.active&&testSignal.channel!=null&&sessionRunning){
    return startTestSignal(testSignal.channel);
   }
  };
  testSignalUi.waveButtons.push(btn);
  seg.append(btn);
 }
 waveGroup.append(waveLabel,seg);

 const freqWrap=document.createElement('div');
 freqWrap.className='test-signal-group test-signal-freq';
 freqWrap.hidden=testSignal.waveform!=='sine';
 const freqLabel=document.createElement('label');
 freqLabel.className='test-signal-label';
 freqLabel.htmlFor='testSignalFreq';
 freqLabel.textContent=t('config.testSignal.frequency');
 const freqBox=document.createElement('div');
 freqBox.className='test-signal-input-box';
 const freqInput=document.createElement('input');
 freqInput.id='testSignalFreq';
 freqInput.type='number';
 freqInput.min=String(TEST_SIGNAL_MIN_FREQ);
 freqInput.max=String(TEST_SIGNAL_MAX_FREQ);
 freqInput.step='10';
 freqInput.value=String(Math.round(testSignal.frequencyHz));
 freqInput.addEventListener('change',()=>{
  const v=parsedTestSignalFreq();
  if(v==null)return;
  testSignal.frequencyHz=v;
  freqInput.value=String(Math.round(v));
  if(testSignal.active&&testSignal.waveform==='sine'&&testSignal.channel!=null&&sessionRunning){
   return startTestSignal(testSignal.channel);
  }
 });
 const freqUnit=document.createElement('span');
 freqUnit.className='test-signal-unit';
 freqUnit.textContent=t('config.testSignal.frequencyUnit');
 freqBox.append(freqInput,freqUnit);
 freqWrap.append(freqLabel,freqBox);
 testSignalUi.freqWrap=freqWrap;
 testSignalUi.freqInput=freqInput;

 const levelGroup=document.createElement('div');
 levelGroup.className='test-signal-group test-signal-level';
 const levelLabel=document.createElement('label');
 levelLabel.className='test-signal-label';
 levelLabel.htmlFor='testSignalLevel';
 levelLabel.textContent=t('config.testSignal.level');
 const levelBox=document.createElement('div');
 levelBox.className='test-signal-input-box';
 const levelInput=document.createElement('input');
 levelInput.id='testSignalLevel';
 levelInput.type='number';
 levelInput.min=String(TEST_SIGNAL_MIN_LEVEL);
 levelInput.max=String(TEST_SIGNAL_MAX_LEVEL);
 levelInput.step='0.5';
 levelInput.value=testSignal.levelDbfs.toFixed(1);
 levelInput.addEventListener('change',()=>{
  const v=parsedTestSignalLevel();
  if(v==null)return;
  testSignal.levelDbfs=v;
  levelInput.value=v.toFixed(1);
  if(testSignal.active&&testSignal.channel!=null&&sessionRunning){
   return startTestSignal(testSignal.channel);
  }
 });
 const levelUnit=document.createElement('span');
 levelUnit.className='test-signal-unit';
 levelUnit.textContent=t('config.testSignal.levelUnit');
 levelBox.append(levelInput,levelUnit);
 const ceilingNote=document.createElement('span');
 ceilingNote.className='test-signal-ceiling';
 ceilingNote.textContent=t('config.testSignal.safetyCeiling');
 levelGroup.append(levelLabel,levelBox,ceilingNote);
 testSignalUi.levelInput=levelInput;

 const statusArea=document.createElement('div');
 statusArea.className='test-signal-status-area';
 const indicator=document.createElement('div');
 indicator.className='test-signal-indicator';
 indicator.id='testSignalIndicator';
 indicator.setAttribute('role','status');
 indicator.setAttribute('aria-live','polite');
 const dot=document.createElement('span');
 dot.className='test-signal-dot';
 dot.setAttribute('aria-hidden','true');
 const indLabel=document.createElement('span');
 indLabel.id='testSignalActiveLabel';
 const countdown=document.createElement('span');
 countdown.className='test-signal-countdown';
 countdown.id='testSignalCountdown';
 indicator.append(dot,indLabel,countdown);
 const stopBtn=document.createElement('button');
 stopBtn.type='button';
 stopBtn.id='testSignalStopBtn';
 stopBtn.className='test-signal-stop-btn';
 stopBtn.textContent=t('config.testSignal.stop');
 stopBtn.onclick=()=>stopTestSignal();
 statusArea.append(indicator,stopBtn);
 testSignalUi.indicator=indicator;
 testSignalUi.indicatorLabel=indLabel;
 testSignalUi.countdownEl=countdown;
 testSignalUi.stopBtn=stopBtn;

 bar.append(waveGroup,freqWrap,levelGroup,statusArea);
 const hint=document.createElement('p');
 hint.className='test-signal-hint';
 hint.id='testSignalSessionHint';
 testSignalUi.hintEl=hint;
 container.append(bar,hint);
}
function createRowTestCell(row,getChannel,getLabel){
 const td=document.createElement('td');
 td.className='test-col-cell';
 const btn=document.createElement('button');
 btn.type='button';
 btn.className='row-test-btn';
 btn.dataset.testChannel=String(getChannel());
 btn.onclick=()=>{
  const chIndex=getChannel();
  if(testSignal.active&&testSignal.channel===chIndex)return stopTestSignal();
  return startTestSignal(chIndex);
 };
 td.append(btn);
 testSignalUi.rowBindings.push({row,button:btn,getChannel,getLabel});
 return td;
}
function syncHostConnectionUi(){
 const ready=Boolean(loaded);
 const tabs=$('configTabs')??document.querySelector?.('.config-tabs');
 if(tabs)tabs.hidden=!ready;
 const editor=$('configEditor')??document.querySelector?.('.config-editor');
 if(editor?.dataset){
  if(ready)delete editor.dataset.offline;
  else editor.dataset.offline='true';
 }
 const editorHeader=$('editorHeader')??document.querySelector?.('.editor-header');
 if(editorHeader)editorHeader.hidden=!ready;
 if($('fileInfo'))$('fileInfo').hidden=!ready;
 if($('revisionInfo'))$('revisionInfo').hidden=!ready;
 const actions=$('configActions')??document.querySelector?.('#configForm .config-actions');
 if(actions)actions.hidden=!ready;
 const fullJson=$('fullJsonDetails');
 if(fullJson){
  fullJson.hidden=!ready;
  if(!ready)fullJson.open=false;
 }
 const presetBar=$('presetBar');
 if(presetBar&&!ready)presetBar.hidden=true;
 if($('playbackTab'))$('playbackTab').disabled=!ready||loading;
 if($('backendTab'))$('backendTab').disabled=!ready||loading;
 if($('toJson'))$('toJson').disabled=!ready||!working;
 if($('fromJson'))$('fromJson').disabled=!ready;
 if($('rawConfig'))$('rawConfig').disabled=!ready;
}
function findInput(path){if(!path)return null;return Array.from($('fields').querySelectorAll('[data-path]')).find(item=>item.dataset.path===path)??Array.from($('fields').querySelectorAll('input')).concat(Array.from($('fields').querySelectorAll('select'))).find(item=>item.dataset?.eqField===path)??null;}
function clearFieldError(input){
 if(!input)return;
 input.removeAttribute?.('aria-invalid');
 input.removeAttribute?.('aria-describedby');
 if(input.attrs){delete input.attrs['aria-invalid'];delete input.attrs['aria-describedby'];}
 const row=input.parentElement;
 if(row){
  if(row.dataset)delete row.dataset.invalid;
  const sel=row.querySelector?.('select');
  if(sel&&sel!==input){
   sel.removeAttribute?.('aria-invalid');
   sel.removeAttribute?.('aria-describedby');
   if(sel.attrs){delete sel.attrs['aria-invalid'];delete sel.attrs['aria-describedby'];}
  }
  const existing=row.querySelector?.('.field-error')??Array.from(row.children??[]).find(c=>c.className==='field-error');
  if(existing){
   if(typeof existing.remove==='function')existing.remove();
   else if(Array.isArray(row.children))row.children=row.children.filter(c=>c!==existing);
  }
 }
}
function eqFieldInputs(){return Array.from($('fields').querySelectorAll('input')).filter(item=>Boolean(item.dataset?.eqField));}
function clearFieldErrors(){
 for(const input of Array.from($('fields').querySelectorAll('[data-path]')))clearFieldError(input);
 for(const input of eqFieldInputs())clearFieldError(input);
}
function expandAncestors(node){
 let cur=node?.parentElement;
 while(cur){
  const tag=(cur.tagName||cur.tag||'').toLowerCase();
  if(tag==='details'){
   cur.open=true;
   if(cur.dataset?.section)openDisclosures.add(cur.dataset.section);
  }
  cur=cur.parentElement;
 }
}
function applyValidationError(detail){
 clearFieldErrors();
 const code=detail?.code??detail?.message??'InvalidConfig';
 const guide=errorGuidance[code];
 const baseText=guide?t(guide.key):(detail?.message||code);
 const expectedText=detail?.expected?t('config.error.expectedSuffix',{expected:detail.expected}):'';
 const fullText=guide?baseText+(detail?.expected&&!baseText.includes(detail.expected)?expectedText:''):baseText+expectedText;
 message(fullText,true);
 if(code==='InvalidJson'||code==='SyntaxError'||code==='UnknownField'){
  const fullJson=$('fullJsonDetails');
  if(fullJson)fullJson.open=true;
  $('rawConfig')?.focus?.();
  return;
 }
 const targetPath=detail?.field??guide?.field??null;
 if(Array.isArray(detail?.invalidFields)){
  for(const extraPath of detail.invalidFields){
   if(extraPath===targetPath)continue;
   const extraTarget=findInput(extraPath);
   if(!extraTarget)continue;
   extraTarget.setAttribute('aria-invalid','true');
   if(extraTarget.parentElement?.dataset)extraTarget.parentElement.dataset.invalid='true';
  }
 }
 const target=findInput(targetPath);
 if(!target)return;
 target.setAttribute('aria-invalid','true');
 const errId='err-'+String(targetPath).replace(/[^a-zA-Z0-9_-]/g,'-');
 target.setAttribute('aria-describedby',errId);
 const row=target.parentElement;
 const focusTarget=(target.hidden&&row?.querySelector?.('select'))||target;
 if(focusTarget!==target){
  focusTarget.setAttribute('aria-invalid','true');
  focusTarget.setAttribute('aria-describedby',errId);
 }
 if(row){
  if(row.dataset)row.dataset.invalid='true';
  const errEl=document.createElement('p');
  errEl.className='field-error';
  errEl.id=errId;
  errEl.setAttribute('role','alert');
  errEl.textContent=fullText;
  row.append(errEl);
 }
 expandAncestors(focusTarget);
 focusTarget.scrollIntoView?.({block:'center',behavior:'smooth'});
 focusTarget.focus?.();
}
function formatBackendLabel(backend){
 if(backend==='asio')return t('config.backend.asio');
 if(backend==='aoip')return t('config.backend.aoip');
 if(backend==='wasapi')return t('config.backend.wasapi');
 return backend?String(backend):'—';
}
function formatSessionState(code){
 if(!code)return t('config.sessionState.offline');
 if(code==='running')return t('config.sessionState.running');
 if(code==='stopped')return t('config.sessionState.stopped');
 if(code==='starting')return t('config.sessionState.starting');
 if(code==='stopping')return t('config.sessionState.stopping');
 return String(code);
}
function renderRuntimeSummary(state){
 const container=$('runtimeConfig');
 const rawPre=$('runtimeRawJson');
 if(!container)return;
 const fsa=state?.fsa;
 const activePlayback=state?.backend?.session?.playback??(id==='playback'?loaded?.config:null);
 const fsaTone=fsa?.known?(fsa.stale?'stale':'online'):'offline';
 const fsaLabel=t(fsa?.known?(fsa.stale?'config.runtime.fsaStale':'config.runtime.fsaOnline'):'config.runtime.fsaUnknown');
 const modeLabel=formatBackendLabel(activePlayback?.outputBackend);
 const layoutId=activePlayback?.outputLayout;
 const layoutLabel=layoutId?t('config.runtime.layoutValue',{layout:layoutId,count:layoutFor(layoutId).channels.length}):'—';
 const rateVal=activePlayback?.sampleRate;
 const rateLabel=Number.isFinite(Number(rateVal))&&Number(rateVal)>0?`${Number(rateVal).toLocaleString('en-US')} Hz`:'—';
 const endpointLabel=fsa?.endpoint||state?.backend?.session?.endpoint||'—';
 const items=[
  {label:t('config.runtime.fsaStatus'),value:fsaLabel,tone:fsaTone},
  {label:t('config.runtime.outputBackend'),value:modeLabel},
  {label:t('config.runtime.layout'),value:layoutLabel},
  {label:t('config.runtime.sampleRate'),value:rateLabel},
  {label:t('config.runtime.activeEndpoint'),value:endpointLabel}
 ];
 container.replaceChildren();
 for(const item of items){
  const wrap=document.createElement('div');
  wrap.className='runtime-item';
  const label=document.createElement('span');
  label.className='runtime-label';
  label.textContent=item.label;
  const val=document.createElement('span');
  val.className='runtime-value';
  if(item.tone)val.dataset.tone=item.tone;
  val.textContent=item.value;
  wrap.append(label,val);
  container.append(wrap);
 }
 if(rawPre){
  rawPre.textContent=state?.backend?.config?JSON.stringify(state.backend.config,null,2):t('config.runtime.noAutoStart');
 }
}
function updateSyncStatus(){
 const sessionEl=$('sessionRevision');
 const revisionEl=$('revisionInfo');
 if(id==='playback'){
  if(sessionRunning&&pendingSessionRevision){
   if(sessionEl){
    sessionEl.dataset.state='pending';
    sessionEl.textContent=activeSessionRevision
     ?t('config.sync.pendingWithActive',{active:shortRev(activeSessionRevision),pending:shortRev(pendingSessionRevision)})
     :t('config.sync.pending',{pending:shortRev(pendingSessionRevision)});
   }
   if(revisionEl&&loaded){
    revisionEl.textContent=t('config.sync.filePending',{file:loaded.revision,pending:shortRev(pendingSessionRevision)});
   }
  }else if(sessionRunning&&dspReloadError){
   if(sessionEl){
    sessionEl.dataset.state='drift';
    sessionEl.textContent=activeSessionRevision
     ?t('config.sync.errorWithActive',{active:shortRev(activeSessionRevision),error:dspReloadError})
     :t('config.sync.error',{error:dspReloadError});
   }
   if(revisionEl&&loaded){
    revisionEl.textContent=t('config.sync.fileError',{file:loaded.revision,error:dspReloadError});
   }
  }else if(sessionRunning&&activeSessionRevision){
   const synced=Boolean(loaded?.revision&&activeSessionRevision===loaded.revision);
   if(sessionEl){
    sessionEl.dataset.state=synced?'synced':'drift';
    sessionEl.textContent=t(synced?'config.sync.synced':'config.sync.drift',{active:shortRev(activeSessionRevision)});
   }
   if(revisionEl&&loaded){
    revisionEl.textContent=synced
     ?t('config.sync.fileSynced',{file:loaded.revision})
     :t('config.sync.fileDrift',{file:loaded.revision,active:shortRev(activeSessionRevision)});
   }
  }else if(sessionRunning){
   if(sessionEl){sessionEl.dataset.state='unknown';sessionEl.textContent=t('config.sync.runningUnknown');}
   if(revisionEl&&loaded){revisionEl.textContent=t('config.sync.fileUnknown',{file:loaded.revision});}
  }else{
   if(sessionEl){sessionEl.dataset.state='offline';sessionEl.textContent=t('config.sync.offline');}
   if(revisionEl&&loaded){revisionEl.textContent=t('config.sync.fileUnknown',{file:loaded.revision});}
  }
 }else{
  if(revisionEl&&loaded){revisionEl.textContent=t('config.sync.fileBackend',{file:loaded.revision});}
 }
}
function updateActionButtons(){
 syncHostConnectionUi();
 if($('save'))$('save').disabled=loading||presetBusy||writeBusy||!loaded;
 const saveApply=$('saveApply');
 if(saveApply){
  if(id!=='playback'){saveApply.hidden=true;saveApply.disabled=true;}
  else{
   saveApply.hidden=false;
   let structural=false;
   if(loaded?.config&&working){
    try{structural=hasStructuralChanges(activePlaybackBaseline??loaded.config,collect());}catch{structural=false;}
   }
   saveApply.dataset.structural=String(structural);
   saveApply.disabled=loading||presetBusy||writeBusy||!loaded||(sessionRunning&&structural);
   if(sessionRunning&&structural){
    saveApply.setAttribute('title',t('config.dirty.structuralTitle'));
    if(dirty){$('dirtyState').dataset.tone='warn';announceStatus($('dirtyState'),'config.dirty.structural');}
   }else{
    saveApply.setAttribute('title','');
   }
  }
 }
 renderPresetBar();
}
function presetUrl(name){return 'presets/'+encodeURIComponent(name);}
function recordActivatedPreset(name){
 if(!name)return;
 if(activePresetName&&activePresetName!==name)previousPresetName=activePresetName;
 activePresetName=name;
}
function selectedPreset(){return presets.find(item=>item.name===selectedPresetName)??null;}
function closeSavePresetInline(){
 const inline=$('savePresetInline');
 const wasOpen=Boolean(inline&&!inline.hidden);
 if(inline)inline.hidden=true;
 const input=$('presetNameInput');
 if(input)input.value='';
 const trigger=$('savePresetAs');
 if(trigger)trigger.setAttribute('aria-expanded','false');
 if(wasOpen&&trigger&&!$('presetBar')?.hidden&&!trigger.disabled)trigger.focus?.();
}
function renderPresetBar(){
 const bar=$('presetBar');
 if(!bar)return;
 if(!loaded||id!=='playback'){bar.hidden=true;return;}
 bar.hidden=false;
 const select=$('presetSelect');
 if(select){
  const nextOptions=presets.length===0
   ?[{value:'',text:t('config.preset.noneSaved'),disabled:true,preserve:false}]
   :presets.map(item=>({
    value:item.name,
    text:sessionRunning&&item.liveCompatible===true
     ?t('config.preset.optionLive',{name:item.name})
     :sessionRunning&&item.liveCompatible===false
      ?t('config.preset.optionRestart',{name:item.name})
      :item.name,
    disabled:false,
    preserve:true
   }));
  if(presets.length>0&&!presets.some(item=>item.name===selectedPresetName)){
   selectedPresetName=presets.find(item=>item.active)?.name??presets[0]?.name??'';
  }
  const existingOptions=select.children??[];
  const optionsChanged=existingOptions.length!==nextOptions.length||nextOptions.some((opt,index)=>{
   const current=existingOptions[index];
   return !current||current.value!==opt.value||current.textContent!==opt.text||Boolean(current.disabled)!==opt.disabled;
  });
  if(optionsChanged){
   select.replaceChildren();
   for(const opt of nextOptions){
    const option=document.createElement('option');
    option.value=opt.value;
    if(opt.disabled)option.disabled=true;
    if(opt.preserve)option.dataset.i18nPreserve='';
    option.textContent=opt.text;
    select.append(option);
   }
  }
  const targetValue=presets.length===0?'':selectedPresetName;
  if(select.value!==targetValue)select.value=targetValue;
  select.disabled=loading||presetBusy||writeBusy||presets.length===0;
 }
 const busy=loading||presetBusy||writeBusy;
 const sel=selectedPreset();
 const restartRequired=Boolean(sessionRunning&&sel&&sel.liveCompatible===false);
 const applyBtn=$('applyPreset');
 if(applyBtn){
  applyBtn.dataset.restartRequired=String(restartRequired);
  applyBtn.textContent=t(restartRequired?'config.preset.saveNextSession':'config.preset.apply');
  applyBtn.disabled=busy||!sel||sel.valid===false;
 }
 const abTarget=previousPresetName&&previousPresetName!==activePresetName&&presets.some(item=>item.name===previousPresetName)?previousPresetName:null;
 const abBtn=$('abTogglePreset');
 if(abBtn){
  abBtn.disabled=busy||!abTarget;
  abBtn.textContent=abTarget?t('config.preset.abToggleTarget',{name:abTarget}):t('config.preset.abToggle');
 }
 if($('savePresetAs'))$('savePresetAs').disabled=busy||!working;
 if($('overwritePreset'))$('overwritePreset').disabled=busy||!sel||!working;
 if($('importPreset'))$('importPreset').disabled=busy||!loaded;
 if($('exportPreset'))$('exportPreset').disabled=busy||(!sel&&!working);
 if($('deletePreset'))$('deletePreset').disabled=busy||!sel;
 const hint=$('presetHint');
 if(hint){
  if(restartRequired){
   hint.dataset.tone='warn';
   hint.textContent=t('config.preset.hintRestart');
  }else if(sel&&sel.valid===false){
   hint.dataset.tone='error';
   hint.textContent=t('config.preset.hintInvalid');
  }else if(sessionRunning&&sel&&sel.liveCompatible===true){
   hint.dataset.tone='live';
   hint.textContent=t('config.preset.hintLive');
  }else{
   hint.dataset.tone='';
   hint.textContent='';
  }
 }
}
async function loadPresets(preferredName=null){
 if(id!=='playback')return;
 const reqTabGen=tabGeneration;
 try{
  const data=await api('presets');
  if(id!=='playback'||tabGeneration!==reqTabGen)return;
  presets=Array.isArray(data.presets)?data.presets:[];
  if(activePresetName&&!presets.some(item=>item.name===activePresetName))activePresetName=null;
  if(previousPresetName&&!presets.some(item=>item.name===previousPresetName))previousPresetName=null;
  if(!activePresetName){
   const activeItem=presets.find(item=>item.active);
   if(activeItem)activePresetName=activeItem.name;
  }
  if(preferredName&&presets.some(item=>item.name===preferredName))selectedPresetName=preferredName;
  else if(!presets.some(item=>item.name===selectedPresetName))selectedPresetName=presets.find(item=>item.active)?.name??presets[0]?.name??'';
  renderPresetBar();
 }catch(error){
  if(id!=='playback'||tabGeneration!==reqTabGen)return;
  const hint=$('presetHint');
  if(hint){hint.dataset.tone='error';hint.textContent=t('config.preset.loadFailed',{error:error.message});}
 }
}
async function savePreset(name,configOverride=null,successKey='config.preset.saved',{overwrite=false,allowConfirmOverwrite=false}={}){
 if(!loaded||loading||presetBusy||writeBusy)return false;
 const trimmed=String(name??'').trim();
 if(!trimmed){message(t('config.preset.nameRequired'),true);return false;}
 clearFieldErrors();
 presetBusy=true;renderPresetBar();
 let shouldCloseInline=false;
 try{
  if(rawDirty&&!configOverride)throw Error(t('config.error.applyRawFirst'));
  const config=configOverride??collect();
  let saved;
  try{
   saved=await ensureAuthorizedWrite(presetUrl(trimmed),{method:'PUT',body:JSON.stringify({config,overwrite})});
  }catch(error){
   if(!overwrite&&allowConfirmOverwrite&&error?.code==='PresetAlreadyExists'){
    if(!confirm(t('config.preset.confirmOverwrite')))throw error;
    saved=await ensureAuthorizedWrite(presetUrl(trimmed),{method:'PUT',body:JSON.stringify({config,overwrite:true})});
   }else{
    throw error;
   }
  }
  shouldCloseInline=true;
  await loadPresets(saved.name??trimmed);
  message(t(successKey),false);
  return true;
 }catch(error){
  applyValidationError(error);
  return false;
 }finally{
  presetBusy=false;renderPresetBar();
  if(shouldCloseInline)closeSavePresetInline();
 }
}
async function activatePreset(name){
 if(id!=='playback'||!name||loading||presetBusy||writeBusy||!loaded)return;
 if((dirty||rawDirty)&&!confirm(t('config.preset.confirmDiscardApply')))return;
 const startTabGen=tabGeneration;
 const startEditGen=editGeneration;
 const startWriteGen=++writeGeneration;
 const startRevision=loaded.revision;
 clearFieldErrors();
 presetBusy=true;$('save').disabled=true;if($('saveApply'))$('saveApply').disabled=true;renderPresetBar();
 try{
  const activated=await ensureAuthorizedWrite(presetUrl(name)+'/activate',{method:'POST',body:JSON.stringify({revision:startRevision})});
  recordActivatedPreset(name);
  const currentRequest=id==='playback'&&tabGeneration===startTabGen&&writeGeneration===startWriteGen;
  const newerEdits=editGeneration!==startEditGen;
  if(!currentRequest){
   if(activated.pendingLive)schedulePoll(250);
   return;
  }
  loaded=activated;
  if(activated.appliedLive){
   sessionRunning=true;
   activeSessionRevision=activated.activeConfigurationRevision??activated.revision;
   pendingSessionRevision=null;
   dspReloadError=null;
   activePlaybackBaseline=structuredClone(activated.config);
  }else if(activated.pendingLive){
   sessionRunning=true;
   activeSessionRevision=activated.activeConfigurationRevision??activeSessionRevision;
   pendingSessionRevision=activated.pendingConfigurationRevision??activated.revision;
   dspReloadError=null;
   schedulePoll(250);
  }else if(activated.requiresRestart||activated.apply==='restart-required'){
   pendingSessionRevision=null;
   dspReloadError=null;
  }else if(activated.dspReloadError){
   sessionRunning=true;
   activeSessionRevision=activated.activeConfigurationRevision??activeSessionRevision;
   pendingSessionRevision=null;
   dspReloadError=activated.dspReloadError;
  }else{
   pendingSessionRevision=null;
   dspReloadError=null;
  }
  if(newerEdits){
   if(activated.path)$('fileInfo').textContent=t('config.file.existing',{path:activated.path});
   updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);
   await loadPresets();
   return;
  }
  working=prepare(activated.config,'playback');dirty=false;rawDirty=false;editGeneration++;
  $('fileInfo').textContent=t('config.file.existing',{path:activated.path});
  $('rawConfig').value=JSON.stringify(activated.config,null,2);
  render();
  selectedPresetName=name;
  if(activated.appliedLive){
   $('dirtyState').dataset.tone='live';
   announceStatus($('dirtyState'),'config.dirty.liveApplied');
   message(t('config.preset.liveApplied'));
  }else if(activated.pendingLive){
   $('dirtyState').dataset.tone='pending';
   announceStatus($('dirtyState'),'config.dirty.livePending');
   message(t('config.preset.livePending'));
  }else if(activated.requiresRestart||activated.apply==='restart-required'){
   $('dirtyState').dataset.tone='warn';
   announceStatus($('dirtyState'),'config.preset.dirtyRestart');
   message(t('config.preset.restartRequired'));
  }else if(activated.dspReloadError){
   $('dirtyState').dataset.tone='warn';
   announceStatus($('dirtyState'),'config.dirty.liveFailed');
   message(t('config.preset.liveFailed',{error:activated.dspReloadError}),true);
  }else{
   $('dirtyState').dataset.tone='saved';
   announceStatus($('dirtyState'),'config.dirty.savedNextSession');
   message(t('config.preset.savedOffline'));
  }
  updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);
  await loadPresets(name);
 }catch(error){
  if(id==='playback'&&tabGeneration===startTabGen&&writeGeneration===startWriteGen)applyValidationError(error);
 }finally{presetBusy=false;updateActionButtons();}
}
async function deleteSelectedPreset(){
 if(!loaded||loading||presetBusy||writeBusy)return;
 const sel=selectedPreset();
 if(!sel)return;
 if(!confirm(t('config.preset.confirmDelete')))return;
 presetBusy=true;renderPresetBar();
 try{
  await ensureAuthorizedWrite(presetUrl(sel.name),{method:'DELETE'});
  if(activePresetName===sel.name)activePresetName=null;
  if(previousPresetName===sel.name)previousPresetName=null;
  if(selectedPresetName===sel.name)selectedPresetName='';
  await loadPresets();
  message(t('config.preset.deleted'),false);
 }catch(error){
  applyValidationError(error);
 }finally{presetBusy=false;renderPresetBar();}
}
async function exportSelectedPreset(){
 if(!loaded)return;
 try{
  const sel=selectedPreset();
  let payload;
  let filename='playback-preset.json';
  if(sel){
   const fetched=await api(presetUrl(sel.name));
   payload=fetched.config??collect();
   filename=`${sel.name}.json`;
  }else{
   payload=collect();
  }
  const text=JSON.stringify(payload,null,2);
  if(typeof Blob!=='undefined'&&typeof URL!=='undefined'&&typeof URL.createObjectURL==='function'){
   const blob=new Blob([text],{type:'application/json'});
   const url=URL.createObjectURL(blob);
   const link=document.createElement('a');
   link.href=url;
   link.download=filename;
   link.click?.();
   URL.revokeObjectURL?.(url);
  }
  message(t('config.preset.exported'),false);
 }catch(error){
  applyValidationError(error);
 }
}
async function importPresetFile(file){
 if(!file||!loaded||loading||presetBusy||writeBusy)return;
 try{
  const text=typeof file.text==='function'?await file.text():String(file.content??'');
  const parsed=JSON.parse(text);
  if(!parsed||Array.isArray(parsed)||typeof parsed!=='object')throw Error(t('config.error.jsonMustBeObject'));
  const baseName=String(file.name??'imported-preset').replace(/\.json$/i,'').trim()||'imported-preset';
  await savePreset(baseName,parsed,'config.preset.imported',{overwrite:false,allowConfirmOverwrite:true});
 }catch(error){
  applyValidationError(error);
 }
}
function formatUnitValue(unitKind,rawValue){
 const value=Number(rawValue);
 if(!Number.isFinite(value))return '';
 if(unitKind==='gain')return gainUnit==='db'?formatDbInput(value):String(value);
 return delayUnit==='ms'?formatMsInput(value):String(Math.round(value));
}
function formatAlternateReadout(unitKind,rawValue){
 const value=Number(rawValue);
 if(!Number.isFinite(value))return '—';
 if(unitKind==='gain'){
  if(gainUnit==='db'){
   if(value===0)return t('config.unit.readoutLinearMute');
   return t('config.unit.readoutLinear',{value:String(Number(value.toFixed(3)))});
  }
  if(value===0)return t('config.unit.readoutDbMute');
  const db=linearToDb(value);
  const rounded=Math.round(db*100)/100;
  const formatted=rounded>0?`+${rounded.toFixed(2)}`:(rounded===0?'0.00':rounded.toFixed(2));
  return t('config.unit.readoutDb',{value:formatted});
 }
 if(delayUnit==='ms')return t('config.unit.readoutFrames',{frames:Math.round(value)});
 return t('config.unit.readoutMs',{value:formatMsInput(value)});
}
function configureUnitInputElement(input,unitKind){
 if(unitKind==='gain'){
  if(gainUnit==='db'){
   input.type='text';
   input.inputMode='decimal';
   input.step='';
   input.min='';
   input.max='';
  }else{
   input.type='number';
   input.inputMode='decimal';
   input.step='any';
   input.min='0';
   input.max=String(MAX_LINEAR_GAIN);
  }
 }else{
  input.type='number';
  input.inputMode=delayUnit==='ms'?'decimal':'numeric';
  input.step=delayUnit==='ms'?'any':'1';
  input.min='0';
  input.max=String(delayUnit==='ms'?MAX_DELAY_MS:MAX_DELAY_FRAMES);
 }
}
function resolveUnitRawValue(input,unitKind,activeUnit=unitKind==='gain'?gainUnit:delayUnit){
 if(!input._edited&&input.value===input._renderedValue&&Number.isFinite(input._rawValue))return input._rawValue;
 return unitKind==='gain'?parseGainInput(input.value,activeUnit):parseDelayInput(input.value,activeUnit);
}
function updateUnitReadout(binding){
 if(!binding?.readout)return;
 try{
  const raw=resolveUnitRawValue(binding.input,binding.unitKind);
  binding.readout.textContent=formatAlternateReadout(binding.unitKind,raw);
 }catch{
  binding.readout.textContent='—';
 }
}
function syncUnitInputsFromWorking(){
 if(!working)return;
 for(const binding of unitFieldBindings){
  const raw=getPath(working,binding.input.dataset.path);
  if(raw!==undefined&&raw!==null&&Number.isFinite(Number(raw))){
   binding.input._rawValue=Number(raw);
   binding.input._edited=false;
   binding.input._renderedValue=binding.input.value;
   updateUnitReadout(binding);
  }
 }
}
function setDisplayUnit(unitKind,nextUnit){
 const isGain=unitKind==='gain';
 const allowed=isGain?['db','linear']:['ms','frames'];
 const prevUnit=isGain?gainUnit:delayUnit;
 if(!allowed.includes(nextUnit)||nextUnit===prevUnit)return;
 const converted=new Map();
 for(const binding of unitFieldBindings){
  if(binding.unitKind!==unitKind||binding.input.disabled)continue;
  const {input}=binding;
  try{
   converted.set(binding,resolveUnitRawValue(input,unitKind,prevUnit));
  }catch(error){
   if(error&&typeof error==='object'&&!error.field)error.field=input.dataset.path;
   applyValidationError(error);
   return;
  }
 }
 if(isGain){
  gainUnit=nextUnit;
  writeStoredUnit(GAIN_UNIT_STORAGE_KEY,gainUnit);
  syncToggleGroup(gainUnitButtons,btn=>btn.dataset.unitValue===gainUnit);
  if(masterLabelEl)masterLabelEl.textContent=t(gainUnit==='db'?'config.field.masterDb':'config.field.master');
  if(trimHeaderEl)trimHeaderEl.textContent=t(gainUnit==='db'?'config.table.trimDb':'config.table.trim');
 }else{
  delayUnit=nextUnit;
  writeStoredUnit(DELAY_UNIT_STORAGE_KEY,delayUnit);
  syncToggleGroup(delayUnitButtons,btn=>btn.dataset.unitValue===delayUnit);
  if(delayHeaderEl)delayHeaderEl.textContent=t(delayUnit==='ms'?'config.table.delayMs':'config.table.delay');
 }
 for(const binding of unitFieldBindings){
  if(binding.unitKind!==unitKind)continue;
  const {input}=binding;
  configureUnitInputElement(input,unitKind);
  clearFieldError(input);
  if(converted.has(binding)){
   const raw=converted.get(binding);
   input._rawValue=raw;
   input._edited=false;
   input.value=formatUnitValue(unitKind,raw);
   input._renderedValue=input.value;
  }
  updateUnitReadout(binding);
 }
 updateCalibrationHighlights();
}
function createUnitToggle(unitKind){
 const isGain=unitKind==='gain';
 const wrap=document.createElement('div');
 wrap.className='unit-toggle-wrap';
 const label=document.createElement('span');
 label.className='unit-toggle-label';
 label.textContent=t(isGain?'config.unit.gainLabel':'config.unit.delayLabel');
 const groupEl=document.createElement('div');
 groupEl.className='unit-toggle-group';
 groupEl.setAttribute('role','group');
 groupEl.setAttribute('aria-label',label.textContent);
 const options=isGain
  ?[{value:'db',label:t('config.unit.db')},{value:'linear',label:t('config.unit.linear')}]
  :[{value:'ms',label:t('config.unit.ms')},{value:'frames',label:t('config.unit.frames')}];
 const current=isGain?gainUnit:delayUnit;
 const list=isGain?gainUnitButtons:delayUnitButtons;
 for(const opt of options){
  const btn=document.createElement('button');
  btn.type='button';
  btn.className='unit-toggle';
  btn.dataset.unitToggle=unitKind;
  btn.dataset.unitValue=opt.value;
  btn.textContent=opt.label;
  btn.onclick=()=>setDisplayUnit(unitKind,opt.value);
  list.push(btn);
  groupEl.append(btn);
 }
 syncToggleGroup(list,btn=>btn.dataset.unitValue===current);
 wrap.append(label,groupEl);
 return wrap;
}
function field(container,path,label,type='number',options=null,note='',offset=0,unitKind=null){
 const row=document.createElement('label');row.className='config-field';const title=document.createElement('span');title.textContent=label;row.append(title);
 const input=document.createElement(options?'select':'input');input.dataset.path=path;input.dataset.kind=type;input._titleEl=title;
 if(options){
  for(const value of options){
   const option=document.createElement('option');
   option.value=typeof value==='object'?value.value:value;
   option.textContent=typeof value==='object'?value.label:value;
   if(typeof value==='object'&&value.disabled)option.disabled=true;
   if(typeof value==='object'&&value.preserveI18n)option.dataset.i18nPreserve='';
   input.append(option);
  }
 }else if(unitKind){
  input.dataset.unitKind=unitKind;
  configureUnitInputElement(input,unitKind);
 }else{
  input.type=type==='integer'?'number':type;if(type==='number')input.step='any';if(type==='integer')input.step='1';
 }
 const configured=getPath(working,path);
 const suggestion=getPath(loaded?.formDefaults,path);
 const value=(configured===undefined||(configured===null&&path!=='wasapiUpmix.cpuFallbackDll')||configured==='')?suggestion??configured:configured;
 let unitBinding=null;
 if(unitKind){
  const rawVal=value==null||value===''?(unitKind==='gain'?1:0):Number(value);
  input._rawValue=Number.isFinite(rawVal)?rawVal:null;
  input._edited=false;
  input.value=Number.isFinite(rawVal)?formatUnitValue(unitKind,rawVal):'';
  input._renderedValue=input.value;
 }else if(type==='checkbox')input.checked=value??false;else input.value=value==null?'':offset?value+offset:value;
 if(offset){input.dataset.offset=String(offset);input.min=String(offset);input.max='256';}
 input.addEventListener('input',()=>{
  clearFieldError(input);
  if(unitBinding){
   input._edited=input.value!==input._renderedValue;
   updateUnitReadout(unitBinding);
  }
  markDirty();
  if(path.startsWith('routing.'))updateRoutePreview();
  if(isCalibrationPath(path))updateCalibrationHighlights();
 });
 input.addEventListener('change',()=>{
  clearFieldError(input);
  if(!['outputBackend','renderer','sourcePolicy','channelOrder','outputLayout'].includes(path)){
   if(unitBinding){
    input._edited=input.value!==input._renderedValue;
    updateUnitReadout(unitBinding);
   }
   if(path.startsWith('routing.'))updateRoutePreview();
   if(isCalibrationPath(path))updateCalibrationHighlights();
   updateActionButtons();
   return;
  }
  try{
   let next=collect({preserveInactive:true});
   const backendChanged=path==='outputBackend'&&next.outputBackend!==working.outputBackend;
   if(backendChanged&&next.outputBackend==='wasapi'){
    if(working.outputLayout&&working.outputLayout!=='7.1.4'&&outputLayouts.some(p=>p.id===working.outputLayout))next.preservedOutputLayout=working.outputLayout;
    else delete next.preservedOutputLayout;
    next.outputLayout='7.1.4';next.lsac??={filterFile:''};next.lsac.enabled=true;
    next.renderer='roar';next.mode='olr';next.sampleRate=48000;
    next.wasapi??={dllPath:'',endpointId:''};
   }else if(backendChanged&&working.outputBackend==='wasapi'){
    if(next.preservedOutputLayout&&outputLayouts.some(p=>p.id===next.preservedOutputLayout)){
     next.outputLayout=next.preservedOutputLayout;
    }
    delete next.preservedOutputLayout;
    const targetCount=layoutFor(next.outputLayout).channels.length;
    if(next.outputProcessing?.trim?.length===2||next.outputProcessing?.delayFrames?.length===2||next.routing?.physicalChannels?.length===2){
     if(targetCount!==2)next=migrateLayout(next,'2.0',next.outputLayout);
    }
    if(next.lsac)next.lsac.enabled=false;
   }
   if(path==='outputLayout'){delete next.preservedOutputLayout;next=migrateLayout(next,working.outputLayout,next.outputLayout);}
   if(backendChanged||path==='renderer'||path==='sourcePolicy'||path==='outputLayout')updateSourceSelection(next,backendChanged);
   working=prepare(next,id);render();markDirty();
  }catch(error){message(error.message,true);}
 });
 row.append(input);
 if(unitKind){
  const readout=document.createElement('small');
  readout.className='unit-readout';
  readout.dataset.unitReadoutFor=path;
  unitBinding={input,readout,unitKind};
  unitFieldBindings.push(unitBinding);
  updateUnitReadout(unitBinding);
  row.append(readout);
 }
 if(note){const small=document.createElement('small');small.textContent=note;row.append(small);}container.append(row);
 return input;
}
function group(title,liveApply=false,parent=$('fields')){
 const fieldset=document.createElement('fieldset');
 const legend=document.createElement('legend');
 legend.textContent=title;
 if(liveApply){fieldset.dataset.liveApply='true';legend.dataset.liveApply='true';}
 fieldset.append(legend);
 const body=document.createElement('div');
 body.className='config-fields';
 fieldset.append(body);
 parent.append(fieldset);
 return body;
}
function disclosure(key,title,liveApply=false){
 const details=document.createElement('details');
 details.className='config-disclosure';
 details.dataset.section=key;
 if(liveApply)details.dataset.liveApply='true';
 details.open=openDisclosures.has(key);
 details.addEventListener('toggle',()=>{if(details.open)openDisclosures.add(key);else openDisclosures.delete(key);});
 const summary=document.createElement('summary');
 summary.textContent=title;
 details.append(summary);
 const body=document.createElement('div');
 body.className='disclosure-body';
 details.append(body);
 $('fields').append(details);
 return body;
}
function driverOptions(){
 const options=[{value:'',label:t('config.driver.placeholder')}];
 const seen=new Set();
 for(const item of registeredDrivers){
  if(!item?.driver||seen.has(item.driver))continue;
  seen.add(item.driver);
  options.push({value:item.driver,label:item.name||item.driver,preserveI18n:true});
 }
 if(working?.driver&&!seen.has(working.driver)){
  options.push({value:working.driver,label:working.driver,preserveI18n:true});
 }
 return options;
}
function normalizeEndpointId(value){return String(value??'').trim().toLowerCase();}
function activeWasapiOutputEndpointId(){
 const input=findInput('wasapi.endpointId');
 if(input)return String(input.value??'').trim();
 return String(working?.wasapi?.endpointId??'').trim();
}
function isCalibrationPath(path){
 return /^(?:lsac|outputProcessing)\.(?:trim|delayFrames)\.\d+$/.test(String(path??''));
}
function updateCalibrationHighlights(){
 const base=activePlaybackBaseline??loaded?.config;
 if(!base||id!=='playback')return;
 const rows=new Set();
 for(const input of Array.from($('fields').querySelectorAll('[data-path]'))){
  const path=input.dataset.path;
  if(!isCalibrationPath(path))continue;
  const fallback=path.includes('.trim.')?1:0;
  const rawBase=getPath(base,path);
  const baseVal=rawBase===undefined||rawBase===null?fallback:Number(rawBase);
  let current=Number.NaN;
  if(input.value!==''){
   if(input.dataset.unitKind){
    try{current=resolveUnitRawValue(input,input.dataset.unitKind);}catch{current=Number.NaN;}
   }else{
    current=Number(input.value);
   }
  }
  const tol=path.includes('.trim.')?1e-6:0;
  const modified=input.value!==''&&Number.isFinite(current)&&Number.isFinite(baseVal)&&Math.abs(current-baseVal)>tol;
  if(modified)input.dataset.modified='true';
  else delete input.dataset.modified;
  const tr=input.parentElement?.parentElement?.parentElement;
  if(tr&&(tr.tagName==='TR'||tr.tag==='tr'))rows.add(tr);
 }
 for(const tr of rows){
  const anyModified=Array.from(tr.querySelectorAll('[data-path]')).some(item=>item.dataset.modified==='true');
  if(anyModified)tr.dataset.modified='true';
  else delete tr.dataset.modified;
 }
}
async function fetchEndpoints(){
 try{
  const listing=await api('endpoints');
  registeredEndpoints=Array.isArray(listing?.endpoints)
   ?listing.endpoints.filter(item=>item&&typeof item.id==='string'&&item.id.trim())
   :[];
 }catch{
  registeredEndpoints=[];
 }
}
async function refreshEndpoints(){
 if(endpointsRefreshing)return;
 endpointsRefreshing=true;
 for(const picker of endpointPickers)picker.syncRefreshState();
 try{
  await fetchEndpoints();
 }finally{
  endpointsRefreshing=false;
  for(const picker of endpointPickers)picker.syncOptions();
 }
}
function syncAllEndpointCollisions(){
 for(const picker of endpointPickers)picker.syncOptions();
}
function endpointField(container,path,label,note='',{checkCollision=false}={}){
 const row=document.createElement('div');
 row.className='config-field endpoint-field';
 const fieldId='field-'+String(path).replace(/[^a-zA-Z0-9_-]/g,'-');
 const labelEl=document.createElement('label');
 labelEl.setAttribute('for',fieldId);
 const title=document.createElement('span');
 title.textContent=label;
 labelEl.append(title);
 row.append(labelEl);

 const controls=document.createElement('div');
 controls.className='endpoint-picker-row';
 const select=document.createElement('select');
 select.id=fieldId;
 select.dataset.endpointSelect=path;
 const refreshBtn=document.createElement('button');
 refreshBtn.type='button';
 refreshBtn.className='endpoint-refresh';
 refreshBtn.dataset.endpointRefresh=path;
 refreshBtn.textContent=t('config.endpoint.refresh');
 controls.append(select,refreshBtn);
 row.append(controls);

 const input=document.createElement('input');
 input.type='text';
 input.className='endpoint-custom-input';
 input.dataset.path=path;
 input.dataset.kind='text';
 input.placeholder=t('config.endpoint.customPlaceholder');
 input.setAttribute('aria-label',t('config.endpoint.customAria',{label}));
 const configured=getPath(working,path);
 const suggestion=getPath(loaded?.formDefaults,path);
 const initialValue=(configured===undefined||configured===null||configured==='')?suggestion??configured:configured;
 input.value=initialValue==null?'':String(initialValue);
 row.append(input);

 const warningEl=document.createElement('p');
 warningEl.className='field-warning';
 warningEl.setAttribute('role','status');
 warningEl.hidden=true;
 row.append(warningEl);

 if(note){
  const small=document.createElement('small');
  small.textContent=note;
  row.append(small);
 }
 container.append(row);

 let isDisabled=false;
 let isFollowsSession=false;
 let customMode=registeredEndpoints.length===0&&!String(input.value||'').trim();

 function syncRefreshState(){
  refreshBtn.disabled=isDisabled||endpointsRefreshing;
  refreshBtn.textContent=t(endpointsRefreshing?'config.endpoint.refreshing':'config.endpoint.refresh');
 }
 function syncOptions(){
  syncRefreshState();
  select.disabled=isDisabled;
  if(isFollowsSession){
   select.replaceChildren();
   const opt=document.createElement('option');
   opt.value='';
   opt.textContent=t('config.placeholder.followsSession');
   select.append(opt);
   select.value='';
   input.hidden=true;
   warningEl.hidden=true;
   warningEl.textContent='';
   return;
  }
  const currentVal=String(input.value??'').trim();
  const currentNorm=normalizeEndpointId(currentVal);
  const blockedNorm=checkCollision?normalizeEndpointId(activeWasapiOutputEndpointId()):'';
  select.replaceChildren();

  const placeholder=document.createElement('option');
  placeholder.value='';
  placeholder.textContent=t('config.endpoint.placeholder');
  select.append(placeholder);

  let matchedRegisteredId=null;
  const seen=new Set();
  for(const item of registeredEndpoints){
   const itemId=String(item.id).trim();
   const itemNorm=normalizeEndpointId(itemId);
   if(!itemNorm||seen.has(itemNorm))continue;
   seen.add(itemNorm);
   const isCurrent=Boolean(currentNorm&&itemNorm===currentNorm);
   if(isCurrent)matchedRegisteredId=itemId;
   const isBlocked=Boolean(checkCollision&&blockedNorm&&itemNorm===blockedNorm);
   const baseLabel=item.isDefault?t('config.endpoint.optionDefault',{name:item.name||itemId}):(item.name||itemId);
   const option=document.createElement('option');
   option.value=itemId;
   option.dataset.i18nPreserve='';
   option.textContent=isBlocked?t('config.endpoint.optionUnavailable',{name:baseLabel}):baseLabel;
   if(isBlocked&&!isCurrent)option.disabled=true;
   select.append(option);
  }

  let hasDisconnectedOption=false;
  if(currentVal&&!matchedRegisteredId&&!customMode){
   const disconnected=document.createElement('option');
   disconnected.value=currentVal;
   disconnected.dataset.i18nPreserve='';
   disconnected.textContent=t('config.endpoint.optionDisconnected',{id:currentVal});
   select.append(disconnected);
   hasDisconnectedOption=true;
  }

  const customOpt=document.createElement('option');
  customOpt.value=CUSTOM_ENDPOINT_VALUE;
  customOpt.textContent=t('config.endpoint.customOption');
  select.append(customOpt);

  if(customMode||(registeredEndpoints.length===0&&!currentVal)){
   customMode=true;
   select.value=CUSTOM_ENDPOINT_VALUE;
   input.hidden=false;
  }else if(matchedRegisteredId){
   select.value=matchedRegisteredId;
   input.hidden=true;
  }else if(hasDisconnectedOption){
   select.value=currentVal;
   input.hidden=true;
  }else{
   select.value='';
   input.hidden=true;
  }

  const hasCollision=Boolean(!isDisabled&&checkCollision&&blockedNorm&&currentNorm&&currentNorm===blockedNorm);
  if(hasCollision){
   warningEl.hidden=false;
   warningEl.textContent=t('config.endpoint.collisionWarning');
  }else if(!isDisabled&&registeredEndpoints.length===0){
   warningEl.hidden=false;
   warningEl.textContent=t('config.endpoint.emptyFallback');
  }else{
   warningEl.hidden=true;
   warningEl.textContent='';
  }
 }
 function setDisabled(nextDisabled,{followsSession=false}={}){
  isDisabled=Boolean(nextDisabled);
  isFollowsSession=Boolean(followsSession);
  input.disabled=isDisabled;
  if(isFollowsSession){
   input.value='';
   input.placeholder=t('config.placeholder.followsSession');
   customMode=false;
  }else{
   input.placeholder=t('config.endpoint.customPlaceholder');
  }
  syncOptions();
 }

 select.addEventListener('change',()=>{
  clearFieldError(input);
  if(select.value===CUSTOM_ENDPOINT_VALUE){
   customMode=true;
   input.hidden=false;
   syncOptions();
   input.focus?.();
   return;
  }
  customMode=false;
  input.hidden=true;
  input.value=select.value;
  markDirty();
  syncAllEndpointCollisions();
  updateActionButtons();
 });
 input.addEventListener('input',()=>{
  clearFieldError(input);
  markDirty();
  syncAllEndpointCollisions();
  updateActionButtons();
 });
 input.addEventListener('change',()=>{
  clearFieldError(input);
  syncAllEndpointCollisions();
  updateActionButtons();
 });
 refreshBtn.onclick=()=>refreshEndpoints();

 const picker={path,input,select,refreshBtn,warningEl,syncOptions,syncRefreshState,setDisabled};
 endpointPickers.push(picker);
 input._picker=picker;
 syncOptions();
 return input;
}
function render(){
 routePreview=null;endpointPickers=[];gainUnitButtons=[];delayUnitButtons=[];unitFieldBindings=[];masterLabelEl=null;trimHeaderEl=null;delayHeaderEl=null;$('fields').replaceChildren();if(!working)return;
 if(id==='backend'){
  const body=group(t('config.group.backendDefaults'));
  field(body,'version',t('config.field.version'),'integer');
  field(body,'spatialFormat',t('config.field.spatialFormat'),'text',formats,t('config.note.spatialFormat'));
  field(body,'fullTiming',t('config.field.fullTiming'),'checkbox',null,t('config.note.fullTiming'));
  updateActionButtons();return;
 }
 const channelLabels=deviceChannels(working);

 // 1. Essential: Output & Device
 let body=group(t('config.group.outputDevice'));
 field(body,'outputBackend',t('config.field.outputBackend'),'text',[
  {value:'asio',label:t('config.backend.asio')},
  {value:'aoip',label:t('config.backend.aoip')},
  {value:'wasapi',label:t('config.backend.wasapi')}
 ],t('config.note.outputBackend'));
 if(working.outputBackend==='asio'){
  field(body,'driver',t('config.field.driver'),'text',driverOptions(),t('config.note.driver'));
 }
 if(working.outputBackend==='wasapi'){
  endpointField(body,'wasapi.endpointId',t('config.field.wasapiEndpoint'),t('config.note.wasapiEndpoint'));
  const wasapiMode=field(body,'wasapi.mode',t('config.field.wasapiMode'),'text',[{value:'shared',label:t('config.option.wasapiShared')},{value:'exclusive',label:t('config.option.wasapiExclusive')}]);
  if(!wasapiMode.value)wasapiMode.value='shared';
  const wasapiPeriod=field(body,'wasapi.periodFrames',t('config.field.wasapiPeriod'),'integer',null,t('config.note.wasapiPeriod'));
  if(wasapiPeriod.value==='')wasapiPeriod.value='480';
  const updateWasapiPeriod=()=>{wasapiPeriod.disabled=wasapiMode.value!=='exclusive';};
  wasapiMode.addEventListener('change',updateWasapiPeriod);updateWasapiPeriod();
  field(body,'lsac.filterFile',t('config.field.lsacFilterFile'),'text');
 }
 field(body,'sampleRate',t('config.field.sampleRate'));
 field(body,'renderer',t('config.field.renderer'),'text',['roar','lira'],t('config.note.renderer'));

 // 2. Essential: Speaker Layout (without unimplemented 6DoF placeholder)
 body=group(t('config.group.speakerLayout'));
 field(body,'outputLayout',t('config.field.outputLayout'),'text',outputLayouts.map(p=>({value:p.id,label:t('config.runtime.layoutValue',{layout:p.id,count:p.channels.length}),disabled:working.outputBackend==='wasapi'&&p.id!=='7.1.4'})),t(working.outputBackend==='wasapi'?'config.note.outputLayoutWasapi':'config.note.outputLayoutDefault'));

 // 3. Essential: Master Volume & Limiter (Live Apply)
 body=group(t('config.group.masterLimiter'),true);
 const masterUnitBar=document.createElement('div');
 masterUnitBar.className='unit-toolbar';
 masterUnitBar.append(createUnitToggle('gain'));
 body.parentElement.insertBefore?body.parentElement.insertBefore(masterUnitBar,body):body.append(masterUnitBar);
 const lsacGain=working.lsac?.enabled&&working.lsac.gain!=null;
 const limiterPath=working.lsac?.enabled&&working.lsac.limiter?'lsac.limiter':'outputProcessing.limiter';
 const masterInput=field(body,lsacGain?'lsac.gain':'master',t(gainUnit==='db'?'config.field.masterDb':'config.field.master'),'number',null,'',0,'gain');
 masterLabelEl=masterInput._titleEl;
 field(body,'outputProcessing.bypass',t('config.field.bypass'),'checkbox',null,t('config.note.bypass'));
 field(body,limiterPath+'.enabled',t('config.field.limiterEnabled'),'checkbox');
 field(body,limiterPath+'.ceiling',t('config.field.limiterCeiling'));
 field(body,limiterPath+'.releaseMs',t('config.field.limiterRelease'));
 field(body,limiterPath+'.lookaheadFrames',t('config.field.limiterLookahead'),'integer','',t('config.note.limiterLookahead'));

 // 3b. Essential: Parametric EQ (Live Apply)
 renderParametricEq(channelLabels);

 // 4. Collapsed Disclosure: Channel Calibration (Live Apply)
 const calibrationPanel=disclosure('calibration',t('config.group.calibration',{count:channelLabels.length}),true);
 const calUnitBar=document.createElement('div');
 calUnitBar.className='unit-toolbar';
 calUnitBar.append(createUnitToggle('gain'),createUnitToggle('delay'));
 calibrationPanel.append(calUnitBar);
 renderTestSignalToolbar(calibrationPanel);
 const wrap=document.createElement('div');wrap.className='config-channels';const table=document.createElement('table');const head=document.createElement('tr');
 const stdTh=document.createElement('th');stdTh.textContent=t('config.table.standardChannel');head.append(stdTh);
 trimHeaderEl=document.createElement('th');trimHeaderEl.textContent=t(gainUnit==='db'?'config.table.trimDb':'config.table.trim');head.append(trimHeaderEl);
 delayHeaderEl=document.createElement('th');delayHeaderEl.textContent=t(delayUnit==='ms'?'config.table.delayMs':'config.table.delay');head.append(delayHeaderEl);
 const calTestTh=document.createElement('th');calTestTh.className='test-col-head';calTestTh.textContent=t('config.table.test');head.append(calTestTh);
 table.append(head);
 const calibrationPrefix=working.outputBackend==='wasapi'?'lsac':'outputProcessing';
 for(let i=0;i<channelLabels.length;i++){
  const row=document.createElement('tr');const name=document.createElement('th');name.scope='row';name.textContent=channelLabels[i];row.append(name);
  for(const [key,kind,unitKind] of [['trim','number','gain'],['delayFrames','integer','delay']]){
   const cell=document.createElement('td');field(cell,`${calibrationPrefix}.${key}.${i}`,`${channelLabels[i]} ${key}`,kind,null,'',0,unitKind);visuallyHideLabel(cell);row.append(cell);
  }
  row.append(createRowTestCell(row,()=>i,()=>channelLabels[i]));
  table.append(row);
 }
 wrap.append(table);calibrationPanel.append(wrap);

 // 5. Collapsed Disclosure: Device Routing (ASIO only)
 if(working.outputBackend==='asio'){
  const routingPanel=disclosure('routing',t('config.group.routingDisclosure'));
  const route=group(t('config.group.routing'),false,routingPanel);
  field(route,'channelOrder',t('config.field.channelOrder'),'text',[
   {value:'olr',label:t('config.option.orderStandard')},
   {value:'dvs-speakers',label:t('config.option.orderDvs'),disabled:working.outputLayout!=='7.1.4'},
   {value:'custom',label:t('config.option.orderCustom')}
  ],t('config.note.channelOrder'));
  routePreview=document.createElement('p');routePreview.className='route-preview';routePreview.dataset.routePreview='true';routePreview.setAttribute('aria-live','polite');route.parentElement.append(routePreview);
  const standard=channelLabels.map((_,i)=>i);
  const source=working.channelOrder==='custom'?(working.routing.sourceChannelIndices??standard):working.channelOrder==='olr'?standard:orders[working.channelOrder];
  if(working.channelOrder==='custom')working.routing.sourceChannelIndices??=standard.slice();
  const routeWrap=document.createElement('div');routeWrap.className='config-channels';const routeTable=document.createElement('table');const routeHead=document.createElement('tr');
  for(const title of [t('config.table.outputSlot'),t('config.table.channel'),t('config.table.asioDeviceChannel')]){const th=document.createElement('th');th.textContent=title;routeHead.append(th);}
  const routeTestTh=document.createElement('th');routeTestTh.className='test-col-head';routeTestTh.textContent=t('config.table.test');routeHead.append(routeTestTh);
  routeTable.append(routeHead);
  for(let i=0;i<channelLabels.length;i++){
   const row=document.createElement('tr');const slot=document.createElement('th');slot.scope='row';slot.textContent=String(i+1);row.append(slot);
   const speaker=document.createElement('td');
   if(working.channelOrder==='custom')field(speaker,`routing.sourceChannelIndices.${i}`,t('config.field.slotChannel',{slot:i+1}),'integer',channelLabels.map((label,value)=>({value,label})));
   else speaker.textContent=channelLabels[source?.[i]]??'?';
   row.append(speaker);
   const device=document.createElement('td');field(device,`routing.physicalChannels.${i}`,t('config.field.slotDeviceChannel',{slot:i+1}),'integer',null,'',1);visuallyHideLabel(device);row.append(device);
   const getLogicalChannel=()=>{
    if(working.channelOrder==='custom'){
     const idx=Number(working.routing?.sourceChannelIndices?.[i]);
     return Number.isInteger(idx)&&idx>=0&&idx<channelLabels.length?idx:i;
    }
    const idx=source?.[i];
    return Number.isInteger(idx)&&idx>=0&&idx<channelLabels.length?idx:i;
   };
   row.append(createRowTestCell(row,getLogicalChannel,()=>channelLabels[getLogicalChannel()]??`Ch ${i+1}`));
   routeTable.append(row);
  }
  routeWrap.append(routeTable);route.parentElement.append(routeWrap);
 }
 updateTestSignalUi();

 // 6. Collapsed Disclosure: Advanced Audio (Source Policy, PCM Capture, Upmix, AoIP, Virtual Bass, Coordinate Mapping)
 const advancedPanel=disclosure('advanced-audio',t('config.group.advancedAudio'));
 body=group(t('config.group.sourceBuffering'),false,advancedPanel);
 const sourcePolicies=[{value:'fixed',label:t('config.option.sourceFixed')},{value:'unified',label:t('config.option.sourceUnified'),disabled:working.renderer==='lira'}];
 if(working.outputBackend==='aoip')sourcePolicies.unshift({value:'active',label:t('config.option.sourceActive')});
 field(body,'sourcePolicy',t('config.field.sourcePolicy'),'text',sourcePolicies);
 if(working.sourcePolicy==='unified'){
  const slotProfile=field(body,'unifiedSlotProfile',t('config.field.unifiedSlotProfile'),'text',[
   {value:'standard',label:t('common.standard')},
   {value:'dtsxHtCompact',label:t('config.option.slotCompact')}
  ],t('config.note.unifiedSlotProfile'));
  if(!slotProfile.value)slotProfile.value='standard';
  const primary=field(body,'unifiedPrimaryPolicy',t('config.field.unifiedPrimaryPolicy'),'text',[
   {value:'legacy',label:t('config.option.primaryLegacy')},
   {value:'objectCount',label:t('config.option.primaryObjectCount')}
  ],t('config.note.unifiedPrimaryPolicy'));
  if(!primary.value)primary.value='legacy';
 }
 if(working.sourcePolicy==='fixed'||(working.outputBackend==='asio'&&working.sourcePolicy!=='unified'))field(body,'sourceStream',t('config.field.sourceStream'),'integer');
 field(body,'mediaFoundation.enabled',t('config.field.mediaFoundation'),'checkbox');
 if(working.outputBackend==='asio'){
  field(body,'bufferFrames',t('config.field.bufferFrames'),'integer');
  field(body,'clockSync',t('config.field.clockSync'),'checkbox');
  field(body,'prebufferFrames',t('config.field.prebufferFrames'),'integer');
 }
 field(body,'drainTimeoutMs',t('config.field.drainTimeout'),'integer');

 body=group(t('config.group.pcmCapture'),false,advancedPanel);
 const pcmEnabled=field(body,'pcmCapture.enabled',t('config.field.pcmEnabled'),'checkbox',null,t('config.note.pcmEnabled'));
 const pcmEndpoint=endpointField(body,'pcmCapture.inputEndpointId',t('config.field.pcmEndpoint'),t('config.note.pcmEndpoint'),{checkCollision:true});
 const pcmPid=field(body,'pcmCapture.sourcePid',t('config.field.pcmPid'),'integer',null,t('config.note.pcmPid'));
 if(pcmPid.value==='')pcmPid.value='0';
 const pcmCaptureDll=field(body,'pcmCapture.captureDll',t('config.field.pcmCaptureDll'),'text');
 const pcmIngressDll=field(body,'pcmCapture.ingressDll',t('config.field.pcmIngressDll'),'text');
 function updatePcmFields(){
  const followsSession=working.sourcePolicy==='unified';
  pcmEndpoint._picker.setDisabled(!pcmEnabled.checked||followsSession,{followsSession});
  for(const input of [pcmPid,pcmCaptureDll,pcmIngressDll])input.disabled=!pcmEnabled.checked;
 }
 pcmEnabled.addEventListener('change',updatePcmFields);updatePcmFields();

 if(working.outputLayout==='7.1.4'&&working.renderer==='roar'){
  body=group(t('config.group.pcmUpmix'),false,advancedPanel);
  const upmixEnabled=field(body,'wasapiUpmix.enabled',t('config.field.upmixEnabled'),'checkbox',null,t('config.note.upmixEnabled'));
  const upmixPaths=[
   field(body,'wasapiUpmix.dllPath',t('config.field.upmixDll'),'text',null,t('config.note.upmixDll')),
   field(body,'wasapiUpmix.modelPath',t('config.field.upmixModel'),'text'),
   field(body,'wasapiUpmix.freeSurroundDll',t('config.field.upmixFreeSurround'),'text'),
   field(body,'wasapiUpmix.cpuFallbackDll',t('config.field.upmixCpuFallback'),'text')
  ];
  function updateUpmixFields(){
   upmixEnabled.disabled=working.sourcePolicy!=='unified'||!pcmEnabled.checked;
   if(upmixEnabled.disabled)upmixEnabled.checked=false;
   for(const input of upmixPaths)input.disabled=!upmixEnabled.checked;
  }
  pcmEnabled.addEventListener('change',updateUpmixFields);
  upmixEnabled.addEventListener('change',updateUpmixFields);updateUpmixFields();
 }

 if(working.outputBackend==='aoip'){
  body=group(t('config.group.aoip'),false,advancedPanel);
  field(body,'aoip.interfaceIp',t('config.field.aoipInterfaceIp'),'text');
  field(body,'aoip.masterIp',t('config.field.aoipMasterIp'),'text',null,t('config.note.aoipMasterIp'));
  field(body,'aoip.mac',t('config.field.aoipMac'),'text');
  field(body,'aoip.name',t('config.field.aoipName'),'text');
  field(body,'aoip.txLatencyUs',t('config.field.aoipTxLatency'),'integer',null,t('config.note.aoipTxLatency'));
  field(body,'aoip.framesPerPacket',t('config.field.aoipFramesPerPacket'),'integer',null,t('config.note.aoipFramesPerPacket'));
  field(body,'aoip.prebufferFrames',t('config.field.aoipPrebuffer'),'integer',null,t('config.note.aoipPrebuffer'));
 }

 if(working.lsac?.enabled){
  body=group(t('config.group.lsacVirtualBass'),false,advancedPanel);
  field(body,'lsac.virtualBass.enabled',t('config.field.virtualBassEnabled'),'checkbox',null,t('config.note.virtualBassEnabled'));
  field(body,'lsac.virtualBass.amount',t('config.field.virtualBassAmount'),'number',null,t('config.note.virtualBassAmount'));
  field(body,'lsac.virtualBass.highpassHz',t('config.field.virtualBassHighpass'),'number',null,t('config.note.virtualBassHighpass'));
 }

 if(working.renderer!=='lira'){
  working.positionMapping??={mode:'scaled',reference:1};
  body=group(t('config.group.positionMapping'),false,advancedPanel);
  field(body,'positionMapping.mode',t('config.field.posMode'),'text',['scaled','direction']);
  field(body,'positionMapping.reference',t('config.field.posReference'),'number',null,t('config.note.posReference'));
 }

 // 7. Collapsed Disclosure: Developer & Diagnostics (Diagnostic Recording + Module DLL Paths)
 const devPanel=disclosure('developer',t('config.group.developer'));
 const recording=group(t('config.group.recording'),false,devPanel);
 field(recording,'recording.rawStreamStats',t('config.field.recRawStats'),'checkbox',null,t('config.note.recRawStats'));
 field(recording,'recording.pcm',t('config.field.recPcm'),'checkbox',null,t('config.note.recPcm'));
 field(recording,'recording.telemetrySnapshots',t('config.field.recTelemetry'),'checkbox',null,t('config.note.recTelemetry'));

 body=group(t('config.group.modulePaths'),false,devPanel);
 field(body,'bridgeDll',t('config.field.bridgeDll'),'text');
 if(working.outputBackend==='asio')field(body,'asioDll',t('config.field.asioDll'),'text');
 if(working.outputBackend==='wasapi')field(body,'wasapi.dllPath',t('config.field.wasapiDll'),'text');
 field(body,'rendererDll',t('config.field.rendererDll'),'text');

 updateRoutePreview();
 updateCalibrationHighlights();
 updateActionButtons();
}
function svgEl(tag,attrs={}){
 const node=typeof document.createElementNS==='function'?document.createElementNS('http://www.w3.org/2000/svg',tag):document.createElement(tag);
 for(const [k,v] of Object.entries(attrs))node.setAttribute(k,String(v));
 return node;
}
function ensureEqState(){
 working.outputProcessing??={};
 working.outputProcessing.eq??=defaultEqConfig();
 working.outputProcessing.eq.globalBands??=[];
 working.outputProcessing.eq.channelBands??={};
 return working.outputProcessing.eq;
}
function getEqBandsForScope(eq,scope,create=false){
 if(!eq)return [];
 if(scope==='Global'){
  if(create)eq.globalBands??=[];
  return eq.globalBands??[];
 }
 if(create){
  eq.channelBands??={};
  eq.channelBands[scope]??=[];
 }
 return eq.channelBands?.[scope]??[];
}
function scopeDisplayLabel(scope){
 return scope==='Global'?t('config.eq.scopeGlobal'):scope;
}
function renderParametricEq(channelLabels){
 if(eqScope!=='Global'&&!channelLabels.includes(eqScope))eqScope='Global';
 const eqBody=group(t('config.group.eq'),true);
 if(eqBody.parentElement)eqBody.parentElement.className='eq-section';

 const eq=working.outputProcessing?.eq??null;
 const eqEnabled=Boolean(eq?.enabled);
 const preampVal=Number.isFinite(Number(eq?.preampDb))?Number(eq.preampDb):0;

 // Header row
 const header=document.createElement('div');
 header.className='eq-header';
 const headerLeft=document.createElement('div');
 headerLeft.className='eq-header-left';

 const toggleWrap=document.createElement('label');
 toggleWrap.className='eq-toggle-label';
 const toggleBtn=document.createElement('button');
 toggleBtn.type='button';
 toggleBtn.id='eqEnabledToggle';
 toggleBtn.className='eq-toggle-switch';
 toggleBtn.dataset.eqToggle='true';
 toggleBtn.setAttribute('role','switch');
 toggleBtn.setAttribute('aria-checked',String(eqEnabled));
 toggleBtn.setAttribute('aria-label',t('config.eq.enabled'));
 const knob=document.createElement('span');
 knob.className='eq-toggle-knob';
 toggleBtn.append(knob);
 const toggleText=document.createElement('span');
 toggleText.textContent=t('config.eq.enabled');
 toggleWrap.append(toggleBtn,toggleText);
 headerLeft.append(toggleWrap);

 const preampWrap=document.createElement('label');
 preampWrap.className='eq-preamp-wrap';
 const preampLabel=document.createElement('span');
 preampLabel.textContent=t('config.eq.preamp');
 const preampBox=document.createElement('span');
 preampBox.className='eq-preamp-box';
 const preampInput=document.createElement('input');
 preampInput.type='number';
 preampInput.step='any';
 preampInput.min='-24';
 preampInput.max='24';
 preampInput.id='eqPreampDb';
 preampInput.dataset.eqPreamp='true';
 preampInput.dataset.eqField='outputProcessing.eq.preampDb';
 preampInput.value=String(preampVal);
 preampInput.setAttribute('aria-label',t('config.eq.preamp'));
 const preampUnit=document.createElement('span');
 preampUnit.className='eq-unit';
 preampUnit.textContent='dB';
 preampBox.append(preampInput,preampUnit);
 preampWrap.append(preampLabel,preampBox);
 headerLeft.append(preampWrap);

 const headerActions=document.createElement('div');
 headerActions.className='eq-header-actions';
 const importBtn=document.createElement('button');
 importBtn.type='button';
 importBtn.id='eqImportRew';
 importBtn.dataset.eqImport='true';
 importBtn.textContent=t('config.eq.importRew');
 const importFile=document.createElement('input');
 importFile.type='file';
 importFile.id='eqImportFile';
 importFile.accept='.txt,text/plain';
 importFile.hidden=true;
 const addBtn=document.createElement('button');
 addBtn.type='button';
 addBtn.id='eqAddBand';
 addBtn.className='eq-add-btn';
 addBtn.dataset.eqAddBand='true';
 addBtn.textContent=t('config.eq.addBand');
 headerActions.append(importBtn,importFile,addBtn);
 header.append(headerLeft,headerActions);
 eqBody.append(header);

 // Scope selector strip
 const scopeStrip=document.createElement('div');
 scopeStrip.className='eq-scope-strip';
 scopeStrip.setAttribute('role','group');
 scopeStrip.setAttribute('aria-label',t('config.eq.scopeAria'));
 const scopes=['Global',...channelLabels];
 const scopePills=[];
 function syncScopePills(){
  for(const pill of scopePills){
   pill.setAttribute('aria-pressed',String(eqScope===pill.dataset.eqScope));
  }
 }
 function validateActiveEqBandFields(){
  const bandInputs=Array.from(tableWrap.querySelectorAll('input')).filter(item=>Boolean(item.dataset?.eqField));
  const bandErrors=[];
  for(const input of bandInputs){
   if(input.disabled)continue;
   try{
    numeric(input.value,false);
   }catch(error){
    error.field=input.dataset.eqField;
    bandErrors.push(error);
   }
  }
  if(bandErrors.length===0)return true;
  const first=bandErrors[0];
  const invalidFields=bandErrors.map(e=>e.field);
  if(!preampInput.disabled){
   try{numeric(preampInput.value,false);}catch{invalidFields.push(preampInput.dataset.eqField);}
  }
  first.invalidFields=invalidFields;
  applyValidationError(first);
  return false;
 }
 for(const scope of scopes){
  const pill=document.createElement('button');
  pill.type='button';
  pill.className='eq-scope-pill';
  pill.dataset.eqScope=scope;
  pill.setAttribute('aria-pressed',String(eqScope===scope));
  pill.textContent=scopeDisplayLabel(scope);
  pill.addEventListener('click',()=>{
   if(scope===eqScope)return;
   if(!validateActiveEqBandFields())return;
   eqScope=scope;
   syncScopePills();
   renderBandTable();
  });
  scopePills.push(pill);
  scopeStrip.append(pill);
 }
 eqBody.append(scopeStrip);

 // Interactive logarithmic frequency-response graph
 const graphWrap=document.createElement('div');
 graphWrap.className='eq-graph-wrap';
 const svg=svgEl('svg',{class:'eq-graph-svg',viewBox:'0 0 920 240',role:'img','aria-label':t('config.eq.graphAria')});
 graphWrap.append(svg);
 eqBody.append(graphWrap);

 // Band table container
 const tableWrap=document.createElement('div');
 tableWrap.className='eq-table-wrap';
 eqBody.append(tableWrap);

 // Status summary line
 const statusEl=document.createElement('p');
 statusEl.className='eq-status';
 statusEl.id='eqStatusText';
 eqBody.append(statusEl);

 const plotX0=48,plotX1=900,plotW=plotX1-plotX0;
 const plotY0=16,plotY1=212,plotMidY=114,plotHalfH=98;
 const logMin=Math.log10(20),logMax=Math.log10(20000);
 const freqToX=hz=>plotX0+plotW*((Math.log10(Math.min(20000,Math.max(20,hz)))-logMin)/(logMax-logMin));
 const xToFreq=x=>20*10**(((Math.min(plotX1,Math.max(plotX0,x))-plotX0)/plotW)*(logMax-logMin));
 const dbToY=db=>plotMidY-(Math.min(15,Math.max(-15,db))/15)*plotHalfH;
 const yToDb=y=>Math.min(24,Math.max(-24,((plotMidY-Math.min(plotY1,Math.max(plotY0,y)))/plotHalfH)*15));

 function drawGraph(){
  const curEq=working.outputProcessing?.eq??null;
  const bands=getEqBandsForScope(curEq,eqScope,false);
  const curPreamp=eqScope==='Global'?(Number.isFinite(Number(curEq?.preampDb))?Number(curEq.preampDb):0):0;
  const sr=DSP_SAMPLE_RATE;
  svg.replaceChildren();

  const defs=svgEl('defs');
  const grad=svgEl('linearGradient',{id:'eqCurveFill',x1:'0',x2:'0',y1:'0',y2:'1'});
  grad.append(
   svgEl('stop',{offset:'0%','stop-color':'#2dd4bf','stop-opacity':'0.20'}),
   svgEl('stop',{offset:'50%','stop-color':'#2dd4bf','stop-opacity':'0.04'}),
   svgEl('stop',{offset:'100%','stop-color':'#2dd4bf','stop-opacity':'0.20'})
  );
  defs.append(grad);
  svg.append(defs);

  // Horizontal dB gridlines
  const hGrid=svgEl('g',{stroke:'#3c4a46','stroke-width':'1'});
  const yLabels=svgEl('g',{fill:'#8fa4aa','font-size':'11','font-family':'Consolas, monospace','text-anchor':'end'});
  for(const db of [15,10,5,0,-5,-10,-15]){
   const y=dbToY(db);
   hGrid.append(svgEl('line',{x1:plotX0,x2:plotX1,y1:y.toFixed(1),y2:y.toFixed(1),'stroke-opacity':db===0?'0.75':'0.35'}));
   const label=svgEl('text',{x:'40',y:(y+3.5).toFixed(1)});
   label.textContent=db===0?'0 dB':(db>0?`+${db}`:String(db));
   yLabels.append(label);
  }
  svg.append(hGrid,yLabels);

  // Vertical log frequency gridlines
  const vGrid=svgEl('g',{stroke:'#3c4a46','stroke-opacity':'0.35','stroke-width':'1'});
  const xLabels=svgEl('g',{fill:'#8fa4aa','font-size':'11','font-family':'Consolas, monospace','text-anchor':'middle'});
  for(const [hz,labelText] of [[20,'20'],[50,'50'],[100,'100'],[200,'200'],[500,'500'],[1000,'1k'],[2000,'2k'],[5000,'5k'],[10000,'10k'],[20000,'20k']]){
   const x=freqToX(hz);
   vGrid.append(svgEl('line',{x1:x.toFixed(1),x2:x.toFixed(1),y1:plotY0,y2:plotY1}));
   const txt=svgEl('text',{x:x.toFixed(1),y:'230'});
   txt.textContent=labelText;
   xLabels.append(txt);
  }
  svg.append(vGrid,xLabels);

  // Composite curve
  const pts=[];
  const steps=140;
  for(let i=0;i<=steps;i++){
   const hz=20*10**((i/steps)*(logMax-logMin));
   const db=evaluateEqMagnitudeDb(bands,hz,curPreamp,sr);
   pts.push([freqToX(hz),dbToY(db)]);
  }
  const linePath=pts.map(([x,y],i)=>`${i===0?'M':'L'} ${x.toFixed(1)},${y.toFixed(1)}`).join(' ');
  const fillPath=`${linePath} L ${plotX1},${plotMidY} L ${plotX0},${plotMidY} Z`;
  svg.append(
   svgEl('path',{d:fillPath,fill:'url(#eqCurveFill)'}),
   svgEl('path',{d:linePath,fill:'none',stroke:curEq?.enabled?'#2dd4bf':'#6d8085','stroke-width':'2.2','stroke-linecap':'round'})
  );

  // Band handles
  bands.forEach((band,idx)=>{
   const hx=freqToX(band.frequencyHz);
   const hy=dbToY(evaluateEqMagnitudeDb(bands,band.frequencyHz,curPreamp,sr));
   const g=svgEl('g',{class:'eq-band-handle',transform:`translate(${hx.toFixed(1)}, ${hy.toFixed(1)})`,'data-band-index':String(idx)});
   g.append(
    svgEl('circle',{r:'10',fill:'#0a0f13',stroke:band.enabled?'#dfe3e7':'#6d8085','stroke-width':'1.5'}),
    (()=>{const tEl=svgEl('text',{fill:band.enabled?'#57f1db':'#8fa4aa','font-size':'11','font-family':'Consolas, monospace','text-anchor':'middle',y:'3.5'});tEl.textContent=String(idx+1);return tEl;})()
   );
   g.addEventListener('pointerdown',event=>{
    if(!svg.getBoundingClientRect)return;
    event.preventDefault?.();
    const onMove=moveEvent=>{
     const rect=svg.getBoundingClientRect();
     if(!rect||rect.width<=0||rect.height<=0)return;
     const sx=((moveEvent.clientX-rect.left)/rect.width)*920;
     const sy=((moveEvent.clientY-rect.top)/rect.height)*240;
     const nextFreq=Math.round(xToFreq(sx)*10)/10;
     const nextGain=Math.round(yToDb(sy)*10)/10;
     const target=getEqBandsForScope(ensureEqState(),eqScope,true)[idx];
     if(!target)return;
     target.frequencyHz=Math.min(23900,Math.max(10,nextFreq));
     if(target.type==='PK'||target.type==='LS'||target.type==='HS')target.gainDb=Math.min(24,Math.max(-24,nextGain));
     const fInput=tableWrap.querySelector(`[data-eq-row="${idx}"][data-eq-prop="frequencyHz"]`);
     const gInput=tableWrap.querySelector(`[data-eq-row="${idx}"][data-eq-prop="gainDb"]`);
     if(fInput)fInput.value=String(target.frequencyHz);
     if(gInput)gInput.value=String(target.gainDb);
     drawGraph();
     markDirty();
    };
    const onUp=()=>{
     window.removeEventListener?.('pointermove',onMove);
     window.removeEventListener?.('pointerup',onUp);
     updateActionButtons();
    };
    window.addEventListener?.('pointermove',onMove);
    window.addEventListener?.('pointerup',onUp);
   });
   svg.append(g);
  });

  const activeCount=bands.filter(b=>b.enabled!==false).length;
  statusEl.textContent=t('config.eq.statusSummary',{count:activeCount,scope:scopeDisplayLabel(eqScope)});
  addBtn.disabled=bands.length>=EQ_MAX_BANDS;
 }

 function renderBandTable(){
  tableWrap.replaceChildren();
  const curEq=working.outputProcessing?.eq??null;
  const bands=getEqBandsForScope(curEq,eqScope,false);
  if(bands.length===0){
   const empty=document.createElement('p');
   empty.className='eq-empty';
   empty.textContent=t('config.eq.emptyScope',{scope:scopeDisplayLabel(eqScope)});
   tableWrap.append(empty);
   drawGraph();
   return;
  }
  const table=document.createElement('table');
  table.className='eq-band-table';
  const thead=document.createElement('thead');
  const headRow=document.createElement('tr');
  for(const col of [t('config.eq.colOn'),t('config.eq.colBand'),t('config.eq.colType'),t('config.eq.colFreq'),t('config.eq.colGain'),t('config.eq.colQ'),'']){
   const th=document.createElement('th');
   th.textContent=col;
   headRow.append(th);
  }
  thead.append(headRow);
  const tbody=document.createElement('tbody');
  const fieldPrefix=eqScope==='Global'?'outputProcessing.eq.globalBands':`outputProcessing.eq.channelBands.${eqScope}`;

  bands.forEach((band,idx)=>{
   const tr=document.createElement('tr');

   // On checkbox
   const tdOn=document.createElement('td');
   const cb=document.createElement('input');
   cb.type='checkbox';
   cb.checked=band.enabled!==false;
   cb.dataset.eqRow=String(idx);
   cb.dataset.eqProp='enabled';
   cb.setAttribute('aria-label',t('config.eq.bandEnabledAria',{index:idx+1}));
   cb.addEventListener('change',()=>{
    const target=getEqBandsForScope(ensureEqState(),eqScope,true)[idx];
    if(target)target.enabled=cb.checked;
    drawGraph();markDirty();updateActionButtons();
   });
   tdOn.append(cb);
   tr.append(tdOn);

   // Band #
   const tdIdx=document.createElement('td');
   tdIdx.className='eq-band-index';
   tdIdx.textContent=String(idx+1);
   tr.append(tdIdx);

   // Type select
   const tdType=document.createElement('td');
   const sel=document.createElement('select');
   sel.dataset.eqRow=String(idx);
   sel.dataset.eqProp='type';
   sel.dataset.eqField=`${fieldPrefix}.${idx}.type`;
   sel.setAttribute('aria-label',t('config.eq.bandTypeAria',{index:idx+1}));
   for(const fType of EQ_FILTER_TYPES){
    const opt=document.createElement('option');
    opt.value=fType;
    opt.textContent=fType;
    sel.append(opt);
   }
   sel.value=band.type;
   tdType.append(sel);
   tr.append(tdType);

   // Freq input
   const tdFreq=document.createElement('td');
   const freqIn=document.createElement('input');
   freqIn.type='number';
   freqIn.step='any';
   freqIn.min='10';
   freqIn.max='23900';
   freqIn.value=String(band.frequencyHz);
   freqIn.dataset.eqRow=String(idx);
   freqIn.dataset.eqProp='frequencyHz';
   freqIn.dataset.eqField=`${fieldPrefix}.${idx}.frequencyHz`;
   freqIn.setAttribute('aria-label',t('config.eq.bandFreqAria',{index:idx+1}));
   tdFreq.append(freqIn);
   tr.append(tdFreq);

   // Gain input
   const tdGain=document.createElement('td');
   const gainIn=document.createElement('input');
   gainIn.type='number';
   gainIn.step='any';
   gainIn.min='-24';
   gainIn.max='24';
   gainIn.value=String(band.gainDb);
   gainIn.dataset.eqRow=String(idx);
   gainIn.dataset.eqProp='gainDb';
   gainIn.dataset.eqField=`${fieldPrefix}.${idx}.gainDb`;
   gainIn.setAttribute('aria-label',t('config.eq.bandGainAria',{index:idx+1}));
   const usesGain=type=>type==='PK'||type==='LS'||type==='HS';
   gainIn.disabled=!usesGain(band.type);
   tdGain.append(gainIn);
   tr.append(tdGain);

   // Q input
   const tdQ=document.createElement('td');
   const qIn=document.createElement('input');
   qIn.type='number';
   qIn.step='any';
   qIn.min='0.1';
   qIn.max='30';
   qIn.value=String(band.q);
   qIn.dataset.eqRow=String(idx);
   qIn.dataset.eqProp='q';
   qIn.dataset.eqField=`${fieldPrefix}.${idx}.q`;
   qIn.setAttribute('aria-label',t('config.eq.bandQAria',{index:idx+1}));
   tdQ.append(qIn);
   tr.append(tdQ);

   // Delete button
   const tdDel=document.createElement('td');
   const delBtn=document.createElement('button');
   delBtn.type='button';
   delBtn.className='eq-delete-btn';
   delBtn.dataset.eqDelete=String(idx);
   delBtn.setAttribute('aria-label',t('config.eq.deleteBandAria',{index:idx+1}));
   delBtn.textContent='×';
   delBtn.addEventListener('click',()=>{
    const list=getEqBandsForScope(ensureEqState(),eqScope,true);
    list.splice(idx,1);
    renderBandTable();markDirty();updateActionButtons();
   });
   tdDel.append(delBtn);
   tr.append(tdDel);

   sel.addEventListener('change',()=>{
    const target=getEqBandsForScope(ensureEqState(),eqScope,true)[idx];
    if(target){
     target.type=sel.value;
     gainIn.disabled=!usesGain(target.type);
     if(!usesGain(target.type)){target.gainDb=0;gainIn.value='0';}
    }
    drawGraph();markDirty();updateActionButtons();
   });
   const bindNum=(input,prop)=>{
    input.addEventListener('input',()=>{
     clearFieldError(input);
     const trimmed=input.value.trim();
     const num=Number(trimmed);
     if(trimmed===''||!Number.isFinite(num)){
      input.setAttribute('aria-invalid','true');
      if(input.parentElement?.dataset)input.parentElement.dataset.invalid='true';
     }else{
      const target=getEqBandsForScope(ensureEqState(),eqScope,true)[idx];
      if(target)target[prop]=num;
     }
     drawGraph();markDirty();
    });
    input.addEventListener('change',()=>{updateActionButtons();});
   };
   bindNum(freqIn,'frequencyHz');
   bindNum(gainIn,'gainDb');
   bindNum(qIn,'q');

   tbody.append(tr);
  });

  table.append(thead,tbody);
  tableWrap.append(table);
  drawGraph();
 }

 toggleBtn.addEventListener('click',()=>{
  const state=ensureEqState();
  state.enabled=!state.enabled;
  toggleBtn.setAttribute('aria-checked',String(state.enabled));
  drawGraph();markDirty();updateActionButtons();
 });
 preampInput.addEventListener('input',()=>{
  clearFieldError(preampInput);
  const trimmed=preampInput.value.trim();
  const num=Number(trimmed);
  if(trimmed===''||!Number.isFinite(num)){
   preampInput.setAttribute('aria-invalid','true');
   if(preampInput.parentElement?.dataset)preampInput.parentElement.dataset.invalid='true';
  }else{
   ensureEqState().preampDb=num;
  }
  drawGraph();markDirty();
 });
 preampInput.addEventListener('change',()=>{updateActionButtons();});

 addBtn.addEventListener('click',()=>{
  if(!validateActiveEqBandFields())return;
  const state=ensureEqState();
  const list=getEqBandsForScope(state,eqScope,true);
  if(list.length>=EQ_MAX_BANDS){
   message(t('config.eq.maxBandsReached',{scope:scopeDisplayLabel(eqScope)}),true);
   return;
  }
  state.enabled=true;
  toggleBtn.setAttribute('aria-checked','true');
  list.push({enabled:true,type:'PK',frequencyHz:1000,gainDb:0,q:1.41});
  renderBandTable();markDirty();updateActionButtons();
 });

 importBtn.addEventListener('click',()=>{importFile.value='';importFile.click?.();});
 importFile.addEventListener('change',async()=>{
  const file=importFile.files?.[0];
  if(!file)return;
  try{
   const text=typeof file.text==='function'?await file.text():String(file.content??'');
   const parsed=parseEqFilterText(text);
   if(parsed.unsupportedDirectives.length>0){
    message(t('config.eq.importUnsupported',{directives:parsed.unsupportedDirectives.join(', ')}),true);
    return;
   }
   const importedChannelKeys=Object.keys(parsed.channelBands);
   if(parsed.hasChannelDirectives){
    const unknownChannels=importedChannelKeys.filter(ch=>!channelLabels.includes(ch));
    if(unknownChannels.length>0){
     message(t('config.eq.importUnknownChannel',{channels:unknownChannels.join(', ')}),true);
     return;
    }
   }
   const importedCount=parsed.hasChannelDirectives
    ?parsed.globalBands.length+importedChannelKeys.reduce((sum,ch)=>sum+parsed.channelBands[ch].length,0)
    :parsed.bands.length;
   if(importedCount===0&&parsed.preampDb===null){
    message(
     parsed.skipped>0
      ?t('config.eq.importEmptySkipped',{skipped:parsed.skipped})
      :t('config.eq.importEmpty'),
     true
    );
    return;
   }
   const touchedScopes=[];
   if(parsed.hasChannelDirectives){
    if(parsed.globalBands.length>0)touchedScopes.push('Global');
    for(const ch of importedChannelKeys){
     if(parsed.channelBands[ch].length>0)touchedScopes.push(ch);
    }
   }
   const willSwitchScope=parsed.hasChannelDirectives&&touchedScopes.length>0&&!touchedScopes.includes(eqScope);
   if(willSwitchScope&&!validateActiveEqBandFields())return;
   const state=ensureEqState();
   state.enabled=true;
   toggleBtn.setAttribute('aria-checked','true');
   if(parsed.preampDb!==null){
    state.preampDb=parsed.preampDb;
    preampInput.value=String(parsed.preampDb);
    clearFieldError(preampInput);
   }
   let scopeSummary=scopeDisplayLabel(eqScope);
   if(parsed.hasChannelDirectives){
    if(parsed.globalBands.length>0)state.globalBands=parsed.globalBands;
    for(const ch of importedChannelKeys){
     if(parsed.channelBands[ch].length>0)state.channelBands[ch]=parsed.channelBands[ch];
    }
    if(touchedScopes.length>0){
     scopeSummary=touchedScopes.map(scopeDisplayLabel).join(', ');
     if(willSwitchScope){
      eqScope=touchedScopes[0];
      syncScopePills();
     }
    }
   }else if(parsed.bands.length>0){
    if(eqScope==='Global')state.globalBands=parsed.bands;
    else state.channelBands[eqScope]=parsed.bands;
   }
   renderBandTable();
   markDirty();updateActionButtons();
   const warningParts=[];
   if(parsed.skipped>0)warningParts.push(t('config.eq.importSkippedNote',{count:parsed.skipped}));
   if(parsed.truncated>0)warningParts.push(t('config.eq.importTruncatedNote',{count:parsed.truncated}));
   const suffix=warningParts.length>0
    ?t('config.eq.importWarningsSuffix',{details:warningParts.join(t('config.eq.importListSeparator'))})
    :'';
   const baseMsg=parsed.preampDb!==null
    ?t('config.eq.importedWithPreamp',{count:importedCount,preamp:parsed.preampDb,scope:scopeSummary})
    :t('config.eq.imported',{count:importedCount,scope:scopeSummary});
   message(baseMsg+suffix,false);
  }catch(error){
   applyValidationError(error);
  }
 });

 renderBandTable();
}
function updateRoutePreview(){
 if(!routePreview)return;
 try{
  const value=collect();
  const channelLabels=layoutFor(value.outputLayout).channels;
  const source=value.channelOrder==='custom'?value.routing.sourceChannelIndices:value.channelOrder==='olr'?channelLabels.map((_,i)=>i):orders[value.channelOrder];
  const order=source.map(index=>channelLabels[index]??'?').join(' → ');
  const output=source.map((index,slot)=>t('config.route.outputItem',{channel:channelLabels[index]??'?',number:value.routing.physicalChannels[slot]+1})).join(t('config.route.separator'));
  routePreview.textContent=t('config.route.preview',{order,output});
 }catch{
  routePreview.textContent=t('config.route.incomplete');
 }
}
function collect(options){
 if(!working)throw Error(t('config.error.notLoaded'));
 const value=structuredClone(working);
 const errors=[];
 for(const input of $('fields').querySelectorAll('[data-path]')){
  if(input.disabled)continue;
  const path=input.dataset.path;
  const kind=input.dataset.kind;
  const unitKind=input.dataset.unitKind;
  if(path==='pcmCapture.enabled'&&!input.checked&&!value.pcmCapture)continue;
  try{
   const nextVal=kind==='checkbox'?input.checked:unitKind?resolveUnitRawValue(input,unitKind):(kind==='integer'||kind==='number'?numeric(input.value,kind==='integer')-Number(input.dataset.offset??0):input.value);
   setPath(value,path,nextVal);
  }catch(error){
   if(error&&typeof error==='object'&&!error.field)error.field=path;
   errors.push(error);
   continue;
  }
 }
 for(const input of eqFieldInputs()){
  if(input.disabled)continue;
  const path=input.dataset.eqField;
  let parsed;
  try{
   parsed=numeric(input.value,false);
  }catch(error){
   error.field=path;
   errors.push(error);
   continue;
  }
  if(path==='outputProcessing.eq.preampDb'&&!value.outputProcessing?.eq){
   if(parsed===0)continue;
   value.outputProcessing??={};
   value.outputProcessing.eq=defaultEqConfig();
  }
  setPath(value,path,parsed);
 }
 if(errors.length>0){
  const first=errors[0];
  first.invalidFields=errors.map(e=>e?.field).filter(Boolean);
  throw first;
 }
 return id==='playback'?finish(value,options):value;
}
async function load(next=id){
 if(loading)return;if((dirty||rawDirty)&&!confirm(t('config.confirm.discard')))return;
 tabGeneration++;editGeneration++;writeGeneration++;loading=true;$('save').disabled=true;if($('saveApply'))$('saveApply').disabled=true;
 try{const value=await api('config/'+next);id=next;loaded=value;dirty=false;working=null;
  if(value.config&&typeof value.config==='object'&&!Array.isArray(value.config)){try{working=prepare(value.config,id);}catch{working=null;}}
  if(id==='playback'&&sessionRunning&&activeSessionRevision&&value.revision===activeSessionRevision){activePlaybackBaseline=structuredClone(value.config);}
  $('configTitle').textContent=t(id==='playback'?'config.tabs.playback':'config.tabs.backend');syncToggleGroup([$('playbackTab'),$('backendTab')],button=>button===$(id==='playback'?'playbackTab':'backendTab'));
  $('applyInfo').textContent=t(id==='playback'?'config.applyInfo.playback':'config.applyInfo.backend');
  $('fileInfo').textContent=t(value.exists?'config.file.existing':'config.file.new',{path:value.path});
  $('dirtyState').dataset.tone='';announceStatus($('dirtyState'),'');
  render();updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);rawDirty=false;$('rawConfig').value=value.raw??JSON.stringify(working??value.config,null,2);
  if(value.validationErrorDetail||value.validationError){
   applyValidationError(value.validationErrorDetail??{code:value.validationError});
  }else{
   clearFieldErrors();
   message(t('config.result.loaded'),false);
  }
  if(id==='playback')await loadPresets();
 }catch(error){applyValidationError(error);}finally{loading=false;$('save').disabled=!loaded;updateActionButtons();}
}
async function applyLive(){
 if(id!=='playback'||!loaded||loading||presetBusy||writeBusy)return;
 const startTabGen=tabGeneration;
 const startEditGen=editGeneration;
 const startWriteGen=++writeGeneration;
 clearFieldErrors();
 writeBusy=true;$('save').disabled=true;if($('saveApply'))$('saveApply').disabled=true;renderPresetBar();
 try{
  if(rawDirty)throw Error(t('config.error.applyRawFirst'));
  const config=collect();
  const applied=await ensureAuthorizedWrite('dsp/apply',{method:'POST',body:JSON.stringify({revision:loaded.revision,config})});
  const currentRequest=id==='playback'&&tabGeneration===startTabGen&&writeGeneration===startWriteGen;
  const newerEdits=editGeneration!==startEditGen;
  if(!currentRequest){
   if(applied.pendingLive)schedulePoll(250);
   return;
  }
  loaded=applied;
  if(applied.appliedLive){
   sessionRunning=true;
   activeSessionRevision=applied.activeConfigurationRevision??applied.revision;
   pendingSessionRevision=null;
   dspReloadError=null;
   activePlaybackBaseline=structuredClone(applied.config);
  }else if(applied.pendingLive){
   sessionRunning=true;
   activeSessionRevision=applied.activeConfigurationRevision??activeSessionRevision;
   pendingSessionRevision=applied.pendingConfigurationRevision??applied.revision;
   dspReloadError=null;
   schedulePoll(250);
  }else if(applied.dspReloadError){
   sessionRunning=true;
   activeSessionRevision=applied.activeConfigurationRevision??activeSessionRevision;
   pendingSessionRevision=null;
   dspReloadError=applied.dspReloadError;
  }else{
   pendingSessionRevision=null;
   dspReloadError=null;
  }
  if(newerEdits){
   if(applied.path)$('fileInfo').textContent=t('config.file.existing',{path:applied.path});
   updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);
   await loadPresets();
   return;
  }
  working=prepare(applied.config,id);dirty=false;rawDirty=false;editGeneration++;
  syncUnitInputsFromWorking();
  $('fileInfo').textContent=t('config.file.existing',{path:applied.path});
  $('rawConfig').value=JSON.stringify(applied.config,null,2);
  if(applied.appliedLive){
   $('dirtyState').dataset.tone='live';
   announceStatus($('dirtyState'),'config.dirty.liveApplied');
   message(t('config.result.liveApplied'));
  }else if(applied.pendingLive){
   $('dirtyState').dataset.tone='pending';
   announceStatus($('dirtyState'),'config.dirty.livePending');
   message(t('config.result.livePending'));
  }else if(applied.dspReloadError){
   $('dirtyState').dataset.tone='warn';
   announceStatus($('dirtyState'),'config.dirty.liveFailed');
   message(t('config.result.liveFailed',{error:applied.dspReloadError}),true);
  }else{
   $('dirtyState').dataset.tone='saved';
   announceStatus($('dirtyState'),'config.dirty.savedNextSession');
   message(t('config.result.savedOffline'));
  }
  updateSyncStatus();updateCalibrationHighlights();if(lastStatus)renderRuntimeSummary(lastStatus);
  await loadPresets();
 }catch(error){
  if(id==='playback'&&tabGeneration===startTabGen&&writeGeneration===startWriteGen)applyValidationError(error);
 }finally{writeBusy=false;updateActionButtons();}
}
if($('saveApply'))$('saveApply').onclick=applyLive;
if($('presetSelect'))$('presetSelect').addEventListener('change',()=>{selectedPresetName=$('presetSelect').value;renderPresetBar();});
if($('applyPreset'))$('applyPreset').onclick=()=>activatePreset(selectedPresetName);
if($('abTogglePreset'))$('abTogglePreset').onclick=()=>{if(previousPresetName&&previousPresetName!==activePresetName)return activatePreset(previousPresetName);};
if($('savePresetAs'))$('savePresetAs').onclick=()=>{
 if(!loaded||!working)return;
 const inline=$('savePresetInline');
 if(!inline)return;
 inline.hidden=false;
 $('savePresetAs').setAttribute('aria-expanded','true');
 const input=$('presetNameInput');
 if(input){input.value='';input.focus?.();}
};
if($('cancelSavePreset'))$('cancelSavePreset').onclick=closeSavePresetInline;
if($('confirmSavePreset'))$('confirmSavePreset').onclick=()=>savePreset($('presetNameInput')?.value??'',null,'config.preset.saved',{overwrite:false,allowConfirmOverwrite:true});
if($('presetNameInput'))$('presetNameInput').addEventListener('keydown',event=>{if(event.key==='Enter'){event.preventDefault();savePreset($('presetNameInput').value,null,'config.preset.saved',{overwrite:false,allowConfirmOverwrite:true});}else if(event.key==='Escape'){closeSavePresetInline();}});
if($('overwritePreset'))$('overwritePreset').onclick=()=>{if(selectedPresetName)return savePreset(selectedPresetName,null,'config.preset.overwritten',{overwrite:true});};
if($('deletePreset'))$('deletePreset').onclick=deleteSelectedPreset;
if($('exportPreset'))$('exportPreset').onclick=exportSelectedPreset;
if($('importPreset'))$('importPreset').onclick=()=>{if(!loaded)return;const input=$('importPresetFile');if(input){input.value='';input.click?.();}};
if($('importPresetFile'))$('importPresetFile').addEventListener('change',event=>{const file=event?.target?.files?.[0]??$('importPresetFile')?.files?.[0];if(file)return importPresetFile(file);});
$('configForm').addEventListener('submit',async event=>{
 event.preventDefault();if(loading||presetBusy||writeBusy||!loaded)return;
 const targetId=id;
 const startTabGen=tabGeneration;
 const startEditGen=editGeneration;
 const startWriteGen=++writeGeneration;
 clearFieldErrors();writeBusy=true;$('save').disabled=true;if($('saveApply'))$('saveApply').disabled=true;renderPresetBar();
 try{
  if(rawDirty)throw Error(t('config.error.applyRawFirst'));
  const config=collect();
  const saved=await ensureAuthorizedWrite('config/'+targetId,{method:'PUT',body:JSON.stringify({revision:loaded.revision,config})});
  const currentRequest=id===targetId&&tabGeneration===startTabGen&&writeGeneration===startWriteGen;
  if(!currentRequest)return;
  loaded=saved;
  if(editGeneration!==startEditGen){
   if(saved.path)$('fileInfo').textContent=t('config.file.existing',{path:saved.path});
   updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);
   if(targetId==='playback')await loadPresets();
   return;
  }
  working=prepare(saved.config,targetId);dirty=false;editGeneration++;syncUnitInputsFromWorking();$('dirtyState').dataset.tone='saved';announceStatus($('dirtyState'),'config.dirty.savedManual');$('fileInfo').textContent=t('config.file.existing',{path:saved.path});$('rawConfig').value=JSON.stringify(saved.config,null,2);updateSyncStatus();updateCalibrationHighlights();if(lastStatus)renderRuntimeSummary(lastStatus);if(targetId==='playback')await loadPresets();message(t(targetId==='playback'?'config.result.savedPlayback':'config.result.savedBackend'));
 }catch(error){
  if(id===targetId&&tabGeneration===startTabGen&&writeGeneration===startWriteGen)applyValidationError(error);
 }finally{writeBusy=false;updateActionButtons();}
});
$('playbackTab').onclick=()=>{if(!loaded)return;return load('playback');};$('backendTab').onclick=()=>{if(!loaded)return;return load('backend');};$('reload').onclick=()=>!loaded?bootstrap():load();
$('toJson').onclick=()=>{if(!loaded||!working)return;try{$('rawConfig').value=JSON.stringify(collect(),null,2);rawDirty=false;message(t('config.result.syncedToJson'));}catch(error){message(error.message,true);}};
$('rawConfig').addEventListener('input',()=>{if(!loaded)return;rawDirty=true;markDirty();});
$('fromJson').onclick=()=>{if(!loaded)return;try{const value=JSON.parse($('rawConfig').value);if(!value||Array.isArray(value)||typeof value!=='object')throw Error(t('config.error.jsonMustBeObject'));working=prepare(value,id);render();rawDirty=false;markDirty();message(t('config.result.appliedFromJson'));}catch(error){message(error.message,true);}};
window.addEventListener('beforeunload',event=>{if(dirty){event.preventDefault();event.returnValue='';}});
let pollStarted=false;
function setHostOfflineStatus(){
 const dot=$('statusDot');
 if(dot)dot.dataset.state='offline';
 const runtime=$('runtime');
 if(runtime){
  runtime.dataset.tone='offline';
  runtime.textContent=t('config.runtime.hostOffline');
 }
}
function renderOfflineRecovery(){
 updateActionButtons();
 const fields=$('fields');
 if(!fields)return;
 const card=document.createElement('div');
 card.className='config-offline';
 const heading=document.createElement('h3');
 heading.textContent=t('config.runtime.hostOffline');
 const note=document.createElement('p');
 note.textContent=t('config.offline.description');
 const retry=document.createElement('button');
 retry.type='button';
 retry.id='retryBootstrap';
 retry.className='btn-primary';
 retry.textContent=t('config.offline.retryConnection');
 retry.onclick=async()=>{
  retry.disabled=true;
  const runtime=$('runtime');
  if(runtime){
   delete runtime.dataset.tone;
   runtime.textContent=t('config.status.reading');
  }
  await bootstrap();
 };
 card.append(heading,note,retry);
 fields.replaceChildren(card);
}
function schedulePoll(delay=2000){
 if(pollInFlight){
  pollPendingDelay=pollPendingDelay==null?delay:Math.min(pollPendingDelay,delay);
  return;
 }
 if(pollTimer!=null){
  clearTimeout(pollTimer);
  pollTimer=null;
 }
 pollTimer=setTimeout(()=>{
  pollTimer=null;
  if(document.hidden){schedulePoll(2000);return;}
  return poll();
 },delay);
}
async function poll(){
 pollStarted=true;
 if(pollInFlight){schedulePoll(250);return;}
 if(pollTimer!=null){clearTimeout(pollTimer);pollTimer=null;}
 pollInFlight=true;
 try{
  const prevRunning=sessionRunning,prevActiveRev=activeSessionRevision;
  const state=await api('status');
  const recoveredFromOffline=!hostConnected;
  hostConnected=true;
  if(recoveredFromOffline){
   try{await refreshWriteToken();}
   catch(refreshError){if(refreshError?.offline)hostConnected=false;}
  }
  lastStatus=state;
  const fsa=state.fsa;
  const code=formatSessionState(state.backend?.sessionState);
  sessionRunning=state.backend?.sessionState==='running';
  activeSessionRevision=state.activeConfigurationRevision??null;
  pendingSessionRevision=state.pendingConfigurationRevision??null;
  dspReloadError=state.dspReloadError??null;
  if(sessionRunning&&activeSessionRevision&&id==='playback'&&loaded?.revision===activeSessionRevision&&!activePlaybackBaseline){activePlaybackBaseline=structuredClone(loaded.config);}
  const backendAbsentConfirmed=state.backend!==null&&state.backend!==undefined&&state.backend.sessionState!=='running'&&state.backend.sessionState!=='starting';
  if(!sessionRunning){activePlaybackBaseline=null;pendingSessionRevision=null;dspReloadError=null;if(backendAbsentConfirmed&&(testSignal.active||testSignal.stopPending||testSignal.needsReconcile)){clearTestSignalState();}}
  const dot=$('statusDot');
  if(dot){dot.dataset.state=fsa.known?(fsa.stale?'stale':(sessionRunning?'online':'idle')):'idle';}
  const runtime=$('runtime');
  if(runtime){
   delete runtime.dataset.tone;
   runtime.textContent=t(fsa.known?(fsa.stale?'config.runtime.fsaStale':'config.runtime.fsaOnline'):'config.runtime.fsaUnknown')+' · '+code+(fsa.message?' · '+fsa.message:'');
  }
  $('endpointInfo').textContent=fsa.endpoint?t('config.runtime.activeEndpointLine',{endpoint:fsa.endpoint}):'';
  renderRuntimeSummary(state);updateSyncStatus();updateActionButtons();updateTestSignalUi();
  if((testSignal.active||testSignal.stopPending||testSignal.needsReconcile)&&!testSignal.busy&&id==='playback'){
   if(sessionRunning&&testSignal.active&&!testSignal.stopFailed&&!testSignal.stopPending&&!testSignal.needsReconcile&&Date.now()-testSignal.lastLeaseRefreshMs>=TEST_SIGNAL_KEEPALIVE_MS&&testSignal.channel!=null){
    await startTestSignal(testSignal.channel,{silent:true});
   }else{
    await reconcileTestSignalStatus();
   }
  }
  if(id==='playback'&&(prevRunning!==sessionRunning||prevActiveRev!==activeSessionRevision))await loadPresets();
 }catch(error){
  if(error?.offline){hostConnected=false;setHostOfflineStatus();}
  else{$('runtime').textContent=t('config.error.statusFetchFailed',{error:error?.message||''});}
 }finally{
  pollInFlight=false;
  const nextDelay=pollPendingDelay??2000;
  pollPendingDelay=null;
  schedulePoll(nextDelay);
 }
}
async function bootstrap(){
 syncHostConnectionUi();
 try{
  const bootstrapData=await api('bootstrap');
  token=bootstrapData.token;
  const listing=await api('drivers');
  registeredDrivers=Array.isArray(listing.drivers)?listing.drivers:[];
  $('asioDrivers').replaceChildren();
  for(const driver of registeredDrivers){const option=document.createElement('option');option.value=driver.driver;option.label=driver.name;option.dataset.i18nPreserve='';$('asioDrivers').append(option);}
  await fetchEndpoints();
  await load();
  if(!loaded)throw Error(t('config.error.bootstrapOffline'));
  hostConnected=true;
  syncHostConnectionUi();
  if(!pollStarted)await poll();
 }catch(error){
  hostConnected=false;
  setHostOfflineStatus();
  renderOfflineRecovery();
  message(t('config.error.bootstrapOffline'),true);
 }
}
await bootstrap();
