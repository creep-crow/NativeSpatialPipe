import assert from 'node:assert/strict';
import {existsSync, readFileSync, readdirSync} from 'node:fs';
import {fileURLToPath} from 'node:url';
import {join} from 'node:path';
import {messages} from './i18n-messages.js';
import {t, hasMessage, localize, normalizeLanguage, setLanguage, getLanguage} from './i18n.js';

// 1. Language normalization
assert.equal(normalizeLanguage('zh'), 'zh');
assert.equal(normalizeLanguage('zh-CN'), 'zh');
for (const value of ['en', 'en-US', 'fr', '', null, undefined]) {
  assert.equal(normalizeLanguage(value), 'en');
}

// 2. Catalog parity (keys and placeholders) between en and zh
const enKeys = Object.keys(messages.en).sort();
const zhKeys = Object.keys(messages.zh).sort();
assert.deepEqual(enKeys, zhKeys, 'en and zh catalogs must have identical keys');
assert.ok(enKeys.length >= 200, `Expected comprehensive message catalog, got ${enKeys.length}`);

function extractPlaceholders(template) {
  const names = new Set();
  for (const match of template.matchAll(/\{([a-zA-Z0-9_]+)(?:,\s*plural,[^}]+(?:\{[^}]*\}[^}]*)+)?\}/g)) {
    names.add(match[1]);
  }
  return [...names].sort();
}

for (const key of enKeys) {
  const enVal = messages.en[key];
  const zhVal = messages.zh[key];
  assert.equal(typeof enVal, 'string', `${key} (en) must be string`);
  assert.equal(typeof zhVal, 'string', `${key} (zh) must be string`);
  assert.ok(enVal.length > 0, `${key} (en) must be non-empty`);
  assert.ok(zhVal.length > 0, `${key} (zh) must be non-empty`);
  assert.deepEqual(
    extractPlaceholders(enVal),
    extractPlaceholders(zhVal),
    `Placeholder mismatch for key ${key}`,
  );
  assert.equal(hasMessage(key), true);
}
assert.equal(hasMessage('nonexistent.key'), false);

// 3. Plural formatting and parameterized templates
assert.equal(t('app.channel.caption', {count: 1}, 'en'), '1 channel · Fixed color scale');
assert.equal(t('app.channel.caption', {count: 12}, 'en'), '12 channels · Fixed color scale');
assert.equal(t('app.channel.caption', {count: 12}, 'zh'), '12 声道 · 固定色标');
assert.ok(t('app.channel.historyCoverage', {percent: '100.00', seconds: 1}, 'en').includes('1 second'));
assert.ok(t('app.channel.historyCoverage', {percent: '100.00', seconds: 2}, 'en').includes('2 seconds'));
assert.equal(t('config.runtime.layoutValue', {layout: '7.1.4', count: 1}, 'en'), '7.1.4 · 1 channel');
assert.equal(t('config.runtime.layoutValue', {layout: '7.1.4', count: 12}, 'en'), '7.1.4 · 12 channels');

// 4. Keyed template rendering across EN and ZH
assert.equal(t('config.brandTitle', {}, 'en'), 'Configuration and status');
assert.equal(t('config.brandTitle', {}, 'zh'), '配置与状态');
assert.equal(t('config.field.slotDeviceChannel', {slot: 3}, 'en'), 'Output slot 3 device output channel');
assert.equal(t('config.route.outputItem', {channel: 'C', number: 2}, 'en'), 'C → Channel 2');
assert.equal(t('config.route.outputItem', {channel: 'C', number: 2}, 'zh'), 'C → 第 2 路');
assert.equal(t('config.note.wasapiPeriod', {}, 'en'), 'Range: 128–1920 frames. Default: 480.');
assert.equal(t('app.object.identity', {slot: 3, generation: 7}, 'en'), 'Slot 3 / Generation 7');
assert.equal(t('app.object.identity', {slot: 3, generation: 7}, 'zh'), '槽位 3 / 代次 7');
assert.equal(t('app.channel.tooltip', {channel: 'FL'}, 'en'), 'Select FL channel');
assert.equal(t('app.channel.tooltip', {channel: 'FL'}, 'zh'), '选择 FL 声道');
assert.equal(
  t('app.error.capabilitiesFailed', {}, 'en'),
  'Unable to read capabilities; check the service and CORS configuration',
);
assert.equal(
  t('config.error.bootstrapHost', {error: 'Failed to fetch'}, 'en'),
  'Unable to connect to Web API Host: Failed to fetch. Open this page using the Web address from FSA.',
);
assert.equal(
  t('config.result.liveApplied', {}, 'en'),
  'Applied live to the active session (0 dropped frames).',
);

