import {readFileSync,readdirSync} from 'node:fs';
import assert from 'node:assert/strict';
import {createValidator} from './data.js';
const root=new URL('../../contracts/visualization/v0/',import.meta.url);
const read=name=>JSON.parse(readFileSync(new URL(name,root),'utf8'));
const validate=createValidator(read('schema.json'));
let positives=0,negatives=0;
for(const name of readdirSync(new URL('fixtures/',root))){validate(read('fixtures/'+name));positives++;}
function reject(mutator){const m=read('fixtures/live-six-axis.json');mutator(m);assert.throws(()=>validate(m));negatives++;}
reject(m=>m.pcm=[0]);reject(m=>m.telemetrySeq=2**53);reject(m=>m.coverage['render-ready'].ratio=.5);
reject(m=>m.taps['render-ready'].channels[0].meter.rmsDbfs=0);
reject(m=>m.taps['render-ready'].channels[0].meter.sumSquares=Infinity);
reject(m=>m.taps['decoded-input'].objects[0].objectKey.streamEpoch=2);
reject(m=>m.taps['decoded-input'].objects[0].spatial.rendererPosition=[0,0,0]);
reject(m=>m.taps['render-ready'].channels[1].channelId='FL');
reject(m=>{m.taps['decoded-input'].quality='gap';m.taps['decoded-input'].snapshotComplete=true;});
const reordered=read('fixtures/gap.json');reordered.coverage['render-ready']={ratio:.8,validSamples:1920,expectedSamples:2400};validate(reordered);
const nativeCaps=read('fixtures/capabilities.json');nativeCaps.schemaVersion='0.2.0';nativeCaps.routes[0].authority='native';nativeCaps.routes[0].decodedInput=false;nativeCaps.routes[0].soundNavigation=false;validate(nativeCaps);
nativeCaps.schemaVersion='0.1.0';assert.throws(()=>validate(nativeCaps));
// Stereo notebook output must negotiate and retain the full object-input tap.
const stereoCaps=read('fixtures/capabilities.json');stereoCaps.routes[0].maxChannels=2;validate(stereoCaps);
const stereoLayout=read('fixtures/layout.json');stereoLayout.layoutId='nsp-layout20';stereoLayout.layoutRevision='ideal20-v1';stereoLayout.channels=stereoLayout.channels.slice(0,2);validate(stereoLayout);
const stereo=read('fixtures/live-six-axis.json');stereo.layoutRevision='ideal20-v1';stereo.taps['render-ready'].channels=stereo.taps['render-ready'].channels.slice(0,2);validate(stereo);
stereoCaps.routes[0].maxChannels=3;assert.throws(()=>validate(stereoCaps));

// Valid payloads must not construct any Error objects on the compiled fast path.
function countErrors(fn){
  const OriginalError=globalThis.Error;
  let constructed=0;
  function CountingError(...args){constructed++;return new OriginalError(...args);}
  CountingError.prototype=OriginalError.prototype;
  Object.setPrototypeOf(CountingError,OriginalError);
  globalThis.Error=CountingError;
  try{fn();}finally{globalThis.Error=OriginalError;}
  return constructed;
}
function scaleSnapshot(objectCount){
  const m=read('fixtures/live-six-axis.json');
  const template=m.taps['decoded-input'].objects[0];
  m.taps['decoded-input'].objects=[];
  for(let i=0;i<objectCount;i++){
    const o=structuredClone(template);
    o.objectKey.slot=i+1;
    o.sourceIdent=100+i;
    m.taps['decoded-input'].objects.push(o);
  }
  return m;
}
assert.equal(countErrors(()=>validate(read('fixtures/live-six-axis.json'))),0,'live-six-axis validation must construct 0 Error objects');
assert.equal(countErrors(()=>validate(scaleSnapshot(128))),0,'128-object snapshot validation must construct 0 Error objects');

// Negative contract tests against the full schema (fallback diagnostics preserved).
function rejectWith(mutator,message){
  const m=read('fixtures/live-six-axis.json');
  mutator(m);
  assert.throws(()=>validate(m),{message});
  negatives++;
}
rejectWith(m=>{m.messageType='unknown-type';},/^\$: Data does not match contract$/);
rejectWith(m=>{delete m.sessionId;},/^\$: Data does not match contract$/);
rejectWith(m=>{m.unexpectedField=1;},/^\$: Data does not match contract$/);
rejectWith(m=>{m.toString=1;},/^\$: Data does not match contract$/);
rejectWith(m=>{m.constructor=1;},/^\$: Data does not match contract$/);
rejectWith(m=>{Object.defineProperty(m,'__proto__',{value:1,enumerable:true,configurable:true,writable:true});},/^\$: Data does not match contract$/);
rejectWith(m=>{m.taps['decoded-input'].objects[0].applicationName=123;},/^\$: Data does not match contract$/);
rejectWith(m=>{m.taps['render-ready'].channels[0].meter.meanSquare='bad';},/^\$: Data does not match contract$/);
rejectWith(m=>{m.taps['decoded-input'].objects[0].spatial.position=[1,2];},/^\$: Data does not match contract$/);
rejectWith(m=>{m.taps['decoded-input'].objects[0].spatial.position=[1,2,3,4];},/^\$: Data does not match contract$/);
rejectWith(m=>{m.sessionId='';},/^\$: Data does not match contract$/);
rejectWith(m=>{m.sessionId='x'.repeat(129);},/^\$: Data does not match contract$/);
rejectWith(m=>{m.streamEpoch=-1;},/^\$: Data does not match contract$/);
rejectWith(m=>{m.coverage['render-ready'].ratio=1.1;},/^\$: Data does not match contract$/);
rejectWith(m=>{m.coverage['render-ready'].ratio=Number.NaN;},/^\$: Data does not match contract$/);
rejectWith(m=>{m.coverage['render-ready'].ratio=Infinity;},/^\$: Data does not match contract$/);
rejectWith(m=>{m.telemetrySeq=1.5;},/^\$: Data does not match contract$/);
rejectWith(m=>{m.telemetrySeq=Number.MAX_SAFE_INTEGER+1;},/^\$: Data does not match contract$/);

