import assert from 'node:assert/strict';
import {
 prepare,numeric,finish,setPath,orders,updateSourceSelection,
 outputLayouts,migrateLayout,layoutFor,hasStructuralChanges,
 DSP_SAMPLE_RATE,MIN_LINEAR_GAIN,MAX_LINEAR_GAIN,MAX_GAIN_DB,MIN_DELAY_FRAMES,MAX_DELAY_FRAMES,MAX_DELAY_MS,MUTE_DB_TOKEN,
 linearToDb,dbToLinear,framesToMs,msToFrames,formatDbInput,formatMsInput,parseGainInput,parseDelayInput,
 parseEqFilterText,evaluateEqMagnitudeDb,EQ_FILTER_TYPES,EQ_MAX_BANDS,
 EQ_BOUNDS,parseEqFieldPath,validateEqNumber,validateEqConfig,getInvalidEqScopes
} from './configuration-model.js';
const original={renderer:'roar',bridgeDll:'C:/bridge.dll',asioDll:'C:/asio.dll',driver:'asio:{test}',startupTimeoutMs:120000};
const prepared=prepare(original,'playback');
assert.equal(original.outputProcessing,undefined);
assert.equal(prepared.outputProcessing.trim.length,12);
assert.equal(prepared.outputProcessing.limiter.enabled,true);
assert.equal(prepared.outputProcessing.limiter.ceiling,0.99);
assert.equal(prepared.startupTimeoutMs,120000);
const omittedLimiterRoundTrip=finish(prepare(original,'playback'));
assert.deepEqual(omittedLimiterRoundTrip.outputProcessing.limiter,{enabled:true,ceiling:0.99,releaseMs:50,lookaheadFrames:48});
const explicitZeroLookaheadRoundTrip=finish(prepare({...original,outputProcessing:{limiter:{lookaheadFrames:0}}},'playback'));
assert.deepEqual(explicitZeroLookaheadRoundTrip.outputProcessing.limiter,{enabled:true,ceiling:0.99,releaseMs:50,lookaheadFrames:0});
const explicitDisabledRoundTrip=finish(prepare({...original,outputProcessing:{limiter:{enabled:false,ceiling:0.85,releaseMs:120,lookaheadFrames:48}}},'playback'));
assert.deepEqual(explicitDisabledRoundTrip.outputProcessing.limiter,{enabled:false,ceiling:0.85,releaseMs:120,lookaheadFrames:48});
const lsacLimiterRoundTrip=finish(prepare({...original,outputBackend:'wasapi',lsac:{enabled:true,filterFile:'C:/f.nbf',limiter:{enabled:false,ceiling:0.8}}},'playback'));
assert.deepEqual(lsacLimiterRoundTrip.lsac.limiter,{enabled:false,ceiling:0.8,releaseMs:50,lookaheadFrames:48});
const lsacZeroLookaheadRoundTrip=finish(prepare({...original,outputBackend:'wasapi',lsac:{enabled:true,filterFile:'C:/f.nbf',limiter:{lookaheadFrames:0}}},'playback'));
assert.deepEqual(lsacZeroLookaheadRoundTrip.lsac.limiter,{enabled:true,ceiling:0.99,releaseMs:50,lookaheadFrames:0});
assert.equal(prepare({...original,renderer:'olr'},'playback').renderer,'roar');
setPath(prepared,'outputProcessing.trim.2',.7);
assert.equal(prepared.outputProcessing.trim[2],.7);
prepared.renderer='lira';prepared.positionMapping={mode:'scaled',reference:1};
assert.equal(finish(prepared).positionMapping,undefined);
assert.equal(prepared.mode,null);
prepared.channelOrder='custom';prepared.routing.sourceChannelIndices=orders['dvs-speakers'].slice();
assert.equal(finish(prepared).routing.sourceChannelIndices.length,12);
prepared.channelOrder='olr';assert.equal(finish(prepared).routing.sourceChannelIndices,undefined);
assert.equal(numeric('0',true),0);assert.equal(numeric('0.5'),.5);
for(const value of ['',' ','NaN','Infinity'])assert.throws(()=>numeric(value));
assert.throws(()=>numeric('1.5',true));
assert.equal(JSON.stringify(prepare({version:1,fullTiming:false},'backend')),JSON.stringify({version:1,fullTiming:false}));
console.log('PASS configuration form defaults, optional fields, renderer/routing conversion and numeric validation');

