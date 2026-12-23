import {outputLayouts,deviceLayouts} from './layout-presets.js';
import {t} from './i18n.js';
const outputAliases={L:'FL',R:'FR',C:'C',LFE:'LFE',Ls:'SL',Rs:'SR',Lrs:'BL',Rrs:'BR',Lw:'FWL',Rw:'FWR',Ltf:'TFL',Rtf:'TFR',Ltm:'TML',Rtm:'TMR',Ltr:'TBL',Rtr:'TBR'};
const legacyOrder=['FL','FR','C','LFE','SL','SR','BL','BR','TFL','TFR','TBL','TBR'];
export const upmixOrder=legacyOrder.slice(0,8);
const staticTypes=Object.fromEntries(legacyOrder.map((c,i)=>[c,2**(i+1)]));
const telemetryLayouts=[...outputLayouts,...deviceLayouts];
const outputOrder=m=>(telemetryLayouts.find(p=>'ideal'+p.id.replaceAll('.','')+'-v1'===m.layoutRevision)?.channels.map(c=>outputAliases[c]))??legacyOrder;
export function assert(ok,text){if(!ok)throw Error(text);}
export function createValidator(schema){
const near=(a,b)=>Math.abs(a-b)<=1e-8*Math.max(1,Math.abs(a),Math.abs(b));
function spatial(s){
  assert(s.positionValid===(s.position!==null),t('data.error.positionValidity'));
  if(s.position===null){assert(s.rendererPosition===null,t('data.error.unknownRendererPos'));return;}
  const [x,y,z]=s.position,r=Math.hypot(x,y,z)||1,expected=[x/r,-z/r,y/r];
  assert(s.rendererPosition!==null&&expected.every((v,i)=>near(v,s.rendererPosition[i])),t('data.error.rendererTransform'));
}
function checkMeter(m){
  const n=m.sampleCount,p=m.samplePeak,e=m.sumSquares;
  if(!n){assert(e===0&&m.meanSquare===null&&p===null&&m.rmsDbfs===null&&m.peakDbfs===null&&!m.silent&&!m.overFullScale,t('data.error.emptyMeter'));return;}
  assert(p!==null&&m.meanSquare!==null&&near(m.meanSquare,e/n),t('data.error.meanSquare'));
  assert(p*p<=e+1e-8&&e<=n*p*p+1e-8,t('data.error.energyPeak'));
  assert(m.silent===(e===0)&&(e===0)===(p===0),t('data.error.silentFlag'));
  assert(m.overFullScale===(p>1),t('data.error.overFullScale'));
  assert(e===0?m.rmsDbfs===null:m.rmsDbfs!==null&&near(m.rmsDbfs,10*Math.log10(e/n)),t('data.error.rmsRef'));
  assert(p===0?m.peakDbfs===null:m.peakDbfs!==null&&near(m.peakDbfs,20*Math.log10(p)),t('data.error.peakRef'));
}

// This browser checks the shipped schema vocabulary, rejecting unknown fields.
function shape(value,s,path='$'){
  if(s.$ref)return shape(value,schema.$defs[s.$ref.split('/').pop()],path);
  for(const variant of ['oneOf','anyOf'])if(s[variant]){
    let count=0;for(const item of s[variant]){try{shape(value,item,path);count++;}catch{}}
    assert(variant==='oneOf'?count===1:count>0,t('data.error.schemaContract',{path}));return;
  }
  if(s.enum)assert(s.enum.some(x=>x===value),t('data.error.unsupportedValue',{path}));
  if(s.type){const valid={object:()=>value!==null&&typeof value==='object'&&!Array.isArray(value),array:()=>Array.isArray(value),
    integer:()=>Number.isSafeInteger(value),number:()=>typeof value==='number'&&Number.isFinite(value),
    string:()=>typeof value==='string',boolean:()=>typeof value==='boolean',null:()=>value===null};
    assert(valid[s.type](),t('data.error.typeError',{path}));}
  if(s.minimum!==undefined)assert(value>=s.minimum,t('data.error.belowMinimum',{path}));
  if(s.maximum!==undefined)assert(value<=s.maximum,t('data.error.aboveMaximum',{path}));
  for(const [limit,test] of [['minItems',(a,b)=>a>=b],['maxItems',(a,b)=>a<=b],['minLength',(a,b)=>a>=b],['maxLength',(a,b)=>a<=b]])
    if(s[limit]!==undefined)assert(test(value.length,s[limit]),t('data.error.lengthError',{path}));
  if(s.type==='object'){
    assert(s.required.every(k=>Object.hasOwn(value,k)),t('data.error.missingField',{path}));
    assert(Object.keys(value).every(k=>Object.hasOwn(s.properties,k)),t('data.error.unknownField',{path}));
    for(const [k,v]of Object.entries(value))shape(v,s.properties[k],`${path}.${k}`);
  }
  if(s.type==='array')value.forEach((v,i)=>shape(v,s.items,`${path}[${i}]`));
}
function compileSchema(root){
  const cache=new Map();
  const compiling=new Set();
  const resolveRef=s=>{
    let cur=s;
    const seen=new Set();
    while(cur&&cur.$ref&&!seen.has(cur)){
      seen.add(cur);
      cur=root.$defs?.[cur.$ref.split('/').pop()];
    }
    return cur;
  };
  const isNullOnly=s=>{
    const r=resolveRef(s);
    return Boolean(r&&!r.oneOf&&!r.anyOf&&!r.enum&&r.type==='null'&&r.minimum===undefined&&r.maximum===undefined&&r.minItems===undefined&&r.maxItems===undefined&&r.minLength===undefined&&r.maxLength===undefined);
  };
  const makeEnumCheck=values=>{
    if(values.length===1){const expected=values[0];return v=>v===expected;}
    const set=new Set();
    for(let i=0;i<values.length;i++)if(!Number.isNaN(values[i]))set.add(values[i]);
    return v=>set.has(v);
  };
  const buildDiscriminator=(rawBranches,compiledBranches)=>{
    if(!rawBranches.length)return null;
    const resolved=rawBranches.map(resolveRef);
    for(let i=0;i<resolved.length;i++){
      const b=resolved[i];
      if(!b||b.oneOf||b.anyOf||b.type!=='object'||!Array.isArray(b.required)||!b.properties||typeof b.properties!=='object')return null;
    }
    const firstRequired=resolved[0].required;
    for(let kIdx=0;kIdx<firstRequired.length;kIdx++){
      const key=firstRequired[kIdx];
      const dispatch=new Map();
      let ok=true;
      for(let i=0;i<resolved.length;i++){
        const b=resolved[i];
        if(!b.required.includes(key)||!Object.hasOwn(b.properties,key)){ok=false;break;}
        const prop=resolveRef(b.properties[key]);
        if(!prop||prop.oneOf||prop.anyOf||!Array.isArray(prop.enum)||!prop.enum.length){ok=false;break;}
        for(let j=0;j<prop.enum.length;j++){
          const val=prop.enum[j];
          if(Number.isNaN(val)||dispatch.has(val)){ok=false;break;}
          dispatch.set(val,compiledBranches[i]);
        }
        if(!ok)break;
      }
      if(ok)return {key,dispatch};
    }
    return null;
  };
  function compileNode(s){
    if(cache.has(s))return cache.get(s);
    if(compiling.has(s))return v=>cache.get(s)(v);
    if(s.$ref){
      const target=root.$defs?.[s.$ref.split('/').pop()];
      if(!target)return ()=>false;
      const compiled=compileNode(target);
      cache.set(s,compiled);
      return compiled;
    }
    compiling.add(s);
    let fn;
    if(s.oneOf){
      const branches=s.oneOf.map(compileNode);
      const disc=buildDiscriminator(s.oneOf,branches);
      if(disc){
        const {key,dispatch}=disc;
        fn=v=>{
          if(v===null||typeof v!=='object'||Array.isArray(v)||!Object.hasOwn(v,key))return false;
          const branch=dispatch.get(v[key]);
          return branch!==undefined&&branch(v);
        };
      }else{
        const len=branches.length;
        fn=v=>{
          let count=0;
          for(let i=0;i<len;i++){
            if(branches[i](v)&&++count>1)return false;
          }
          return count===1;
        };
      }
    }else if(s.anyOf){
      const raw=s.anyOf;
      const branches=raw.map(compileNode);
      if(raw.length===2&&isNullOnly(raw[1])){
        const nonNull=branches[0];
        fn=v=>v===null||nonNull(v);
      }else if(raw.length===2&&isNullOnly(raw[0])){
        const nonNull=branches[1];
        fn=v=>v===null||nonNull(v);
      }else{
        const len=branches.length;
        fn=v=>{
          for(let i=0;i<len;i++)if(branches[i](v))return true;
          return false;
        };
      }
    }else{
      const checkEnum=s.enum?makeEnumCheck(s.enum):null;
      const min=s.minimum,max=s.maximum;
      const hasMin=min!==undefined,hasMax=max!==undefined;
      const minLen=s.minItems!==undefined?(s.minLength!==undefined?Math.max(s.minItems,s.minLength):s.minItems):s.minLength;
      const maxLen=s.maxItems!==undefined?(s.maxLength!==undefined?Math.min(s.maxItems,s.maxLength):s.maxItems):s.maxLength;
      const hasMinLen=minLen!==undefined,hasMaxLen=maxLen!==undefined;
      const type=s.type;
      if(type==='object'){
        const required=Array.isArray(s.required)?s.required.slice():[];
        const reqLen=required.length;
        const props=new Map();
        if(s.properties){
          for(const [k,propSchema]of Object.entries(s.properties))props.set(k,compileNode(propSchema));
        }
        fn=v=>{
          if(v===null||typeof v!=='object'||Array.isArray(v))return false;
          if(checkEnum&&!checkEnum(v))return false;
          for(let i=0;i<reqLen;i++)if(!Object.hasOwn(v,required[i]))return false;
          for(const k in v){
            if(!Object.hasOwn(v,k))continue;
            const checkProp=props.get(k);
            if(checkProp===undefined||!checkProp(v[k]))return false;
          }
          return true;
        };
      }else if(type==='array'){
        const checkItem=compileNode(s.items);
        fn=v=>{
          if(!Array.isArray(v))return false;
          if(checkEnum&&!checkEnum(v))return false;
          const len=v.length;
          if(hasMinLen&&!(len>=minLen))return false;
          if(hasMaxLen&&!(len<=maxLen))return false;
          for(let i=0;i<len;i++)if(!checkItem(v[i]))return false;
          return true;
        };
      }else if(type==='integer'){
        fn=v=>{
          if(!Number.isSafeInteger(v))return false;
          if(checkEnum&&!checkEnum(v))return false;
          if(hasMin&&!(v>=min))return false;
          if(hasMax&&!(v<=max))return false;
          return true;
        };
      }else if(type==='number'){
        fn=v=>{
          if(typeof v!=='number'||!Number.isFinite(v))return false;
          if(checkEnum&&!checkEnum(v))return false;
          if(hasMin&&!(v>=min))return false;
          if(hasMax&&!(v<=max))return false;
          return true;
        };
      }else if(type==='string'){
        fn=v=>{
          if(typeof v!=='string')return false;
          if(checkEnum&&!checkEnum(v))return false;
          if(hasMinLen&&!(v.length>=minLen))return false;
          if(hasMaxLen&&!(v.length<=maxLen))return false;
          return true;
        };
      }else if(type==='boolean'){
        fn=checkEnum?(v=>typeof v==='boolean'&&checkEnum(v)):(v=>typeof v==='boolean');
      }else if(type==='null'){
        fn=checkEnum?(v=>v===null&&checkEnum(v)):(v=>v===null);
      }else if(type!==undefined){
        fn=()=>false;
      }else{
        fn=v=>{
          if(checkEnum&&!checkEnum(v))return false;
          if(hasMin&&!(v>=min))return false;
          if(hasMax&&!(v<=max))return false;
          if(hasMinLen||hasMaxLen){
            if(v==null)return false;
            if(hasMinLen&&!(v.length>=minLen))return false;
            if(hasMaxLen&&!(v.length<=maxLen))return false;
          }
          return true;
        };
      }
    }
    compiling.delete(s);
    cache.set(s,fn);
    return fn;
  }
  return compileNode(root);
}
const compiledShape=compileSchema(schema);
function validate(m){
  if(!compiledShape(m))shape(m,schema);
  if(m.messageType==='capabilities')for(const route of m.routes){
    assert(route.authority!=='native'||m.schemaVersion==='0.2.0','native authority requires 0.2.0');
    assert(!route.soundNavigation||route.decodedInput,'navigation requires decoded input');
    assert(!route.soundSpectrum||route.renderReady,'spectrum requires render output');
  }
  if(m.messageType==='snapshot'){
    assert(m.publishedTimeUs>=m.sourceTimeUs,t('data.error.publishedBeforeSource'));
    const span=m.audioSampleRange.endExclusive-m.audioSampleRange.start;
    assert(span>0&&m.audioSampleRange.start===m.sourceSequenceRange.start*480&&m.audioSampleRange.endExclusive===m.sourceSequenceRange.endExclusive*480,t('data.error.audioSampleRange'));
    if(m.pcmUpmixedBed){
      const n=m.pcmUpmixedBed[0].meter.sampleCount;
      assert(n>0&&n<=span&&n%480===0,t('data.error.upmixCoverage'));
      m.pcmUpmixedBed.forEach((c,i)=>{
        assert(c.channelId===upmixOrder[i]&&c.meter.sampleCount===n&&c.validDurationUs*48000===n*1000000,t('data.error.upmixChannel'));
        checkMeter(c.meter);
      });
    }
    for(const [name,tap]of Object.entries(m.taps)){
      const c=tap.coverage, ratio=c.expectedSamples?c.validSamples/c.expectedSamples:0;
      assert(c.expectedSamples===span&&c.validSamples<=span&&Math.abs(c.ratio-ratio)<1e-8,t('data.error.coverageMismatch'));
      assert(c.validSamples%480===0&&tap.droppedBlocks*480===span-c.validSamples,t('data.error.dropCountMismatch'));
      assert(['expectedSamples','validSamples','ratio'].every(k=>c[k]===m.coverage[name][k])&&tap.droppedBlocks===m.droppedBlocks[name],t('data.error.tapEnvelopeMismatch'));
      assert(!tap.snapshotComplete||(tap.quality==='live'&&c.ratio===1),t('data.error.gapComplete'));
      assert(tap.quality!=='live'||c.ratio===1,t('data.error.liveIncomplete'));
      const ids=new Set();
      assert(name==='render-ready'?tap.gainMode==='not-applicable'&&!tap.objects.length:tap.gainMode!=='not-applicable'&&!tap.channels.length,t('data.error.tapKindMismatch'));
      for(const o of tap.objects){assert(o.objectKey.sessionId===m.sessionId&&o.objectKey.streamEpoch===m.streamEpoch,t('data.error.objectSession'));assert(!ids.has(o.objectKey.slot),t('data.error.duplicateObject'));ids.add(o.objectKey.slot);spatial(o.spatial);assert((o.kind==='dynamic')===(o.staticType===null),t('data.error.staticTypeMismatch'));assert(o.meter.sampleCount<=c.validSamples,t('data.error.objectMeterOverflow'));}
      for(const item of [...tap.objects,...tap.channels]){
        checkMeter(item.meter);
      }
      for(const c of tap.channels)assert(c.meter.sampleCount===tap.coverage.validSamples&&c.validDurationUs*48000===tap.coverage.validSamples*1000000,t('data.error.channelDuration'));
    }
    assert(m.taps['render-ready'].channels.length===outputOrder(m).length&&new Set(m.taps['render-ready'].channels.map(c=>c.channelId)).size===outputOrder(m).length,t('data.error.channelSetMismatch'));
    const ids=new Set();for(const e of m.events){assert(!ids.has(e.eventId),t('data.error.duplicateEvent'));ids.add(e.eventId);assert(e.expiresTimeUs>e.sourceTimeUs&&e.sourceTimeUs<=m.sourceTimeUs,t('data.error.eventTime'));assert(e.objectKey.sessionId===m.sessionId&&e.objectKey.streamEpoch===m.streamEpoch,t('data.error.eventIdentity'));assert(e.kind==='onset'?e.endReason===null:e.endReason!==null,t('data.error.eventEnd'));spatial(e.spatial);}
  }else if(m.messageType==='layout'){
    const order=outputOrder(m);
    assert(m.channels.every((c,i)=>c.channelId===order[i]&&c.staticType===(staticTypes[order[i]]??null)),t('data.error.layoutOrder'));
    for(const c of m.channels)assert(c.channelId==='LFE'?c.direction===null:c.direction!==null&&near(Math.hypot(...c.direction),1),t('data.error.idealDirection'));
  }else if(m.messageType==='history'){
    const c=m.coverage,r=m.requestedRangeUs,a=m.actualRangeUs;
    assert(r.endExclusive-r.start===m.requestedWindowSeconds*1e6&&c.expectedSamples===m.requestedWindowSeconds*48000,t('data.error.historyWindow'));
    assert(c.validSamples<=c.expectedSamples&&near(c.ratio,c.expectedSamples?c.validSamples/c.expectedSamples:0),t('data.error.historyCoverage'));
    assert(a!==null? a.start>=r.start&&a.endExclusive<=r.endExclusive&&a.start<a.endExclusive&&c.validSamples<=(a.endExclusive-a.start)*.048:c.validSamples===0,t('data.error.historyActiveRange'));
    const total=m.channels.reduce((s,c)=>s+c.sumSquares,0);
    assert(new Set(m.channels.map(c=>c.channelId)).size===outputOrder(m).length,t('data.error.historyDuplicateChannel'));
    for(const v of m.channels){assert(v.validSamples===c.validSamples&&near(v.energyIntegral,v.sumSquares/48000),t('data.error.historyIntegral'));assert(near(v.contribution,total?v.sumSquares/total:0),t('data.error.historyContribution'));assert(v.validSamples?v.meanSquare!==null&&near(v.meanSquare,v.sumSquares/v.validSamples):v.meanSquare===null&&v.samplePeak===null&&v.sumSquares===0,t('data.error.historyMeanSquare'));}
  }
  return m;
}

return validate;
}
