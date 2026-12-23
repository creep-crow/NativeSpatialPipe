import {messages} from './i18n-messages.js';

// The host receives FSA's resolved language. There is one language authority;
// no browser preference, saved override, or language-selector UI is used.
let language = 'en';

export function normalizeLanguage(value) {
  const lower = typeof value === 'string' ? value.toLowerCase() : '';
  return lower === 'zh' || lower.startsWith('zh-') ? 'zh' : 'en';
}

export function getLanguage() {
  return language;
}

export function setLanguage(value) {
  language = normalizeLanguage(value);
  return language;
}

export function hasMessage(key) {
  return typeof key === 'string' && Object.hasOwn(messages.en, key);
}

const pluralPattern = /\{([a-zA-Z0-9_]+),\s*plural,\s*one\s*\{([^{}]*)\}\s*other\s*\{([^{}]*)\}\}/g;
const paramPattern = /\{([a-zA-Z0-9_]+)\}/g;

function formatTemplate(template, params = {}) {
  const expanded = template.replace(pluralPattern, (_, name, one, other) => {
    const raw = params?.[name];
    const numeric = Number(raw);
    const chosen = numeric === 1 ? one : other;
    return chosen.replaceAll('#', raw == null ? '' : String(raw));
  });
  return expanded.replace(paramPattern, (match, name) => {
    if (!params || !Object.hasOwn(params, name)) return match;
    const value = params[name];
    return value == null ? '' : String(value);
  });
}

export function t(key, params = {}, locale = language) {
  const catalog = messages[normalizeLanguage(locale)] ?? messages.en;
  const template = Object.hasOwn(catalog, key)
    ? catalog[key]
    : Object.hasOwn(messages.en, key)
      ? messages.en[key]
      : String(key ?? '');
  return formatTemplate(template, params);
}

const skipSelector = 'script,style,[data-i18n-preserve]';

function isPreserved(element) {
  return Boolean(element?.closest?.(skipSelector));
}

export function localize(root = document, locale = language) {
  if (!root || typeof root.querySelectorAll !== 'function') return;
  const resolvedLocale = normalizeLanguage(locale);
  const title = root.querySelector?.('title[data-i18n]');
  const titleKey = title?.dataset?.i18n ?? title?.getAttribute?.('data-i18n');
  if (titleKey && globalThis.document) {
    document.title = t(titleKey, {}, resolvedLocale);
  }
  for (const element of root.querySelectorAll('[data-i18n]')) {
    if (element.tagName === 'TITLE' || isPreserved(element)) continue;
    const key = element.dataset?.i18n ?? element.getAttribute?.('data-i18n');
    if (!key) continue;
    let params = {};
    const rawParams = element.dataset?.i18nParams ?? element.getAttribute?.('data-i18n-params');
    if (rawParams) {
      try { params = JSON.parse(rawParams); } catch {}
    }
    element.textContent = t(key, params, resolvedLocale);
  }
  for (const element of root.querySelectorAll('[data-i18n-attr]')) {
    if (isPreserved(element)) continue;
    const spec = element.dataset?.i18nAttr ?? element.getAttribute?.('data-i18n-attr');
    if (!spec) continue;
    for (const pair of spec.split(';')) {
      const trimmed = pair.trim();
      if (!trimmed) continue;
      const sep = trimmed.indexOf(':');
      if (sep <= 0) continue;
      const attr = trimmed.slice(0, sep).trim();
      const key = trimmed.slice(sep + 1).trim();
      if (attr && key) element.setAttribute(attr, t(key, {}, resolvedLocale));
    }
  }
}

export async function initializeLocalization() {
  // Non-browser contract fixtures exercise modules without a full DOM.
  if (!globalThis.document?.documentElement) return;
  // Parser-blocking host script sets this before body parsing. The resolved
  // value stays fixed for this host; pages never poll or select a language.
  language = normalizeLanguage(document.documentElement.lang);
  document.documentElement.lang = language === 'zh' ? 'zh-CN' : 'en';
  localize(document, language);
  document.documentElement.dataset.uiLanguage = 'ready';
}

export const uiReady = initializeLocalization();
