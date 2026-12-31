/* 显示范围：四个可重叠的类别（全年龄 / R18 / AI / Coser），改完立刻重取列表。
   服务端才是判据的来源 —— 这里只是把服务端的当前值渲染出来，并在保存后把新值同步回界面。

   设置存在两个地方，面板按**当前身份**选一个，不自己合并：
   * 有管理会话（站长）→ 管理侧 `/api/admin/rating`，范围存在 admin.json 上；
   * 只有普通账号会话 → 用户侧 `/api/user/rating`，范围存在账号上。
   为什么必须分成两条：管理会话不是普通账号，用户侧那条路对站长永远 401 ——
   原先面板把四个开关摆给他、点保存却报「请先登录」，等于这个功能对站长根本不存在。

   普通账号需先用邀请码解锁 R18 与 Coser（`locked === true` 时显示填码入口）。
   解锁与「打开哪几档」是两件事，服务端也分开判。站长不填码：那是给站外访客的内容闸门。 */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const t = (key, params) => (window.I18n ? window.I18n.t(key, params) : key);
  const toast = (m, k) => UI.toast(m, k);

  /** 开关顺序由服务端的 Rating.SwitchableTags 决定；本地这份只是首屏兜底。 */
  const FALLBACK = ['all_ages', 'R18', 'AI', 'Coser'];
  const GATED_FALLBACK = ['R18', 'Coser'];

  let switchable = FALLBACK.slice();
  let gated = new Set(GATED_FALLBACK);
  let selected = new Set();
  /** 这次面板读的是站长那一份。它决定走哪个端点、以及那句说明怎么写。 */
  let asAdmin = false;
  /** 站长的范围还没设置过：服务端按全开处理，界面要说清楚，免得他以为范围被谁改过。 */
  let adminDefaulted = false;
  /** 未解锁：服务端判定的结果，前端不自己推断。 */
  let locked = false;

  function label(tag) {
    if (tag === 'all_ages' || tag === 'default') return t('rating.generalLabel');
    if (tag === 'cos' || tag === 'Coser') return t('rating.cosLabel');
    return tag;
  }

  function summary() {
    return switchable.filter((tag) => selected.has(tag)).map(label).join(' + ') || label('all_ages');
  }

  /**
   * 该问哪个端点：有管理会话就走管理侧（站长要的是「按我自己设的那一份看」，与
   * 服务端 `Router::resolve_rating` 的「管理会话优先」同一条规则）；否则走用户侧。
   * 两边必须一致，否则面板显示的范围与实际生效的不是一回事。
   */
  function adminOnly() {
    return !!(window.Auth && Auth.isAdmin);
  }

  /** 把当前选择渲染进弹层。任何时候都以 selected 为准，不做增量猜测。 */
  function render() {
    const host = $('ratingOptions');
    if (!host) return;
    host.textContent = '';

    const lockBox = $('ratingLocked');
    if (lockBox) lockBox.classList.toggle('is-hidden', !locked);
    host.classList.toggle('is-hidden', false);
    const saveBox = $('ratingSave');
    if (saveBox) saveBox.classList.toggle('is-hidden', false);

    const rows = switchable;
    for (const tag of rows) {
      const id = 'ratingOpt-' + tag;
      const row = document.createElement('label');
      row.className = 'rating-row';

      const box = document.createElement('input');
      box.type = 'checkbox';
      box.id = id;
      box.dataset.tag = tag;
      box.disabled = locked && gated.has(tag);
      box.checked = !box.disabled && selected.has(tag);

      const text = document.createElement('span');
      text.textContent = label(tag) + (box.disabled ? t('rating.gatedSuffix') : '');

      row.appendChild(box);
      row.appendChild(text);
      host.appendChild(row);
    }

    const summaryText = t('userCenter.ratingPrefix', { summary: summary() });
    for (const sid of ['ratingModalSummary', 'upRatingSummary']) {
      const el = $(sid);
      if (el) el.textContent = summaryText;
    }

    // 两套会话同时在线时，面板显示当前生效的站长设置。
    const note = $('ratingUnrestricted');
    if (note) {
      note.classList.toggle('is-hidden', !asAdmin);
      note.textContent = asAdmin
        ? t(adminDefaulted ? 'rating.adminScopeDefaultHint' : 'rating.adminScopeHint')
        : '';
    }
  }

  /** 从服务端取一次真值。登录状态变化后必须调它，否则界面会停在上一个账号的设置上。 */
  async function refresh() {
    if (!window.Auth || (!Auth.authenticated && !Auth.isAdmin)) {
      selected = new Set();
      asAdmin = false;
      adminDefaulted = false;
      locked = false;
      render();
      return;
    }
    asAdmin = adminOnly();
    try {
      const data = asAdmin ? await API.adminRating() : await API.rating();
      switchable = (data.switchable && data.switchable.length ? data.switchable : FALLBACK).slice();
      gated = new Set(Array.isArray(data.gated) && data.gated.length ? data.gated : GATED_FALLBACK);
      selected = new Set(data.selected || []);
      adminDefaulted = data.defaulted === true;
      // locked 只认服务端：前端自己按 ratingTags 是否为空来猜，会把"解锁了但一档都没开"误判成未解锁
      locked = data.locked === true;
    } catch (err) {
      toast(err.message || t('rating.loadFailed'), 'err');
      return;
    }
    render();
  }

  /** 提交邀请码。成功后重新拉一次真值，绝不本地假装已解锁。 */
  async function unlock() {
    const input = $('unlockCode');
    const btn = $('unlockSubmit');
    const code = input ? input.value.trim() : '';
    if (!code) {
      toast(t('rating.inviteCodeRequired'), 'err');
      if (input) input.focus();
      return;
    }
    if (btn) btn.disabled = true;
    try {
      await API.unlockRating(code);
      if (input) input.value = '';
      await refresh();
      toast(t('rating.unlockSuccess'), 'ok');
    } catch (err) {
      toast(err.message || t('rating.unlockFailed'), 'err');
    } finally {
      if (btn) btn.disabled = false;
    }
  }

  function readChecked() {
    const host = $('ratingOptions');
    if (!host) return [];
    return Array.from(host.querySelectorAll('input[type=checkbox]'))
      .filter((b) => b.checked && !b.disabled)
      .map((b) => b.dataset.tag);
  }

  async function save() {
    const tags = readChecked();
    if (tags.length === 0) {
      toast(t('rating.selectAtLeastOne'), 'err');
      return;
    }
    const btn = $('ratingSave');
    if (btn) btn.disabled = true;
    try {
      // 存哪儿由身份决定，与 refresh 同一条判据：站长那份存 admin.json，普通账号存 users.json
      const res = asAdmin ? await API.saveAdminRating(tags) : await API.saveRating(tags);
      selected = new Set(res.ratingTags || tags);
      adminDefaulted = false;
      render();
      if (window.Auth && Auth.setRatingTags) Auth.setRatingTags(res.ratingTags || tags);
      close();
      toast(t('rating.saveSuccess'), 'ok');
      // 状态同步：范围一变，随机图与图库的可见集合就变了，让两个视图各自重取
      document.dispatchEvent(new CustomEvent('library:changed', { detail: { reason: 'rating' } }));
    } catch (err) {
      toast(err.message || t('rating.saveFailed'), 'err');
    } finally {
      if (btn) btn.disabled = false;
    }
  }

  function open() {
    // 站长也要能开这张面板：他的范围存 admin.json，不需要普通账号
    if (!window.Auth || (!Auth.authenticated && !Auth.isAdmin)) {
      if (window.Auth) Auth.requireLogin(t('rating.loginRequired'), null);
      return;
    }
    refresh();
    const panel = $('ratingPanel');
    if (panel) panel.classList.remove('is-hidden');
    UI.syncModalScroll();
  }

  function close() {
    const panel = $('ratingPanel');
    if (panel) panel.classList.add('is-hidden');
    UI.syncModalScroll();
  }

  document.addEventListener('DOMContentLoaded', () => {
    const closeBtn = $('ratingClose');
    if (closeBtn) closeBtn.addEventListener('click', close);
    const backdrop = $('ratingBackdrop');
    if (backdrop) backdrop.addEventListener('click', close);
    const saveBtn = $('ratingSave');
    if (saveBtn) saveBtn.addEventListener('click', save);
    const unlockBtn = $('unlockSubmit');
    if (unlockBtn) unlockBtn.addEventListener('click', unlock);
    // 回车等于点解锁：填码是一次性动作，不该逼用户回去找按钮
    const codeInput = $('unlockCode');
    if (codeInput) {
      codeInput.addEventListener('keydown', (event) => {
        if (event.key === 'Enter') { event.preventDefault(); unlock(); }
      });
    }

    // 身份变了（登录 / 退出 / 管理端登录）就重新取一次：这份设置是账号级的，不能跨账号沿用
    document.addEventListener('user:changed', () => { refresh(); });
    render();
  });

  window.Rating = {
    open,
    close,
    refresh,
    get selected() { return switchable.filter((t) => selected.has(t)); },
    /** 界面上用来解释「为什么有些图看不到」的一句话。 */
    summary,
  };
})();
