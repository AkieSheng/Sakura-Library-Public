/* 审核权：申请、获批后读规范并确认（确认后才生效），以及处理其他用户的投稿。
   规范确认是权限生效的前提，所以这张弹层不是「提示一下就完」，而是必读的一道闸：
   「我已了解规范～」在打开后的头 5 秒是禁用的灰按钮，5 秒后才变彩色可点。 */
(function () {
  'use strict';
  const $ = (id) => document.getElementById(id);
  const t = (key, params) => window.I18n?.t(key, params)
    ?? (params ? `${key}:${Object.values(params).join(',')}` : key);
  const permissionNames = (kinds) => new Intl.ListFormat(window.I18n?.locale).format(
    kinds.map((kind) => t(kind === 'tag' ? 'review.tagPermission' : 'review.uploadPermission')),
  );
  const close = (id) => {
    $(id).classList.add('is-hidden');
    UI.syncModalScroll();
  };
  const open = (id) => {
    $(id).classList.remove('is-hidden');
    UI.syncModalScroll();
  };

  /** 「我已了解规范～」在**滚到最底部之后**多少秒才允许点击。 */
  const ACK_WAIT_SECONDS = 5;

  let ackTimer = null;
  /** 本页是否已经自动弹过规范确认窗。会话每次刷新都会广播 user:changed，没有它就会反复糊在脸上。 */
  let notified = false;
  /** 公告/规范这类「读完才能继续」的滚动监听。每次打开都要重新挂、重新判。 */
  let gateScrollHandler = null;
  /** 渲染后那次「内容本来就装得下」的判定。换弹层内容时要取消，否则它会去开上一份闸门。 */
  let gateRaf = 0;

  // ------------------------------------------------------------ 规范确认

  /**
   * 内容是否已经看到底。留 2px 容差：滚动位置是小数，缩放与行高会让最后一行差零点几像素，
   * 按 `=== scrollHeight - clientHeight` 判会让用户「明明到底了却点不动」。
   */
  function atBottom(el) {
    return el.scrollHeight - el.scrollTop - el.clientHeight <= 2;
  }

  /** 按钮回到「还不能点」的样子，并给出原因文案。 */
  function setAckWaiting(label) {
    const btn = $('reviewRulesAck');
    if (!btn) return;
    if (ackTimer) { clearInterval(ackTimer); ackTimer = null; }
    btn.disabled = true;
    btn.classList.add('is-waiting');
    btn.textContent = label;
  }

  /** 起一轮 5 秒倒计时：按钮从灰色禁用变成可点的彩色按钮，文案带剩余秒数。 */
  function startAckCountdown() {
    const btn = $('reviewRulesAck');
    if (!btn) return;
    if (ackTimer) { clearInterval(ackTimer); ackTimer = null; }
    let left = ACK_WAIT_SECONDS;
    btn.disabled = true;
    btn.classList.add('is-waiting');
    btn.textContent = t('review.ackCountdown', { seconds: left });
    ackTimer = setInterval(() => {
      left -= 1;
      if (left > 0) {
        btn.textContent = t('review.ackCountdown', { seconds: left });
        return;
      }
      clearInterval(ackTimer);
      ackTimer = null;
      btn.disabled = false;
      btn.classList.remove('is-waiting');
      btn.textContent = t('review.ackBtn');
    }, 1000);
  }

  /**
   * 阅读闸门：规范正文滚到最底部之后才开始那 5 秒倒计时。
   *
   * 为什么不是打开弹层就计时：站长要的是「先看完再确认」。原先从打开那一刻开始算，
   * 用户完全可以一眼不看、等 5 秒点掉；而规范里写的正是他要遵守的规则。
   *
   * 内容短到不需要滚动时（`scrollHeight <= clientHeight`）直接放行 —— 那种情况下
   * 「滚到底部」这个动作根本不存在，不通融就会把按钮永久锁死。
   */
  function armReadGate() {
    const text = $('reviewRulesText');
    const hint = $('reviewRulesReadHint');
    if (!text) return;
    if (gateScrollHandler) { text.removeEventListener('scroll', gateScrollHandler); gateScrollHandler = null; }
    if (gateRaf) { cancelAnimationFrame(gateRaf); gateRaf = 0; }

    const openGate = () => {
      if (gateScrollHandler) { text.removeEventListener('scroll', gateScrollHandler); gateScrollHandler = null; }
      if (gateRaf) { cancelAnimationFrame(gateRaf); gateRaf = 0; }
      if (hint) hint.textContent = '';
      startAckCountdown();
    };

    gateScrollHandler = () => { if (atBottom(text)) openGate(); };
    setAckWaiting(t('contribute.rulesAckWaiting'));
    if (hint) hint.textContent = t('contribute.rulesAckScrollHint');
    text.addEventListener('scroll', gateScrollHandler, { passive: true });
    // 渲染完再判一次：内容本来就一屏装得下的话，这里就直接开始倒计时。
    // 判据是「滚动处理器还在不在」——openGate 会把它清掉，所以重复进入不会起两轮倒计时。
    gateRaf = requestAnimationFrame(() => {
      gateRaf = 0;
      if (!gateScrollHandler) return;
      if (atBottom(text)) openGate();
    });
  }

  function renderRules(data) {
    const host = $('reviewRulesText');
    host.textContent = '';
    const pending = data.pendingKinds || [];
    // 只把「还没确认的那几类」摆出来；从用户中心回看时 pendingKinds 为空，就把两份都列出来。
    const texts = pending.length
      ? [pending.includes('tag') ? data.tag : null, pending.includes('upload') ? data.upload : null].filter(Boolean)
      : [data.tag, data.upload];
    for (const text of texts) {
      const p = document.createElement('p');
      // 文本由站长在管理端改，因此一律按纯文本插入，不解析任何标记
      p.textContent = text || '';
      host.appendChild(p);
    }
    // 这行只说「主人现在有哪些权限」，不复述「确认之后才开哪三件事」——
    // 那三件事写在按钮上方的第一句里已经够了，重复列举只会把一段话读成两张清单。
    const hint = $('reviewRulesHint');
    const kinds = pending.length ? pending : (data.permissions || []);
    hint.textContent = kinds.length
      ? t(pending.length ? 'review.grantedPermissions' : 'review.confirmedPermissions', { permissions: permissionNames(kinds) })
      : t('contribute.rulesNoPermissionHint');
  }

  async function showRules() {
    if (!window.Auth?.authenticated) { Auth.requireLogin(t('contribute.rulesLoginRequired')); return; }
    open('reviewRulesModal');
    // 读取期间按钮先锁着并说明原因；正文渲染出来之后才挂阅读闸门（那时才有内容高度可判）
    setAckWaiting(t('common.loading'));
    const readHint = $('reviewRulesReadHint');
    if (readHint) readHint.textContent = '';
    $('reviewRulesText').textContent = t('common.loading');
    try {
      renderRules(await API.reviewRules());
      armReadGate();
    } catch (err) {
      $('reviewRulesText').textContent = err.message || t('review.rulesLoadFailed');
      setAckWaiting(t('review.rulesLoadRetry'));
    }
  }

  async function ackRules() {
    const btn = $('reviewRulesAck');
    // 5 秒没过完时按钮是禁用的；这里再判一次，防止有人用脚本直接触发点击
    if (!btn || btn.disabled) return;
    btn.disabled = true;
    try {
      await API.ackReviewRules();
      // 回读会话：权限生效后，「编辑标签」「选目录直传」与「投稿审核」会一起出现
      await Auth.refreshSession();
      UI.toast(t('review.ackSuccess'), 'ok');
      close('reviewRulesModal');
    } catch (err) {
      UI.toast(err.message || t('review.ackFailed'), 'err');
      btn.disabled = false;
    }
  }

  // ------------------------------------------------------------ 申请审核权

  async function showApplication() {
    if (!window.Auth?.authenticated) { Auth.requireLogin(t('contribute.permLoginRequired')); return; }
    open('reviewPermissionModal');
    try {
      const data = await API.reviewPermission();
      const grants = data.permissions || [];
      const application = data.application;
      const parts = [t('review.grantedPermissions', { permissions: grants.length ? permissionNames(grants) : t('common.none') })];
      if (window.Auth?.reviewRulesPending) parts.push(t('review.rulesPending'));
      if (application) {
        const statusKey = {
          pending: 'auth.statusPending',
          approved: 'auth.statusApproved',
          rejected: 'auth.statusRejected',
        }[application.status];
        const status = t(statusKey || 'common.unknown');
        parts.push(application.rejectReason
          ? t('review.latestApplicationWithReason', { status, reason: application.rejectReason })
          : t('review.latestApplication', { status }));
      }
      $('reviewPermissionStatus').textContent = parts.join(' · ');
    } catch (err) { $('reviewPermissionStatus').textContent = err.message || t('review.permissionLoadFailed'); }
  }

  async function apply() {
    const kinds = [];
    if ($('reviewUploadKind').checked) kinds.push('upload');
    if ($('reviewTagKind').checked) kinds.push('tag');
    const reason = $('reviewPermissionReason').value.trim();
    if (!kinds.length || reason.length < 5) { UI.toast(t('review.applyValidation'), 'err'); return; }
    const btn = $('reviewPermissionSubmit');
    btn.disabled = true;
    try {
      await API.applyReviewPermission(kinds, reason);
      UI.toast(t('review.applySuccess'), 'ok');
      await showApplication();
    } catch (err) { UI.toast(err.message || t('review.applyFailed'), 'err'); }
    finally { btn.disabled = false; }
  }

  // ------------------------------------------------------------ 投稿审核（别人的投稿）

  function row(kind, item) {
    const host = document.createElement('article');
    host.className = 'submission-row';
    const thumb = document.createElement('div');
    thumb.className = 'submission-thumb';
    if (kind === 'upload') {
      const img = document.createElement('img');
      img.src = item.previewUrl; img.alt = item.fileName; img.loading = 'lazy';
      thumb.appendChild(img);
    } else thumb.textContent = t('contribute.tagsLabel');
    host.appendChild(thumb);
    const main = document.createElement('div');
    main.className = 'submission-main';
    const title = document.createElement('strong');
    title.textContent = `${kind === 'upload' ? item.fileName : item.imageId} · ${item.username}`;
    main.appendChild(title);
    if (item.note) {
      const note = document.createElement('p'); note.textContent = item.note; main.appendChild(note);
    }
    const tags = document.createElement('input');
    tags.type = 'text'; tags.value = (item.tags || []).join(', ');
    tags.setAttribute('aria-label', t('review.finalTags'));
    main.appendChild(tags);
    const actions = document.createElement('div'); actions.className = 'review-actions';
    for (const action of ['approve', 'reject']) {
      const approve = action === 'approve';
      const btn = document.createElement('button');
      btn.className = approve ? 'btn btn-sm btn-primary' : 'btn btn-sm btn-danger';
      btn.type = 'button'; btn.textContent = t(approve ? 'review.approveBtn' : 'review.rejectBtn');
      btn.addEventListener('click', async () => {
        const reason = approve ? '' : window.prompt(t('review.optionalRejectReason'), '');
        if (reason === null) return;
        btn.disabled = true;
        try {
          await API.moderate(kind, item.id, action,
            tags.value.split(/[,，;；]+/).map((x) => x.trim()).filter(Boolean), '', reason);
          UI.toast(t(approve ? 'review.approveSuccess' : 'review.rejectSuccess'), 'ok');
          if (approve) document.dispatchEvent(new CustomEvent('library:changed', { detail: { reason: 'user-review' } }));
          await showModeration();
        } catch (err) { UI.toast(err.message || t(approve ? 'review.approveFailed' : 'review.rejectFailed'), 'err'); }
        finally { btn.disabled = false; }
      });
      actions.appendChild(btn);
    }
    main.appendChild(actions);
    host.appendChild(main);
    return host;
  }

  async function showModeration() {
    if (!window.Auth?.authenticated) { Auth.requireLogin(t('contribute.modLoginRequired')); return; }
    if (!Auth.reviewActive.length) {
      UI.toast(t(window.Auth?.reviewRulesPending ? 'review.rulesPending' : 'review.noPermission'), 'err');
      if (window.Auth?.reviewRulesPending) showRules();
      return;
    }
    open('moderationModal');
    $('moderationStatus').textContent = t('common.loading');
    try {
      const data = await API.moderation();
      for (const [kind, id, items] of [['upload', 'moderationUploads', data.uploads || []],
        ['tag', 'moderationTags', data.suggestions || []]]) {
        const host = $(id); host.textContent = '';
        if (!items.length) host.textContent = t('review.moderationEmpty');
        items.forEach((item) => host.appendChild(row(kind, item)));
      }
      $('moderationStatus').textContent = t('review.moderationSummary', {
        uploads: data.uploads?.length || 0,
        tags: data.suggestions?.length || 0,
      });
    } catch (err) { $('moderationStatus').textContent = err.message || t('review.moderationLoadFailed'); }
  }

  document.addEventListener('DOMContentLoaded', () => {
    $('upBtnReviewPerm')?.addEventListener('click', showApplication);
    $('upBtnReviewRules')?.addEventListener('click', showRules);
    $('upBtnModeration')?.addEventListener('click', showModeration);
    $('reviewPermissionSubmit')?.addEventListener('click', apply);
    $('reviewRulesAck')?.addEventListener('click', ackRules);
    for (const [button, modal] of [['reviewPermissionClose', 'reviewPermissionModal'],
      ['reviewPermissionBackdrop', 'reviewPermissionModal'], ['moderationClose', 'moderationModal'],
      ['moderationBackdrop', 'moderationModal'],
      ['reviewRulesBackdrop', 'reviewRulesModal'], ['reviewRulesLater', 'reviewRulesModal']]) {
      $(button)?.addEventListener('click', () => close(modal));
    }

    // 身份一变就同步界面：投稿审核入口、用户中心与抽屉的红点与摘要、以及「要不要弹规范确认窗」。
    const sync = () => {
      const active = window.Auth?.reviewActive || [];
      $('upBtnModeration')?.classList.toggle('is-hidden', !active.length);
      const pending = !!window.Auth?.reviewRulesPending;
      $('upRulesDot')?.classList.toggle('is-hidden', !pending);
      $('drawerRulesDot')?.classList.toggle('is-hidden', !pending);
      const summary = $('upRulesSummary');
      if (summary) {
        const key = pending ? 'review.rulesPending' : (active.length ? 'review.ackSuccess' : 'userCenter.reviewRulesDesc');
        summary.textContent = t(key);
        summary.dataset.i18n = key;
      }
      // 通知：刚拿到授权、还没读规范时自动弹一次（本页只弹一次，关掉之后靠用户中心的红点提示）
      if (pending && !notified && window.Auth?.authenticated) {
        notified = true;
        UI.toast(t('review.rulesPending'), 'ok');
        showRules();
      }
    };
    document.addEventListener('user:changed', sync);
    sync();
  });
})();