for(const layout of outputLayouts){
 const value=prepare({...original,outputLayout:layout.id},'playback');
 assert.equal(value.outputProcessing.trim.length,layout.channels.length);
 assert.equal(value.routing.physicalChannels.length,layout.channels.length);
}
let routed=prepare(original,'playback');
routed.outputProcessing.trim[0]=.7;routed.outputProcessing.delayFrames[2]=123;
routed.channelOrder='dvs-speakers';routed.routing.physicalChannels=Array.from({length:12},(_,i)=>i+20);
const wide=migrateLayout(routed,'7.1.4','9.1.6');
assert.equal(wide.outputProcessing.trim[6],.7);
assert.equal(wide.outputProcessing.delayFrames[2],123);
assert.equal(wide.routing.physicalChannels[6],20);
assert.equal(wide.routing.physicalChannels[2],21);
assert.equal(new Set(wide.routing.physicalChannels).size,16);
assert.equal(wide.outputProcessing.trim[0],1);
assert.equal(wide.channelOrder,'olr');
const back=migrateLayout(wide,'9.1.6','7.1.4');
assert.equal(back.outputProcessing.trim[0],.7);
assert.equal(back.routing.physicalChannels[2],21);
assert.equal(layoutFor('9.1.6').channels.length,16);
console.log('PASS seven layouts, speaker-identity calibration migration and collision-free device routing');

const pcm={enabled:true,captureDll:'C:/capture.dll',ingressDll:'C:/ingress.dll',routeToOutput:true};
const mixed={outputBackend:'wasapi',outputLayout:'7.1.4',renderer:'roar',sourcePolicy:'unified',sourceStream:2,
 pcmCapture:{...pcm},wasapiUpmix:{enabled:true,modelPath:'C:/model.onnx'}};
updateSourceSelection(mixed);
assert.equal(mixed.sourceStream,0);
assert.equal(mixed.pcmCapture.routeToOutput,false);
assert.equal(mixed.wasapiUpmix.enabled,true);
mixed.outputBackend='aoip';
updateSourceSelection(mixed,true);
assert.equal(mixed.sourcePolicy,'unified');
assert.equal(mixed.wasapiUpmix.enabled,true);
assert.equal(mixed.wasapiUpmix.modelPath,'C:/model.onnx');
mixed.outputBackend='asio';
assert.equal(updateSourceSelection(mixed,true).sourcePolicy,'unified');
mixed.outputBackend='wasapi';
mixed.sourcePolicy='unified';
mixed.unifiedSlotProfile='dtsxHtCompact';
mixed.unifiedPrimaryPolicy='objectCount';
mixed.renderer='lira';
assert.equal(updateSourceSelection(mixed).sourcePolicy,'fixed');
assert.equal(mixed.unifiedSlotProfile,undefined);
assert.equal(mixed.unifiedPrimaryPolicy,undefined);
const disabled=finish({renderer:'roar',pcmCapture:{...pcm,enabled:false},
 browserIdentity:{enabled:true,identityFile:'C:/identity.json'},wasapiUpmix:{enabled:true}});
assert.equal(disabled.pcmCapture.captureDll,pcm.captureDll);
assert.equal(disabled.pcmCapture.routeToOutput,false);
assert.equal(disabled.browserIdentity.enabled,false);
assert.equal(disabled.browserIdentity.identityFile,'C:/identity.json');
assert.equal(disabled.wasapiUpmix.enabled,false);
const followsSession=finish({renderer:'roar',sourcePolicy:'unified',pcmCapture:{...pcm,enabled:true}});
assert.equal(followsSession.pcmCapture.inputEndpointId,undefined);
const independent=finish({renderer:'roar',sourcePolicy:'fixed',pcmCapture:{...pcm,enabled:true}});
assert.equal(independent.pcmCapture.inputEndpointId,pcm.inputEndpointId);
const legacyWasapi=prepare({outputBackend:'wasapi',outputLayout:'7.1.4',lsac:{enabled:true,filterFile:'C:/f.nbf'},outputProcessing:{trim:[0.8,0.9],delayFrames:[3,6]}},'playback');
assert.deepEqual(legacyWasapi.lsac.trim,[0.8,0.9]);
assert.deepEqual(legacyWasapi.lsac.delayFrames,[3,6]);
const toggledLira=finish({renderer:'lira',positionMapping:{mode:'scaled',reference:2.5},roarCustomLayout:{version:1,measurementFile:'C:/m.json'}},{preserveInactive:true});
assert.equal(toggledLira.mode,null);
assert.deepEqual(toggledLira.positionMapping,{mode:'scaled',reference:2.5});
assert.deepEqual(toggledLira.roarCustomLayout,{version:1,measurementFile:'C:/m.json'});
const preservedWasapi=prepare({outputBackend:'wasapi',outputLayout:'7.1.4',preservedOutputLayout:'9.1.6',lsac:{enabled:true,filterFile:'C:/f.nbf'}},'playback');
assert.equal(preservedWasapi.outputProcessing.trim.length,16);
assert.equal(preservedWasapi.routing.physicalChannels.length,16);
assert.equal(finish(structuredClone(preservedWasapi)).preservedOutputLayout,'9.1.6');
assert.equal(finish({...structuredClone(preservedWasapi),outputBackend:'asio'}).preservedOutputLayout,undefined);
console.log('PASS backend source selection, PCM disable, session endpoint following and dependent settings');