// Route preview separator and whitespace check
const enPreview = t('config.route.preview', {
  order: 'L → R',
  output: [
    t('config.route.outputItem', {channel: 'L', number: 1}, 'en'),
    t('config.route.outputItem', {channel: 'R', number: 2}, 'en'),
  ].join(t('config.route.separator', {}, 'en')),
}, 'en');
assert.equal(enPreview, 'Channel order: L → R\nDevice output: L → Channel 1 | R → Channel 2');

const zhPreview = t('config.route.preview', {
  order: 'L → R',
  output: [
    t('config.route.outputItem', {channel: 'L', number: 1}, 'zh'),
    t('config.route.outputItem', {channel: 'R', number: 2}, 'zh'),
  ].join(t('config.route.separator', {}, 'zh')),
}, 'zh');
assert.equal(zhPreview, '声道排列：L → R\n设备输出：L → 第 1 路 ｜ R → 第 2 路');

// Chinese unknown-session revision status must not have duplicate middle dot
assert.equal(t('config.sync.runningUnknown', {}, 'zh'), '会话运行中 · 当前会话修订未知');
assert.ok(!t('config.sync.runningUnknown', {}, 'zh').includes('· ·'));

// Per-channel peak/clip latch labels (#58)
assert.equal(t('app.channel.clipSummary', {count: 1}, 'en'), '1 clipped');
assert.equal(t('app.channel.clipSummary', {count: 1}, 'zh'), '1 路削波');
assert.equal(t('app.channel.resetClip', {}, 'en'), 'Reset clip');
assert.equal(t('app.channel.resetClip', {}, 'zh'), '清除削波');
assert.equal(t('app.inspector.peakHold', {}, 'en'), 'Peak hold');
assert.equal(t('app.inspector.peakHold', {}, 'zh'), '峰值保持');
assert.equal(t('app.inspector.clippingStatus', {}, 'en'), 'Clipping');
assert.equal(t('app.inspector.clippingStatus', {}, 'zh'), '削波状态');
assert.equal(t('app.inspector.clippingOver', {}, 'en'), 'Over 0 dBFS');
assert.equal(t('app.inspector.clippingOver', {}, 'zh'), '超过 0 dBFS');
assert.equal(t('app.inspector.clippingOk', {}, 'en'), 'OK');
assert.equal(t('app.inspector.clippingOk', {}, 'zh'), '正常');
assert.equal(t('app.inspector.clipSnapshots', {}, 'en'), 'Clipped snapshots');
assert.equal(t('app.inspector.clipSnapshots', {}, 'zh'), '削波快照');
assert.equal(t('common.unavailable', {}, 'en'), 'Unavailable');
assert.equal(t('common.unavailable', {}, 'zh'), '不可用');

// Parameterized DSP preset switcher templates across EN and ZH
assert.equal(t('config.preset.optionLive', {name: 'Daytime 7.1.4'}, 'en'), 'Daytime 7.1.4 (Live DSP · 0 dropouts)');
assert.equal(t('config.preset.optionLive', {name: 'Daytime 7.1.4'}, 'zh'), 'Daytime 7.1.4（实时 DSP · 0 丢帧）');
assert.equal(t('config.preset.optionRestart', {name: 'Studio Headphone'}, 'en'), 'Studio Headphone (Requires session restart)');
assert.equal(t('config.preset.optionRestart', {name: 'Studio Headphone'}, 'zh'), 'Studio Headphone（需重启会话）');
assert.equal(t('config.preset.abToggleTarget', {name: 'Late-Night Limiter'}, 'en'), 'A/B Toggle (Late-Night Limiter)');
assert.equal(t('config.preset.abToggleTarget', {name: 'Late-Night Limiter'}, 'zh'), 'A/B 切换 (Late-Night Limiter)');
assert.equal(t('config.preset.loadFailed', {error: 'HTTP 500'}, 'en'), 'Failed to load presets: HTTP 500');
assert.equal(t('config.preset.loadFailed', {error: 'HTTP 500'}, 'zh'), '预设列表读取失败：HTTP 500');
assert.equal(
  t('config.preset.liveFailed', {error: 'NoDspPipelineAvailable'}, 'en'),
  'Preset saved to playback.json, but live DSP reload failed: NoDspPipelineAvailable.',
);
assert.equal(
  t('config.preset.liveFailed', {error: 'NoDspPipelineAvailable'}, 'zh'),
  '预设已保存至 playback.json，但实时 DSP 应用失败：NoDspPipelineAvailable。',
);

