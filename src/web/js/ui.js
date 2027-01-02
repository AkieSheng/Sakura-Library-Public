/* 共享小工具：Toast、尺寸格式化、防抖、DOM 助手。 */
(function () {
  'use strict';

  const t = (key, params) => I18n.t(key, params);
  let tagAutocompleteId = 0;

  function normalizeToastMessage(message) {
    const clean = String(message ?? '').replace(/\s+/g, ' ').trim();
    if (!clean) return '';
    if (/^(?:<!doctype|<html|<head|<body|<div|<script|<!--)/i.test(clean) ||
        /<\/(?:html|body|div|script|head)>/i.test(clean)) {
      return window.I18n ? window.I18n.t('common.requestFailed') : 'Request failed';
    }
    return clean.length > 180 ? clean.slice(0, 179) + '…' : clean;
  }

  function toast(message, kind) {
    const host = document.getElementById('toasts');
    if (!host) return;
    const text = normalizeToastMessage(message);
    if (!text) return;
    while (host.children && host.children.length >= 4 && host.firstChild) {
      host.firstChild.remove();
    }
    const el = document.createElement('div');
    el.className = 'toast ' + (kind || '');
    el.textContent = text;
    host.appendChild(el);
    setTimeout(() => { el.style.transition = 'opacity .35s'; el.style.opacity = '0'; }, 2300);
    setTimeout(() => el.remove(), 2800);
  }

  function fmtSize(bytes) {
    if (!bytes && bytes !== 0) return '—';
    if (bytes < 1024) return bytes + ' B';
    if (bytes < 1024 * 1024) return (bytes / 1024).toFixed(0) + ' KB';
    if (bytes < 1024 * 1024 * 1024) return (bytes / 1024 / 1024).toFixed(1) + ' MB';
    return (bytes / 1024 / 1024 / 1024).toFixed(2) + ' GB';
  }

  function debounce(fn, ms) {
    let timer = null;
    return function (...args) {
      clearTimeout(timer);
      timer = setTimeout(() => fn.apply(this, args), ms);
    };
  }

  function fmtDate(iso) {
    if (!iso) return '—';
    const d = new Date(iso);
    if (isNaN(d)) return '—';
    const pad = (n) => String(n).padStart(2, '0');
    return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}`;
  }

  /** 切分并清理标签，按小写去重，保留首次出现的拼写。 */
  function parseTags(raw, { splitSpace = false, max = 0 } = {}) {
    const seen = new Set();
    const tags = [];
    for (const part of (raw ?? '').split(splitSpace ? /[,，;；\s]+/ : /[,，;；]+/)) {
      const tag = part.trim();
      const key = tag.toLowerCase();
      if (!tag || seen.has(key)) continue;
      seen.add(key);
      tags.push(tag);
    }
    return max > 0 ? tags.slice(0, max) : tags;
  }

  function bindTagAutocomplete(inputEl, {
    hashMode = false, getExtraTags = () => [], getRecentTags = () => [],
    onPick = null, limit = 16, splitSpace = false,
  } = {}) {
    const parent = inputEl.parentElement;
    if (getComputedStyle(parent).position === 'static') parent.classList.add('tag-ac-host');
    const menu = document.createElement('div');
    menu.id = `tag-ac-${++tagAutocompleteId}`;
    menu.className = 'tag-ac-menu is-hidden';
    menu.setAttribute('role', 'listbox');
    parent.appendChild(menu);
    inputEl.setAttribute('role', 'combobox');
    inputEl.setAttribute('aria-autocomplete', 'list');
    inputEl.setAttribute('aria-controls', menu.id);
    inputEl.setAttribute('aria-expanded', 'false');

    const segment = hashMode ? /(?:^|\s)#([^\s,，#]*)$/ : splitSpace ? /([^,，\s]*)$/ : /([^,，]*)$/;
    let active = -1;
    let blurTimer;
    const close = () => {
      menu.classList.add('is-hidden');
      inputEl.setAttribute('aria-expanded', 'false');
      inputEl.removeAttribute('aria-activedescendant');
    };

    const refresh = () => {
      const pos = inputEl.selectionStart ?? inputEl.value.length;
      const before = inputEl.value.slice(0, pos);
      const after = inputEl.value.slice(pos);
      const match = before.match(segment);
      if (!match) return close();
      const needle = match[1].trim();
      const recent = needle ? [] : getRecentTags();
      let matches = I18n.searchTagVocab(needle, [...recent, ...getExtraTags()], recent.length ? Infinity : limit);
      if (recent.length) {
        const byKey = new Map(matches.map((item) => [item.key.toLowerCase(), item]));
        const first = [];
        for (const name of recent) {
          const key = name.toLowerCase();
          if (byKey.has(key)) first.push(byKey.get(key));
          byKey.delete(key);
        }
        matches = [...first, ...byKey.values()].slice(0, limit);
      }

      menu.textContent = '';
      active = -1;
      inputEl.removeAttribute('aria-activedescendant');
      if (!matches.length) return close();
      matches.forEach(({ key, label, sub, category }, index) => {
        const button = document.createElement('button');
        button.type = 'button';
        button.tabIndex = -1;
        button.id = `${menu.id}-${index}`;
        button.className = 'tag-ac-item';
        if (category) button.classList.add(`tag-cat-${category}`);
        button.setAttribute('role', 'option');
        button.setAttribute('aria-selected', 'false');
        button.textContent = label;
        if (sub) {
          const secondary = document.createElement('span');
          secondary.className = 'tag-ac-sub';
          secondary.textContent = sub;
          button.appendChild(secondary);
        }
        button.addEventListener('mousedown', (event) => event.preventDefault());
        button.addEventListener('click', () => {
          const prefix = before.slice(0, match.index);
          if (hashMode) {
            inputEl.value = [prefix.trimEnd(), after.trimStart()].filter(Boolean).join(' ');
            onPick?.(key);
          } else {
            const tags = parseTags(`${prefix}, ${key}`, { splitSpace }).join(', ');
            inputEl.value = tags + ', ' + after.replace(/^[,，;；\s]+/, '');
            inputEl.dispatchEvent(new Event('input', { bubbles: true }));
          }
          close();
        });
        menu.appendChild(button);
      });
      menu.scrollTop = 0;
      menu.classList.remove('is-hidden');
      inputEl.setAttribute('aria-expanded', 'true');
    };

    inputEl.addEventListener('input', (event) => { if (!event.isComposing) refresh(); });
    inputEl.addEventListener('compositionend', refresh);
    inputEl.addEventListener('focus', () => { clearTimeout(blurTimer); refresh(); });
    inputEl.addEventListener('blur', () => { blurTimer = setTimeout(close, 120); });
    inputEl.addEventListener('keydown', (event) => {
      if (event.isComposing) return;
      const { key } = event;
      const move = key === 'ArrowDown' || key === 'ArrowUp';
      if (menu.classList.contains('is-hidden') && move) refresh();
      if (menu.classList.contains('is-hidden') || (!move && key !== 'Enter' && key !== 'Escape')) return;
      if (key !== 'Enter') event.preventDefault();
      if (key === 'Escape') {
        event.stopPropagation();
        close();
      } else if (key === 'Enter') {
        if (active < 0) return;
        event.preventDefault();
        menu.children[active].click();
      } else {
        const items = menu.children;
        const step = key === 'ArrowDown' ? 1 : -1;
        active = active < 0 && step < 0 ? items.length - 1 : (active + step + items.length) % items.length;
        for (let i = 0; i < items.length; i++) {
          items[i].classList.toggle('is-active', i === active);
          items[i].setAttribute('aria-selected', String(i === active));
        }
        inputEl.setAttribute('aria-activedescendant', items[active].id);
        items[active].scrollIntoView({ block: 'nearest' });
      }
    });

    return { close, refresh };
  }

  /**
   * 复制文本，优先使用 Clipboard API。
   * @returns {Promise<boolean>}
   */
  async function copyText(text) {
    try {
      if (navigator.clipboard?.writeText) {
        await navigator.clipboard.writeText(text);
        return true;
      }
    } catch (_) {
      // Clipboard API 不可用时尝试通过文本框复制。
    }

    const input = document.createElement('textarea');
    input.value = text;
    input.readOnly = true;
    input.style.cssText = 'position:fixed;left:-9999px;opacity:0';
    document.body.appendChild(input);
    try {
      input.select();
      return document.execCommand('copy');
    } catch (_) {
      return false;
    } finally {
      input.remove();
    }
  }

  /**
   * 图库与排行榜共用的「渐进式缩略图」：先用小图占位，再换成大图；任何一次失败都不许把
   * 已经显示出来的小图弄丢。
   *
   * 为什么需要它（真实缺陷）：原来的写法是「大图 onload 后 `img.src = big.src`」。
   * 换 src 会让浏览器丢掉当前这张图 —— 如果那次换图请求失败（边缘节点偶发 520/524、
   * 或缓存里躺着一条旧的 404），卡片就从「已经显示出来的小图」变成一个破图，
   * 而受限图片（R18/AI/Coser 与隐藏图）响应是 `no-store`、换图一定走网络，没有缓存兜底。
   * 这就是「图库和排行榜里有些图片缩略图显示失败」的机制。
   *
   * 现在的行为：
   *   1. 小图失败 → 带一个参数重试两次（`?retry=n` 绕开缓存里的旧记录，也不影响正常 URL 的缓存）；
   *   2. 大图探测失败 → 保持小图，什么都不做；
   *   3. 换大图之后如果那次加载失败 → 立刻退回小图；
   *   4. 仍然失败 → 给卡片加上 `card-broken`，界面显示「图片无法显示」而不是一个空洞。
   */
  function thumbImage(item, options) {
    const opts = options || {};
    const small = opts.small || (window.API && API.imageUrl(item, 320));
    const big = Object.prototype.hasOwnProperty.call(opts, 'big')
      ? opts.big
      : null;
    const img = document.createElement('img');
    img.loading = opts.priority === 'high' ? 'eager' : 'lazy';
    if (opts.priority === 'high') img.fetchPriority = 'high';
    img.decoding = 'async';
    img.alt = opts.alt || item.name || '';
    img.classList.add('is-thumb-loading');

    let smallTries = 0;
    let showingSmall = true;

    const markBroken = () => {
      img.classList.remove('is-thumb-loading');
      const card = img.closest('.card');
      if (card) card.classList.add('card-broken');
      if (opts.onBroken) opts.onBroken();
    };

    img.addEventListener('load', () => {
      img.classList.remove('is-thumb-loading');
      const card = img.closest('.card');
      if (card) card.classList.remove('card-broken');
      // 单档紧凑模式下不再发起第二次放大请求，首屏请求数减半、刷新提速一倍以上
      if (!big || !showingSmall || img.dataset.upgraded === '1') return;
      img.dataset.upgraded = '1';
      const probe = new Image();
      probe.decoding = 'async';
      probe.onload = () => {
        img.addEventListener('error', () => { showingSmall = true; img.src = small; }, { once: true });
        showingSmall = false;
        img.src = big;
      };
      probe.onerror = () => { /* 大图拿不到就继续用小图，不打扰使用者 */ };
      probe.src = big;
    });

    img.addEventListener('error', () => {
      if (window.SakuraMedia && SakuraMedia.shouldDecrypt(item)) {
        markBroken();
        return;
      }
      if (big && !showingSmall) return;
      if (smallTries < 2) {
        smallTries += 1;
        let baseUrl = small;
        if (smallTries === 2) {
          const qIdx = small.indexOf('?');
          const path = qIdx >= 0 ? small.slice(0, qIdx) : small;
          const query = qIdx >= 0 ? small.slice(qIdx) : '';
          if (path.endsWith('.webp')) baseUrl = path.replace(/\.webp$/, '.jpg') + query;
        }
        const retryUrl = baseUrl + (baseUrl.indexOf('?') >= 0 ? '&' : '?') + 'retry=' + smallTries;
        setTimeout(() => { img.src = retryUrl; }, 350 * smallTries);
        return;
      }
      markBroken();
    });

    if (window.SakuraMedia && SakuraMedia.shouldDecrypt(item)) {
      SakuraMedia.resolveUrl(item, opts.width || 320).then((blobUrl) => {
        if (blobUrl) img.src = blobUrl;
        else markBroken();
      }).catch(markBroken);
      return img;
    }
    img.src = small;
    return img;
  }

  /**
   * Material Design 3 Expressive 径向水波纹（Radial Ripple）：
   * 仅作用于主要按钮、页签与磁贴；遵循 prefers-reduced-motion，零外部依赖。
   */
  function initRipple() {
    if (window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches) return;
    const SEL = '.btn, .tab, .nav-item, .atab, .hero-topbar-item, .user-center-item, .tag-chip, .icon-btn, .hub-subtab, .seg-btn, .settings-seed-btn, .settings-lang-btn, .user-stat-card';
    document.addEventListener('pointerdown', (event) => {
      if (event.button !== 0) return;
      const host = event.target && event.target.closest ? event.target.closest(SEL) : null;
      if (!host || host.disabled) return;
      const r = host.getBoundingClientRect();
      if (!(r.width > 0 && r.height > 0)) return;
      const size = Math.max(r.width, r.height) * 1.15;
      const wave = document.createElement('span');
      wave.className = 'md-ripple-wave';
      wave.style.width = size + 'px';
      wave.style.height = size + 'px';
      wave.style.left = (event.clientX - r.left - size / 2) + 'px';
      wave.style.top = (event.clientY - r.top - size / 2) + 'px';
      host.appendChild(wave);
      wave.addEventListener('animationend', () => wave.remove(), { once: true });
      setTimeout(() => wave.remove(), 600);
    }, { passive: true });
  }

  /**
   * M3 Monet 动态主题色点（樱花粉 / 薰衣草 / 晴空蓝 / 抹茶青）：
   * 静默切换整站 accent 色系（不弹 Toast），浅色/深色模式下色点自动适配亮度，桌面顶栏可见。
   */
  function initMonetSeeds() {
    const SEEDS = ['sakura', 'lavender', 'cobalt', 'sage'];
    const apply = (seed) => {
      const valid = SEEDS.includes(seed) ? seed : 'sakura';
      document.documentElement.dataset.seed = valid;
      try { localStorage.setItem('m3_seed', valid); } catch (_) {}
      document.querySelectorAll('.m3-seed-dot').forEach((btn) => {
        const active = btn.dataset.seed === valid;
        btn.classList.toggle('is-active', active);
        btn.setAttribute('aria-pressed', active ? 'true' : 'false');
      });
      document.querySelectorAll('#settingsSeeds .settings-seed-btn').forEach((btn) => {
        btn.classList.toggle('is-active', btn.dataset.seed === valid);
      });
    };
    applySeedFn = apply;

    const saved = (() => { try { return localStorage.getItem('m3_seed') || 'sakura'; } catch (_) { return 'sakura'; } })();
    document.documentElement.dataset.seed = saved;

    const mount = () => {
      apply(saved);
    };

    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', mount);
    else mount();
  }

  /**
   * 滑动 3 页窗口分页 + 快速跳页输入框（图库 / 排行榜 / 社区共用）：
   * 例如共 10 页，当前第 1 页显示 [1][2][3]；点第 2 页后窗口右移显示 [2][3][4]；
   * 尾部不足 3 页时停在最后 3 页（如 [8][9][10]）。输入框支持输入数字回车或点跳转直达。
   */
  function renderPager(host, { page, pageCount, onPage }) {
    if (!host) return;
    host.textContent = '';
    const total = Math.max(1, Number(pageCount) || 1);
    const current = Math.max(1, Math.min(total, Number(page) || 1));
    if (total <= 1) return;

    const go = (target) => {
      const next = Math.max(1, Math.min(total, Math.floor(Number(target) || 1)));
      if (next !== current) onPage(next);
    };

    const mkBtn = (label, target, opts = {}) => {
      const btn = document.createElement('button');
      btn.type = 'button';
      btn.textContent = label;
      if (opts.aria) btn.setAttribute('aria-label', opts.aria);
      if (opts.active) {
        btn.classList.add('is-active');
        btn.setAttribute('aria-current', 'page');
      }
      if (opts.disabled) btn.disabled = true;
      if (!opts.disabled && !opts.active) btn.addEventListener('click', () => go(target));
      host.appendChild(btn);
    };

    mkBtn('‹', current - 1, { disabled: current <= 1, aria: t('common.prevPage') });

    const winSize = Math.min(3, total);
    const start = Math.max(1, Math.min(current, total - winSize + 1));
    for (let p = start; p < start + winSize; p++) {
      mkBtn(String(p), p, { active: p === current, aria: t('pager.pageNumber', { page: p }) });
    }

    const jump = document.createElement('form');
    jump.className = 'pager-jump';
    jump.setAttribute('aria-label', t('pager.jumpLabel'));
    const input = document.createElement('input');
    input.type = 'number';
    input.min = '1';
    input.max = String(total);
    input.inputMode = 'numeric';
    input.placeholder = `1~${total}`;
    input.setAttribute('aria-label', t('pager.pageInput', { total }));
    const goBtn = document.createElement('button');
    goBtn.type = 'submit';
    goBtn.className = 'pager-go';
    goBtn.textContent = t('pager.go');
    jump.append(input, goBtn);
    jump.addEventListener('submit', (event) => {
      event.preventDefault();
      const raw = parseInt(input.value, 10);
      if (!Number.isFinite(raw) || raw < 1 || raw > total) {
        toast(t('pager.invalidPage', { total }), 'err');
        input.focus();
        return;
      }
      go(raw);
    });
    host.appendChild(jump);

    const info = document.createElement('span');
    info.className = 'pager-total';
    info.textContent = t('pager.totalPages', { total });
    host.appendChild(info);

    mkBtn('›', current + 1, { disabled: current >= total, aria: t('common.nextPage') });
  }

  const customSelectControllers = new WeakMap();
  let selectGlobalBound = false;

  function closeAllCustomSelects(exceptWrap = null) {
    document.querySelectorAll('.m3-select.is-open').forEach((other) => {
      if (other === exceptWrap) return;
      const ctrl = customSelectControllers.get(other);
      if (ctrl) ctrl.close();
      else {
        other.classList.remove('is-open', 'is-align-right', 'is-drop-up');
        const m = other.querySelector('.m3-select-menu');
        if (m) m.classList.add('is-hidden');
        const trig = other.querySelector('.m3-select-trigger');
        if (trig) trig.setAttribute('aria-expanded', 'false');
      }
    });
  }

  function bindGlobalSelectHandlers() {
    if (selectGlobalBound) return;
    selectGlobalBound = true;
    document.addEventListener('click', (e) => {
      const target = e.target;
      document.querySelectorAll('.m3-select.is-open').forEach((wrap) => {
        if (!target || !wrap.contains(target)) {
          customSelectControllers.get(wrap)?.close();
        }
      });
    });
    document.addEventListener('keydown', (e) => {
      if (e.key !== 'Escape') return;
      const openWrap = document.querySelector('.m3-select.is-open');
      if (!openWrap) return;
      const ctrl = customSelectControllers.get(openWrap);
      if (ctrl) {
        e.preventDefault();
        e.stopPropagation();
        if (typeof e.stopImmediatePropagation === 'function') e.stopImmediatePropagation();
        ctrl.close();
        ctrl.trigger.focus();
      }
    });
    window.addEventListener?.('i18n:changed', () => {
      document.querySelectorAll('.m3-select').forEach((wrap) => {
        customSelectControllers.get(wrap)?.sync();
      });
    });
  }

  /**
   * M3 Expressive 自绘下拉菜单：
   * 保留原生 <select>（含 id、value、selectedOptions 与 change 事件，保证既有脚本与无障碍兼容），
   * 视觉替换为圆角悬浮菜单，自动同步隐藏态、禁用态、语言切换与程序化 value 写入。
   */
  function enhanceSelect(select) {
    if (!select || !select.parentNode || select.dataset.m3Enhanced === '1' || select.dataset.m3Native === '1') return;
    select.dataset.m3Enhanced = '1';
    select.classList.add('sr-only');
    select.tabIndex = -1;
    bindGlobalSelectHandlers();

    const wrap = document.createElement('div');
    wrap.className = 'm3-select';
    if (select.id) wrap.dataset.selectId = select.id;
    if (select.classList.contains('autotag-folder-select')) wrap.classList.add('m3-select-folder');

    const trigger = document.createElement('button');
    trigger.type = 'button';
    trigger.className = 'm3-select-trigger';
    trigger.setAttribute('aria-haspopup', 'listbox');
    trigger.setAttribute('aria-expanded', 'false');

    const label = document.createElement('span');
    label.className = 'm3-select-label';
    const caret = document.createElement('span');
    caret.className = 'm3-select-caret';
    caret.setAttribute('aria-hidden', 'true');
    caret.innerHTML = '<svg viewBox="0 0 24 24" width="18" height="18" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><polyline points="6 9 12 15 18 9"/></svg>';
    trigger.append(label, caret);

    const menu = document.createElement('div');
    menu.className = 'm3-select-menu is-hidden';
    menu.setAttribute('role', 'listbox');

    const sync = () => {
      const hidden = select.classList.contains('is-hidden') || !!select.hidden;
      wrap.classList.toggle('is-hidden', hidden);
      if (hidden && wrap.classList.contains('is-open')) close();
      const disabled = !!select.disabled;
      trigger.disabled = disabled;
      wrap.classList.toggle('is-disabled', disabled);
      const ariaLabel = select.getAttribute('aria-label');
      if (ariaLabel) {
        trigger.setAttribute('aria-label', ariaLabel);
        menu.setAttribute('aria-label', ariaLabel);
      }

      const opts = Array.from(select.options || []);
      const opt = opts[select.selectedIndex] || opts.find((o) => o.value === select.value) || opts[0];
      label.textContent = opt ? opt.textContent : '';
      menu.textContent = '';
      opts.forEach((o) => {
        const selected = o === opt || o.value === select.value;
        const item = document.createElement('button');
        item.type = 'button';
        item.className = 'm3-select-option' + (selected ? ' is-selected' : '');
        item.setAttribute('role', 'option');
        item.setAttribute('aria-selected', selected ? 'true' : 'false');
        item.disabled = !!o.disabled;
        const text = document.createElement('span');
        text.className = 'm3-select-option-text';
        text.textContent = o.textContent;
        const mark = document.createElement('span');
        mark.className = 'm3-select-check';
        mark.setAttribute('aria-hidden', 'true');
        item.append(text, mark);
        item.addEventListener('click', (e) => {
          e.stopPropagation();
          close();
          if (select.value !== o.value) {
            select.value = o.value;
            select.dispatchEvent(new Event('change', { bubbles: true }));
          }
          sync();
        });
        menu.appendChild(item);
      });
    };

    const positionMenu = () => {
      wrap.classList.remove('is-align-right', 'is-drop-up');
      if (!wrap.getBoundingClientRect || !menu.getBoundingClientRect) return;
      const rect = wrap.getBoundingClientRect();
      const menuRect = menu.getBoundingClientRect();
      const vw = window.innerWidth || document.documentElement?.clientWidth || 1280;
      const vh = window.innerHeight || document.documentElement?.clientHeight || 800;
      const sheet = wrap.closest ? wrap.closest('.sidebar') : null;
      const bounds = sheet && sheet.getBoundingClientRect
        ? sheet.getBoundingClientRect()
        : { left: 8, right: vw - 8, top: 8, bottom: vh - 8 };
      if (menuRect.right > bounds.right - 4 && rect.right - menuRect.width >= bounds.left) {
        wrap.classList.add('is-align-right');
      }
      const spaceBelow = bounds.bottom - rect.bottom;
      const spaceAbove = rect.top - bounds.top;
      if (menuRect.height > spaceBelow - 8 && spaceAbove > spaceBelow) {
        wrap.classList.add('is-drop-up');
      }
    };

    const close = () => {
      wrap.classList.remove('is-open', 'is-align-right', 'is-drop-up');
      menu.classList.add('is-hidden');
      trigger.setAttribute('aria-expanded', 'false');
    };
    const open = () => {
      if (select.disabled) return;
      closeAllCustomSelects(wrap);
      sync();
      wrap.classList.add('is-open');
      menu.classList.remove('is-hidden');
      trigger.setAttribute('aria-expanded', 'true');
      positionMenu();
      const cur = menu.querySelector('.is-selected');
      if (cur && cur.scrollIntoView) cur.scrollIntoView({ block: 'nearest' });
    };

    customSelectControllers.set(wrap, { close, sync, trigger });

    trigger.addEventListener('click', (e) => {
      e.stopPropagation();
      if (wrap.classList.contains('is-open')) close();
      else open();
    });
    trigger.addEventListener('keydown', (e) => {
      if (e.key === 'ArrowDown' || e.key === 'ArrowUp') {
        e.preventDefault();
        if (!wrap.classList.contains('is-open')) open();
        const items = Array.from(menu.querySelectorAll('.m3-select-option:not([disabled])'));
        if (!items.length) return;
        const curIdx = items.findIndex((it) => it.classList.contains('is-selected'));
        const nextIdx = e.key === 'ArrowDown'
          ? Math.min(items.length - 1, curIdx + 1)
          : Math.max(0, (curIdx < 0 ? items.length : curIdx) - 1);
        items[nextIdx]?.focus();
      }
    });
    menu.addEventListener('keydown', (e) => {
      if (e.key !== 'ArrowDown' && e.key !== 'ArrowUp' && e.key !== 'Home' && e.key !== 'End') return;
      const items = Array.from(menu.querySelectorAll('.m3-select-option:not([disabled])'));
      if (!items.length) return;
      e.preventDefault();
      const idx = items.indexOf(document.activeElement);
      let next = 0;
      if (e.key === 'ArrowDown') next = Math.min(items.length - 1, idx + 1);
      else if (e.key === 'ArrowUp') next = Math.max(0, idx - 1);
      else if (e.key === 'End') next = items.length - 1;
      items[next]?.focus();
    });

    select.addEventListener('change', sync);
    if (typeof MutationObserver === 'function') {
      const mo = new MutationObserver(sync);
      mo.observe(select, { childList: true, subtree: true, attributes: true, attributeFilter: ['class', 'hidden', 'disabled', 'aria-label'] });
    }
    // 拦截脚本直接写入 select.value / select.selectedIndex（例如清除筛选时不会派发 change 事件）
    const proto = typeof HTMLSelectElement === 'function' ? HTMLSelectElement.prototype : null;
    for (const prop of ['value', 'selectedIndex']) {
      const desc = proto ? Object.getOwnPropertyDescriptor(proto, prop) : null;
      if (desc && desc.get && desc.set) {
        Object.defineProperty(select, prop, {
          configurable: true,
          get() { return desc.get.call(this); },
          set(v) {
            desc.set.call(this, v);
            sync();
          },
        });
      }
    }

    wrap.append(trigger, menu);
    select.parentNode.insertBefore(wrap, select.nextSibling);
    sync();
  }

  function initCustomSelects() {
    bindGlobalSelectHandlers();
    const run = () => {
      document.querySelectorAll('select').forEach(enhanceSelect);
    };
    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', run);
    else run();
  }

  /**
   * 禁止全站图片拖拽与非输入区元素拖拽；输入框与文本域保持原生选中/编辑体验。
   */
  function initAntiDrag() {
    document.addEventListener('dragstart', (event) => {
      const target = event.target;
      if (!target || !target.closest) { event.preventDefault(); return; }
      if (target.closest('input, textarea, [contenteditable="true"]')) return;
      event.preventDefault();
    });
  }

  function syncModalScroll() {
    const anyModal = Array.from(document.querySelectorAll('.auth-modal, #lightbox, #siteLockOverlay'))
      .some((el) => !el.classList.contains('is-hidden'));
    const drawerOpen = document.body.classList.contains('nav-drawer-open') || document.body.classList.contains('sidebar-open');
    document.body.style.overflow = (anyModal || drawerOpen) ? 'hidden' : '';
  }

  function initGlobalModalEsc() {
    const closable = [
      ['folderLockAdminModal', 'folderLockAdminClose'],
      ['folderUnlockModal', 'folderUnlockClose'],
      ['authModal', 'authClose'],
      ['uploadModal', 'uploadClose'],
      ['deleteSuggestModal', 'deleteSuggestClose'],
      ['tagSuggestModal', 'tagSuggestClose'],
      ['directTagModal', 'directTagClose'],
      ['reviewRulesModal', 'reviewRulesLater'],
      ['adminUploadModal', 'adminUploadClose'],
      ['ratingPanel', 'ratingClose'],
      ['moderationModal', 'moderationClose'],
      ['reviewPermissionModal', 'reviewPermissionClose'],
    ];
    document.addEventListener('keydown', (event) => {
      if (event.key !== 'Escape') return;
      for (const [modalId, closeId] of closable) {
        const modal = document.getElementById(modalId);
        if (modal && !modal.classList.contains('is-hidden')) {
          document.getElementById(closeId)?.click();
          syncModalScroll();
          return;
        }
      }
    });
  }

  /**
   * 区分触摸与键盘输入模态：触摸交互时标记 is-touch-nav，键盘导航时恢复 is-keyboard-nav，
   * 配合样式表在移动端隐藏按钮聚焦框，同时保留桌面与外接键盘的无障碍焦点提示。
   */
  function initInputModality() {
    const root = document.documentElement;
    if (!root || !root.classList) return;
    const markTouch = () => {
      root.classList.add('is-touch-nav');
      root.classList.remove('is-keyboard-nav');
    };
    document.addEventListener('touchstart', markTouch, { passive: true, capture: true });
    document.addEventListener('pointerdown', (event) => {
      if (event.pointerType === 'touch') markTouch();
    }, { passive: true, capture: true });
    document.addEventListener('keydown', (event) => {
      if (event.key === 'Tab' || event.key === 'ArrowUp' || event.key === 'ArrowDown' ||
          event.key === 'ArrowLeft' || event.key === 'ArrowRight') {
        root.classList.add('is-keyboard-nav');
        root.classList.remove('is-touch-nav');
      }
    }, { passive: true, capture: true });
  }

  /** 卡片缩略图宽度：单档极速 WebP（窄屏 240px / 桌面 320px）。 */
  function cardThumbWidth() {
    return (window.innerWidth || 1280) <= 640 ? 240 : 320;
  }

  /** 统一绑定点击与键盘确认（Enter / Space）。 */
  function bindActivate(el, onActivate) {
    if (!el || typeof onActivate !== 'function') return el;
    el.addEventListener('click', onActivate);
    el.addEventListener('keydown', (event) => {
      if (event.key === 'Enter' || event.key === ' ') {
        event.preventDefault();
        onActivate(event);
      }
    });
    return el;
  }

  /** 图库与排行榜共用的图片卡片骨架。 */
  function createImageCard(item, opts = {}) {
    const fig = document.createElement('figure');
    fig.className = opts.className || 'card';
    fig.style.aspectRatio = '1 / 1';
    if (opts.withDatasetId && item?.id) fig.dataset.id = item.id;
    fig.tabIndex = 0;
    fig.setAttribute('role', 'button');
    if (opts.ariaLabel) fig.setAttribute('aria-label', opts.ariaLabel);

    const w = opts.width || cardThumbWidth();
    const img = thumbImage(item, {
      small: window.API ? API.imageUrl(item, w) : '',
      width: w,
      big: null,
      priority: opts.priority || 'low',
    });
    fig.appendChild(img);

    if (typeof opts.onOpen === 'function') {
      bindActivate(fig, (event) => {
        if (event) event.preventDefault();
        opts.onOpen(item, event);
      });
    }
    return fig;
  }

  let applySeedFn = null;
  initInputModality();
  initRipple();
  initMonetSeeds();
  initCustomSelects();
  initAntiDrag();
  initGlobalModalEsc();

  window.UI = {
    toast, fmtSize, debounce, fmtDate, parseTags, bindTagAutocomplete, copyText, thumbImage, renderPager, enhanceSelect, syncModalScroll,
    cardThumbWidth, bindActivate, createImageCard,
    applySeed: (seed) => { if (applySeedFn) applySeedFn(seed); },
  };
})();