const dspBase=finish(prepare(original,'playback'));
const dspEdited=structuredClone(dspBase);
dspEdited.master=0.72;
dspEdited.outputProcessing.bypass=true;
dspEdited.outputProcessing.trim[0]=0.85;
dspEdited.outputProcessing.delayFrames[1]=24;
dspEdited.outputProcessing.limiter={enabled:true,ceiling:0.92,releaseMs:80,lookaheadFrames:120};
assert.equal(hasStructuralChanges(dspBase,dspEdited),false);
const structuralLayout=structuredClone(dspBase);
structuralLayout.outputLayout='5.1.2';
assert.equal(hasStructuralChanges(dspBase,structuralLayout),true);
const structuralBackend=structuredClone(dspBase);
structuralBackend.outputBackend='aoip';
assert.equal(hasStructuralChanges(dspBase,structuralBackend),true);
const structuralRouting=structuredClone(dspBase);
structuralRouting.routing.physicalChannels[0]=4;
assert.equal(hasStructuralChanges(dspBase,structuralRouting),true);
const asio512=finish(prepare({...original,outputBackend:'asio',outputLayout:'5.1.2'},'playback'));
const wasapiPreserved512=finish(prepare({...asio512,outputBackend:'wasapi',outputLayout:'7.1.4',preservedOutputLayout:'5.1.2',lsac:{enabled:true,filterFile:'C:/f.nbf'}},'playback'));
assert.equal(hasStructuralChanges(asio512,wasapiPreserved512),true);
const restoredAsio512=finish(prepare({...wasapiPreserved512,outputBackend:'asio',outputLayout:'5.1.2',lsac:{...wasapiPreserved512.lsac,enabled:false}},'playback'));
assert.equal(hasStructuralChanges(wasapiPreserved512,restoredAsio512),true);
const wasapiPreserved916=structuredClone(wasapiPreserved512);
wasapiPreserved916.preservedOutputLayout='9.1.6';
assert.equal(hasStructuralChanges(wasapiPreserved512,wasapiPreserved916),true);
const wasapiBase=finish(prepare({...original,outputBackend:'wasapi',outputLayout:'7.1.4',wasapi:{endpointId:'{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}',mode:'shared',periodFrames:480},lsac:{enabled:true,filterFile:'C:/f.nbf',gain:1,trim:[1,1],delayFrames:[0,0],limiter:{enabled:true,ceiling:0.99,releaseMs:50,lookaheadFrames:48}}},'playback'));
const wasapiLiveCal=structuredClone(wasapiBase);
wasapiLiveCal.lsac.trim=[0.85,0.92];
wasapiLiveCal.lsac.delayFrames=[12,4];
wasapiLiveCal.lsac.gain=0.88;
wasapiLiveCal.lsac.limiter={enabled:true,ceiling:0.95,releaseMs:60,lookaheadFrames:48};
assert.equal(hasStructuralChanges(wasapiBase,wasapiLiveCal),false);
for(const mutate of [
 cfg=>{cfg.wasapi.endpointId='{0.0.0.00000000}.{aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee}';},
 cfg=>{cfg.wasapi.mode='exclusive';},
 cfg=>{cfg.wasapi.periodFrames=240;},
 cfg=>{cfg.lsac.filterFile='C:/other.nbf';}
]){
 const structural=structuredClone(wasapiBase);
 mutate(structural);
 assert.equal(hasStructuralChanges(wasapiBase,structural),true);
}
console.log('PASS live DSP vs structural configuration change classification');

