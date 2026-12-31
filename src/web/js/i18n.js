/* 轻量本地化运行时（零依赖）。
   读取 window.I18N_MESSAGES[locale]，提供文本查找、占位符插值与 DOM 自动注入。 */
(function () {
  'use strict';

  const STORAGE_KEY = 'sakura_locale';
  const DEFAULT_LOCALE = 'zh-CN';
  let tagVocab = new Map();

  function resolveKey(dict, key) {
    if (!dict || !key) return undefined;
    const parts = key.split('.');
    let cur = dict;
    for (let i = 0; i < parts.length; i += 1) {
      if (cur == null || typeof cur !== 'object') return undefined;
      cur = cur[parts[i]];
    }
    return typeof cur === 'string' ? cur : undefined;
  }

  function format(text, params) {
    if (!params) return text;
    return text.replace(/\{(\w+)\}/g, (match, name) => (
      Object.prototype.hasOwnProperty.call(params, name) ? String(params[name]) : match
    ));
  }

  function initialLocale() {
    const messages = window.I18N_MESSAGES || {};
    try {
      const fromUrl = new URLSearchParams(window.location.search).get('lang');
      if (fromUrl && messages[fromUrl]) return fromUrl;
    } catch (_) { /* 忽略非浏览器环境 */ }
    try {
      const saved = localStorage.getItem(STORAGE_KEY);
      if (saved && messages[saved]) return saved;
    } catch (_) { /* 隐私模式下忽略存储读取 */ }
    return DEFAULT_LOCALE;
  }

  const I18n = {
    locale: initialLocale(),

    setTagVocab(entries) {
      tagVocab.clear();
      if (!Array.isArray(entries)) return;
      for (const entry of entries) {
        if (!entry || entry.key == null) continue;
        const { key, zh, en, category } = entry;
        const normalizedKey = String(key).toLowerCase();
        if (normalizedKey) tagVocab.set(normalizedKey, { key, zh, en, category });
      }
    },

    tagLabel(name) {
      const entry = tagVocab.get(String(name).toLowerCase());
      if (!entry) return name;
      return this.locale.startsWith('en')
        ? entry.en || entry.zh || name
        : entry.zh || entry.en || name;
    },

    has(key, locale) {
      const messages = window.I18N_MESSAGES || {};
      const lang = locale || this.locale;
      return resolveKey(messages[lang], key) !== undefined;
    },

    t(key, params) {
      const messages = window.I18N_MESSAGES || {};
      const raw = resolveKey(messages[this.locale], key)
        ?? resolveKey(messages[DEFAULT_LOCALE], key)
        ?? key;
      return format(raw, params);
    },

    applyDom(root) {
      const scope = root || document;
      scope.querySelectorAll('[data-i18n]').forEach((el) => {
        el.textContent = this.t(el.getAttribute('data-i18n'));
      });
      scope.querySelectorAll('[data-i18n-placeholder]').forEach((el) => {
        el.setAttribute('placeholder', this.t(el.getAttribute('data-i18n-placeholder')));
      });
      scope.querySelectorAll('[data-i18n-title]').forEach((el) => {
        el.setAttribute('title', this.t(el.getAttribute('data-i18n-title')));
      });
      scope.querySelectorAll('[data-i18n-aria-label]').forEach((el) => {
        el.setAttribute('aria-label', this.t(el.getAttribute('data-i18n-aria-label')));
      });
    },

    setLocale(locale) {
      const messages = window.I18N_MESSAGES || {};
      if (!messages[locale]) return false;
      this.locale = locale;
      document.documentElement.lang = locale;
      try { localStorage.setItem(STORAGE_KEY, locale); } catch (_) { /* 隐私模式下忽略 */ }
      this.applyDom(document);
      window.dispatchEvent(new CustomEvent('i18n:changed', { detail: { locale } }));
      return true;
    },
  };

  window.I18n = I18n;
  document.documentElement.lang = I18n.locale;

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', () => I18n.applyDom(document));
  } else {
    I18n.applyDom(document);
  }
})();