// Bounded backoff, paused state, manual retry, and offline guidance labels (#59)
assert.equal(t('app.liveBar.retryNow', {}, 'en'), 'Retry now');
assert.equal(t('app.liveBar.retryNow', {}, 'zh'), '立即重试');
assert.equal(t('app.liveBar.stopRetrying', {}, 'en'), 'Stop retrying');
assert.equal(t('app.liveBar.stopRetrying', {}, 'zh'), '停止重连');
assert.equal(
  t('app.liveBar.retryingDetail', {error: 'Service disconnected', attempt: 2, max: 5}, 'en'),
  'Service disconnected · Retrying (2 / 5)',
);
assert.equal(
  t('app.liveBar.retryingDetail', {error: '服务已断开', attempt: 2, max: 5}, 'zh'),
  '服务已断开 · 正在重试 (2 / 5)',
);
assert.equal(
  t('app.liveBar.countdownDetail', {error: 'Service disconnected', seconds: 4, attempt: 3, max: 5}, 'en'),
  'Service disconnected · Retrying in 4s (3 / 5)',
);
assert.equal(
  t('app.liveBar.countdownDetail', {error: '服务已断开', seconds: 4, attempt: 3, max: 5}, 'zh'),
  '服务已断开 · 重试倒计时 4s (3 / 5)',
);
assert.equal(
  t('app.liveBar.pausedDetail', {error: 'Service disconnected', max: 5}, 'en'),
  'Service disconnected · Auto-retry paused (tried 5)',
);
assert.equal(
  t('app.liveBar.pausedDetail', {error: '服务已断开', max: 5}, 'zh'),
  '服务已断开 · 已暂停自动重试 (已尝试 5 次)',
);
assert.equal(t('app.offline.title', {}, 'en'), 'Waiting for live telemetry');
assert.equal(t('app.offline.title', {}, 'zh'), '等待实时遥测');
assert.equal(t('config.runtime.hostOffline', {}, 'en'), 'Web API Host offline');
assert.equal(t('config.runtime.hostOffline', {}, 'zh'), 'Web API Host 离线');
assert.equal(t('config.offline.retryConnection', {}, 'en'), 'Retry connection');
assert.equal(t('config.offline.retryConnection', {}, 'zh'), '重试连接');
assert.ok(
  t('config.err.WriteAuthorizationRequired', {}, 'en').includes('FSA')
    && !t('config.err.WriteAuthorizationRequired', {}, 'en').includes('WriteAuthorizationRequired'),
  'EN WriteAuthorizationRequired guidance must be plain-language and reference FSA',
);
assert.ok(
  t('config.err.WriteAuthorizationRequired', {}, 'zh').includes('FSA')
    && !t('config.err.WriteAuthorizationRequired', {}, 'zh').includes('WriteAuthorizationRequired'),
  'ZH WriteAuthorizationRequired guidance must be plain-language and reference FSA',
);

// Calibration dB / ms unit controls and live readouts across EN and ZH
assert.equal(t('config.field.masterDb', {}, 'en'), 'Master volume (dB, 0 = unity, -inf = mute)');
assert.equal(t('config.field.masterDb', {}, 'zh'), '主音量（dB，0 为原值，-inf 为静音）');
assert.equal(t('config.table.trimDb', {}, 'en'), 'Trim (dB)');
assert.equal(t('config.table.trimDb', {}, 'zh'), 'Trim（dB）');
assert.equal(t('config.table.delayMs', {}, 'en'), 'Delay (ms)');
assert.equal(t('config.table.delayMs', {}, 'zh'), '延迟（ms）');
assert.equal(t('config.unit.readoutLinear', {value: '0.5'}, 'en'), '≈ 0.5× linear');
assert.equal(t('config.unit.readoutLinear', {value: '0.5'}, 'zh'), '≈ 0.5× 线性');
assert.equal(t('config.unit.readoutFrames', {frames: 1}, 'en'), '1 frame');
assert.equal(t('config.unit.readoutFrames', {frames: 48}, 'en'), '48 frames');
assert.equal(t('config.unit.readoutFrames', {frames: 48}, 'zh'), '48 帧');
assert.equal(t('config.unit.readoutMs', {value: '1'}, 'en'), '1 ms');
assert.equal(t('config.unit.readoutMs', {value: '1'}, 'zh'), '1 ms');

// 5. Active language switching via setLanguage/getLanguage
const previousLanguage = getLanguage();
setLanguage('zh');
assert.equal(getLanguage(), 'zh');
assert.equal(t('config.brandTitle'), '配置与状态');
setLanguage('en');
assert.equal(getLanguage(), 'en');
assert.equal(t('config.brandTitle'), 'Configuration and status');
setLanguage(previousLanguage);

