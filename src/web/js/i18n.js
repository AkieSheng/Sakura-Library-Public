/* 轻量本地化运行时（零依赖）。
   读取 window.I18N_MESSAGES[locale]，提供文本查找、占位符插值与 DOM 自动注入。 */
(function () {
  'use strict';

  const STORAGE_KEY = 'sakura_locale';
  const DEFAULT_LOCALE = 'zh-CN';
  const tagVocab = new Map();

  function tagMatchRank(key, entry, needle) {
    const names = [key, entry.zh?.toLowerCase(), entry.en?.toLowerCase()];
    if (names.some((name) => name?.startsWith(needle))) return 0;
    if (names.some((name) => name?.includes(needle))) return 1;
    return entry.aliases?.some((alias) => alias.toLowerCase().includes(needle)) ? 2 : -1;
  }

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
        const key = String(entry.key);
        const { zh, en, aliases, implies, category } = entry;
        if (key) tagVocab.set(key.toLowerCase(), {
          key, zh, en, category: category ?? '',
          aliases: Array.isArray(aliases) ? aliases : [],
          implies: Array.isArray(implies) ? implies : [],
        });
      }
    },

    tagLabel(name) {
      const entry = tagVocab.get(String(name).toLowerCase());
      if (!entry) return name;
      return this.locale.startsWith('en')
        ? entry.en || entry.zh || name
        : entry.zh || entry.en || name;
    },

    tagCategory(name) {
      return tagVocab.get(String(name).toLowerCase())?.category ?? '';
    },

    tagMatches(name, needle) {
      const query = (needle ?? '').trim().toLowerCase();
      if (!query) return true;
      const key = String(name).toLowerCase();
      return tagMatchRank(key, tagVocab.get(key) ?? {}, query) >= 0;
    },

    searchTagVocab(needle, extraNames = [], limit = 16) {
      const query = (needle ?? '').trim().toLowerCase();
      const entries = new Map(tagVocab);
      for (const name of extraNames) {
        const key = name.toLowerCase();
        if (key && !entries.has(key)) entries.set(key, { key: name });
      }

      const matches = [];
      for (const [key, entry] of entries) {
        const rank = query ? tagMatchRank(key, entry, query) : 0;
        if (rank >= 0) matches.push({ entry, rank });
      }
      if (query) matches.sort((a, b) => a.rank - b.rank);

      const english = this.locale.startsWith('en');
      return matches.slice(0, limit).map(({ entry, rank }) => {
        const { key, category = '' } = entry;
        const label = this.tagLabel(key);
        const alias = rank === 2 && entry.aliases.find((name) => (
          name !== label && name.toLowerCase().includes(query)
        ));
        const other = english ? entry.zh : entry.en;
        const sub = alias || (other !== label && other) || '';
        return { key, label, sub, category };
      });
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