assert.equal(DSP_SAMPLE_RATE,48000);
assert.equal(MIN_LINEAR_GAIN,0);
assert.equal(MAX_LINEAR_GAIN,16);
assert.equal(MIN_DELAY_FRAMES,0);
assert.equal(MAX_DELAY_FRAMES,48000);
assert.equal(MAX_DELAY_MS,1000);
assert.equal(MUTE_DB_TOKEN,'-inf');

// linearToDb & dbToLinear conversions and zero-gain mute handling
assert.equal(linearToDb(1),0);
assert.equal(linearToDb(0),-Infinity);
assert.ok(Math.abs(linearToDb(0.5)-(-6.020599913279624))<1e-12);
assert.ok(Math.abs(linearToDb(2)-6.020599913279624)<1e-12);
assert.ok(Math.abs(linearToDb(16)-MAX_GAIN_DB)<1e-12);
assert.ok(Number.isNaN(linearToDb(-0.1)));
assert.ok(Number.isNaN(linearToDb(Number.NaN)));
assert.equal(dbToLinear(0),1);
assert.equal(dbToLinear(-Infinity),0);
assert.ok(Math.abs(dbToLinear(-6.020599913279624)-0.5)<1e-12);
assert.ok(Math.abs(dbToLinear(MAX_GAIN_DB)-16)<1e-12);
assert.ok(Number.isNaN(dbToLinear(Number.NaN)));
assert.ok(Number.isNaN(dbToLinear(Infinity)));

// framesToMs & msToFrames conversions at 48 kHz
assert.equal(framesToMs(0),0);
assert.equal(framesToMs(48),1);
assert.equal(framesToMs(24),0.5);
assert.equal(framesToMs(48000),1000);
assert.equal(msToFrames(0),0);
assert.equal(msToFrames(1),48);
assert.equal(msToFrames(0.5),24);
assert.equal(msToFrames(1000),48000);
assert.equal(msToFrames(-0),0);
assert.equal(Object.is(msToFrames(-0),0),true);
assert.ok(Number.isNaN(framesToMs(Number.NaN)));
assert.ok(Number.isNaN(msToFrames(Number.NaN)));

// Input formatting & lossless 48 kHz frame round-trips
assert.equal(formatDbInput(1),'0');
assert.equal(formatDbInput(0),'-inf');
assert.equal(formatDbInput(0.5),'-6.02');
assert.equal(formatDbInput(16),'24.08');
assert.equal(formatMsInput(0),'0');
assert.equal(formatMsInput(48),'1');
assert.equal(formatMsInput(12),'0.25');
assert.equal(formatMsInput(48000),'1000');
for(const f of [0,1,2,3,4,7,12,24,47,48,49,123,480,4800,48000]){
 assert.equal(parseDelayInput(formatMsInput(f),'ms'),f,`48 kHz frame ${f} must round-trip losslessly via formatMsInput`);
}

// parseGainInput validation, mute tokens, and boundary clamping
assert.equal(parseGainInput('0','db'),1);
assert.equal(parseGainInput('-inf','db'),0);
assert.equal(parseGainInput(' -INF ','db'),0);
assert.equal(parseGainInput('-infinity','db'),0);
assert.equal(parseGainInput('-∞','db'),0);
assert.equal(parseGainInput('-inf dB','db'),0);
assert.ok(Math.abs(parseGainInput('-6','db')-10**(-6/20))<1e-12);
assert.equal(parseGainInput(String(MAX_GAIN_DB),'db'),16);
assert.ok(parseGainInput('24.08','db')<=16&&parseGainInput('24.08','db')>15.99);
assert.equal(parseGainInput('0','linear'),0);
assert.equal(parseGainInput('1','linear'),1);
assert.equal(parseGainInput('16','linear'),16);
for(const bad of ['',' ','abc','NaN','Infinity','+inf','24.09','30']){
 assert.throws(()=>parseGainInput(bad,'db'),`Invalid dB input "${bad}" must throw`);
}
for(const bad of ['',' ','-0.01','16.01','100','NaN','Infinity']){
 assert.throws(()=>parseGainInput(bad,'linear'),`Invalid linear gain "${bad}" must throw`);
}

