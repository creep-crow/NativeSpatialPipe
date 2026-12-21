import assert from 'node:assert/strict';
import fs from 'node:fs';
import {
  SPECTRUM_POINT_COUNT,
  SPECTRUM_POINTS,
  createSpectrumFieldCache,
  evaluateSpectrumField,
  spectrumFrameSignature,
  spectrumLayoutSignature,
} from './spectrum-field.js';
import {outputLayouts} from './layout-presets.js';

function baselineEvaluate(layout, channels) {
  const directions = layout.channels.filter(c => c.direction && c.channelId !== 'LFE');
  const out = new Float64Array(SPECTRUM_POINT_COUNT);
  for (let i = 0; i < SPECTRUM_POINT_COUNT; i++) {
    const y = 1 - 2 * (i + 0.5) / SPECTRUM_POINT_COUNT;
    const r = Math.sqrt(1 - y * y);
    const a = i * 2.39996;
    const p = [Math.sin(a) * r, y, Math.cos(a) * r];
    let sum = 0;
    let weight = 0;
    for (const c of directions) {
      const v = channels.find(x => x.channelId === c.channelId)?.meter?.meanSquare;
      if (v == null) continue;
      const dot = p.reduce((s, x, j) => s + x * c.direction[j], 0);
      const k = Math.exp(10 * (dot - 1));
      sum += k * v;
      weight += k;
    }
    out[i] = sum > 0 ? 10 * Math.log10(sum / Math.max(weight, 1e-9)) : -60;
  }
  return out;
}

function directionFromAzEl(azDeg, elDeg = 0) {
  const az = azDeg * Math.PI / 180;
  const el = elDeg * Math.PI / 180;
  const c = Math.cos(el);
  return [Math.sin(az) * c, Math.sin(el), -Math.cos(az) * c];
}

function buildLayout916() {
  const preset = outputLayouts.find(p => p.id === '9.1.6');
  assert(preset, '9.1.6 preset must exist');
  const angles = {
    L: [-30, 0], R: [30, 0], C: [0, 0],
    Lw: [-60, 0], Rw: [60, 0],
    Ls: [-90, 0], Rs: [90, 0],
    Lrs: [-150, 0], Rrs: [150, 0],
    Ltf: [-45, 45], Rtf: [45, 45],
    Ltm: [-90, 45], Rtm: [90, 45],
    Ltr: [-135, 45], Rtr: [135, 45],
  };
  return {
    routeId: 'route-916',
    layoutRevision: 'ideal916-v1',
    channels: preset.channels.map(channelId => ({
      channelId,
      direction: channelId === 'LFE' ? null : directionFromAzEl(...angles[channelId]),
    })),
  };
}

function makeChannels(layout, fn) {
  return layout.channels.map((c, idx) => ({
    channelId: c.channelId,
    meter: {meanSquare: fn(c.channelId, idx)},
  }));
}

function maxAbsDelta(a, b) {
  assert.equal(a.length, b.length);
  let maxDelta = 0;
  for (let i = 0; i < a.length; i++) {
    const delta = Math.abs(a[i] - b[i]);
    if (delta > maxDelta) maxDelta = delta;
  }
  return maxDelta;
}

// 1. Precomputed sphere geometry invariants
assert.equal(SPECTRUM_POINTS.length, SPECTRUM_POINT_COUNT * 3);
for (let i = 0; i < SPECTRUM_POINT_COUNT; i++) {
  const x = SPECTRUM_POINTS[i * 3];
  const y = SPECTRUM_POINTS[i * 3 + 1];
  const z = SPECTRUM_POINTS[i * 3 + 2];
  const len = Math.hypot(x, y, z);
  assert(Math.abs(len - 1) < 1e-6, `unit sphere point ${i} length ${len}`);
}

// 2. Numerical equivalence on 7.1.4 fixture layout
const layout714 = JSON.parse(
  fs.readFileSync(new URL('../../contracts/visualization/v0/fixtures/layout.json', import.meta.url), 'utf8')
);
const cache = createSpectrumFieldCache();
const field714 = cache.get(layout714);
assert.equal(field714.directionCount, 11);
assert.equal(field714.weights.length, SPECTRUM_POINT_COUNT * 11);

