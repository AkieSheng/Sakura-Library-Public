/* 账号侧小中心：浏览历史 + 我的投稿/审核进度。
   浏览历史只保存图片 id 和时间到当前浏览器；打开历史时必须重新向服务端取卡片，
   这样当前账号的隐藏目录/分级设置仍然是最终判据。 */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const t = (key, params) => I18n.t(key, params);
  const EMAIL_BIND_STORE_KEY = 'sakura_email_bind_flow_v1';
  const emailBindFlow = {
    userId: '', challengeId: '', email: '', code: '', verifyAddress: '', mailtoUrl: '',
    expiresAt: 0, verified: false, polling: false, confirming: false, timer: null,
  };

  function saveEmailBindFlow() {
    try {
      const uid = userId();
      if (!uid || !emailBindFlow.challengeId) {
        sessionStorage.removeItem(EMAIL_BIND_STORE_KEY);
        return;
      }
      sessionStorage.setItem(EMAIL_BIND_STORE_KEY, JSON.stringify({
        userId: uid,
        challengeId: emailBindFlow.challengeId,
        email: emailBindFlow.email,
        code: emailBindFlow.code,
        verifyAddress: emailBindFlow.verifyAddress,
        mailtoUrl: emailBindFlow.mailtoUrl,
        expiresAt: emailBindFlow.expiresAt,
      }));
    } catch (_) {}
  }

  function restoreEmailBindFlow() {
    if (emailBindFlow.challengeId) return;
    try {
      const raw = sessionStorage.getItem(EMAIL_BIND_STORE_KEY);
      if (!raw) return;
      const saved = JSON.parse(raw);
      const uid = userId();
      if (!saved || !uid || saved.userId !== uid || !saved.challengeId || Date.now() >= Number(saved.expiresAt || 0)) {
        sessionStorage.removeItem(EMAIL_BIND_STORE_KEY);
        return;
      }
      emailBindFlow.userId = uid;
      emailBindFlow.challengeId = saved.challengeId;
      emailBindFlow.email = saved.email || '';
      emailBindFlow.code = saved.code || '';
      emailBindFlow.verifyAddress = saved.verifyAddress || '';
      emailBindFlow.mailtoUrl = saved.mailtoUrl || '';
      emailBindFlow.expiresAt = Number(saved.expiresAt || 0);
      emailBindFlow.verified = false;
      const input = $('profileEmailInput');
      if (input && emailBindFlow.email) input.value = emailBindFlow.email;
      if ($('profileEmailAddr')) $('profileEmailAddr').textContent = emailBindFlow.verifyAddress;
      if ($('profileEmailCode')) $('profileEmailCode').textContent = emailBindFlow.code || '—';
      if ($('profileEmailMailto')) $('profileEmailMailto').href = emailBindFlow.mailtoUrl || `mailto:${emailBindFlow.verifyAddress}`;
      setEmailVerifyStatus('is-waiting', 'email.waitingStatus');
      $('profileEmailBox')?.classList.remove('is-hidden');
    } catch (_) {}
  }

  function stopEmailBindPoll() {
    if (emailBindFlow.timer) { clearInterval(emailBindFlow.timer); emailBindFlow.timer = null; }
  }

  function resetEmailBindFlow() {
    stopEmailBindPoll();
    emailBindFlow.userId = '';
    emailBindFlow.challengeId = '';
    emailBindFlow.email = '';
    emailBindFlow.code = '';
    emailBindFlow.verifyAddress = '';
    emailBindFlow.mailtoUrl = '';
    emailBindFlow.expiresAt = 0;
    emailBindFlow.verified = false;
    emailBindFlow.polling = false;
    emailBindFlow.confirming = false;
    saveEmailBindFlow();
    if ($('profileEmailAddr')) $('profileEmailAddr').textContent = '';
    if ($('profileEmailCode')) $('profileEmailCode').textContent = '';
    if ($('profileEmailMailto')) $('profileEmailMailto').removeAttribute('href');
    if ($('profileEmailVerifyStatus')) $('profileEmailVerifyStatus').textContent = '';
    $('profileEmailBox')?.classList.add('is-hidden');
    $('btnProfileEmailBind')?.classList.add('is-hidden');
  }

  function clearPersonalDom() {
    for (const id of [
      'mineFavGrid', 'mineOvFavGrid', 'mineHistGrid', 'mineOvHistGrid',
      'mineUploadList', 'mineSuggestionList', 'mineDeletionList',
      'mineOvSubList', 'userPagePendingList', 'mineFavPager',
    ]) {
      const el = $(id);
      if (el) el.textContent = '';
    }
    for (const id of [
      'mineFavEmpty', 'mineOvFavEmpty', 'mineHistEmpty', 'mineOvHistEmpty',
      'mineOvSubEmpty', 'userPagePendingEmpty',
    ]) {
      $(id)?.classList.remove('is-hidden');
    }
    for (const id of ['statFavCount', 'statHistCount', 'statPendingCount', 'statUploadCount']) {
      const el = $(id);
      if (el) el.textContent = '0';
    }
    for (const id of [
      'mineFavSummary', 'mineHistSummary', 'mineSubSummary',
      'userPageName', 'userPageBio', 'upRatingSummary', 'profileEmailStatus',
    ]) {
      const el = $(id);
      if (el) el.textContent = '';
    }
    for (const id of ['profileUsername', 'profileEmailInput', 'profileBio']) {
      const el = $(id);
      if (el) el.value = '';
    }
    const badge = $('userPageEmailBadge');
    if (badge) {
      badge.textContent = '';
      badge.classList.add('is-hidden');
    }
  }
  /**
   * 每个账号在本机保留的浏览历史条数。它同时是存储上限与页面上显示的上限 ——
   * 用户要的是「最近看过什么」，不是一份归档：150 条会把列表撑得很长、也白占本机存储。
   * 服务端另有 150 个 id 的收件上限，那是防滥用的兜底，与这里的产品上限不是一回事。
   */
  const MAX_HISTORY = 30;

  let lastUserId = '';
  let userEpoch = 0;

  function userId() {
    return window.Auth && Auth.authenticated && Auth.user ? Auth.user.id : null;
  }

  function historyKey() {
    const id = userId();
    return id ? `sakura_history_v1:${id}` : null;
  }

  function readHistory() {
    if (isIncognito()) return [];
    const key = historyKey();
    if (!key) return [];
    try {
      const value = JSON.parse(localStorage.getItem(key) || '[]');
      if (!Array.isArray(value)) return [];
      return value
        .filter((x) => x && typeof x.id === 'string' && x.id)
        .slice(0, MAX_HISTORY)
        .map((x) => ({ id: x.id, at: Number(x.at) || 0 }));
    } catch (_) {
      return [];
    }
  }

  function isIncognito() {
    try { return localStorage.getItem('sakura_incognito') === '1'; } catch (_) { return false; }
  }

  function writeHistory(rows) {
    const key = historyKey();
    if (!key || isIncognito()) return;
    try { localStorage.setItem(key, JSON.stringify(rows.slice(0, MAX_HISTORY))); } catch (_) { /* 配额不足不影响主站 */ }
  }

  function record(imageId) {
    if (!userId() || !imageId || isIncognito()) return;
    const rows = readHistory().filter((x) => x.id !== imageId);
    rows.unshift({ id: imageId, at: Date.now() });
    writeHistory(rows);
  }

  function historyCard(item, at, items, fallbackLabel = t('userCenter.historyTitle')) {
    const fig = document.createElement('figure');
    fig.className = 'history-card';
    fig.tabIndex = 0;
    fig.setAttribute('role', 'button');
    fig.setAttribute('aria-label', item.name);

    const img = document.createElement('img');
    img.loading = 'lazy';
    img.decoding = 'async';
    img.alt = item.name;
    if (window.SakuraMedia && SakuraMedia.shouldDecrypt(item)) {
      SakuraMedia.resolveUrl(item, 240).then((u) => { if (img.isConnected && u) img.src = u; }).catch(() => {});
    } else {
      img.src = API.imageUrl(item, 240);
    }
    fig.appendChild(img);

    const when = document.createElement('span');
    when.className = 'history-time';
    when.textContent = at ? UI.fmtDate(new Date(at).toISOString()) : fallbackLabel;
    fig.appendChild(when);

    const body = document.createElement('figcaption');
    body.className = 'card-body';
    const name = document.createElement('span');
    name.className = 'card-name';
    name.textContent = item.name;
    body.appendChild(name);
    fig.appendChild(body);

    if (window.Auth) {
      fig.appendChild(Auth.likeButton(item, {
        likes: item.likes,
        liked: item.liked,
        onChange: (liked, likes) => {
          item.liked = liked;
          item.likes = likes;
          if (window.Rank) Rank.markDirty();
        },
      }));
    }

    const open = (event) => {
      if (event) event.preventDefault();
      const idx = items.findIndex((x) => x.id === item.id);
      if (window.Lightbox) Lightbox.open(item, items, Math.max(0, idx));
    };
    fig.addEventListener('click', open);
    fig.addEventListener('keydown', (event) => {
      if (event.key === 'Enter' || event.key === ' ') { event.preventDefault(); open(event); }
    });
    return fig;
  }

  function clearHistory() {
    const key = historyKey();
    if (!key) return;
    try { localStorage.removeItem(key); } catch (_) { /* ignore */ }
  }

  const statusLabel = (status) => ({
    pending: t('userCenter.statusPending'),
    approved: t('userCenter.statusApproved'),
    rejected: t('userCenter.statusRejected'),
  }[status] || status || t('common.unknown'));

  function statusBadge(status) {
    const span = document.createElement('span');
    span.className = 'review-status ' + (status || '');
    span.textContent = statusLabel(status);
    return span;
  }

  function tagsLine(tags) {
    const wrap = document.createElement('div');
    wrap.className = 'submission-tags';
    (tags || []).forEach((tag) => {
      const t = document.createElement('span');
      t.textContent = tag;
      wrap.appendChild(t);
    });
    return wrap;
  }

  function uploadRow(item) {
    const row = document.createElement('article');
    row.className = 'submission-row';

    const thumb = document.createElement('div');
    thumb.className = 'submission-thumb';
    if (item.image) {
      const img = document.createElement('img');
      img.loading = 'lazy';
      img.alt = item.fileName;
      if (window.SakuraMedia && SakuraMedia.shouldDecrypt(item.image)) {
        SakuraMedia.resolveUrl(item.image, 160).then((u) => { if (img.isConnected && u) img.src = u; }).catch(() => {});
      } else {
        img.src = API.imageUrl(item.image, 160);
      }
      img.addEventListener('click', () => window.Lightbox && Lightbox.open(item.image, [item.image], 0));
      thumb.appendChild(img);
    } else if (item.hiddenByRating) {
      thumb.textContent = t('userCenter.imageHidden');
    } else if (item.status === 'pending') {
      thumb.textContent = t('userCenter.statusPending');
    } else if (item.imageMissing) {
      thumb.textContent = t('userCenter.imageRemoved');
    } else {
      thumb.textContent = item.status === 'rejected' ? t('userCenter.statusRejected') : t('mine.imageSubmissions');
    }
    row.appendChild(thumb);

    const main = document.createElement('div');
    main.className = 'submission-main';
    const title = document.createElement('div');
    title.className = 'submission-title';
    const strong = document.createElement('strong');
    strong.textContent = item.fileName || t('userCenter.unnamedImage');
    title.appendChild(strong);
    title.appendChild(statusBadge(item.status));
    main.appendChild(title);

    const meta = document.createElement('div');
    meta.className = 'submission-meta';
    const parts = [t('userCenter.submittedAt', { date: UI.fmtDate(item.createdUtc) })];
    if (item.reviewedUtc) parts.push(t('userCenter.reviewedAt', { date: UI.fmtDate(item.reviewedUtc) }));
    if (item.status === 'approved') {
      parts.push(t('userCenter.published'));
      if (item.targetFolder) parts.push(item.targetFolder);
    }
    meta.textContent = parts.join(' · ');
    main.appendChild(meta);
    main.appendChild(tagsLine(item.tags));

    if (item.rejectReason) {
      const reason = document.createElement('div');
      reason.className = 'submission-reason';
      reason.textContent = t('userCenter.rejectionReason', { reason: item.rejectReason });
      main.appendChild(reason);
    }
    row.appendChild(main);
    return row;
  }

  function suggestionRow(item) {
    const row = document.createElement('article');
    row.className = 'submission-row';
    const thumb = document.createElement('div');
    thumb.className = 'submission-thumb';
    thumb.textContent = t('contribute.suggestTitle');
    row.appendChild(thumb);

    const main = document.createElement('div');
    main.className = 'submission-main';
    const title = document.createElement('div');
    title.className = 'submission-title';
    const strong = document.createElement('strong');
    strong.textContent = item.imageName || item.imageId || t('userCenter.targetImage');
    title.appendChild(strong);
    title.appendChild(statusBadge(item.status));
    main.appendChild(title);

    const meta = document.createElement('div');
    meta.className = 'submission-meta';
    const parts = [t('userCenter.submittedAt', { date: UI.fmtDate(item.createdUtc) })];
    if (item.reviewedUtc) parts.push(t('userCenter.reviewedAt', { date: UI.fmtDate(item.reviewedUtc) }));
    if (item.hiddenByRating) parts.push(t('userCenter.imageHidden'));
    if (item.imageMissing) parts.push(t('userCenter.imageRemoved'));
    meta.textContent = parts.join(' · ');
    main.appendChild(meta);
    main.appendChild(tagsLine(item.tags));
    if (item.note) {
      const note = document.createElement('div');
      note.className = 'submission-meta';
      note.textContent = t('userCenter.suggestionNote', { note: item.note });
      main.appendChild(note);
    }
    if (item.rejectReason) {
      const reason = document.createElement('div');
      reason.className = 'submission-reason';
      reason.textContent = t('userCenter.rejectionReason', { reason: item.rejectReason });
      main.appendChild(reason);
    }
    row.appendChild(main);
    return row;
  }

  function deletionRow(item) {
    const row = document.createElement('article');
    row.className = 'submission-row';
    const thumb = document.createElement('div');
    thumb.className = 'submission-thumb';
    thumb.textContent = t('contribute.reportTitle');
    row.appendChild(thumb);
    const main = document.createElement('div');
    main.className = 'submission-main';
    const title = document.createElement('div');
    title.className = 'submission-title';
    const strong = document.createElement('strong');
    strong.textContent = item.imageName || t('userCenter.imageRemoved');
    title.appendChild(strong);
    title.appendChild(statusBadge(item.status));
    main.appendChild(title);
    const reason = document.createElement('div');
    reason.className = 'submission-meta';
    reason.textContent = t('userCenter.removalReason', { reason: item.reason });
    main.appendChild(reason);
    if (item.rejectReason) {
      const rejected = document.createElement('div');
      rejected.className = 'submission-reason';
      rejected.textContent = t('userCenter.rejectionReason', { reason: item.rejectReason });
      main.appendChild(rejected);
    }
    row.appendChild(main);
    return row;
  }

  function renderSubmissionList(host, items, renderer, emptyText) {
    if (!host) return;
    host.textContent = '';
    if (!items.length) {
      const p = document.createElement('p');
      p.className = 'review-empty';
      p.textContent = emptyText;
      host.appendChild(p);
      return;
    }
    items.forEach((item) => host.appendChild(renderer(item)));
  }

  function profileFeedback(errorKey, okKey, errorMessage) {
    const error = errorMessage || (errorKey ? t(errorKey) : '');
    const err = $('profileError');
    const good = $('profileOk');
    if (err) {
      err.textContent = error;
      if (errorKey && !errorMessage) err.dataset.i18n = errorKey;
      else delete err.dataset.i18n;
    }
    if (good) {
      good.textContent = okKey ? t(okKey) : '';
      if (okKey) good.dataset.i18n = okKey;
      else delete good.dataset.i18n;
    }
    if (error) UI.toast(error, 'err');
  }

  function updateBioCounter() {
    const bio = $('profileBio');
    const counter = $('profileBioCount');
    if (bio && counter) counter.textContent = `${bio.value.length}/20`;
  }

  function renderEmailBindStatus() {
    const status = $('profileEmailStatus');
    const card = $('profileEmailCard');
    const user = window.Auth && Auth.user;
    if (card) card.classList.toggle('is-hidden', !user);
    if (!status || !user) return;
    if (user.email && user.emailVerified) {
      status.textContent = t('email.statusVerified', { email: user.email });
    } else {
      status.textContent = t('email.statusUnbound');
    }
  }

  function setEmailVerifyStatus(state, key) {
    const status = $('profileEmailVerifyStatus');
    if (!status) return;
    status.className = 'email-verify-status ' + state;
    status.dataset.i18n = key;
    status.textContent = t(key);
  }

  function fillProfile() {
    const input = $('profileUsername');
    if (input && window.Auth && Auth.user) input.value = Auth.user.username || '';
    const email = $('profileEmailInput');
    if (email && !emailBindFlow.challengeId) email.value = Auth.user.email || '';
    const bio = $('profileBio');
    if (bio) bio.value = (window.Auth && Auth.bio) || '';
    updateBioCounter();
    renderEmailBindStatus();
  }

  async function pollEmailBindOnce() {
    if (!emailBindFlow.challengeId || emailBindFlow.verified || emailBindFlow.polling || emailBindFlow.confirming) return;
    const cid = emailBindFlow.challengeId;
    const uid = emailBindFlow.userId;
    emailBindFlow.polling = true;
    const confirmBtn = $('btnProfileEmailBind');
    try {
      const st = await API.emailVerifyStatus(cid);
      if (emailBindFlow.challengeId !== cid || emailBindFlow.userId !== uid) return;
      if (st.verified) {
        emailBindFlow.verified = true;
        stopEmailBindPoll();
        setEmailVerifyStatus('is-ok', 'email.verifiedStatus');
        confirmBtn?.classList.remove('is-hidden');
        await confirmEmailBind();
      } else if (st.expired) {
        stopEmailBindPoll();
        emailBindFlow.challengeId = '';
        saveEmailBindFlow();
        setEmailVerifyStatus('is-expired', 'email.expiredStatus');
      }
    } catch (_) { /* 下次轮询继续 */ }
    finally {
      if (emailBindFlow.challengeId === cid && emailBindFlow.userId === uid) {
        emailBindFlow.polling = false;
      }
    }
  }

  function startEmailBindPoller() {
    stopEmailBindPoll();
    if (!emailBindFlow.challengeId || emailBindFlow.verified) return;
    emailBindFlow.timer = setInterval(pollEmailBindOnce, 2500);
  }

  async function startEmailBind() {
    if (!window.Auth || !Auth.user) return;
    const input = $('profileEmailInput');
    const btn = $('btnProfileEmailStart');
    const box = $('profileEmailBox');
    const addrEl = $('profileEmailAddr');
    const codeEl = $('profileEmailCode');
    const mailtoEl = $('profileEmailMailto');
    const email = (input?.value || '').trim();
    profileFeedback('');
    if (!email) {
      profileFeedback('auth.errEmptyEmail');
      input?.focus();
      return;
    }
    if (btn) {
      btn.disabled = true;
      btn.dataset.i18n = 'email.startingBtn';
      btn.textContent = t('email.startingBtn');
    }
    const startUid = userId() || '';
    resetEmailBindFlow();
    try {
      const res = await API.emailVerifyStart(email, 'bind');
      if ((userId() || '') !== startUid) return;
      emailBindFlow.userId = startUid;
      emailBindFlow.challengeId = res.challengeId;
      emailBindFlow.email = res.email;
      emailBindFlow.code = res.code || '—';
      emailBindFlow.verifyAddress = res.verifyAddress || '';
      emailBindFlow.mailtoUrl = res.mailtoUrl || `mailto:${res.verifyAddress}`;
      emailBindFlow.expiresAt = Date.now() + Number(res.expiresInSec || 600) * 1000;
      emailBindFlow.verified = false;
      saveEmailBindFlow();
      if (addrEl) addrEl.textContent = emailBindFlow.verifyAddress;
      if (codeEl) codeEl.textContent = emailBindFlow.code;
      if (mailtoEl) mailtoEl.href = emailBindFlow.mailtoUrl;
      setEmailVerifyStatus('is-waiting', 'email.waitingStatus');
      box?.classList.remove('is-hidden');
      UI.toast(t('email.startedToast'), 'ok');
      startEmailBindPoller();
    } catch (err) {
      profileFeedback('email.startFailed', '', err.message);
    } finally {
      if (btn) {
        btn.disabled = false;
        btn.dataset.i18n = 'email.resendBtn';
        btn.textContent = t('email.resendBtn');
      }
    }
  }

  async function confirmEmailBind() {
    if (emailBindFlow.confirming) return;
    if (!emailBindFlow.challengeId || !emailBindFlow.verified) {
      profileFeedback('auth.errEmailNotVerified');
      return;
    }
    emailBindFlow.confirming = true;
    const confirmBtn = $('btnProfileEmailBind');
    if (confirmBtn) confirmBtn.disabled = true;
    try {
      await API.emailBind(emailBindFlow.email, emailBindFlow.challengeId);
      resetEmailBindFlow();
      await Auth.refreshSession();
      onShowSettings();
      profileFeedback('', 'email.bindSuccess');
      UI.toast(t('email.bindSuccess'), 'ok');
    } catch (err) {
      profileFeedback('email.bindFailed', '', err.message);
    } finally {
      emailBindFlow.confirming = false;
      if (confirmBtn) confirmBtn.disabled = false;
    }
  }

  async function saveBio() {
    if (!window.Auth || !Auth.authenticated) return;
    const input = $('profileBio');
    const bio = (input?.value || '').trim();
    const button = $('profileSaveBio');
    if (button) button.disabled = true;
    try {
      await API.changeOwnUsername(Auth.user ? Auth.user.username : '', bio);
      await Auth.refreshSession();
      onShowSettings();
      profileFeedback('', 'userCenter.bioSaved');
      UI.toast(t('userCenter.bioSaved'), 'ok');
    } catch (err) {
      profileFeedback('userCenter.bioFailed', '', err.message);
    } finally {
      if (button) button.disabled = false;
    }
  }

  async function saveUsername() {
    if (!window.Auth || !Auth.authenticated) return;
    const input = $('profileUsername');
    const next = (input?.value || '').trim();
    if (!next) { profileFeedback('userCenter.errEmptyUsername'); input?.focus(); return; }
    if (Auth.user && next === Auth.user.username) { profileFeedback('userCenter.errSameUsername'); return; }
    const button = $('profileSaveName');
    if (button) button.disabled = true;
    try {
      await API.changeOwnUsername(next);
      await Auth.refreshSession();
      onShowSettings();
      profileFeedback('', 'userCenter.usernameSaved');
      UI.toast(t('userCenter.usernameSaved'), 'ok');
    } catch (err) {
      profileFeedback('userCenter.usernameFailed', '', err.message);
    } finally {
      if (button) button.disabled = false;
    }
  }

  async function savePassword() {
    if (!window.Auth || !Auth.authenticated) return;
    const current = $('profileCurrentPassword');
    const next = $('profileNewPassword');
    const again = $('profileConfirmPassword');
    const c = current?.value || '';
    const n = next?.value || '';
    const a = again?.value || '';
    if (!c) { profileFeedback('userCenter.errEmptyCurrentPassword'); current?.focus(); return; }
    if (n.length < 6) { profileFeedback('auth.errShortPassword'); next?.focus(); return; }
    if (n !== a) { profileFeedback('auth.errPasswordMismatch'); again?.focus(); return; }
    const button = $('profileSavePassword');
    if (button) button.disabled = true;
    try {
      await API.changeOwnPassword(c, n, a);
      if (current) current.value = '';
      if (next) next.value = '';
      if (again) again.value = '';
      profileFeedback('', 'userCenter.passwordSaved');
      UI.toast(t('userCenter.passwordSaved'), 'ok');
    } catch (err) {
      profileFeedback('userCenter.passwordFailed', '', err.message);
    } finally {
      if (button) button.disabled = false;
    }
  }

  function bindProfile() {
    $('profileSaveName')?.addEventListener('click', saveUsername);
    $('profileSaveBio')?.addEventListener('click', saveBio);
    $('profileSavePassword')?.addEventListener('click', savePassword);
    $('btnProfileEmailStart')?.addEventListener('click', startEmailBind);
    $('btnProfileEmailBind')?.addEventListener('click', confirmEmailBind);
    for (const [buttonId, sourceId] of [
      ['profileEmailCopyAddr', 'profileEmailAddr'],
      ['profileEmailCopyCode', 'profileEmailCode'],
    ]) {
      $(buttonId)?.addEventListener('click', async () => {
        const text = $(sourceId)?.textContent?.trim();
        if (!text) return;
        if (await UI.copyText(text)) UI.toast(t('common.copied'), 'ok');
        else UI.toast(t('common.copyFailed'), 'err');
      });
    }
    $('profileEmailInput')?.addEventListener('input', () => {
      if (emailBindFlow.email && $('profileEmailInput').value.trim().toLowerCase() !== emailBindFlow.email.toLowerCase()) {
        resetEmailBindFlow();
      }
    });
    $('profileUsername')?.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); saveUsername(); } });
    $('profileBio')?.addEventListener('input', updateBioCounter);
    $('profileBio')?.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); saveBio(); } });
    $('profileConfirmPassword')?.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); savePassword(); } });
  }

  // ------------------------------------------------------------ 独立页面：我的 / 用户 / 设置

  let activeMineTab = 'overview';
  let activeFavoritesPage = 1;

  function switchMineTab(tab) {
    const valid = ['overview', 'favorites', 'history', 'submissions'];
    activeMineTab = valid.includes(tab) ? tab : 'overview';
    document.querySelectorAll('#mineSubTabs .hub-subtab').forEach((b) => {
      b.classList.toggle('is-active', b.dataset.minetab === activeMineTab);
    });
    $('minePanelOverview')?.classList.toggle('is-hidden', activeMineTab !== 'overview');
    $('minePanelFavorites')?.classList.toggle('is-hidden', activeMineTab !== 'favorites');
    $('minePanelHistory')?.classList.toggle('is-hidden', activeMineTab !== 'history');
    $('minePanelSubmissions')?.classList.toggle('is-hidden', activeMineTab !== 'submissions');
    if (window.Auth && Auth.authenticated) loadMineData(activeMineTab);
  }

  async function loadMineFavorites(page = 1, previewOnly = false) {
    const host = $(previewOnly ? 'mineOvFavGrid' : 'mineFavGrid');
    const empty = $(previewOnly ? 'mineOvFavEmpty' : 'mineFavEmpty');
    const summary = $('mineFavSummary');
    const pager = $('mineFavPager');
    if (!host) return;
    if (!previewOnly) activeFavoritesPage = page;
    host.textContent = '';
    if (!previewOnly && pager) pager.textContent = '';
    const reqEpoch = userEpoch;
    try {
      const data = await API.favorites(page, previewOnly ? 8 : 32);
      if (reqEpoch !== userEpoch) return;
      if (!previewOnly && page !== activeFavoritesPage) return;
      const items = data.items || [];
      if (empty) empty.classList.toggle('is-hidden', items.length > 0);
      const label = t('userCenter.favoritesTitle');
      host.replaceChildren(...items.map((item) => historyCard(item, 0, items, label)));
      if (!previewOnly) {
        if (summary) {
          summary.textContent = data.total
            ? t('userCenter.favoritesSummary', { total: data.total, page: data.page })
            : t('userCenter.favoritesEmpty');
        }
        const pages = Math.ceil((data.total || 0) / (data.pageSize || 32));
        if (pager && pages > 1) UI.renderPager(pager, { page: data.page, pageCount: pages, onPage: (p) => loadMineFavorites(p, false) });
      }
      if ($('statFavCount')) $('statFavCount').textContent = String(data.total || 0);
    } catch (err) {
      if (summary && !previewOnly && page === activeFavoritesPage) {
        summary.textContent = err.message || t('userCenter.favoritesLoadFailed');
      }
    }
  }

  async function loadMineHistory(previewOnly = false) {
    const host = $(previewOnly ? 'mineOvHistGrid' : 'mineHistGrid');
    const empty = $(previewOnly ? 'mineOvHistEmpty' : 'mineHistEmpty');
    const summary = $('mineHistSummary');
    if (!host) return;
    host.textContent = '';
    const rows = readHistory();
    if ($('statHistCount')) $('statHistCount').textContent = String(rows.length);
    if (!rows.length) {
      if (empty) empty.classList.remove('is-hidden');
      if (summary && !previewOnly) summary.textContent = t('userCenter.historyEmpty');
      return;
    }
    if (empty) empty.classList.add('is-hidden');
    const reqEpoch = userEpoch;
    try {
      const slice = previewOnly ? rows.slice(0, 8) : rows;
      const data = await API.history(slice.map((x) => x.id));
      if (reqEpoch !== userEpoch) return;
      const items = data.items || [];
      const byId = new Map(rows.map((x) => [x.id, x]));
      host.replaceChildren(...items.map((item) => historyCard(item, byId.get(item.id)?.at || 0, items)));
      if (empty) empty.classList.toggle('is-hidden', items.length > 0);
      if (summary && !previewOnly) {
        const hidden = data.hiddenOrMissing || 0;
        summary.textContent = hidden
          ? t('userCenter.historySummaryHidden', { count: items.length, hidden })
          : t('userCenter.historySummary', { count: items.length });
      }
    } catch (err) {
      if (summary && !previewOnly) summary.textContent = err.message || t('userCenter.historyLoadFailed');
    }
  }

  async function loadMineSubmissions(previewOnly = false) {
    const reqEpoch = userEpoch;
    try {
      const data = await API.submissions(150);
      if (reqEpoch !== userEpoch) return;
      const uploads = data.uploads || [];
      const suggestions = data.suggestions || [];
      const deletions = data.deletions || [];
      if ($('statPendingCount')) $('statPendingCount').textContent = String(data.pending || 0);
      if ($('statUploadCount')) $('statUploadCount').textContent = String(uploads.length);

      if (previewOnly) {
        const ovHost = $('mineOvSubList');
        const ovEmpty = $('mineOvSubEmpty');
        if (ovHost) {
          ovHost.textContent = '';
          const recent = uploads.slice(0, 6);
          if (ovEmpty) ovEmpty.classList.toggle('is-hidden', recent.length > 0);
          recent.forEach((item) => ovHost.appendChild(uploadRow(item)));
        }
        const upHost = $('userPagePendingList');
        const upEmpty = $('userPagePendingEmpty');
        if (upHost) {
          upHost.textContent = '';
          const recent = uploads.slice(0, 6);
          if (upEmpty) upEmpty.classList.toggle('is-hidden', recent.length > 0);
          recent.forEach((item) => upHost.appendChild(uploadRow(item)));
        }
        return;
      }

      renderSubmissionList($('mineUploadList'), uploads, uploadRow, t('userCenter.submissionsEmpty'));
      renderSubmissionList($('mineSuggestionList'), suggestions, suggestionRow, t('userCenter.suggestionsEmpty'));
      renderSubmissionList($('mineDeletionList'), deletions, deletionRow, t('userCenter.removalRequestsEmpty'));
      const summary = $('mineSubSummary');
      if (summary) {
        const approved = uploads.filter((x) => x.status === 'approved').length;
        const rejected = uploads.filter((x) => x.status === 'rejected').length;
        summary.textContent = t('userCenter.submissionsSummary', {
          pending: data.pending || 0,
          uploads: uploads.length,
          approved,
          rejected,
          tags: suggestions.length,
          deletions: deletions.length,
        });
      }
    } catch (err) {
      if ($('mineSubSummary') && !previewOnly) $('mineSubSummary').textContent = err.message || t('userCenter.submissionsLoadFailed');
    }
  }

  async function loadMineData(tab) {
    if (tab === 'overview') {
      await Promise.all([loadMineFavorites(1, true), loadMineHistory(true), loadMineSubmissions(true)]);
    } else if (tab === 'favorites') {
      await loadMineFavorites(1, false);
    } else if (tab === 'history') {
      await loadMineHistory(false);
    } else if (tab === 'submissions') {
      await loadMineSubmissions(false);
    }
  }

  function onShowMine(subtab) {
    const authed = !!(window.Auth && Auth.authenticated && Auth.user);
    $('mineGuestCard')?.classList.toggle('is-hidden', authed);
    $('mineContent')?.classList.toggle('is-hidden', !authed);
    $('mineQuickUpload')?.classList.toggle('is-hidden', !authed);
    if (!authed) return;
    switchMineTab(subtab || activeMineTab || 'overview');
  }

  async function onShowUser() {
    const authed = !!(window.Auth && Auth.authenticated && Auth.user);
    $('userPageGuest')?.classList.toggle('is-hidden', authed);
    $('userPageContent')?.classList.toggle('is-hidden', !authed);
    if (!authed) return;
    if ($('userPageName')) $('userPageName').textContent = Auth.user.username || '—';
    if ($('userPageBio')) $('userPageBio').textContent = Auth.bio || t('userPage.noBio');
    const badge = $('userPageEmailBadge');
    if (badge) {
      if (Auth.user.email) {
        badge.textContent = Auth.user.email + (Auth.user.emailVerified ? ' ✓' : '');
        badge.classList.remove('is-hidden');
      } else {
        badge.classList.add('is-hidden');
      }
    }
    if (window.Rating && $('upRatingSummary')) {
      $('upRatingSummary').textContent = t('userCenter.ratingPrefix', { summary: Rating.summary() });
    }
    await Promise.all([loadMineFavorites(1, true), loadMineHistory(true), loadMineSubmissions(true)]);
  }

  function onShowSettings() {
    const authed = !!(window.Auth && Auth.authenticated && Auth.user);
    $('settingsAccountGuest')?.classList.toggle('is-hidden', authed);
    $('settingsLoginBtn')?.classList.toggle('is-hidden', authed);
    $('settingsAccountBody')?.classList.toggle('is-hidden', !authed);
    if (authed) {
      restoreEmailBindFlow();
      fillProfile();
      if (emailBindFlow.challengeId && !emailBindFlow.verified) {
        if (!emailBindFlow.timer) startEmailBindPoller();
        pollEmailBindOnce();
      }
    }
  }

  function bind() {
    bindProfile();
    $('userName')?.addEventListener('click', () => window.App?.showView('user'));
    $('btnUserCenter')?.addEventListener('click', () => window.App?.showView('user'));

    // 独立页面交互绑定（我的 / 用户 / 设置）
    document.querySelectorAll('#mineSubTabs .hub-subtab').forEach((btn) => {
      btn.addEventListener('click', () => switchMineTab(btn.dataset.minetab));
    });
    $('mineLoginBtn')?.addEventListener('click', () => window.Auth && Auth.openAuth());
    $('mineQuickUpload')?.addEventListener('click', () => $('btnUserUpload')?.click());
    $('mineRefresh')?.addEventListener('click', () => loadMineData(activeMineTab));
    $('mineOvMoreFav')?.addEventListener('click', () => switchMineTab('favorites'));
    $('mineOvMoreHist')?.addEventListener('click', () => switchMineTab('history'));
    $('mineOvMoreSub')?.addEventListener('click', () => switchMineTab('submissions'));
    $('mineHistClear')?.addEventListener('click', () => {
      clearHistory();
      loadMineHistory(false);
    });

    $('userPageLoginBtn')?.addEventListener('click', () => window.Auth && Auth.openAuth());
    $('userPageGoMine')?.addEventListener('click', () => window.App && App.showView('mine'));
    $('userPageGoSettings')?.addEventListener('click', () => window.App && App.showView('settings'));
    $('userPageLogout')?.addEventListener('click', () => $('btnUserLogout')?.click());
    $('statBtnFavorites')?.addEventListener('click', () => window.App && App.showView('mine', { subtab: 'favorites' }));
    $('statBtnHistory')?.addEventListener('click', () => window.App && App.showView('mine', { subtab: 'history' }));
    $('statBtnPending')?.addEventListener('click', () => window.App && App.showView('mine', { subtab: 'submissions' }));
    $('statBtnUploads')?.addEventListener('click', () => window.App && App.showView('mine', { subtab: 'submissions' }));
    $('userPageMoreSubs')?.addEventListener('click', () => window.App && App.showView('mine', { subtab: 'submissions' }));
    $('upBtnRating')?.addEventListener('click', () => window.Rating?.open());
    $('settingsLoginBtn')?.addEventListener('click', () => window.Auth && Auth.openAuth());

    document.addEventListener('visibilitychange', () => {
      if (!document.hidden && emailBindFlow.challengeId && !emailBindFlow.verified) pollEmailBindOnce();
    });
    window.addEventListener('focus', () => {
      if (emailBindFlow.challengeId && !emailBindFlow.verified) pollEmailBindOnce();
    });
    window.addEventListener('i18n:changed', () => {
      const view = document.body.dataset.view;
      if (view === 'settings') renderEmailBindStatus();
      if (!userId()) return;
      if (view === 'user') onShowUser();
      if (view === 'mine') {
        if (activeMineTab === 'favorites') loadMineFavorites(activeFavoritesPage);
        else loadMineData(activeMineTab);
      }
    });

    // 首页随机图与灯箱翻页都算“真正看过”。只记录当前普通账号，不跨账号共享。
    document.addEventListener('hero:changed', (event) => record(event.detail && event.detail.id));
    document.addEventListener('image:viewed', (event) => record(event.detail && event.detail.id));
    document.addEventListener('user:changed', () => {
      userEpoch += 1;
      const uid = userId() || '';
      const switched = !!(lastUserId && lastUserId !== uid);
      if (!uid || switched || (emailBindFlow.userId && emailBindFlow.userId !== uid)) {
        resetEmailBindFlow();
        clearPersonalDom();
      } else {
        stopEmailBindPoll();
      }
      lastUserId = uid;
      if (document.body.dataset.view === 'mine') onShowMine();
      if (document.body.dataset.view === 'user') onShowUser();
      if (document.body.dataset.view === 'settings') onShowSettings();
    });
    document.addEventListener('submission:changed', () => {
      if (document.body.dataset.view === 'mine' && Auth.authenticated) loadMineData(activeMineTab);
      if (document.body.dataset.view === 'user' && Auth.authenticated) onShowUser();
    });
    document.addEventListener('like:changed', () => {
      if (document.body.dataset.view === 'mine' && Auth.authenticated) loadMineFavorites(1, activeMineTab === 'overview');
      if (document.body.dataset.view === 'user' && Auth.authenticated) loadMineFavorites(1, true);
    });
  }

  document.addEventListener('DOMContentLoaded', bind);

  window.UserHub = {
    record,
    openUserCenter: () => window.App?.showView('user'),
    openFavorites: () => window.App?.showView('mine', { subtab: 'favorites' }),
    openHistory: () => window.App?.showView('mine', { subtab: 'history' }),
    openSubmissions: () => window.App?.showView('mine', { subtab: 'submissions' }),
    onTracesCleared() {
      for (const id of ['mineHistGrid', 'mineOvHistGrid']) {
        const el = $(id);
        if (el) el.textContent = '';
      }
      for (const id of ['mineHistEmpty', 'mineOvHistEmpty']) {
        $(id)?.classList.remove('is-hidden');
      }
      if ($('statHistCount')) $('statHistCount').textContent = '0';
      if ($('mineHistSummary')) $('mineHistSummary').textContent = t('userCenter.historyEmpty');
    },
    onShowMine, onShowUser, onShowSettings,
  };
})();