// parseDelayInput validation and boundary clamping
assert.equal(parseDelayInput('0','ms'),0);
assert.equal(parseDelayInput('1','ms'),48);
assert.equal(parseDelayInput('1000','ms'),48000);
assert.equal(parseDelayInput('0','frames'),0);
assert.equal(parseDelayInput('48','frames'),48);
assert.equal(parseDelayInput('48000','frames'),48000);
for(const bad of ['',' ','-0.1','1000.1','2000','NaN','Infinity']){
 assert.throws(()=>parseDelayInput(bad,'ms'),`Invalid ms delay "${bad}" must throw`);
}
for(const bad of ['',' ','-1','1.5','48001','NaN','Infinity']){
 assert.throws(()=>parseDelayInput(bad,'frames'),`Invalid frames delay "${bad}" must throw`);
}
console.log('PASS calibration unit conversions (dB/linear, ms/frames), zero-gain mute handling, and boundary validation');

assert.deepEqual(EQ_FILTER_TYPES,['PK','LS','HS','LP','HP','NO','AP']);
assert.equal(EQ_MAX_BANDS,16);
const rewSample=`
# Room EQ Wizard export
Preamp: -3.5 dB
Filter 1: ON PK Fc 63 Hz Gain -6.2 dB Q 4.50
Filter 2: ON LSC Fc 120 Hz Gain +2.5 dB Q 0.71
Filter 3: ON HSC Fc 8000 Hz Gain -1.5 dB Q 0.71
Filter 4: OFF PK Fc 500 Hz Gain -3.0 dB Q 2.0
Filter 5: ON LPQ Fc 18000 Hz Q 0.707
Filter 6: ON HP Fc 25 Hz
Filter 7: ON NO Fc 1000 Hz Q 8.0
Filter 8: ON AP Fc 400 Hz Q 1.0
`;
const parsedEq=parseEqFilterText(rewSample);
assert.equal(parsedEq.preampDb,-3.5);
assert.equal(parsedEq.bands.length,8);
assert.equal(parsedEq.hasChannelDirectives,false);
assert.equal(parsedEq.skipped,0);
assert.equal(parsedEq.truncated,0);
assert.deepEqual(parsedEq.unsupportedDirectives,[]);
assert.deepEqual(parsedEq.bands[0],{enabled:true,type:'PK',frequencyHz:63,gainDb:-6.2,q:4.5});
assert.deepEqual(parsedEq.bands[1],{enabled:true,type:'LS',frequencyHz:120,gainDb:2.5,q:0.71});
assert.deepEqual(parsedEq.bands[2],{enabled:true,type:'HS',frequencyHz:8000,gainDb:-1.5,q:0.71});
assert.equal(parsedEq.bands[3].enabled,false);
assert.equal(parsedEq.bands[4].type,'LP');
assert.equal(parsedEq.bands[5].type,'HP');
assert.equal(parsedEq.bands[6].type,'NO');
assert.equal(parsedEq.bands[7].type,'AP');
// Regression: explicit Channel: directives must preserve per-channel scopes rather than flattening.
const multiChannelSample='Channel: L\nFilter 1: ON PK Fc 200 Hz Gain -4 dB Q 1\nChannel: R\nFilter 2: ON PK Fc 400 Hz Gain 3 dB Q 1';
const parsedMultiCh=parseEqFilterText(multiChannelSample);
assert.equal(parsedMultiCh.hasChannelDirectives,true);
assert.deepEqual(parsedMultiCh.bands,[]);
assert.deepEqual(parsedMultiCh.globalBands,[]);
assert.equal(parsedMultiCh.skipped,0);
assert.equal(parsedMultiCh.truncated,0);
assert.deepEqual(parsedMultiCh.unsupportedDirectives,[]);
assert.deepEqual(parsedMultiCh.channelBands,{
 L:[{enabled:true,type:'PK',frequencyHz:200,gainDb:-4,q:1}],
 R:[{enabled:true,type:'PK',frequencyHz:400,gainDb:3,q:1}]
});
// Mixed global + multi-channel target (Channel: L R) + Channel: all.
const mixedScopeSample='Preamp: -2 dB\nFilter 1: ON HP Fc 30 Hz Q 0.707\nChannel: L R\nFilter 2: ON PK Fc 100 Hz Gain -3 dB Q 2\nChannel: all\nFilter 3: ON HS Fc 10000 Hz Gain -1 dB Q 0.71';
const parsedMixed=parseEqFilterText(mixedScopeSample);
assert.equal(parsedMixed.hasChannelDirectives,true);
assert.equal(parsedMixed.preampDb,-2);
assert.equal(parsedMixed.globalBands.length,2);
assert.equal(parsedMixed.channelBands.L.length,1);
assert.equal(parsedMixed.channelBands.R.length,1);
assert.equal(parsedMixed.skipped,0);
assert.deepEqual(parsedMixed.unsupportedDirectives,[]);
// Regression: malformed numeric tokens like 1,000 Hz must not truncate to 1 -> 10 Hz.
const commaFreqSample='Filter 1: ON PK Fc 1,000 Hz Gain -4 dB Q 1\nFilter 2: ON PK Fc 500 Hz Gain -2,5 dB Q 1\nFilter 3: ON PK Fc 800 Hz Gain -1 dB Q 1.2.3\nFilter 4: ON PK Fc 250 Hz Gain -3 dB Q 2';
const parsedComma=parseEqFilterText(commaFreqSample);
assert.equal(parsedComma.bands.length,1);
assert.equal(parsedComma.bands[0].frequencyHz,250);
assert.equal(parsedComma.skipped,3);
assert.equal(parsedComma.truncated,0);
// Regression: unsupported directives and per-channel Preamp must be flagged, not silently ignored.
const unsupportedSample='Include: other.txt\nChannel: L\nPreamp: -3 dB\nChannel: UNKNOWN_CH\nGraphicEQ: 25 0; 40 -2\nFilter 1: ON PK Fc 200 Hz Gain -2 dB Q 1';
const parsedUnsupported=parseEqFilterText(unsupportedSample);
assert.equal(parsedUnsupported.unsupportedDirectives.length,4);
// Regression: stacked global Preamp: directives sum in dB with float/-0 normalization, and out-of-range cumulative sums are rejected.
const stackedPreampSample='Preamp: -4.0 dB\nPreamp: -2.5 dB\nFilter 1: ON NO Fc 60 Hz\nFilter 2: ON NOTCH Fc 120 Hz\nFilter 3: ON NO Fc 1000 Hz Q 8.0\n';
const parsedStacked=parseEqFilterText(stackedPreampSample);
assert.equal(parsedStacked.preampDb,-6.5);
assert.equal(parsedStacked.bands.length,3);
assert.equal(parsedStacked.skipped,0);
assert.deepEqual(parsedStacked.unsupportedDirectives,[]);
assert.deepEqual(parsedStacked.bands[0],{enabled:true,type:'NO',frequencyHz:60,gainDb:0,q:30});
assert.deepEqual(parsedStacked.bands[1],{enabled:true,type:'NO',frequencyHz:120,gainDb:0,q:30});
assert.deepEqual(parsedStacked.bands[2],{enabled:true,type:'NO',frequencyHz:1000,gainDb:0,q:8});
const parsedFloatSum=parseEqFilterText('Preamp: -0.1 dB\nPreamp: -0.2 dB\n');
assert.equal(parsedFloatSum.preampDb,-0.3);
assert.deepEqual(parsedFloatSum.unsupportedDirectives,[]);
const parsedZeroSum=parseEqFilterText('Preamp: -1.5 dB\nPreamp: +1.5 dB\n');
assert.ok(Object.is(parsedZeroSum.preampDb,0),'Cancelling stacked preamps normalize to +0');
const parsedNegZero=parseEqFilterText('Preamp: -0 dB\n');
assert.ok(Object.is(parsedNegZero.preampDb,0),'Negative zero preamp normalizes to +0');
const parsedBoundarySum=parseEqFilterText('Preamp: 0.1 dB\nPreamp: 0.2 dB\nPreamp: 23.7 dB\n');
assert.equal(parsedBoundarySum.preampDb,24);
assert.deepEqual(parsedBoundarySum.unsupportedDirectives,[]);
const parsedOverflowNeg=parseEqFilterText('Preamp: -15 dB\nPreamp: -12 dB\n');
assert.equal(parsedOverflowNeg.preampDb,-15);
assert.deepEqual(parsedOverflowNeg.unsupportedDirectives,['Preamp: -12 dB']);
const parsedOverflowPos=parseEqFilterText('Preamp: 18 dB\nPreamp: 7 dB\n');
assert.equal(parsedOverflowPos.preampDb,18);
assert.deepEqual(parsedOverflowPos.unsupportedDirectives,['Preamp: 7 dB']);
const parsedGlobalAfterAll=parseEqFilterText('Preamp: -1.5 dB\nChannel: L\nFilter 1: ON PK Fc 200 Hz Gain -2 dB Q 1\nChannel: all\nPreamp: -2.0 dB\n');
assert.equal(parsedGlobalAfterAll.preampDb,-3.5);
assert.deepEqual(parsedGlobalAfterAll.unsupportedDirectives,[]);
const notch58Db=evaluateEqMagnitudeDb([parsedStacked.bands[0]],58,0,DSP_SAMPLE_RATE);
const notch60Db=evaluateEqMagnitudeDb([parsedStacked.bands[0]],60,0,DSP_SAMPLE_RATE);
const notch62Db=evaluateEqMagnitudeDb([parsedStacked.bands[0]],62,0,DSP_SAMPLE_RATE);
assert.ok(Math.abs(notch58Db-(-0.94))<0.05,`Expected ~-0.94 dB at 58 Hz for 60 Hz NO Q=30 at 48 kHz, got ${notch58Db}`);
assert.ok(notch60Db<-100,`Expected deep notch (<-100 dB) at 60 Hz for 60 Hz NO Q=30 at 48 kHz, got ${notch60Db}`);
assert.ok(Math.abs(notch62Db-(-1.00))<0.05,`Expected ~-1.00 dB at 62 Hz for 60 Hz NO Q=30 at 48 kHz, got ${notch62Db}`);
// Regression: filters exceeding EQ_MAX_BANDS (16) are reported as truncated separately from skipped.
const overLimitLines=Array.from({length:18},(_,i)=>`Filter ${i+1}: ON PK Fc ${100+i*100} Hz Gain -1 dB Q 2`).join('\n');
const parsedOverLimit=parseEqFilterText(overLimitLines);
assert.equal(parsedOverLimit.bands.length,EQ_MAX_BANDS);
assert.equal(parsedOverLimit.truncated,2);
assert.equal(parsedOverLimit.skipped,0);
const peakMag=evaluateEqMagnitudeDb([{enabled:true,type:'PK',frequencyHz:1000,gainDb:6,q:2}],1000,-3.5,DSP_SAMPLE_RATE);
assert.ok(Math.abs(peakMag-2.5)<0.05,`Expected +2.5 dB at 1 kHz (+6 dB peak - 3.5 dB preamp), got ${peakMag}`);
const lp15kDsp=evaluateEqMagnitudeDb([{enabled:true,type:'LP',frequencyHz:15000,gainDb:0,q:0.7}],20000);
const lp15k96k=evaluateEqMagnitudeDb([{enabled:true,type:'LP',frequencyHz:15000,gainDb:0,q:0.7}],20000,0,96000);
assert.ok(Math.abs(lp15kDsp-(-16.01))<0.05,`Expected ~-16.01 dB at 20 kHz for 15 kHz LP Q=0.7 at DSP 48 kHz, got ${lp15kDsp}`);
assert.ok(Math.abs(lp15k96k-(-7.27))<0.05,`Expected ~-7.27 dB at 20 kHz for 15 kHz LP Q=0.7 at 96 kHz, got ${lp15k96k}`);
const flatMag=evaluateEqMagnitudeDb([{enabled:false,type:'PK',frequencyHz:1000,gainDb:12,q:2}],1000,0,DSP_SAMPLE_RATE);
assert.ok(Math.abs(flatMag)<1e-6);
const eqPrepared=prepare({...original,outputProcessing:{eq:{enabled:true,preampDb:-3.5,globalBands:[parsedEq.bands[0]],channelBands:{L:[parsedEq.bands[2]]}}}},'playback');
assert.equal(eqPrepared.outputProcessing.eq.enabled,true);
assert.equal(eqPrepared.outputProcessing.eq.preampDb,-3.5);
assert.equal(eqPrepared.outputProcessing.eq.globalBands.length,1);
assert.equal(eqPrepared.outputProcessing.eq.channelBands.L.length,1);
const eqFinished=finish(structuredClone(eqPrepared));
assert.equal(eqFinished.outputProcessing.eq.enabled,true);
assert.equal(eqFinished.outputProcessing.eq.preampDb,-3.5);
assert.deepEqual(eqFinished.outputProcessing.eq.globalBands,[parsedEq.bands[0]]);
assert.deepEqual(eqFinished.outputProcessing.eq.channelBands,{L:[parsedEq.bands[2]]});
const eqLiveEdited=structuredClone(dspBase);
eqLiveEdited.outputProcessing.eq={enabled:true,preampDb:-2.0,globalBands:[{enabled:true,type:'PK',frequencyHz:100,gainDb:-4,q:3}],channelBands:{R:[{enabled:true,type:'HS',frequencyHz:8000,gainDb:-1.5,q:0.71}]}};
assert.equal(hasStructuralChanges(dspBase,eqLiveEdited),false);
// EQ range bounds, path parsing, and cross-scope pure validator matching output_processing.zig
assert.deepEqual(EQ_BOUNDS,{
 preampDb:{min:-24,max:24},
 frequencyHz:{min:10,max:23900},
 gainDb:{min:-24,max:24},
 q:{min:0.1,max:30}
});
assert.deepEqual(parseEqFieldPath('outputProcessing.eq.preampDb'),{kind:'preamp',prop:'preampDb'});
assert.deepEqual(parseEqFieldPath('outputProcessing.eq.globalBands'),{kind:'scope',scope:'Global'});
assert.deepEqual(parseEqFieldPath('outputProcessing.eq.globalBands.2.frequencyHz'),{kind:'band',scope:'Global',index:2,prop:'frequencyHz'});
assert.deepEqual(parseEqFieldPath('outputProcessing.eq.channelBands.LFE'),{kind:'scope',scope:'LFE'});
assert.deepEqual(parseEqFieldPath('outputProcessing.eq.channelBands.LFE.0.q'),{kind:'band',scope:'LFE',index:0,prop:'q'});
assert.equal(parseEqFieldPath('outputProcessing.trim.0'),null);
assert.equal(validateEqNumber('preampDb','-24'),-24);
assert.equal(validateEqNumber('preampDb','24'),24);
assert.equal(validateEqNumber('frequencyHz','10'),10);
assert.equal(validateEqNumber('frequencyHz','23900'),23900);
assert.equal(validateEqNumber('gainDb','-24'),-24);
assert.equal(validateEqNumber('gainDb','24'),24);
assert.equal(validateEqNumber('q','0.1'),0.1);
assert.equal(validateEqNumber('q','30'),30);
for(const [prop,bad] of [['preampDb','-24.1'],['preampDb','24.1'],['preampDb','-30'],['frequencyHz','9.9'],['frequencyHz','23900.1'],['frequencyHz','30000'],['gainDb','-24.1'],['gainDb','24.1'],['q','0.09'],['q','30.1'],['q','0']]){
 assert.throws(()=>validateEqNumber(prop,bad),err=>err.code==='InvalidOutputConfig'&&err.eqOutOfRange===true&&err.eqProp===prop,`Expected out-of-range error for ${prop}=${bad}`);
}
for(const bad of ['',' ','-','abc',NaN,Infinity]){
 assert.throws(()=>validateEqNumber('frequencyHz',bad),`Expected invalid numeric error for frequencyHz=${String(bad)}`);
}
const invalidEqObj={
 enabled:true,
 preampDb:-30,
 globalBands:[{enabled:true,type:'PK',frequencyHz:1000,gainDb:0,q:1.41}],
 channelBands:{
  L:[{enabled:true,type:'PK',frequencyHz:30000,gainDb:0,q:1.41}],
  LFE:[{enabled:true,type:'PK',frequencyHz:80,gainDb:0,q:45}]
 }
};
const eqErrors=validateEqConfig(invalidEqObj);
assert.deepEqual(eqErrors.map(e=>e.field),['outputProcessing.eq.preampDb','outputProcessing.eq.channelBands.L.0.frequencyHz','outputProcessing.eq.channelBands.LFE.0.q']);
assert.deepEqual([...getInvalidEqScopes(invalidEqObj)].sort(),['L','LFE']);
assert.deepEqual([...getInvalidEqScopes({enabled:true,preampDb:0,globalBands:[],channelBands:{}},undefined,['outputProcessing.eq.globalBands.0.gainDb'])],['Global']);
assert.ok(Number.isFinite(evaluateEqMagnitudeDb([{enabled:true,type:'PK',frequencyHz:30000,gainDb:-30,q:0}],1000,NaN,DSP_SAMPLE_RATE)),'evaluateEqMagnitudeDb remains resilient on out-of-range/NaN values');
console.log('PASS parametric EQ REW/APO parser, frequency response evaluator, config round-trip and live-DSP classification');