// 6. DOM localize() binding check
const makeNode = (attrs = {}) => ({
  attrs: {...attrs},
  textContent: '',
  getAttribute(name) { return this.attrs[name] ?? null; },
  setAttribute(name, value) { this.attrs[name] = String(value); },
  hasAttribute(name) { return Object.hasOwn(this.attrs, name); },
  closest(selector) {
    if (selector.includes('[data-i18n-preserve]') && this.hasAttribute('data-i18n-preserve')) return this;
    return null;
  },
  querySelectorAll() { return []; },
});

const textNode = makeNode({'data-i18n': 'app.channel.caption', 'data-i18n-params': '{"count":12}'});
const attrNode = makeNode({'data-i18n-attr': 'title:app.action.resetTitle;aria-label:app.navModesAria'});
const preservedNode = makeNode({'data-i18n': 'config.brandTitle', 'data-i18n-preserve': ''});
preservedNode.textContent = 'asio:{1234} 48000 7.1.4';
const root = {
  querySelectorAll(selector) {
    if (selector === '[data-i18n]') return [textNode, preservedNode];
    if (selector === '[data-i18n-attr]') return [attrNode];
    return [];
  },
};
localize(root, 'en');
assert.equal(textNode.textContent, '12 channels · Fixed color scale');
assert.equal(attrNode.attrs.title, 'Press R or 0 while the canvas is focused to reset the view');
assert.equal(attrNode.attrs['aria-label'], 'Visualization mode');
assert.equal(preservedNode.textContent, 'asio:{1234} 48000 7.1.4');

// 7. Single language authority and removal of MutationObserver / regex fallback
for (const name of ['index.html', 'configuration.html']) {
  const html = readFileSync(new URL(name, import.meta.url), 'utf8');
  assert.ok(html.indexOf('/ui-language.js') < html.indexOf('<body'), `${name} must load /ui-language.js before <body>`);
  assert.ok(html.includes('data-ui-language="pending"'), `${name} must declare data-ui-language="pending"`);
}

const i18nSource = readFileSync(new URL('./i18n.js', import.meta.url), 'utf8');
assert.ok(!i18nSource.includes("fetch('/api/web/bootstrap'"), 'Language is supplied before the body, not fetched after rendering');
assert.ok(!i18nSource.includes('MutationObserver'), 'i18n.js must not use MutationObserver DOM rewriting');
assert.ok(!i18nSource.includes('\\u3400-\\u9fff'), 'i18n.js must not use CJK regex chunk replacement');
assert.equal(existsSync(new URL('./i18n-en.js', import.meta.url)), false, 'Legacy i18n-en.js must be removed');

// 8. Static audit: every t('key'), data-i18n, and data-i18n-attr key exists in both catalogs,
//    and no hardcoded CJK remains in runtime JS modules outside i18n-messages.js.
const directory = fileURLToPath(new URL('.', import.meta.url));
const missingKeys = new Set();
const strayCjk = [];
let keyRefs = 0;

for (const name of readdirSync(directory)) {
  if (name.startsWith('test-') || name === 'i18n-messages.js') continue;
  if (!name.endsWith('.js') && !name.endsWith('.html')) continue;
  const source = readFileSync(join(directory, name), 'utf8');
  if (name.endsWith('.js')) {
    for (const match of source.matchAll(/\bt\(\s*['"]([a-zA-Z0-9._-]+)['"]/g)) {
      keyRefs++;
      const key = match[1];
      if (!Object.hasOwn(messages.en, key) || !Object.hasOwn(messages.zh, key)) {
        missingKeys.add(`${name}:${key}`);
      }
    }
    if (/[\u3400-\u9fff]/.test(source)) {
      strayCjk.push(name);
    }
  } else if (name.endsWith('.html')) {
    for (const match of source.matchAll(/data-i18n="([^"]+)"/g)) {
      keyRefs++;
      const key = match[1];
      if (!Object.hasOwn(messages.en, key) || !Object.hasOwn(messages.zh, key)) {
        missingKeys.add(`${name}:${key}`);
      }
    }
    for (const match of source.matchAll(/data-i18n-attr="([^"]+)"/g)) {
      for (const pair of match[1].split(';')) {
        const idx = pair.indexOf(':');
        if (idx <= 0) continue;
        keyRefs++;
        const key = pair.slice(idx + 1).trim();
        if (!Object.hasOwn(messages.en, key) || !Object.hasOwn(messages.zh, key)) {
          missingKeys.add(`${name}:${key}`);
        }
      }
    }
  }
}

assert.deepEqual([...missingKeys], [], 'Found undefined i18n keys in frontend sources');
assert.deepEqual(strayCjk, [], 'Found hardcoded CJK characters in runtime JS files');
assert.ok(keyRefs >= 200, `Expected >=200 keyed references, scanned ${keyRefs}`);

console.log(`PASS keyed i18n: ${enKeys.length} paired keys, ${keyRefs} references, plural & placeholder parity verified`);