const channels714 = makeChannels(layout714, (id, i) => 10 ** ((-42 + 30 * (0.5 + 0.5 * Math.sin(i * 0.9 + 0.3))) / 10));
const expected714 = baselineEvaluate(layout714, channels714);
const actual714 = evaluateSpectrumField(field714, channels714);
const delta714 = maxAbsDelta(expected714, actual714);
assert(delta714 < 1e-5, `7.1.4 max |dB delta| ${delta714} exceeded 1e-5`);

// 3. Numerical equivalence on 9.1.6 layout (15 directional channels excluding LFE)
const layout916 = buildLayout916();
const field916 = cache.get(layout916);
assert.equal(field916.directionCount, 15);
assert.equal(field916.weights.length, SPECTRUM_POINT_COUNT * 15);

const channels916 = makeChannels(layout916, (id, i) => 10 ** ((-48 + 36 * (0.5 + 0.5 * Math.cos(i * 0.7 + 1.1))) / 10));
const expected916 = baselineEvaluate(layout916, channels916);
const actual916 = evaluateSpectrumField(field916, channels916);
const delta916 = maxAbsDelta(expected916, actual916);
assert(delta916 < 1e-5, `9.1.6 max |dB delta| ${delta916} exceeded 1e-5`);

// 4. Layout-change cache hit and invalidation
const field916Hit = cache.get(layout916);
assert.strictEqual(field916Hit, field916, 'identical layout should hit cache');
assert.strictEqual(field916Hit.weights, field916.weights, 'weights buffer should be reused');

const layout916NewRoute = {...layout916, routeId: 'route-916-b'};
const fieldNewRoute = cache.get(layout916NewRoute);
assert.notStrictEqual(fieldNewRoute, field916, 'routeId change must invalidate cache');

const layout916NewRev = {...layout916NewRoute, layoutRevision: 'ideal916-v2'};
const fieldNewRev = cache.get(layout916NewRev);
assert.notStrictEqual(fieldNewRev, fieldNewRoute, 'layoutRevision change must invalidate cache');

const layout916Moved = {
  ...layout916NewRev,
  channels: layout916NewRev.channels.map(c => c.channelId === 'C' ? {...c, direction: [0.1, 0, -Math.sqrt(0.99)]} : c),
};
const fieldMoved = cache.get(layout916Moved);
assert.notStrictEqual(fieldMoved, fieldNewRev, 'directional vector change must invalidate cache');

// 5. Missing channel meters, null meanSquare, silent channels, and duplicate channelIds
const partialChannels = [
  {channelId: 'FL', meter: {meanSquare: 0.25}},
  {channelId: 'FL', meter: {meanSquare: 0.9}}, // duplicate should be ignored (matches channels.find)
  {channelId: 'FR', meter: {meanSquare: null}}, // excluded from sum and weight
  {channelId: 'C', meter: {}}, // undefined meanSquare excluded from sum and weight
  {channelId: 'LFE', meter: {meanSquare: 1.0}}, // LFE ignored
  {channelId: 'SL', meter: {meanSquare: 0}}, // valid silent channel contributes to weight
];
const field714Again = cache.get(layout714);
const expectedPartial = baselineEvaluate(layout714, partialChannels);
const actualPartial = evaluateSpectrumField(field714Again, partialChannels);
const deltaPartial = maxAbsDelta(expectedPartial, actualPartial);
assert(deltaPartial < 1e-5, `partial/missing channels max |dB delta| ${deltaPartial} exceeded 1e-5`);

const allSilentChannels = makeChannels(layout714, () => 0);
const silentDb = evaluateSpectrumField(field714Again, allSilentChannels);
assert(silentDb.every(v => v === -60), 'all-silent channels must evaluate to -60 dB');

const allNullChannels = makeChannels(layout714, () => null);
const nullDb = evaluateSpectrumField(field714Again, allNullChannels);
assert(nullDb.every(v => v === -60), 'all-null channels must evaluate to -60 dB');

