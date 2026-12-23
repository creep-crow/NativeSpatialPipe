import assert from 'node:assert/strict';
import fs from 'node:fs';

const styleCss = fs.readFileSync(new URL('./style.css', import.meta.url), 'utf8');
const configCss = fs.readFileSync(new URL('./configuration.css', import.meta.url), 'utf8');

function extractTokens(block) {
  const tokens = {};
  for (const match of block.matchAll(/(--[a-z0-9-]+)\s*:\s*([^;}]+)/gi)) {
    tokens[match[1]] = match[2].trim();
  }
  return tokens;
}

function parseHex(hex) {
  const clean = hex.trim().replace(/^#/, '');
  assert.match(clean, /^[0-9a-f]{6}$/i, `Expected 6-digit hex color, got ${hex}`);
  return [
    parseInt(clean.slice(0, 2), 16),
    parseInt(clean.slice(2, 4), 16),
    parseInt(clean.slice(4, 6), 16),
  ];
}

function parseRgba(value) {
  const match = value.match(/rgba?\(\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*(?:,\s*([0-9.]+)\s*)?\)/i);
  assert.ok(match, `Expected rgba() color, got ${value}`);
  return [Number(match[1]), Number(match[2]), Number(match[3]), match[4] === undefined ? 1 : Number(match[4])];
}

function compositeRgba(fgRgba, bgHex) {
  const [fr, fg, fb, a] = parseRgba(fgRgba);
  const [br, bg, bb] = parseHex(bgHex);
  return [
    Math.round(fr * a + br * (1 - a)),
    Math.round(fg * a + bg * (1 - a)),
    Math.round(fb * a + bb * (1 - a)),
  ];
}

function relativeLuminance([r, g, b]) {
  const linear = [r, g, b].map((channel) => {
    const s = channel / 255;
    return s <= 0.03928 ? s / 12.92 : ((s + 0.055) / 1.055) ** 2.4;
  });
  return 0.2126 * linear[0] + 0.7152 * linear[1] + 0.0722 * linear[2];
}

function contrastRatio(rgbA, rgbB) {
  const l1 = relativeLuminance(rgbA);
  const l2 = relativeLuminance(rgbB);
  return (Math.max(l1, l2) + 0.05) / (Math.min(l1, l2) + 0.05);
}

// 1. Parse :root tokens and prefers-contrast:more overrides
const rootMatch = styleCss.match(/:root\s*\{([^}]+)\}/);
assert.ok(rootMatch, 'style.css must define :root tokens');
const baseTokens = extractTokens(rootMatch[1]);

for (const name of ['--text-muted', '--text-on-active', '--border-control', '--border-control-active', '--surface-scrim', '--accent', '--clip-text', '--clip-border', '--clip-surface', '--clip-badge-bg', '--meter-peak', '--meter-peak-clip', '--meter-zero-line']) {
  assert.ok(baseTokens[name], `Missing :root token ${name}`);
}

const moreMatch = styleCss.match(/@media\s*\(\s*prefers-contrast\s*:\s*more\s*\)\s*\{\s*:root\s*\{([^}]+)\}/);
assert.ok(moreMatch, 'style.css must define @media(prefers-contrast:more) :root overrides');
const highContrastTokens = { ...baseTokens, ...extractTokens(moreMatch[1]) };

const forcedMatch = styleCss.match(/@media\s*\(\s*forced-colors\s*:\s*active\s*\)\s*\{([\s\S]*?)\n\}/);
assert.ok(forcedMatch, 'style.css must define @media(forced-colors:active) rules');
assert.ok(forcedMatch[1].includes('ButtonBorder'), 'forced-colors rule must reference ButtonBorder');
assert.ok(forcedMatch[1].includes('Highlight'), 'forced-colors rule must reference Highlight');
assert.ok(forcedMatch[1].includes('.channel.clipped'), 'forced-colors rule must cover .channel.clipped');
assert.ok(forcedMatch[1].includes('.meter-peak'), 'forced-colors rule must cover .meter-peak');

// 2. WCAG 2.2 SC 1.4.3 (Level AA >= 4.5:1) for base text tokens
const textSurfaces = ['#0b1015', '#0b1217', '#0c151b', '#0c161b', '#10171c', '#111a20', '#111e23', '#131d23', '#14242a', '#15252c', '#162229', '#172126'];
for (const surface of textSurfaces) {
  const ratio = contrastRatio(parseHex(baseTokens['--text-muted']), parseHex(surface));
  assert.ok(ratio >= 4.5, `--text-muted (${baseTokens['--text-muted']}) on ${surface} = ${ratio.toFixed(2)}:1 < 4.5:1`);
}

for (const canvasBg of ['#15252c', '#0c151b']) {
  const scrimBg = compositeRgba(baseTokens['--surface-scrim'], canvasBg);
  const ratio = contrastRatio(parseHex(baseTokens['--text-muted']), scrimBg);
  assert.ok(ratio >= 4.5, `--text-muted over --surface-scrim on ${canvasBg} = ${ratio.toFixed(2)}:1 < 4.5:1`);
}