// Direct sub-schema tests verifying exact ${path} diagnostics and non-disjoint oneOf handling.
const directValidate=createValidator({
  type:'object',
  required:['req','num','int','str','arr','nullable'],
  properties:{
    req:{type:'boolean'},
    num:{type:'number',minimum:0,maximum:10},
    int:{type:'integer',minimum:0,maximum:5},
    str:{type:'string',minLength:2,maxLength:4},
    arr:{type:'array',minItems:1,maxItems:2,items:{type:'integer'}},
    nullable:{anyOf:[{type:'string'},{type:'null'}]},
  },
});
const baseDirect=()=>({req:true,num:5,int:2,str:'ab',arr:[1],nullable:null});
assert.equal(countErrors(()=>directValidate(baseDirect())),0);
assert.equal(countErrors(()=>directValidate({...baseDirect(),nullable:'ok'})),0);
assert.throws(()=>directValidate({num:5,int:2,str:'ab',arr:[1],nullable:null}),{message:/^\$: Missing required field$/});
assert.throws(()=>directValidate({...baseDirect(),extra:1}),{message:/^\$: Unknown field$/});
assert.throws(()=>directValidate({...baseDirect(),toString:1}),{message:/^\$: Unknown field$/});
assert.throws(()=>directValidate({...baseDirect(),constructor:1}),{message:/^\$: Unknown field$/});
assert.throws(()=>directValidate(JSON.parse('{"req":true,"num":5,"int":2,"str":"ab","arr":[1],"nullable":null,"__proto__":1}')),{message:/^\$: Unknown field$/});
assert.throws(()=>directValidate({...baseDirect(),nullable:42}),{message:/^\$\.nullable: Data does not match contract$/});
assert.throws(()=>directValidate({...baseDirect(),num:-1}),{message:/^\$\.num: Below minimum$/});
assert.throws(()=>directValidate({...baseDirect(),num:11}),{message:/^\$\.num: Above maximum$/});
assert.throws(()=>directValidate({...baseDirect(),num:Number.NaN}),{message:/^\$\.num: Type error$/});
assert.throws(()=>directValidate({...baseDirect(),num:Infinity}),{message:/^\$\.num: Type error$/});
assert.throws(()=>directValidate({...baseDirect(),int:2**53}),{message:/^\$\.int: Type error$/});
assert.throws(()=>directValidate({...baseDirect(),int:1.5}),{message:/^\$\.int: Type error$/});
assert.throws(()=>directValidate({...baseDirect(),str:'a'}),{message:/^\$\.str: Length error$/});
assert.throws(()=>directValidate({...baseDirect(),str:'abcde'}),{message:/^\$\.str: Length error$/});
assert.throws(()=>directValidate({...baseDirect(),arr:[]}),{message:/^\$\.arr: Length error$/});
assert.throws(()=>directValidate({...baseDirect(),arr:[1,2,3]}),{message:/^\$\.arr: Length error$/});
assert.throws(()=>directValidate({...baseDirect(),arr:[1,'x']}),{message:/^\$\.arr\[1\]: Type error$/});

const nonDisjointOneOf=createValidator({
  oneOf:[
    {type:'object',required:['kind'],properties:{kind:{enum:['shared']},a:{type:'integer'}}},
    {type:'object',required:['kind'],properties:{kind:{enum:['shared']},b:{type:'integer'}}},
  ],
});
assert.equal(countErrors(()=>nonDisjointOneOf({kind:'shared',a:1})),0);
assert.equal(countErrors(()=>nonDisjointOneOf({kind:'shared',b:2})),0);
assert.throws(()=>nonDisjointOneOf({kind:'shared'}),{message:/^\$: Data does not match contract$/});
assert.throws(()=>nonDisjointOneOf({kind:'other'}),{message:/^\$: Data does not match contract$/});

console.log(`PASS ${positives} contract fixtures; ${negatives} invalid messages rejected; field-order independence; 0 Error allocations on valid payloads`);