// 6. Redraw-skip signature transitions
const historyA = {messageType: 'history', requestedWindowSeconds: 600};
const historyB = {messageType: 'history', requestedWindowSeconds: 600};
const baseFrame = {
  mode: 'spectrum',
  width: 1200,
  height: 700,
  dpr: 1.5,
  yaw: -0.28,
  tilt: 0.36,
  zoom: 1,
  selected: null,
  window: 0,
  history: null,
  layoutOk: true,
  layoutSignature: spectrumLayoutSignature(layout714),
  routeId: layout714.routeId,
  sessionId: 'session-a',
  streamEpoch: 0,
  telemetrySeq: 42,
};
const baseSig = spectrumFrameSignature(baseFrame);
assert.equal(spectrumFrameSignature({...baseFrame}), baseSig, 'unchanged frame must match signature');

const transitions = [
  ['mode', {mode: 'navigation'}],
  ['width', {width: 1201}],
  ['height', {height: 701}],
  ['dpr', {dpr: 1}],
  ['yaw', {yaw: -0.27}],
  ['tilt', {tilt: 0.37}],
  ['zoom', {zoom: 1.1}],
  ['selected', {selected: 'FL'}],
  ['window', {window: 600}],
  ['history', {history: historyA}],
  ['layoutOk', {layoutOk: false}],
  ['layoutSignature', {layoutSignature: spectrumLayoutSignature(layout916)}],
  ['routeId', {routeId: 'route-other'}],
  ['sessionId', {sessionId: 'session-b'}],
  ['streamEpoch', {streamEpoch: 1}],
  ['telemetrySeq', {telemetrySeq: 43}],
];
for (const [label, patch] of transitions) {
  assert.notEqual(
    spectrumFrameSignature({...baseFrame, ...patch}),
    baseSig,
    `changing ${label} must invalidate spectrum frame signature`
  );
}

// Cross-session and cross-epoch first frame with the same telemetrySeq, same layout, no selection, and different levels
const sessionALastChannels = makeChannels(layout714, id => (id === 'FL' ? 0.5 : 0.001));
const sessionBFirstChannels = makeChannels(layout714, id => (id === 'FR' ? 0.5 : 0.001));
const sessionADb = evaluateSpectrumField(field714Again, sessionALastChannels, new Float64Array(SPECTRUM_POINT_COUNT));
const sessionBDb = evaluateSpectrumField(field714Again, sessionBFirstChannels, new Float64Array(SPECTRUM_POINT_COUNT));
assert(maxAbsDelta(sessionADb, sessionBDb) > 1, 'cross-session frames should represent distinct channel levels');

const sessionALastSig = spectrumFrameSignature({
  ...baseFrame,
  selected: null,
  sessionId: 'session-a',
  streamEpoch: 0,
  telemetrySeq: 1,
});
const sessionBFirstSig = spectrumFrameSignature({
  ...baseFrame,
  selected: null,
  sessionId: 'session-b',
  streamEpoch: 0,
  telemetrySeq: 1,
});
const epoch1FirstSig = spectrumFrameSignature({
  ...baseFrame,
  selected: null,
  sessionId: 'session-a',
  streamEpoch: 1,
  telemetrySeq: 1,
});
assert.notEqual(
  sessionBFirstSig,
  sessionALastSig,
  'new session first frame with identical telemetrySeq and layout must not skip redraw'
);
assert.notEqual(
  epoch1FirstSig,
  sessionALastSig,
  'new streamEpoch first frame with identical telemetrySeq and layout must not skip redraw'
);

// Distinct history objects must invalidate signature, while background live scope/seq ticks stay static in history view
const historySigA = spectrumFrameSignature({...baseFrame, window: 600, history: historyA, sessionId: 'session-a', streamEpoch: 0, telemetrySeq: 42});
const historySigATick = spectrumFrameSignature({...baseFrame, window: 600, history: historyA, sessionId: 'session-b', streamEpoch: 1, telemetrySeq: 43});
const historySigB = spectrumFrameSignature({...baseFrame, window: 600, history: historyB, sessionId: 'session-b', streamEpoch: 1, telemetrySeq: 43});
assert.equal(historySigA, historySigATick, 'history view signature stays static across live scope/telemetrySeq updates');
assert.notEqual(historySigA, historySigB, 'new history object must invalidate spectrum frame signature');

console.log(`PASS spectrum-field tests (7.1.4 maxDelta=${delta714.toExponential(3)}, 9.1.6 maxDelta=${delta916.toExponential(3)}, partial maxDelta=${deltaPartial.toExponential(3)})`);
