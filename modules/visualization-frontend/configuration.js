import {orders,getPath,setPath,prepare,numeric,finish,outputLayouts,layoutFor,deviceChannels,migrateLayout,updateSourceSelection,hasStructuralChanges} from './configuration-model.js';
import {translate,uiReady} from './i18n.js';
import {visuallyHideLabel,syncToggleGroup,announceStatus} from './a11y.js';
await uiReady;
const $=id=>document.getElementById(id);
let token='',id='playback',loaded=null,working=null,dirty=false,loading=false,rawDirty=false,routePreview=null;
let activeSessionRevision=null,pendingSessionRevision=null,dspReloadError=null,sessionRunning=false,activePlaybackBaseline=null;
let registeredDrivers=[],lastStatus=null;
let presets=[],selectedPresetName='',activePresetName=null,previousPresetName=null,presetBusy=false,writeBusy=false;
let editGeneration=0,tabGeneration=0,writeGeneration=0,pollTimer=null,pollInFlight=false,pollPendingDelay=null;
const openDisclosures=new Set();
const formats=['WindowsSonic','DTSXForHomeTheater','DolbyAtmosForHomeTheater','DolbyAtmosForHeadphones','DolbyAtmosForSpeakers','DTSHeadphoneX','DTSXUltra'];
const errorGuidance={
 RevisionConflict:{message:'文件已被其他入口修改，请重新读取后再编辑。'},
 RestartRequiredForStructuralChange:{message:'包含需重启会话的结构性变更，请点击“仅保存”后重启会话。'},
 DspReloadUnavailable:{message:'当前会话暂不支持实时 DSP 更新，请点击“仅保存”后重启会话。'},
 DspReloadFailed:{message:'实时 DSP 应用失败，请稍后重试或重启会话。'},
 ConfigurationBusy:{message:'配置文件正被其他进程占用，请稍后重试。'},
 InvalidJson:{field:null,message:'配置文件不是有效的 JSON，请在下方完整 JSON 编辑器中修正后重新应用。'},
 SyntaxError:{field:null,message:'配置文件不是有效的 JSON，请在下方完整 JSON 编辑器中修正后重新应用。'},
 UnknownField:{field:null,message:'配置包含后端不识别的字段，请检查完整 JSON 中的字段名。'},
 AoipRequires48000:{field:'sampleRate',message:'使用原生 AoIP 输出时，设备采样率必须为 48000 Hz。'},
 WasapiRequiresLsac48000:{field:'sampleRate',message:'使用 WASAPI 输出时，设备采样率必须为 48000 Hz 且需启用 LSAC。'},
 InvalidWasapiPeriod:{field:'wasapi.periodFrames',message:'WASAPI 独占周期必须在 128 至 1920 帧之间。'},
 InvalidWasapiMode:{field:'wasapi.mode',message:'WASAPI 输出模式必须选择共享或独占。'},
 InvalidWasapiEndpoint:{field:'wasapi.endpointId',message:'请输入有效的 WASAPI 输出端点 ID（格式为 {0.0.0.00000000}.{GUID}）。'},
 WasapiConfigRequired:{field:'wasapi.endpointId',message:'选择 WASAPI 输出时，必须提供输出端点 ID 和 WASAPI 输出 DLL 路径。'},
 InvalidOutputBackend:{field:'outputBackend',message:'输出方式必须选择原生 AoIP、外挂 ASIO 或 WASAPI。'},
 UnsupportedOutputLayout:{field:'outputLayout',message:'请选择受支持的核心渲染布局。'},
 ReservedCustomLayoutNotReady:{field:'outputLayout',message:'该自定义布局尚未开放，请选择标准扬声器布局。'},
 LsacRequires714Wasapi:{field:'outputLayout',message:'WASAPI 与 LSAC 仅支持 7.1.4 核心渲染布局。'},
 LsacFilterRequired:{field:'lsac.filterFile',message:'使用 WASAPI 输出时，必须填写有效的 LSAC 实测 FIR 绝对路径。'},
 LsacAdapterRequired:{field:'lsac.filterFile',message:'请先启用 WASAPI 与 LSAC 适配器，再配置虚拟低音或等响曲线。'},
 ConflictingLsacConfig:{field:'lsac.filterFile',message:'存在冲突的旧版 LSAC 字段，请在完整 JSON 中仅保留 lsac 配置。'},
 InvalidVirtualBass:{field:'lsac.virtualBass.amount',message:'LSAC 虚拟低音增强强度需在 0–0.5 之间，高通频率需为 0 或 80–180 Hz。'},
 DuplicatePhysicalChannel:{field:'routing.physicalChannels.0',message:'ASIO 设备输出通道号不能重复，请为每个输出槽分配唯一的通道号。'},
 InvalidPhysicalChannel:{field:'routing.physicalChannels.0',message:'ASIO 设备输出通道号必须在 1 至 256 之间。'},
 InvalidPhysicalChannelCount:{field:'routing.physicalChannels.0',message:'设备输出通道数量必须与当前扬声器布局的声道数一致。'},
 CustomRoutingRequired:{field:'channelOrder',message:'选择自定义顺序时，必须为每个输出槽指定源声道。'},
 InvalidSourceChannelCount:{field:'channelOrder',message:'自定义声道排列长度必须与当前布局声道数一致。'},
 InvalidSourceChannel:{field:'channelOrder',message:'源声道索引超出当前布局声道范围。'},
 CustomRoutingNeedsCustomOrder:{field:'channelOrder',message:'仅当输出声道排列为自定义顺序时才允许设置自定义源声道。'},
 DvsOrderRequires714:{field:'channelOrder',message:'DVS 扬声器接线顺序仅支持 7.1.4 布局。'},
 UnknownOutputOrder:{field:'channelOrder',message:'输出声道排列必须为标准顺序、DVS 接线顺序或自定义顺序。'},
 InvalidCalibrationChannelCount:{field:'outputProcessing.trim.0',message:'声道校准数组长度必须与当前布局声道数一致。'},
 InvalidOutputConfig:{field:'master',message:'公共 DSP 参数超出允许范围，请检查主音量、限幅器或声道校准值。'},
 InvalidDesktopPlayback:{field:'driver',message:'播放配置参数无效，请检查驱动标识、采样率、缓冲、主音量或排空超时。'},
 InvalidDesktopPlaybackPath:{field:'bridgeDll',message:'模块路径必须为不超过 1024 字符的绝对路径。'},
 InvalidRendererMode:{field:'renderer',message:'渲染后端配置无效，请选择 ROAR 或 LIRA。'},
 RoarOptionsWithLiraBackend:{field:'renderer',message:'LIRA 渲染后端不支持 ROAR 专用选项。'},
 OlrOptionsWithLiraBackend:{field:'positionMapping.mode',message:'坐标映射仅适用于 ROAR 渲染后端。'},
 InvalidPositionMapping:{field:'positionMapping.reference',message:'半径映射参考值必须大于 0；使用 direction 模式时参考值必须为 1。'},
 AoipConfigRequired:{field:'aoip.interfaceIp',message:'选择原生 AoIP 输出时，必须填写完整的网络模块配置。'},
 InvalidAoipIp:{field:'aoip.interfaceIp',message:'请输入有效的单播 IPv4 地址（发送网卡不能为 127.x 回环地址）。'},
 InvalidAoipConfig:{field:'aoip.txLatencyUs',message:'AoIP 网络参数超出允许范围，请检查 MAC、设备名称、TX 延迟、每包帧数或预缓冲。'},
 InvalidSourcePolicy:{field:'sourcePolicy',message:'选流方式无效，请重新选择受支持的选流策略。'},
 UnifiedInputRequired:{field:'sourcePolicy',message:'仅在统一输入模式下允许配置输入槽位或空间主流选举策略。'},
 UnifiedInputRequiresRoarStreamZero:{field:'sourcePolicy',message:'统一输入模式要求使用 ROAR 渲染后端且固定源流索引为 0。'},
 UnifiedInputConflictsWithDedicatedPcm:{field:'sourcePolicy',message:'统一输入模式与独立 PCM 输出冲突，请关闭独立 PCM 路由。'},
 WasapiRequiresFixedSource:{field:'sourcePolicy',message:'WASAPI 输出仅支持固定源流或统一输入模式。'},
 InvalidPcmInputEndpoint:{field:'pcmCapture.inputEndpointId',message:'请输入有效的 PCM 输入端点 ID（格式为 {0.0.0.00000000}.{GUID}）。'},
 PcmInputEqualsOutput:{field:'pcmCapture.inputEndpointId',message:'PCM 输入端点不能与 WASAPI 输出端点相同。'},
 PcmCaptureDisabled:{field:'pcmCapture.enabled',message:'请先启用普通 WASAPI PCM 捕获。'},
 PcmOutputRequiresWasapi:{field:'outputBackend',message:'独立 PCM 路由仅支持 WASAPI 输出模式。'},
 BrowserIdentityRequiresPcm:{field:'pcmCapture.enabled',message:'浏览器身份绑定要求先启用普通 WASAPI PCM 捕获。'},
 UpmixRequiresUnifiedPcm714:{field:'wasapiUpmix.enabled',message:'启用 Joint 上混前，请先选择统一输入、7.1.4 布局并启用普通 PCM 捕获。'},
 UpmixPathRequired:{field:'wasapiUpmix.dllPath',message:'启用 Joint 上混时，必须填写 Joint DLL、模型文件与 FreeSurround DLL 的绝对路径。'},
 InvalidConfig:{field:'version',message:'后端默认配置无效，请检查配置版本与默认空间格式。'},
 InvalidConfigPath:{field:null,message:'配置文件路径无效，请检查安装配置中的路径设置。'},
 InvalidPresetName:{field:null,message:'预设名称无效，请使用 1–64 个字符，且不得包含路径分隔符、..、控制字符或 Windows 保留文件名。'},
 PresetNotFound:{field:null,message:'未找到指定的预设文件，请刷新预设列表后重试。'},
 PresetAlreadyExists:{field:null,message:'同名预设已存在，请更换名称或使用覆盖保存。'}
};
function shortRev(rev){return rev?String(rev).slice(0,8):'';}
function message(text,error=false){$('result').textContent=text.split(/(?<=。)/u).filter(Boolean).map(part=>translate(part)).join(' ');$('result').dataset.error=String(error);}
function markDirty(){editGeneration++;dirty=true;$('dirtyState').dataset.tone='dirty';announceStatus($('dirtyState'),'有未保存修改');updateActionButtons();}
async function api(path,options={}){const response=await fetch('/api/web/'+path,{cache:'no-store',...options});const data=await response.json();if(!response.ok){const error=Error(data.error??`HTTP ${response.status}`);error.status=response.status;error.code=data.error;error.field=data.field??null;error.expected=data.expected??null;throw error;}return data;}
function findInput(path){if(!path)return null;return Array.from($('fields').querySelectorAll('[data-path]')).find(item=>item.dataset.path===path)??null;}
function clearFieldError(input){
 if(!input)return;
 input.removeAttribute?.('aria-invalid');
 input.removeAttribute?.('aria-describedby');
 if(input.attrs){delete input.attrs['aria-invalid'];delete input.attrs['aria-describedby'];}
 const row=input.parentElement;
 if(row){
  if(row.dataset)delete row.dataset.invalid;
  const existing=row.querySelector?.('.field-error')??Array.from(row.children??[]).find(c=>c.className==='field-error');
  if(existing){
   if(typeof existing.remove==='function')existing.remove();
   else if(Array.isArray(row.children))row.children=row.children.filter(c=>c!==existing);
  }
 }
}
function clearFieldErrors(){
 for(const input of Array.from($('fields').querySelectorAll('[data-path]')))clearFieldError(input);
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
 const baseText=guide?guide.message:(detail?.message||code);
 const expectedText=detail?.expected?`（${translate('预期范围或规则')}：${detail.expected}）`:'';
 const fullText=guide?baseText+(detail?.expected&&!baseText.includes(detail.expected)?expectedText:''):baseText+expectedText;
 message(fullText,true);
 if(code==='InvalidJson'||code==='SyntaxError'||code==='UnknownField'){
  const fullJson=$('fullJsonDetails');
  if(fullJson)fullJson.open=true;
  $('rawConfig')?.focus?.();
  return;
 }
 const targetPath=detail?.field??guide?.field??null;
 const target=findInput(targetPath);
 if(!target)return;
 target.setAttribute('aria-invalid','true');
 const errId='err-'+String(targetPath).replace(/[^a-zA-Z0-9_-]/g,'-');
 target.setAttribute('aria-describedby',errId);
 const row=target.parentElement;
 if(row){
  if(row.dataset)row.dataset.invalid='true';
  const errEl=document.createElement('p');
  errEl.className='field-error';
  errEl.id=errId;
  errEl.setAttribute('role','alert');
  errEl.textContent=translate(fullText);
  row.append(errEl);
 }
 expandAncestors(target);
 target.scrollIntoView?.({block:'center',behavior:'smooth'});
 target.focus?.();
}
function formatBackendLabel(backend){
 if(backend==='asio')return translate('外挂 ASIO 输出');
 if(backend==='aoip')return translate('原生 AoIP 网络输出');
 if(backend==='wasapi')return translate('WASAPI 系统播放端点');
 return backend?String(backend):'—';
}
function renderRuntimeSummary(state){
 const container=$('runtimeConfig');
 const rawPre=$('runtimeRawJson');
 if(!container)return;
 const fsa=state?.fsa;
 const activePlayback=state?.backend?.session?.playback??(id==='playback'?loaded?.config:null);
 const fsaTone=fsa?.known?(fsa.stale?'stale':'online'):'offline';
 const fsaLabel=translate(fsa?.known?(fsa.stale?'FSA 状态已过期':'FSA 在线'):'FSA 状态未知');
 const modeLabel=formatBackendLabel(activePlayback?.outputBackend);
 const layoutId=activePlayback?.outputLayout;
 const layoutLabel=layoutId?`${layoutId} · ${layoutFor(layoutId).channels.length} ${translate('声道')}`:'—';
 const rateVal=activePlayback?.sampleRate;
 const rateLabel=Number.isFinite(Number(rateVal))&&Number(rateVal)>0?`${Number(rateVal).toLocaleString('en-US')} Hz`:'—';
 const endpointLabel=fsa?.endpoint||state?.backend?.session?.endpoint||'—';
 const items=[
  {label:translate('FSA 状态'),value:fsaLabel,tone:fsaTone},
  {label:translate('输出方式'),value:modeLabel},
  {label:translate('布局'),value:layoutLabel},
  {label:translate('设备采样率'),value:rateLabel},
  {label:translate('活动端点'),value:endpointLabel}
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
  rawPre.textContent=state?.backend?.config?JSON.stringify(state.backend.config,null,2):translate('读取状态不会启动 NSp。');
 }
}
function updateSyncStatus(){
 const sessionEl=$('sessionRevision');
 const revisionEl=$('revisionInfo');
 if(id==='playback'){
  if(sessionRunning&&pendingSessionRevision){
   if(sessionEl){
    sessionEl.dataset.state='pending';
    sessionEl.textContent=(activeSessionRevision?translate('当前会话修订：')+' '+shortRev(activeSessionRevision)+' · ':'')+translate('待应用修订：')+' '+shortRev(pendingSessionRevision)+' · '+translate('等待会话管线确认');
   }
   if(revisionEl&&loaded){
    revisionEl.textContent=translate('文件修订：')+' '+loaded.revision+' · '+translate('待应用修订：')+' '+shortRev(pendingSessionRevision);
   }
  }else if(sessionRunning&&dspReloadError){
   if(sessionEl){
    sessionEl.dataset.state='drift';
    sessionEl.textContent=(activeSessionRevision?translate('当前会话修订：')+' '+shortRev(activeSessionRevision)+' · ':'')+translate('实时 DSP 应用失败：')+' '+dspReloadError;
   }
   if(revisionEl&&loaded){
    revisionEl.textContent=translate('文件修订：')+' '+loaded.revision+' · '+translate('实时 DSP 应用失败：')+' '+dspReloadError;
   }
  }else if(sessionRunning&&activeSessionRevision){
   const synced=Boolean(loaded?.revision&&activeSessionRevision===loaded.revision);
   if(sessionEl){
    sessionEl.dataset.state=synced?'synced':'drift';
    sessionEl.textContent=synced
     ?translate('当前会话修订：')+' '+shortRev(activeSessionRevision)+' · '+translate('已与已保存的 playback.json 同步（实时 DSP 已启用）')
     :translate('当前会话修订：')+' '+shortRev(activeSessionRevision)+' · '+translate('与磁盘文件不同步（需实时应用或重启会话）');
   }
   if(revisionEl&&loaded){
    revisionEl.textContent=translate('文件修订：')+' '+loaded.revision+' · '+(synced?translate('当前会话已同步'):translate('当前会话修订：')+' '+shortRev(activeSessionRevision));
   }
  }else if(sessionRunning){
   if(sessionEl){sessionEl.dataset.state='unknown';sessionEl.textContent=translate('会话运行中 · 当前会话修订未知');}
   if(revisionEl&&loaded){revisionEl.textContent=translate('文件修订：')+' '+loaded.revision+' · '+translate(' · 当前会话是否已加载：未知（不假定保存即生效）');}
  }else{
   if(sessionEl){sessionEl.dataset.state='offline';sessionEl.textContent=translate('当前无运行中的会话 · 保存后将在下次会话启动时生效');}
   if(revisionEl&&loaded){revisionEl.textContent=translate('文件修订：')+' '+loaded.revision+' · '+translate(' · 当前会话是否已加载：未知（不假定保存即生效）');}
  }
 }else{
  if(revisionEl&&loaded){revisionEl.textContent=translate('文件修订：')+' '+loaded.revision+' · '+translate('保存后需要重启后端服务才能加载');}
 }
}
function updateActionButtons(){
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
    saveApply.setAttribute('title',translate('检测到结构性变更，需仅保存并重启会话'));
    if(dirty){$('dirtyState').dataset.tone='warn';announceStatus($('dirtyState'),'检测到结构性变更，请仅保存并重启会话');}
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
 if(inline)inline.hidden=true;
 const input=$('presetNameInput');
 if(input)input.value='';
}
function renderPresetBar(){
 const bar=$('presetBar');
 if(!bar)return;
 if(id!=='playback'){bar.hidden=true;return;}
 bar.hidden=false;
 const select=$('presetSelect');
 if(select){
  select.replaceChildren();
  if(presets.length===0){
   const empty=document.createElement('option');
   empty.value='';
   empty.disabled=true;
   empty.textContent=translate('暂无已保存预设');
   select.append(empty);
   select.value='';
  }else{
   for(const item of presets){
    const option=document.createElement('option');
    option.value=item.name;
    option.dataset.i18nPreserve='';
    let suffix='';
    if(sessionRunning&&item.liveCompatible===true)suffix=` (${translate('实时 DSP · 0 丢帧')})`;
    else if(sessionRunning&&item.liveCompatible===false)suffix=` (${translate('需重启会话')})`;
    option.textContent=item.name+suffix;
    select.append(option);
   }
   if(!presets.some(item=>item.name===selectedPresetName)){
    selectedPresetName=presets.find(item=>item.active)?.name??presets[0]?.name??'';
   }
   select.value=selectedPresetName;
  }
  select.disabled=loading||presetBusy||writeBusy||presets.length===0;
 }
 const busy=loading||presetBusy||writeBusy;
 const sel=selectedPreset();
 const restartRequired=Boolean(sessionRunning&&sel&&sel.liveCompatible===false);
 const applyBtn=$('applyPreset');
 if(applyBtn){
  applyBtn.dataset.restartRequired=String(restartRequired);
  applyBtn.textContent=translate(restartRequired?'保存供下次会话':'应用预设');
  applyBtn.disabled=busy||!sel||sel.valid===false;
 }
 const abTarget=previousPresetName&&previousPresetName!==activePresetName&&presets.some(item=>item.name===previousPresetName)?previousPresetName:null;
 const abBtn=$('abTogglePreset');
 if(abBtn){
  abBtn.disabled=busy||!abTarget;
  abBtn.textContent=abTarget?`${translate('A/B 切换')} (${abTarget})`:translate('A/B 切换');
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
   hint.textContent=translate('所选预设包含结构性变更，将保存至 playback.json 供下次会话通过 FSA 重启生效。');
  }else if(sel&&sel.valid===false){
   hint.dataset.tone='error';
   hint.textContent=translate('所选预设文件未通过校验，无法直接应用。');
  }else if(sessionRunning&&sel&&sel.liveCompatible===true){
   hint.dataset.tone='live';
   hint.textContent=translate('所选预设与当前运行会话兼容，可实时切换且不中断音频。');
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
  if(hint){hint.dataset.tone='error';hint.textContent=translate('预设列表读取失败：')+' '+error.message;}
 }
}
async function savePreset(name,configOverride=null,successText='预设已保存。',{overwrite=false,allowConfirmOverwrite=false}={}){
 if(loading||presetBusy||writeBusy)return false;
 const trimmed=String(name??'').trim();
 if(!trimmed){message('请输入预设名称。',true);return false;}
 clearFieldErrors();
 presetBusy=true;renderPresetBar();
 try{
  if(rawDirty&&!configOverride)throw Error('请先将修改的 JSON 应用到表单，再保存。');
  const config=configOverride??collect();
  let saved;
  try{
   saved=await api(presetUrl(trimmed),{method:'PUT',headers:{'Content-Type':'application/json','X-NSP-Token':token},body:JSON.stringify({config,overwrite})});
  }catch(error){
   if(!overwrite&&allowConfirmOverwrite&&error?.code==='PresetAlreadyExists'){
    if(!confirm(translate('同名预设已存在，是否覆盖保存？')))throw error;
    saved=await api(presetUrl(trimmed),{method:'PUT',headers:{'Content-Type':'application/json','X-NSP-Token':token},body:JSON.stringify({config,overwrite:true})});
   }else{
    throw error;
   }
  }
  closeSavePresetInline();
  await loadPresets(saved.name??trimmed);
  message(successText,false);
  return true;
 }catch(error){
  applyValidationError(error);
  return false;
 }finally{presetBusy=false;renderPresetBar();}
}
async function activatePreset(name){
 if(id!=='playback'||!name||loading||presetBusy||writeBusy||!loaded)return;
 if((dirty||rawDirty)&&!confirm(translate('放弃未保存的修改并应用所选预设？')))return;
 const startTabGen=tabGeneration;
 const startEditGen=editGeneration;
 const startWriteGen=++writeGeneration;
 const startRevision=loaded.revision;
 clearFieldErrors();
 presetBusy=true;$('save').disabled=true;if($('saveApply'))$('saveApply').disabled=true;renderPresetBar();
 try{
  const activated=await api(presetUrl(name)+'/activate',{method:'POST',headers:{'Content-Type':'application/json','X-NSP-Token':token},body:JSON.stringify({revision:startRevision})});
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
   if(activated.path)$('fileInfo').textContent=translate('文件：')+' '+activated.path;
   updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);
   await loadPresets();
   return;
  }
  working=prepare(activated.config,'playback');dirty=false;rawDirty=false;editGeneration++;
  $('fileInfo').textContent=translate('文件：')+' '+activated.path;
  $('rawConfig').value=JSON.stringify(activated.config,null,2);
  render();
  selectedPresetName=name;
  if(activated.appliedLive){
   $('dirtyState').dataset.tone='live';
   announceStatus($('dirtyState'),'已实时应用到当前会话（0 丢帧）');
   message('预设已实时应用到当前会话（0 丢帧）。');
  }else if(activated.pendingLive){
   $('dirtyState').dataset.tone='pending';
   announceStatus($('dirtyState'),'已提交实时 DSP 更新，等待会话管线确认');
   message('预设已保存并提交实时 DSP 更新，等待运行中的会话管线确认生效。');
  }else if(activated.requiresRestart||activated.apply==='restart-required'){
   $('dirtyState').dataset.tone='warn';
   announceStatus($('dirtyState'),'预设已保存，需通过 FSA 重启会话生效');
   message('所选预设包含结构性变更，已保存至 playback.json，请通过 FSA 重启会话后生效。');
  }else if(activated.dspReloadError){
   $('dirtyState').dataset.tone='warn';
   announceStatus($('dirtyState'),'已保存到文件，但实时 DSP 应用失败');
   message('预设已保存至 playback.json，但实时 DSP 应用失败：'+activated.dspReloadError+'。',true);
  }else{
   $('dirtyState').dataset.tone='saved';
   announceStatus($('dirtyState'),'已保存，将在下次会话启动时生效');
   message('预设已保存至 playback.json，将在下次会话启动时生效。');
  }
  updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);
  await loadPresets(name);
 }catch(error){
  if(id==='playback'&&tabGeneration===startTabGen&&writeGeneration===startWriteGen)applyValidationError(error);
 }finally{presetBusy=false;updateActionButtons();}
}
async function deleteSelectedPreset(){
 if(loading||presetBusy||writeBusy)return;
 const sel=selectedPreset();
 if(!sel)return;
 if(!confirm(translate('确认删除所选预设？')))return;
 presetBusy=true;renderPresetBar();
 try{
  await api(presetUrl(sel.name),{method:'DELETE',headers:{'Content-Type':'application/json','X-NSP-Token':token}});
  if(activePresetName===sel.name)activePresetName=null;
  if(previousPresetName===sel.name)previousPresetName=null;
  if(selectedPresetName===sel.name)selectedPresetName='';
  await loadPresets();
  message('预设已删除。',false);
 }catch(error){
  applyValidationError(error);
 }finally{presetBusy=false;renderPresetBar();}
}
async function exportSelectedPreset(){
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
  message('预设已导出为 JSON 文件。',false);
 }catch(error){
  applyValidationError(error);
 }
}
async function importPresetFile(file){
 if(!file||loading||presetBusy||writeBusy)return;
 try{
  const text=typeof file.text==='function'?await file.text():String(file.content??'');
  const parsed=JSON.parse(text);
  if(!parsed||Array.isArray(parsed)||typeof parsed!=='object')throw Error('配置必须是 JSON 对象');
  const baseName=String(file.name??'imported-preset').replace(/\.json$/i,'').trim()||'imported-preset';
  await savePreset(baseName,parsed,'预设已导入并保存。',{overwrite:false,allowConfirmOverwrite:true});
 }catch(error){
  applyValidationError(error);
 }
}
function field(container,path,label,type='number',options=null,note='',offset=0){
 const row=document.createElement('label');row.className='config-field';const title=document.createElement('span');title.textContent=label;row.append(title);
 const input=document.createElement(options?'select':'input');input.dataset.path=path;input.dataset.kind=type;
 if(options){
  for(const value of options){
   const option=document.createElement('option');
   option.value=typeof value==='object'?value.value:value;
   option.textContent=typeof value==='object'?value.label:value;
   if(typeof value==='object'&&value.disabled)option.disabled=true;
   if(typeof value==='object'&&value.preserveI18n)option.dataset.i18nPreserve='';
   input.append(option);
  }
 }else{
  input.type=type==='integer'?'number':type;if(type==='number')input.step='any';if(type==='integer')input.step='1';
 }
 const configured=getPath(working,path);
 const suggestion=getPath(loaded?.formDefaults,path);
 const value=(configured===undefined||(configured===null&&path!=='wasapiUpmix.cpuFallbackDll')||configured==='')?suggestion??configured:configured;
 if(type==='checkbox')input.checked=value??false;else input.value=value==null?'':offset?value+offset:value;
 if(offset){input.dataset.offset=String(offset);input.min=String(offset);input.max='256';}
 input.addEventListener('input',()=>{clearFieldError(input);markDirty();if(path.startsWith('routing.'))updateRoutePreview();});
 input.addEventListener('change',()=>{
  clearFieldError(input);
  if(!['outputBackend','renderer','sourcePolicy','channelOrder','outputLayout'].includes(path)){
   if(path.startsWith('routing.'))updateRoutePreview();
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
 row.append(input);if(note){const small=document.createElement('small');small.textContent=note;row.append(small);}container.append(row);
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
 const options=[{value:'',label:'请选择 ASIO 驱动'}];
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
function render(){
 routePreview=null;$('fields').replaceChildren();if(!working)return;
 if(id==='backend'){
  const body=group('后端启动默认值');
  field(body,'version','配置版本','integer');
  field(body,'spatialFormat','默认空间格式','text',formats,'这是启动默认值，不会切换当前端点；FSA 启动时可能显式指定格式。');
  field(body,'fullTiming','完整时序统计','checkbox',null,'保存后需要重启后端服务才能加载。');
  updateActionButtons();return;
 }
 const channelLabels=deviceChannels(working);

 // 1. Essential: Output & Device
 let body=group('输出与设备');
 field(body,'outputBackend','输出方式','text',[
  {value:'asio',label:'外挂 ASIO 输出'},
  {value:'aoip',label:'原生 AoIP 网络输出'},
  {value:'wasapi',label:'WASAPI 系统播放端点'}
 ],'保存后下次 NSp 会话生效，不自动中断当前播放。');
 if(working.outputBackend==='asio'){
  field(body,'driver','ASIO 驱动','text',driverOptions(),'从本机注册驱动中选择，保存时自动写入对应的 asio:{CLSID}。这里只读取注册表，不打开设备。');
 }
 if(working.outputBackend==='wasapi'){
  field(body,'wasapi.endpointId','WASAPI 输出端点 ID','text',null,'共享模式，当前支持 48 kHz 双声道；保留端点 APO 处理。不会改变默认输入端点。');
  const wasapiMode=field(body,'wasapi.mode','WASAPI 输出模式','text',[{value:'shared',label:'共享'},{value:'exclusive',label:'独占'}]);
  if(!wasapiMode.value)wasapiMode.value='shared';
  const wasapiPeriod=field(body,'wasapi.periodFrames','WASAPI 独占周期（帧）','integer',null,'范围 128–1920 帧，默认 480。');
  if(wasapiPeriod.value==='')wasapiPeriod.value='480';
  const updateWasapiPeriod=()=>{wasapiPeriod.disabled=wasapiMode.value!=='exclusive';};
  wasapiMode.addEventListener('change',updateWasapiPeriod);updateWasapiPeriod();
  field(body,'lsac.filterFile','LSAC 实测 FIR 路径','text');
 }
 field(body,'sampleRate','设备采样率（Hz）');
 field(body,'renderer','渲染后端','text',['roar','lira'],'ROAR 当前使用 OLR 模式；LIRA 是独立渲染后端。');

 // 2. Essential: Speaker Layout (without unimplemented 6DoF placeholder)
 body=group('扬声器布局');
 field(body,'outputLayout','核心渲染布局','text',outputLayouts.map(p=>({value:p.id,label:p.id+' · '+p.channels.length+' 声道',disabled:working.outputBackend==='wasapi'&&p.id!=='7.1.4'})),working.outputBackend==='wasapi'?'LSAC 将 7.1.4 下混至 WASAPI 设备的 2.0 输出。':'切换布局会按声道名称迁移校准和接线。');

 // 3. Essential: Master Volume & Limiter (Live Apply)
 body=group('主音量与限幅器（实时生效）',true);
 const lsacGain=working.lsac?.enabled&&working.lsac.gain!=null;
 const limiterPath=working.lsac?.enabled&&working.lsac.limiter?'lsac.limiter':'outputProcessing.limiter';
 field(body,lsacGain?'lsac.gain':'master','主音量（线性，1 为原值）');
 field(body,'outputProcessing.bypass','跳过整个公共 DSP','checkbox',null,'开启后音量、trim、延迟和 limiter 均不处理；中性配置也会自动跳过。');
 field(body,limiterPath+'.enabled','启用 limiter','checkbox');
 field(body,limiterPath+'.ceiling','峰值上限（0–1）');
 field(body,limiterPath+'.releaseMs','释放时间（ms）');
 field(body,limiterPath+'.lookaheadFrames','前视（0–4800 源帧）','integer','','默认 48 帧（1 ms，48 kHz）；小于 6 帧关闭真峰值检测，小于 7 帧关闭起音平滑。');

 // 4. Collapsed Disclosure: Channel Calibration (Live Apply)
 const calibrationPanel=disclosure('calibration',`声道校准（${channelLabels.length} 声道 · 实时生效）`,true);
 const wrap=document.createElement('div');wrap.className='config-channels';const table=document.createElement('table');const head=document.createElement('tr');
 for(const title of ['标准声道','Trim（线性）','延迟（源帧）']){const th=document.createElement('th');th.textContent=title;head.append(th);}
 table.append(head);
 const calibrationPrefix=working.outputBackend==='wasapi'?'lsac':'outputProcessing';
 for(let i=0;i<channelLabels.length;i++){
  const row=document.createElement('tr');const name=document.createElement('th');name.scope='row';name.textContent=channelLabels[i];row.append(name);
  for(const [key,kind] of [['trim','number'],['delayFrames','integer']]){
   const cell=document.createElement('td');field(cell,`${calibrationPrefix}.${key}.${i}`,`${channelLabels[i]} ${key}`,kind);visuallyHideLabel(cell);row.append(cell);
  }
  table.append(row);
 }
 wrap.append(table);calibrationPanel.append(wrap);

 // 5. Collapsed Disclosure: Device Routing (ASIO only)
 if(working.outputBackend==='asio'){
  const routingPanel=disclosure('routing','设备路由与声道接线');
  const route=group('设备路由',false,routingPanel);
  field(route,'channelOrder','输出声道排列','text',[
   {value:'olr',label:'标准顺序'},
   {value:'dvs-speakers',label:'DVS 扬声器接线顺序（仅 7.1.4）',disabled:working.outputLayout!=='7.1.4'},
   {value:'custom',label:'自定义顺序'}
  ],'切换后，下方每个输出槽的声道随之变化；设备输出通道号保留。');
  routePreview=document.createElement('p');routePreview.className='route-preview';routePreview.dataset.routePreview='true';routePreview.setAttribute('aria-live','polite');route.parentElement.append(routePreview);
  const standard=channelLabels.map((_,i)=>i);
  const source=working.channelOrder==='custom'?(working.routing.sourceChannelIndices??standard):working.channelOrder==='olr'?standard:orders[working.channelOrder];
  if(working.channelOrder==='custom')working.routing.sourceChannelIndices??=standard.slice();
  const routeWrap=document.createElement('div');routeWrap.className='config-channels';const routeTable=document.createElement('table');const routeHead=document.createElement('tr');
  for(const title of ['输出槽','声道','ASIO 设备输出通道（从 1 开始）']){const th=document.createElement('th');th.textContent=title;routeHead.append(th);}
  routeTable.append(routeHead);
  for(let i=0;i<channelLabels.length;i++){
   const row=document.createElement('tr');const slot=document.createElement('th');slot.scope='row';slot.textContent=String(i+1);row.append(slot);
   const speaker=document.createElement('td');
   if(working.channelOrder==='custom')field(speaker,`routing.sourceChannelIndices.${i}`,`输出槽 ${i+1} 的声道`,'integer',channelLabels.map((label,value)=>({value,label})));
   else speaker.textContent=channelLabels[source?.[i]]??'?';
   row.append(speaker);
   const device=document.createElement('td');field(device,`routing.physicalChannels.${i}`,`输出槽 ${i+1} 的设备输出通道`,'integer',null,'',1);visuallyHideLabel(device);row.append(device);
   routeTable.append(row);
  }
  routeWrap.append(routeTable);route.parentElement.append(routeWrap);
 }

 // 6. Collapsed Disclosure: Advanced Audio (Source Policy, PCM Capture, Upmix, AoIP, Virtual Bass, Coordinate Mapping)
 const advancedPanel=disclosure('advanced-audio','高级音频：选流、PCM 捕获、上混与 AoIP');
 body=group('选流与缓冲调优',false,advancedPanel);
 const sourcePolicies=[{value:'fixed',label:'固定源流'},{value:'unified',label:'空间流与普通 PCM 统一输入',disabled:working.renderer==='lira'}];
 if(working.outputBackend==='aoip')sourcePolicies.unshift({value:'active',label:'自动跟随活动流'});
 field(body,'sourcePolicy','选流方式','text',sourcePolicies);
 if(working.sourcePolicy==='unified'){
  const slotProfile=field(body,'unifiedSlotProfile','输入槽位配置','text',[
   {value:'standard',label:'标准'},
   {value:'dtsxHtCompact',label:'DTS:X HT 紧凑（测试）'}
  ],'紧凑配置仅供 DTS:X 家庭影院端点使用。Bed 和 PCM 各预热 4 路，最多各 8 路。');
  if(!slotProfile.value)slotProfile.value='standard';
  const primary=field(body,'unifiedPrimaryPolicy','空间主流选举','text',[
   {value:'legacy',label:'沿用当前默认策略'},
   {value:'objectCount',label:'按活跃对象数异步选举（测试）'}
  ],'保存后在下一次会话启动时生效。');
  if(!primary.value)primary.value='legacy';
 }
 if(working.sourcePolicy==='fixed'||(working.outputBackend==='asio'&&working.sourcePolicy!=='unified'))field(body,'sourceStream','固定源流索引（0–3）','integer');
 field(body,'mediaFoundation.enabled','启用 Media Foundation 播放适配','checkbox');
 if(working.outputBackend==='asio'){
  field(body,'bufferFrames','驱动缓冲（帧，0 为驱动默认）','integer');
  field(body,'clockSync','匹配设备时钟','checkbox');
  field(body,'prebufferFrames','预缓冲（源帧，0 为自动）','integer');
 }
 field(body,'drainTimeoutMs','显式停止时排空超时（ms）','integer');

 body=group('普通 PCM 捕获',false,advancedPanel);
 const pcmEnabled=field(body,'pcmCapture.enabled','启用普通 WASAPI PCM 捕获','checkbox',null,'选流方式设为「空间流与普通 PCM 统一输入」时，与空间流合流。');
 const pcmEndpoint=field(body,'pcmCapture.inputEndpointId','PCM 输入端点 ID','text',null,'统一输入在启动时跟随 FSA 会话端点。此字段用于独立 PCM 捕获。');
 const pcmPid=field(body,'pcmCapture.sourcePid','来源进程 PID','integer',null,'0 表示自动选择唯一符合条件的活动流。');
 if(pcmPid.value==='')pcmPid.value='0';
 const pcmCaptureDll=field(body,'pcmCapture.captureDll','PCM 采集 DLL（绝对路径）','text');
 const pcmIngressDll=field(body,'pcmCapture.ingressDll','PCM 入口 DLL（绝对路径）','text');
 function updatePcmFields(){
  const followsSession=working.sourcePolicy==='unified';
  pcmEndpoint.disabled=!pcmEnabled.checked||followsSession;
  if(followsSession){pcmEndpoint.value='';pcmEndpoint.placeholder='跟随 FSA 会话端点';}
  for(const input of [pcmPid,pcmCaptureDll,pcmIngressDll])input.disabled=!pcmEnabled.checked;
 }
 pcmEnabled.addEventListener('change',updatePcmFields);updatePcmFields();

 if(working.outputLayout==='7.1.4'&&working.renderer==='roar'){
  body=group('普通 PCM 上混',false,advancedPanel);
  const upmixEnabled=field(body,'wasapiUpmix.enabled','启用 Joint 上混','checkbox',null,'先选择「空间流与普通 PCM 统一输入」并启用普通 PCM 捕获。');
  const upmixPaths=[
   field(body,'wasapiUpmix.dllPath','Joint DLL（绝对路径）','text',null,'安装位置未检测到文件时，可填自定义路径。'),
   field(body,'wasapiUpmix.modelPath','模型文件（绝对路径）','text'),
   field(body,'wasapiUpmix.freeSurroundDll','FreeSurround DLL（绝对路径）','text'),
   field(body,'wasapiUpmix.cpuFallbackDll','CPU 回退 DLL（可留空）','text')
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
  body=group('AoIP 网络模块',false,advancedPanel);
  field(body,'aoip.interfaceIp','本机发送网卡 IPv4','text');
  field(body,'aoip.masterIp','主时钟 IPv4','text',null,'留空时自动跟随发送网卡上的 PTPv1 主时钟；填写地址时固定跟随。');
  field(body,'aoip.mac','设备 MAC（12 位十六进制，无分隔符）','text');
  field(body,'aoip.name','网络设备名称（ASCII）','text');
  field(body,'aoip.txLatencyUs','TX 延迟设置（微秒）','integer',null,'默认 4000，即 4 ms；不是发包周期。');
  field(body,'aoip.framesPerPacket','每包帧数','integer',null,'默认 32；0 按接收端请求，覆盖值需接收端兼容。');
  field(body,'aoip.prebufferFrames','PCM 预缓冲（帧）','integer',null,'范围 32–4800 帧；默认 960（20 ms），64 帧约 1.33 ms。');
 }

 if(working.lsac?.enabled){
  body=group('LSAC 虚拟低音',false,advancedPanel);
  field(body,'lsac.virtualBass.enabled','启用虚拟低音','checkbox',null,'生成可重放的较高谐波，保留原有空间方向；保存后下次会话生效。');
  field(body,'lsac.virtualBass.amount','增强强度（0–0.5）','number',null,'首版建议 0.18；0 仅保留低频保护。');
  field(body,'lsac.virtualBass.highpassHz','低频保护高通（Hz）','number',null,'0 为关闭保护高通；启用范围 80–180Hz。虚拟低音可继续工作。');
 }

 if(working.renderer!=='lira'){
  working.positionMapping??={mode:'scaled',reference:1};
  body=group('ROAR / OLR 坐标映射',false,advancedPanel);
  field(body,'positionMapping.mode','半径映射','text',['scaled','direction']);
  field(body,'positionMapping.reference','半径参考值','number',null,'scaled 保留完整半径并除以参考值；direction 使用单位方向，参考值必须为 1。');
 }

 // 7. Collapsed Disclosure: Developer & Diagnostics (Diagnostic Recording + Module DLL Paths)
 const devPanel=disclosure('developer','开发者与诊断：诊断录制与模块路径');
 const recording=group('诊断录制（默认关闭）',false,devPanel);
 field(recording,'recording.rawStreamStats','原始空间流统计','checkbox',null,'下次启动时启用每路对象和 Bed 声道统计。');
 field(recording,'recording.pcm','PCM 旁录','checkbox',null,'独立有界录音池，保存 DSP 前音频；磁盘跟不上会丢录音块，不阻塞播放。');
 field(recording,'recording.telemetrySnapshots','遥测快照存档','checkbox',null,'额外保存 JSONL，可能占用大量磁盘；关闭后实时遥测与可视化仍可使用。');

 body=group('模块路径',false,devPanel);
 field(body,'bridgeDll','ROAR 桥接 DLL（绝对路径）','text');
 if(working.outputBackend==='asio')field(body,'asioDll','ASIO 输出 DLL（绝对路径）','text');
 if(working.outputBackend==='wasapi')field(body,'wasapi.dllPath','WASAPI 输出 DLL（绝对路径）','text');
 field(body,'rendererDll','LIRA DLL（LIRA 时必填）','text');

 updateRoutePreview();
 updateActionButtons();
}
function updateRoutePreview(){if(!routePreview)return;try{const value=collect();const channelLabels=layoutFor(value.outputLayout).channels;const source=value.channelOrder==='custom'?value.routing.sourceChannelIndices:value.channelOrder==='olr'?channelLabels.map((_,i)=>i):orders[value.channelOrder];routePreview.textContent='声道排列：'+source.map(index=>channelLabels[index]??'?').join(' → ')+'\n设备输出：'+source.map((index,slot)=>`${channelLabels[index]??'?'} → 第 ${value.routing.physicalChannels[slot]+1} 路`).join(' ｜ ');}catch{routePreview.textContent='请补全有效配置，查看声道与设备输出的对应关系。';}}
function collect(options){if(!working)throw Error('配置尚未加载');const value=structuredClone(working);for(const input of $('fields').querySelectorAll('[data-path]')){if(input.disabled)continue;const path=input.dataset.path;const kind=input.dataset.kind;if(path==='pcmCapture.enabled'&&!input.checked&&!value.pcmCapture)continue;setPath(value,path,kind==='checkbox'?input.checked:(kind==='integer'||kind==='number'?numeric(input.value,kind==='integer')-Number(input.dataset.offset??0):input.value));}return id==='playback'?finish(value,options):value;}
async function load(next=id){
 if(loading)return;if((dirty||rawDirty)&&!confirm(translate('放弃未保存的修改，重新读取配置？')))return;
 tabGeneration++;editGeneration++;writeGeneration++;loading=true;$('save').disabled=true;if($('saveApply'))$('saveApply').disabled=true;
 try{const value=await api('config/'+next);id=next;loaded=value;dirty=false;working=null;
  if(value.config&&typeof value.config==='object'&&!Array.isArray(value.config)){try{working=prepare(value.config,id);}catch{working=null;}}
  if(id==='playback'&&sessionRunning&&activeSessionRevision&&value.revision===activeSessionRevision){activePlaybackBaseline=structuredClone(value.config);}
  $('configTitle').textContent=id==='playback'?'播放与公共 DSP':'后端默认配置';syncToggleGroup([$('playbackTab'),$('backendTab')],button=>button===$(id==='playback'?'playbackTab':'backendTab'));
  $('applyInfo').textContent=id==='playback'?'公共 DSP 与声道校准修改可实时生效，不中断音频。输出方式与 AoIP 参数修改后需重启会话。':'保存后需要后端服务重启；FSA 重启不一定会重启已驻留的后端。';
  $('fileInfo').textContent=translate(value.exists?'文件：':'尚无文件；首次保存会创建并登记：')+' '+value.path;
  $('dirtyState').dataset.tone='';announceStatus($('dirtyState'),'');
  render();updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);rawDirty=false;$('rawConfig').value=value.raw??JSON.stringify(working??value.config,null,2);
  if(value.validationErrorDetail||value.validationError){
   applyValidationError(value.validationErrorDetail??{code:value.validationError});
  }else{
   clearFieldErrors();
   message('已读取配置。',false);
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
  if(rawDirty)throw Error('请先将修改的 JSON 应用到表单，再保存。');
  const config=collect();
  const applied=await api('dsp/apply',{method:'POST',headers:{'Content-Type':'application/json','X-NSP-Token':token},body:JSON.stringify({revision:loaded.revision,config})});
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
   if(applied.path)$('fileInfo').textContent=translate('文件：')+' '+applied.path;
   updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);
   await loadPresets();
   return;
  }
  working=prepare(applied.config,id);dirty=false;rawDirty=false;editGeneration++;
  $('fileInfo').textContent=translate('文件：')+' '+applied.path;
  $('rawConfig').value=JSON.stringify(applied.config,null,2);
  if(applied.appliedLive){
   $('dirtyState').dataset.tone='live';
   announceStatus($('dirtyState'),'已实时应用到当前会话（0 丢帧）');
   message('已实时应用到当前会话（0 丢帧）。');
  }else if(applied.pendingLive){
   $('dirtyState').dataset.tone='pending';
   announceStatus($('dirtyState'),'已提交实时 DSP 更新，等待会话管线确认');
   message('已保存并提交实时 DSP 更新，等待运行中的会话管线确认生效。');
  }else if(applied.dspReloadError){
   $('dirtyState').dataset.tone='warn';
   announceStatus($('dirtyState'),'已保存到文件，但实时 DSP 应用失败');
   message('已保存至 playback.json，但实时 DSP 应用失败：'+applied.dspReloadError+'。',true);
  }else{
   $('dirtyState').dataset.tone='saved';
   announceStatus($('dirtyState'),'已保存，将在下次会话启动时生效');
   message('当前无运行中的会话，已保存至 playback.json，将在下次会话启动时生效。');
  }
  updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);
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
 const inline=$('savePresetInline');
 if(!inline)return;
 inline.hidden=false;
 const input=$('presetNameInput');
 if(input){input.value='';input.focus?.();}
};
if($('cancelSavePreset'))$('cancelSavePreset').onclick=closeSavePresetInline;
if($('confirmSavePreset'))$('confirmSavePreset').onclick=()=>savePreset($('presetNameInput')?.value??'',null,'预设已保存。',{overwrite:false,allowConfirmOverwrite:true});
if($('presetNameInput'))$('presetNameInput').addEventListener('keydown',event=>{if(event.key==='Enter'){event.preventDefault();savePreset($('presetNameInput').value,null,'预设已保存。',{overwrite:false,allowConfirmOverwrite:true});}else if(event.key==='Escape'){closeSavePresetInline();}});
if($('overwritePreset'))$('overwritePreset').onclick=()=>{if(selectedPresetName)return savePreset(selectedPresetName,null,'预设已覆盖保存。',{overwrite:true});};
if($('deletePreset'))$('deletePreset').onclick=deleteSelectedPreset;
if($('exportPreset'))$('exportPreset').onclick=exportSelectedPreset;
if($('importPreset'))$('importPreset').onclick=()=>{const input=$('importPresetFile');if(input){input.value='';input.click?.();}};
if($('importPresetFile'))$('importPresetFile').addEventListener('change',event=>{const file=event?.target?.files?.[0]??$('importPresetFile')?.files?.[0];if(file)return importPresetFile(file);});
$('configForm').addEventListener('submit',async event=>{
 event.preventDefault();if(loading||presetBusy||writeBusy||!loaded)return;
 const targetId=id;
 const startTabGen=tabGeneration;
 const startEditGen=editGeneration;
 const startWriteGen=++writeGeneration;
 clearFieldErrors();writeBusy=true;$('save').disabled=true;if($('saveApply'))$('saveApply').disabled=true;renderPresetBar();
 try{
  if(rawDirty)throw Error('请先将修改的 JSON 应用到表单，再保存。');
  const config=collect();
  const saved=await api('config/'+targetId,{method:'PUT',headers:{'Content-Type':'application/json','X-NSP-Token':token},body:JSON.stringify({revision:loaded.revision,config})});
  const currentRequest=id===targetId&&tabGeneration===startTabGen&&writeGeneration===startWriteGen;
  if(!currentRequest)return;
  loaded=saved;
  if(editGeneration!==startEditGen){
   if(saved.path)$('fileInfo').textContent=translate('文件：')+' '+saved.path;
   updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);
   if(targetId==='playback')await loadPresets();
   return;
  }
  working=prepare(saved.config,targetId);dirty=false;editGeneration++;$('dirtyState').dataset.tone='saved';announceStatus($('dirtyState'),'已保存，未自动应用');$('fileInfo').textContent=translate('文件：')+' '+saved.path;$('rawConfig').value=JSON.stringify(saved.config,null,2);updateSyncStatus();if(lastStatus)renderRuntimeSummary(lastStatus);if(targetId==='playback')await loadPresets();message('校验通过，已保存。'+(targetId==='playback'?'输出方式或 AoIP 参数修改后重启 FSA；其他配置下次会话读取。':'重启后端服务后加载。'));
 }catch(error){
  if(id===targetId&&tabGeneration===startTabGen&&writeGeneration===startWriteGen)applyValidationError(error);
 }finally{writeBusy=false;updateActionButtons();}
});
$('playbackTab').onclick=()=>load('playback');$('backendTab').onclick=()=>load('backend');$('reload').onclick=()=>load();
$('toJson').onclick=()=>{try{$('rawConfig').value=JSON.stringify(collect(),null,2);rawDirty=false;message('表单已同步到 JSON，尚未保存。');}catch(error){message(error.message,true);}};
$('rawConfig').addEventListener('input',()=>{rawDirty=true;markDirty();});
$('fromJson').onclick=()=>{try{const value=JSON.parse($('rawConfig').value);if(!value||Array.isArray(value)||typeof value!=='object')throw Error('配置必须是 JSON 对象');working=prepare(value,id);render();rawDirty=false;markDirty();message('JSON 已应用到表单，尚未保存。');}catch(error){message(error.message,true);}};
window.addEventListener('beforeunload',event=>{if(dirty){event.preventDefault();event.returnValue='';}});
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
 if(pollInFlight){schedulePoll(250);return;}
 if(pollTimer!=null){clearTimeout(pollTimer);pollTimer=null;}
 pollInFlight=true;
 try{const prevRunning=sessionRunning,prevActiveRev=activeSessionRevision;const state=await api('status');lastStatus=state;const fsa=state.fsa;const code=state.backend?.sessionState??'后端离线 / 未启动';sessionRunning=state.backend?.sessionState==='running';activeSessionRevision=state.activeConfigurationRevision??null;pendingSessionRevision=state.pendingConfigurationRevision??null;dspReloadError=state.dspReloadError??null;if(sessionRunning&&activeSessionRevision&&id==='playback'&&loaded?.revision===activeSessionRevision&&!activePlaybackBaseline){activePlaybackBaseline=structuredClone(loaded.config);}if(!sessionRunning){activePlaybackBaseline=null;pendingSessionRevision=null;dspReloadError=null;}const dot=$('statusDot');if(dot){dot.dataset.state=fsa.known?(fsa.stale?'stale':(sessionRunning?'online':'idle')):'idle';}$('runtime').textContent=translate(fsa.known?(fsa.stale?'FSA 状态已过期':'FSA 在线'):'FSA 状态未知')+' · '+translate(code)+(fsa.message?' · '+fsa.message:'');$('endpointInfo').textContent=fsa.endpoint?translate('活动端点：')+' '+fsa.endpoint:'';renderRuntimeSummary(state);updateSyncStatus();updateActionButtons();if(id==='playback'&&(prevRunning!==sessionRunning||prevActiveRev!==activeSessionRevision))await loadPresets();}catch(error){$('runtime').textContent='状态读取失败：'+error.message;}finally{pollInFlight=false;const nextDelay=pollPendingDelay??2000;pollPendingDelay=null;schedulePoll(nextDelay);}
}
try{const bootstrap=await api('bootstrap');token=bootstrap.token;const listing=await api('drivers');registeredDrivers=Array.isArray(listing.drivers)?listing.drivers:[];for(const driver of registeredDrivers){const option=document.createElement('option');option.value=driver.driver;option.label=driver.name;option.dataset.i18nPreserve='';$('asioDrivers').append(option);}await load();poll();}catch(error){message('无法连接 Web API Host：'+error.message+'。请通过 FSA 的 Web 地址打开此页。',true);}
