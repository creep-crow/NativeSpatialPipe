export const SPECTRUM_POINT_COUNT = 1300;
const GOLDEN_ANGLE = 2.39996;

export const SPECTRUM_POINTS = new Float32Array(SPECTRUM_POINT_COUNT * 3);
for (let i = 0; i < SPECTRUM_POINT_COUNT; i++) {
  const y = 1 - 2 * (i + 0.5) / SPECTRUM_POINT_COUNT;
  const r = Math.sqrt(1 - y * y);
  const a = i * GOLDEN_ANGLE;
  const offset = i * 3;
  SPECTRUM_POINTS[offset] = Math.sin(a) * r;
  SPECTRUM_POINTS[offset + 1] = y;
  SPECTRUM_POINTS[offset + 2] = Math.cos(a) * r;
}

export function spectrumLayoutSignature(layout) {
  if (!layout) return '';
  const parts = [layout.routeId ?? '', layout.layoutRevision ?? ''];
  const channels = layout.channels || [];
  for (let i = 0; i < channels.length; i++) {
    const channel = channels[i];
    if (!channel?.direction || channel.channelId === 'LFE') continue;
    parts.push(`${channel.channelId}:${channel.direction[0]},${channel.direction[1]},${channel.direction[2]}`);
  }
  return parts.join('|');
}

function buildSpectrumField(layout, signature) {
  const directions = (layout?.channels || []).filter(c => c?.direction && c.channelId !== 'LFE');
  const directionCount = directions.length;
  const channelIds = new Array(directionCount);
  const channelIndex = new Map();
  const weights = new Float32Array(SPECTRUM_POINT_COUNT * directionCount);

  for (let d = 0; d < directionCount; d++) {
    const channel = directions[d];
    channelIds[d] = channel.channelId;
    if (!channelIndex.has(channel.channelId)) {
      channelIndex.set(channel.channelId, d);
    }
  }

  for (let i = 0; i < SPECTRUM_POINT_COUNT; i++) {
    const pOffset = i * 3;
    const px = SPECTRUM_POINTS[pOffset];
    const py = SPECTRUM_POINTS[pOffset + 1];
    const pz = SPECTRUM_POINTS[pOffset + 2];
    const wOffset = i * directionCount;
    for (let d = 0; d < directionCount; d++) {
      const dir = directions[d].direction;
      const dot = px * dir[0] + py * dir[1] + pz * dir[2];
      weights[wOffset + d] = Math.exp(10 * (dot - 1));
    }
  }

  return {
    signature,
    points: SPECTRUM_POINTS,
    count: SPECTRUM_POINT_COUNT,
    directions,
    directionCount,
    channelIds,
    channelIndex,
    weights,
    values: new Float64Array(directionCount),
    present: new Uint8Array(directionCount),
    activeIndices: new Uint16Array(directionCount),
    activeValues: new Float64Array(directionCount),
  };
}

export function createSpectrumFieldCache() {
  let cached = null;
  return {
    get(layout) {
      const signature = spectrumLayoutSignature(layout);
      if (cached && cached.signature === signature) {
        return cached;
      }
      cached = buildSpectrumField(layout, signature);
      return cached;
    },
    clear() {
      cached = null;
    },
  };
}

const defaultCache = createSpectrumFieldCache();

export function getSpectrumField(layout) {
  return defaultCache.get(layout);
}

export function evaluateSpectrumField(field, channels, outDb = new Float64Array(field.count)) {
  const {
    count,
    directionCount,
    channelIndex,
    weights,
    values,
    present,
    activeIndices,
    activeValues,
  } = field;

  if (directionCount === 0 || !channels?.length) {
    outDb.fill(-60);
    return outDb;
  }

  present.fill(0);
  for (let i = 0; i < channels.length; i++) {
    const channel = channels[i];
    const d = channelIndex.get(channel?.channelId);
    if (d === undefined || present[d]) continue;
    const meanSquare = channel.meter?.meanSquare;
    if (meanSquare != null) {
      present[d] = 1;
      values[d] = meanSquare;
    } else {
      present[d] = 2;
    }
  }

  let activeCount = 0;
  for (let d = 0; d < directionCount; d++) {
    if (present[d] === 1) {
      activeIndices[activeCount] = d;
      activeValues[activeCount] = values[d];
      activeCount++;
    }
  }

  if (activeCount === 0) {
    outDb.fill(-60);
    return outDb;
  }

  if (activeCount === directionCount) {
    for (let i = 0; i < count; i++) {
      const base = i * directionCount;
      let sum = 0;
      let weight = 0;
      for (let d = 0; d < directionCount; d++) {
        const k = weights[base + d];
        sum += k * activeValues[d];
        weight += k;
      }
      outDb[i] = sum > 0 ? 10 * Math.log10(sum / Math.max(weight, 1e-9)) : -60;
    }
  } else {
    for (let i = 0; i < count; i++) {
      const base = i * directionCount;
      let sum = 0;
      let weight = 0;
      for (let j = 0; j < activeCount; j++) {
        const k = weights[base + activeIndices[j]];
        sum += k * activeValues[j];
        weight += k;
      }
      outDb[i] = sum > 0 ? 10 * Math.log10(sum / Math.max(weight, 1e-9)) : -60;
    }
  }

  return outDb;
}

const historyIds = new WeakMap();
let nextHistoryId = 1;

function historyToken(history) {
  if (!history || typeof history !== 'object') return history ? String(history) : '';
  let id = historyIds.get(history);
  if (!id) {
    id = nextHistoryId++;
    historyIds.set(history, id);
  }
  return String(id);
}

export function spectrumFrameSignature({
  mode,
  width,
  height,
  dpr,
  yaw,
  tilt,
  zoom,
  selected,
  window,
  history,
  layoutOk,
  layoutSignature,
  routeId,
  sessionId,
  streamEpoch,
  telemetrySeq,
}) {
  const activeHistory = Boolean(window && history);
  const liveToken = activeHistory
    ? ''
    : JSON.stringify([routeId ?? '', sessionId ?? '', streamEpoch ?? '', telemetrySeq ?? '']);
  return [
    mode ?? '',
    width ?? 0,
    height ?? 0,
    dpr ?? 1,
    yaw ?? 0,
    tilt ?? 0,
    zoom ?? 1,
    selected ?? '',
    window ?? 0,
    historyToken(history),
    layoutOk ? 1 : 0,
    layoutSignature ?? '',
    liveToken,
  ].join('|');
}