for (const activeBg of ['#24443f', '#25433d']) {
  const ratio = contrastRatio(parseHex(baseTokens['--text-on-active']), parseHex(activeBg));
  assert.ok(ratio >= 4.5, `--text-on-active (${baseTokens['--text-on-active']}) on ${activeBg} = ${ratio.toFixed(2)}:1 < 4.5:1`);
}

const clipTextSurfaces = ['#111a20', '#131d23', '#162229', baseTokens['--clip-surface'], baseTokens['--clip-badge-bg']];
for (const surface of clipTextSurfaces) {
  const ratio = contrastRatio(parseHex(baseTokens['--clip-text']), parseHex(surface));
  assert.ok(ratio >= 4.5, `--clip-text (${baseTokens['--clip-text']}) on ${surface} = ${ratio.toFixed(2)}:1 < 4.5:1`);
}

// 3. WCAG 2.2 SC 1.4.11 (Level AA >= 3.0:1) for interactive control borders
const borderSurfaces = ['#0b1015', '#0c161b', '#0c171c', '#0f1a20', '#10171c', '#111a20', '#111e23', '#131d23', '#14242a', '#162229', '#172126', '#172b30'];
for (const surface of borderSurfaces) {
  const ratio = contrastRatio(parseHex(baseTokens['--border-control']), parseHex(surface));
  assert.ok(ratio >= 3.0, `--border-control (${baseTokens['--border-control']}) vs ${surface} = ${ratio.toFixed(2)}:1 < 3.0:1`);
}

for (const surface of ['#24443f', '#25433d', '#0b1015', '#0b1217', '#111a20']) {
  const ratio = contrastRatio(parseHex(baseTokens['--border-control-active']), parseHex(surface));
  assert.ok(ratio >= 3.0, `--border-control-active (${baseTokens['--border-control-active']}) vs ${surface} = ${ratio.toFixed(2)}:1 < 3.0:1`);
}

const clipBorderSurfaces = ['#111a20', '#162229', baseTokens['--clip-surface'], baseTokens['--clip-badge-bg']];
for (const surface of clipBorderSurfaces) {
  const ratio = contrastRatio(parseHex(baseTokens['--clip-border']), parseHex(surface));
  assert.ok(ratio >= 3.0, `--clip-border (${baseTokens['--clip-border']}) vs ${surface} = ${ratio.toFixed(2)}:1 < 3.0:1`);
}

// 4. WCAG 2.2 SC 1.4.6 (Level AAA >= 7.0:1) under prefers-contrast: more
for (const surface of textSurfaces) {
  const ratio = contrastRatio(parseHex(highContrastTokens['--text-muted']), parseHex(surface));
  assert.ok(ratio >= 7.0, `prefers-contrast:more --text-muted on ${surface} = ${ratio.toFixed(2)}:1 < 7.0:1`);
}

for (const surface of borderSurfaces) {
  const ratio = contrastRatio(parseHex(highContrastTokens['--border-control']), parseHex(surface));
  assert.ok(ratio >= 7.0, `prefers-contrast:more --border-control vs ${surface} = ${ratio.toFixed(2)}:1 < 7.0:1`);
}

for (const activeBg of ['#24443f', '#25433d']) {
  const textRatio = contrastRatio(parseHex(highContrastTokens['--text-on-active']), parseHex(activeBg));
  assert.ok(textRatio >= 7.0, `prefers-contrast:more --text-on-active on ${activeBg} = ${textRatio.toFixed(2)}:1 < 7.0:1`);
  const borderRatio = contrastRatio(parseHex(highContrastTokens['--border-control-active']), parseHex(activeBg));
  assert.ok(borderRatio >= 7.0, `prefers-contrast:more --border-control-active vs ${activeBg} = ${borderRatio.toFixed(2)}:1 < 7.0:1`);
}

for (const surface of clipTextSurfaces) {
  const ratio = contrastRatio(parseHex(highContrastTokens['--clip-text']), parseHex(surface));
  assert.ok(ratio >= 7.0, `prefers-contrast:more --clip-text on ${surface} = ${ratio.toFixed(2)}:1 < 7.0:1`);
}

for (const surface of clipBorderSurfaces) {
  const ratio = contrastRatio(parseHex(highContrastTokens['--clip-border']), parseHex(surface));
  assert.ok(ratio >= 7.0, `prefers-contrast:more --clip-border vs ${surface} = ${ratio.toFixed(2)}:1 < 7.0:1`);
}

// 5. Ensure shared tokens are wired into style.css and configuration.css and old failing rules are removed
assert.ok(!styleCss.includes('nav small{font-size:11px;opacity:.6'), 'nav small must not dim with opacity:.6');
assert.ok(styleCss.includes('nav button.active small{color:var(--text-on-active)}'), 'active nav small must use --text-on-active');
assert.ok(configCss.includes('border:1px solid var(--border-control)'), 'configuration.css must use --border-control');
assert.ok(!configCss.includes('#39545c'), 'configuration.css must not keep failing #39545c border');

console.log('PASS contrast tokens meet WCAG 2.2 AA (4.5:1 text, 3.0:1 borders), AAA prefers-contrast:more (>=7.0:1), and forced-colors rules');
