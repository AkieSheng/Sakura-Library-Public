/* 普通用户：会话状态、登录/注册弹层、点赞按钮（红心固定在图片右下角）。 */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const toast = (m, k) => UI.toast(m, k);
  const t = (key, params) => window.I18n.t(key, params);

  function setText(element, key) {
    element.dataset.i18n = key;
    element.textContent = t(key);
  }

  function authErrorText(error, fallbackKey) {
    // 认证接口通过错误文案返回封禁原因。
    const ban = error.status === 403 && /^账号已被封禁：([\s\S]*)$/.exec(error.message);
    return ban ? t('auth.accountBanned', { reason: ban[1] }) : error.message || t(fallbackKey);
  }

  const state = {
    authenticated: false,
    /** 普通用户身份；管理员访问图库时这里是 false，但 canBrowse 仍然为 true */
    isAdmin: false,
    user: null,
    likesGiven: 0,
    /** 该账号允许看到的分级标签（空＝只显示默认档）。真源在服务端，这里只是当前值。 */
    ratingTags: [],
    /** 限制级内容是否已用邀请码解锁。服务端判定，前端只读它决定"填码"还是"勾开关"。 */
    ratingUnlocked: false,
    /** 个人简介（最多 20 字）。存在账号上，用户中心读它回填输入框。 */
    bio: '',
    reviewPermissions: [],
    /**
     * 现在真的能用的审核权类别。它与 reviewPermissions 的区别就是「规范确认」这道闸门：
     * 管理员批准了但用户还没读规范时，reviewPermissions 有值而这里是空的，权限不生效。
     * 生效权限由服务端会话接口用 reviewActive 返回，前端直接使用。
     */
    reviewActive: [],
    /** 已授权但还没确认规范：界面据此弹一次规范确认窗，并给用户中心挂个红点。 */
    reviewRulesPending: false,
    /** 机房 / 广播 IP 登录后待完成的二次人机验证状态 */
    humanVerifyRequired: false,
    ipRisk: null,
    /** 图片 id → { likes, liked }，用于避免重复请求 */
    cache: new Map(),
  };

  // 首次身份探测是异步的。App/Gallery 如果在它完成前读取 Auth.canBrowse，
  // 已登录用户也会被短暂当成游客，出现登录弹层闪现或多发一轮 401 请求。
  // ready 只代表“首轮探测已经结束”（成功或失败），后续登录/退出仍走 refreshSession。
  let resolveReady;
  const ready = new Promise((resolve) => { resolveReady = resolve; });

  // ---- 会话 ----

  let sessionReqSeq = 0;

  async function refreshSession() {
    const reqSeq = ++sessionReqSeq;
    let s;
    try {
      s = await API.userSession();
    } catch (err) {
      if (reqSeq !== sessionReqSeq) return state.authenticated;
      toast(err?.message || t('api.requestFailedStatus', { status: err?.status || 0 }), 'err');
      // 瞬态网络/5xx 故障不覆盖既有身份态，避免误触发管理退出或清空邮箱绑定流程。
      return state.authenticated;
    }
    if (reqSeq !== sessionReqSeq) return state.authenticated;
    if (!s || typeof s !== 'object') s = { authenticated: false, isAdmin: false };
    state.authenticated = !!s.authenticated;
    state.isAdmin = !!s.isAdmin;
    state.user = s.user || null;
    state.likesGiven = s.likesGiven || 0;
    state.ratingTags = Array.isArray(s.ratingTags) ? s.ratingTags.slice() : [];
    state.ratingUnlocked = s.ratingUnlocked === true;
    state.bio = typeof s.bio === 'string' ? s.bio : '';
    state.reviewPermissions = Array.isArray(s.reviewPermissions) ? s.reviewPermissions.slice() : [];
    state.reviewActive = Array.isArray(s.reviewActive) ? s.reviewActive.slice() : [];
    state.reviewRulesPending = s.reviewRulesPending === true;
    state.humanVerifyRequired = s.humanVerifyRequired === true;
    state.ipRisk = s.ipRisk || null;
    state.cache.clear();
    renderChip();
    // 已经有身份就不该再让登录框挡着。管理端登录也走这条：登录框可能是在访客状态下被门禁弹出来的。
    if (canBrowse() && $('authModal') && !$('authModal').classList.contains('is-hidden')) closeAuth();
    if (state.authenticated && state.humanVerifyRequired && Date.now() >= hvPassedUntil) openHumanVerify(state.ipRisk);
    else closeHumanVerify();
    // detail 带上 isAdmin 与 canBrowse：消费方要判的是「能不能浏览」，而 authenticated 对管理员恒为
    // false（管理员不是普通用户），按它判断会把站长自己挡在门外。
    document.dispatchEvent(new CustomEvent('user:changed', {
      detail: {
        authenticated: state.authenticated, isAdmin: state.isAdmin, canBrowse: canBrowse(), user: state.user,
        ratingUnlocked: state.ratingUnlocked, ratingTags: state.ratingTags.slice(),
        reviewActive: state.reviewActive.slice(), reviewRulesPending: state.reviewRulesPending,
      },
    }));
    return state.authenticated;
  }

  /** 能否浏览图库：普通用户登录，或带管理员会话（站长不该被自己的门禁挡住） */
  function canBrowse() { return state.authenticated || state.isAdmin; }

  function renderChip() {
    const chip = $('userChip');
    const btn = $('btnUserLogin');
    if (!chip || !btn) return;

    const signedIn = state.authenticated && !!state.user;
    $('btnUserUpload')?.classList.toggle('is-hidden', !signedIn);

    // 用户名按钮里还有图标与折叠箭头两个子元素，只能写进 #userNameText，
    // 直接写 textContent 会把它们一起抹掉。
    const nameText = $('userNameText');
    // 两套会话各有一颗自己的「退出」。原先只有一颗，它按「chip 当前显示谁」去猜该退哪一个，
    // 于是站长与普通账号同时在线时只能退掉其中一个、另一个没有任何入口（顶栏那颗退的是
    // 普通账号，管理会话只留在管理面板里），两颗按钮还会挤在同一个位置上。
    const adminChip = $('adminChip');

    if (signedIn) {
      chip.classList.remove('is-hidden');
      btn.classList.add('is-hidden');
      if (nameText) nameText.textContent = state.user.username;
      $('userName').title = t('nav.signedInUserCenterTitle', { name: state.user.username, count: state.likesGiven });
    } else {
      chip.classList.add('is-hidden');
      btn.classList.remove('is-hidden');
      // 只有管理员会话时，这个按钮的含义是「再登录一个普通账号」；两套会话都没有时是「登录 / 注册」。
      // 文案必须跟着身份走：chip 上写着「站长」而旁边一个「登录 / 注册」，读起来是自相矛盾的两句话。
      setText(btn, state.isAdmin ? 'nav.loginUserAccount' : 'nav.loginOrRegister');
    }
    adminChip?.classList.toggle('is-hidden', !state.isAdmin);
  }

  // ---- 弹层 ----

  let pendingAfterLogin = null;

  let hvPassedUntil = 0;

  function openAuth(reason, afterLogin) {
    pendingAfterLogin = afterLogin || null;
    const hint = $('authHint');
    if (hint) hint.textContent = reason || t('auth.loginRequired');
    $('authError').textContent = '';
    $('authModal').classList.remove('is-hidden');
    UI.syncModalScroll();
    setTimeout(() => { const f = $('userLoginName'); if (f) f.focus(); }, 60);
  }

  function closeAuth() {
    $('authModal').classList.add('is-hidden');
    stopAllEmailPolls();
    pendingAfterLogin = null;
    UI.syncModalScroll();
    // 访客未登录时关闭登录弹层，若停留在需登录的空白社区页，自动回退随机主页
    if (!canBrowse() && document.body.dataset.view === 'community' && window.App) {
      App.showView('hero');
    }
  }

  function switchAuthTab(which) {
    document.querySelectorAll('.auth-tab').forEach((t) => {
      const on = t.dataset.authtab === which;
      t.classList.toggle('is-active', on);
      t.setAttribute('aria-selected', on ? 'true' : 'false');
    });
    $('loginFormUser').classList.toggle('is-hidden', which !== 'login');
    $('registerFormUser').classList.toggle('is-hidden', which !== 'register');
    $('resetFormUser')?.classList.toggle('is-hidden', which !== 'reset');
    $('authError').textContent = '';
  }

  // ---- 邮箱反向收信验证状态管理（注册 / 快捷登录 / 找回口令共用） ----

  const emailFlows = {
    register: { challengeId: '', email: '', verified: false, polling: false, timer: null, pollNow: null },
    login: { challengeId: '', email: '', verified: false, polling: false, timer: null, pollNow: null },
    reset: { challengeId: '', email: '', verified: false, polling: false, timer: null, pollNow: null },
  };

  function stopEmailPoll(purpose) {
    const f = emailFlows[purpose];
    if (!f) return;
    if (f.timer) {
      clearInterval(f.timer);
      f.timer = null;
    }
    f.polling = false;
  }

  function stopAllEmailPolls() {
    stopEmailPoll('register');
    stopEmailPoll('login');
    stopEmailPoll('reset');
  }

  function bindEmailFlow(cfg) {
    const startBtn = $(cfg.startBtn);
    const emailInput = $(cfg.emailInput);
    const box = $(cfg.box);
    const addrEl = $(cfg.addr);
    const codeEl = $(cfg.code);
    const copyAddrBtn = $(cfg.copyAddr);
    const copyCodeBtn = $(cfg.copyCode);
    const mailtoLink = $(cfg.mailto);
    const statusEl = $(cfg.status);
    if (!startBtn || !emailInput || !box) return;

    const flow = emailFlows[cfg.purpose];

    copyAddrBtn?.addEventListener('click', async () => {
      const text = addrEl.textContent.trim();
      if (await UI.copyText(text)) toast(t('email.addressCopied'), 'ok');
      else toast(text, '');
    });
    copyCodeBtn?.addEventListener('click', async () => {
      const text = codeEl.textContent.trim();
      if (await UI.copyText(text)) toast(t('email.codeCopied'), 'ok');
      else toast(text, '');
    });

    emailInput.addEventListener('input', () => {
      if (flow.email && emailInput.value.trim().toLowerCase() !== flow.email) {
        stopEmailPoll(cfg.purpose);
        flow.challengeId = '';
        flow.verified = false;
        box.classList.add('is-hidden');
      }
    });

    startBtn.addEventListener('click', async () => {
      const email = emailInput.value.trim();
      $('authError').textContent = '';
      if (!email) {
        $('authError').textContent = t('auth.errEmptyEmail');
        emailInput.focus();
        return;
      }
      startBtn.disabled = true;
      setText(startBtn, 'email.startingBtn');
      stopEmailPoll(cfg.purpose);
      try {
        const res = await API.emailVerifyStart(email, cfg.purpose);
        flow.challengeId = res.challengeId;
        flow.email = res.email;
        flow.verified = false;
        if (addrEl) addrEl.textContent = res.verifyAddress || 'verify@akie.dpdns.org';
        if (codeEl) codeEl.textContent = res.code || '—';
        if (mailtoLink) mailtoLink.href = res.mailtoUrl || `mailto:${res.verifyAddress}`;
        if (statusEl) {
          statusEl.className = 'email-verify-status is-waiting';
          setText(statusEl, 'email.waitingStatus');
        }
        box.classList.remove('is-hidden');
        toast(t('email.startedToast'), 'ok');

        const pollOnce = async () => {
          if (!flow.challengeId || flow.verified || flow.polling) {
            if (!flow.challengeId) stopEmailPoll(cfg.purpose);
            return;
          }
          const cid = flow.challengeId;
          flow.polling = true;
          try {
            const st = await API.emailVerifyStatus(cid);
            if (flow.challengeId !== cid) return;
            if (st.verified) {
              flow.verified = true;
              stopEmailPoll(cfg.purpose);
              if (statusEl) {
                statusEl.className = 'email-verify-status is-ok';
                setText(statusEl, 'email.verifiedStatus');
              }
              if (typeof cfg.onVerified === 'function') cfg.onVerified(flow);
            } else if (st.expired) {
              stopEmailPoll(cfg.purpose);
              flow.challengeId = '';
              if (statusEl) {
                statusEl.className = 'email-verify-status is-expired';
                setText(statusEl, 'email.expiredStatus');
              }
            }
          } catch (_) { /* 静默重试下一次轮询 */ }
          finally {
            if (flow.challengeId === cid) flow.polling = false;
          }
        };
        flow.pollNow = pollOnce;
        flow.timer = setInterval(pollOnce, 2500);
      } catch (err) {
        $('authError').textContent = authErrorText(err, 'email.startFailed');
      } finally {
        startBtn.disabled = false;
        setText(startBtn, 'email.resendBtn');
      }
    });
  }

  const wakeActiveEmailPolls = () => {
    for (const f of Object.values(emailFlows)) {
      if (f.challengeId && !f.verified && typeof f.pollNow === 'function') f.pollNow();
    }
  };
  document.addEventListener('visibilitychange', () => {
    if (!document.hidden) wakeActiveEmailPolls();
  });
  window.addEventListener('focus', wakeActiveEmailPolls);

  // ---- 机房 / 广播 IP 自研 Google reCAPTCHA 风格二次人机验证 ----

  // 题目接口以中文图形名标识目标。
  const shapeKeys = new Map([
    ['五角星', 'captcha.shapeStar'],
    ['爱心', 'captcha.shapeHeart'],
    ['月亮', 'captcha.shapeMoon'],
    ['菱形', 'captcha.shapeDiamond'],
    ['三角形', 'captcha.shapeTriangle'],
    ['樱花', 'captcha.shapeSakura'],
  ]);

  const hvState = {
    challengeId: '',
    powSalt: '',
    powBits: 12,
    selected: new Set(),
    busy: false,
    afterVerified: null,
  };

  function hexPrefixZeroBits(hex, bits) {
    const full = Math.floor(bits / 4);
    const rem = bits % 4;
    for (let i = 0; i < full; i++) if (hex[i] !== '0') return false;
    if (rem > 0) {
      const v = parseInt(hex[full], 16);
      if ((v >> (4 - rem)) !== 0) return false;
    }
    return true;
  }

  async function sha256Hex(text) {
    const enc = new TextEncoder().encode(text);
    const buf = await crypto.subtle.digest('SHA-256', enc);
    return Array.from(new Uint8Array(buf), (b) => b.toString(16).padStart(2, '0')).join('');
  }

  async function solvePow(salt, bits) {
    for (let n = 0; n < 300000; n++) {
      const nonce = String(n);
      const h = await sha256Hex(`${salt}:${nonce}`);
      if (hexPrefixZeroBits(h, bits)) return nonce;
      if ((n & 511) === 511) await new Promise((r) => setTimeout(r, 0));
    }
    return '0';
  }

  function formatRiskText(risk) {
    if (!risk) return t('captcha.defaultReason');
    let label = risk.label || t('captcha.riskProxy');
    if (risk.category === 'datacenter') {
      label = t(risk.edgeCountry === 'T1' ? 'captcha.riskTor' : 'captcha.riskDatacenter');
    } else if (risk.category === 'broadcast') {
      label = t('captcha.riskBroadcast', { registration: risk.rirCountry, exit: risk.edgeCountry });
    }
    const parts = [label];
    if (risk.asn) parts.push(`AS${risk.asn}`);
    if (risk.org) parts.push(risk.org);
    return t('captcha.reasonWithRisk', { risk: parts.join(' · ') });
  }

  function openHumanVerify(risk, afterVerified) {
    const modal = $('humanVerifyModal');
    if (!modal) return;
    if (typeof afterVerified === 'function') hvState.afterVerified = afterVerified;
    const badge = $('hvRiskBadge');
    if (badge) badge.textContent = formatRiskText(risk || state.ipRisk);
    const err = $('hvError');
    if (err) err.textContent = '';
    const box = $('hvCheckboxBox');
    const lbl = $('hvCheckboxLabel');
    const btn = $('hvCheckboxBtn');
    if (box) { box.className = 'hv-checkbox-box'; box.textContent = ''; }
    if (lbl) setText(lbl, 'captcha.notRobot');
    if (btn) { btn.disabled = false; btn.setAttribute('aria-pressed', 'false'); }
    $('hvGridWrap')?.classList.add('is-hidden');
    modal.classList.remove('is-hidden');
    UI.syncModalScroll();
  }

  function closeHumanVerify() {
    const modal = $('humanVerifyModal');
    if (!modal || modal.classList.contains('is-hidden')) return;
    modal.classList.add('is-hidden');
    hvState.challengeId = '';
    hvState.selected.clear();
    UI.syncModalScroll();
  }

  async function loadHumanChallenge() {
    if (hvState.busy) return;
    hvState.busy = true;
    const box = $('hvCheckboxBox');
    const err = $('hvError');
    const grid = $('hvGrid');
    if (err) err.textContent = '';
    if (box) { box.className = 'hv-checkbox-box is-loading'; box.textContent = ''; }
    try {
      const ch = await API.captchaNew();
      hvState.challengeId = ch.challengeId;
      hvState.powSalt = ch.powSalt;
      hvState.powBits = ch.powBits || 12;
      hvState.selected.clear();
      const target = $('hvPromptTarget');
      const targetKey = shapeKeys.get(ch.targetLabel);
      if (target) target.textContent = targetKey ? t(targetKey) : ch.targetLabel || t('captcha.targetShape');
      if (grid) {
        grid.textContent = '';
        (ch.tiles || []).forEach((uri, idx) => {
          const tile = document.createElement('button');
          tile.type = 'button';
          tile.className = 'hv-tile';
          tile.setAttribute('aria-pressed', 'false');
          tile.setAttribute('aria-label', t('captcha.tileAria', { index: idx + 1 }));
          const im = document.createElement('img');
          im.src = uri;
          im.alt = '';
          im.draggable = false;
          const badge = document.createElement('span');
          badge.className = 'hv-tile-check';
          badge.textContent = '✓';
          tile.append(im, badge);
          tile.addEventListener('click', () => {
            if (hvState.selected.has(idx)) {
              hvState.selected.delete(idx);
              tile.classList.remove('is-selected');
              tile.setAttribute('aria-pressed', 'false');
            } else {
              hvState.selected.add(idx);
              tile.classList.add('is-selected');
              tile.setAttribute('aria-pressed', 'true');
            }
          });
          grid.appendChild(tile);
        });
      }
      $('hvGridWrap')?.classList.remove('is-hidden');
      if (box) box.className = 'hv-checkbox-box is-active';
    } catch (e) {
      if (err) err.textContent = e.message || t('captcha.loadFailed');
      if (box) box.className = 'hv-checkbox-box';
    } finally {
      hvState.busy = false;
    }
  }

  async function submitHumanChallenge() {
    if (hvState.busy || !hvState.challengeId) return;
    const err = $('hvError');
    const vbtn = $('hvVerifyBtn');
    const box = $('hvCheckboxBox');
    const lbl = $('hvCheckboxLabel');
    if (hvState.selected.size === 0) {
      if (err) err.textContent = t('captcha.selectAtLeastOne');
      return;
    }
    hvState.busy = true;
    if (err) err.textContent = '';
    if (vbtn) { vbtn.disabled = true; setText(vbtn, 'captcha.verifyingBtn'); }
    try {
      const nonce = await solvePow(hvState.powSalt, hvState.powBits);
      await API.captchaVerify(hvState.challengeId, Array.from(hvState.selected).sort((a, b) => a - b), nonce);
      state.humanVerifyRequired = false;
      hvPassedUntil = Date.now() + 4000;
      if (box) { box.className = 'hv-checkbox-box is-passed'; box.textContent = '✓'; }
      if (lbl) setText(lbl, 'captcha.passedLabel');
      $('hvGridWrap')?.classList.add('is-hidden');
      toast(t('captcha.passedToast'), 'ok');
      const cb = hvState.afterVerified;
      hvState.afterVerified = null;
      await refreshSession();
      setTimeout(() => {
        closeHumanVerify();
        if (typeof cb === 'function') cb();
      }, 450);
    } catch (e) {
      if (err) err.textContent = e.message || t('captcha.verifyFailed');
      hvState.busy = false;
      if (e.payload && e.payload.retry) {
        await loadHumanChallenge();
      }
    } finally {
      hvState.busy = false;
      if (vbtn) { vbtn.disabled = false; setText(vbtn, 'captcha.verifyBtn'); }
    }
  }

  function bindHumanVerify() {
    $('hvCheckboxBtn')?.addEventListener('click', () => {
      if (hvState.busy) return;
      $('hvCheckboxBtn').setAttribute('aria-pressed', 'true');
      loadHumanChallenge();
    });
    $('hvRefreshBtn')?.addEventListener('click', () => loadHumanChallenge());
    $('hvVerifyBtn')?.addEventListener('click', () => submitHumanChallenge());
    $('hvLogoutBtn')?.addEventListener('click', async () => {
      await API.userLogout().catch(() => {});
      hvState.afterVerified = null;
      closeHumanVerify();
      await refreshSession();
      toast(t('auth.logoutSuccess'));
    });
    document.addEventListener('user:human-verify-required', () => {
      state.humanVerifyRequired = true;
      openHumanVerify(state.ipRisk);
    });
  }

  async function afterAuthSuccess(message, authResult) {
    const cb = pendingAfterLogin;
    closeAuth();
    if (authResult && authResult.humanVerifyRequired) {
      state.humanVerifyRequired = true;
      state.ipRisk = authResult.ipRisk || null;
      await refreshSession();
      openHumanVerify(authResult.ipRisk, cb);
      return;
    }
    await refreshSession();
    toast(message, 'ok');
    if (typeof cb === 'function') cb();
  }

  function bindAuth() {
    bindHumanVerify();
    $('btnUserLogin').addEventListener('click', () => {
      if (window.App && App.closeNavDrawer) App.closeNavDrawer();
      openAuth();
    });
    $('authClose').addEventListener('click', closeAuth);
    $('authBackdrop').addEventListener('click', closeAuth);
    document.querySelectorAll('.auth-tab').forEach((t) => {
      t.addEventListener('click', () => switchAuthTab(t.dataset.authtab));
    });

    const setLoginMode = (mode) => {
      const isMail = mode === 'mail';
      $('loginModePwd')?.classList.toggle('is-active', !isMail);
      $('loginModeMail')?.classList.toggle('is-active', isMail);
      $('loginPwdFields')?.classList.toggle('is-hidden', isMail);
      $('loginMailFields')?.classList.toggle('is-hidden', !isMail);
      $('authError').textContent = '';
    };
    $('loginModePwd')?.addEventListener('click', () => setLoginMode('pwd'));
    $('loginModeMail')?.addEventListener('click', () => setLoginMode('mail'));
    $('btnGoResetPwd')?.addEventListener('click', () => switchAuthTab('reset'));

    bindEmailFlow({
      purpose: 'register',
      emailInput: 'userRegEmail',
      startBtn: 'regEmailStartBtn',
      box: 'regVerifyBox',
      addr: 'regVerifyAddr',
      code: 'regVerifyCode',
      copyAddr: 'regCopyAddr',
      copyCode: 'regCopyCode',
      mailto: 'regMailtoLink',
      status: 'regVerifyStatus',
      onVerified: () => toast(t('auth.emailVerifiedRegister'), 'ok'),
    });

    bindEmailFlow({
      purpose: 'login',
      emailInput: 'loginEmailInput',
      startBtn: 'loginEmailStartBtn',
      box: 'loginVerifyBox',
      addr: 'loginVerifyAddr',
      code: 'loginVerifyCode',
      copyAddr: 'loginCopyAddr',
      copyCode: 'loginCopyCode',
      mailto: 'loginMailtoLink',
      status: 'loginVerifyStatus',
      onVerified: async (flow) => {
        try {
          const r = await API.userEmailLogin(flow.email, flow.challengeId);
          flow.challengeId = '';
          await afterAuthSuccess(t('auth.welcomeBack', { name: r.user.username }), r);
        } catch (err) {
          $('authError').textContent = authErrorText(err, 'auth.emailLoginFailed');
        }
      },
    });

    bindEmailFlow({
      purpose: 'reset',
      emailInput: 'resetEmailInput',
      startBtn: 'resetEmailStartBtn',
      box: 'resetVerifyBox',
      addr: 'resetVerifyAddr',
      code: 'resetVerifyCode',
      copyAddr: 'resetCopyAddr',
      copyCode: 'resetCopyCode',
      mailto: 'resetMailtoLink',
      status: 'resetVerifyStatus',
      onVerified: () => toast(t('auth.emailVerifiedReset'), 'ok'),
    });

    $('loginFormUser').addEventListener('submit', async (event) => {
      event.preventDefault();
      if (!$('loginMailFields')?.classList.contains('is-hidden')) return;
      const btn = $('userLoginBtn');
      $('authError').textContent = '';
      btn.disabled = true; setText(btn, 'auth.signingIn');
      try {
        const r = await API.userLogin($('userLoginName').value.trim(), $('userLoginPass').value);
        $('userLoginPass').value = '';
        await afterAuthSuccess(t('auth.welcomeBack', { name: r.user.username }), r);
      } catch (err) {
        $('authError').textContent = authErrorText(err, 'auth.loginFailed');
      } finally {
        btn.disabled = false; setText(btn, 'auth.loginBtn');
      }
    });

    $('registerFormUser').addEventListener('submit', async (event) => {
      event.preventDefault();
      const btn = $('userRegBtn');
      $('authError').textContent = '';
      const email = ($('userRegEmail')?.value || '').trim();
      const flow = emailFlows.register;
      if (!email) {
        $('authError').textContent = t('auth.supportedEmailRequired');
        return;
      }
      if (!flow.challengeId || !flow.verified) {
        $('authError').textContent = t('auth.errEmailNotVerified');
        return;
      }

      btn.disabled = true; setText(btn, 'auth.registering');
      try {
        const r = await API.register(
          $('userRegName').value.trim(),
          $('userRegPass').value,
          $('userRegPass2').value,
          email,
          flow.challengeId,
        );
        $('userRegPass').value = ''; $('userRegPass2').value = '';
        flow.challengeId = ''; flow.verified = false;
        $('regVerifyBox')?.classList.add('is-hidden');
        await afterAuthSuccess(t('auth.welcomeRegister', { name: r.user.username }), r);
      } catch (err) {
        $('authError').textContent = authErrorText(err, 'auth.registerFailed');
      } finally {
        btn.disabled = false; setText(btn, 'auth.registerAndLoginBtn');
      }
    });

    $('resetFormUser')?.addEventListener('submit', async (event) => {
      event.preventDefault();
      const btn = $('resetSubmitBtn');
      $('authError').textContent = '';
      const email = ($('resetEmailInput')?.value || '').trim();
      const flow = emailFlows.reset;
      if (!email || !flow.challengeId || !flow.verified) {
        $('authError').textContent = t('auth.errEmailNotVerified');
        return;
      }
      btn.disabled = true; setText(btn, 'auth.resetting');
      try {
        const r = await API.resetPassword(
          email,
          flow.challengeId,
          $('resetNewPass').value,
          $('resetNewPass2').value,
        );
        $('resetNewPass').value = ''; $('resetNewPass2').value = '';
        flow.challengeId = ''; flow.verified = false;
        $('resetVerifyBox')?.classList.add('is-hidden');
        await afterAuthSuccess(t('auth.welcomeReset', { name: r.user.username }), r);
      } catch (err) {
        $('authError').textContent = authErrorText(err, 'auth.resetFailed');
      } finally {
        btn.disabled = false; setText(btn, 'auth.resetAndLoginBtn');
      }
    });

    // 顶栏这颗只退普通账号：管理会话有自己的一颗（#btnAdminLogout）。
    // 原先它按「chip 显示谁」猜该退谁，站长与普通账号同时在线时就会出现「点了退出却退错了」。
    $('btnUserLogout').addEventListener('click', async () => {
      if (!state.authenticated) return;
      await API.userLogout().catch(() => {});
      await refreshSession();
      toast(t(state.isAdmin ? 'auth.userLogoutWithAdmin' : 'auth.logoutSuccess'));
    });

    // 站长那颗：只清 sakura_session，动不到普通账号。
    $('btnAdminLogout')?.addEventListener('click', async () => {
      if (!state.isAdmin) return;
      await API.logout();
      await refreshSession();
      toast(t(state.authenticated ? 'auth.adminLogoutWithUser' : 'auth.logoutSuccess'));
    });
  }

  // ---- 点赞 ----

  /**
   * 红心按钮：绝对定位锚在图片/缩略图盒子上，位置敏感（改锚点会让红心漂移）。
   * @param {object} item 图片卡片
   * @param {{likes?:number, liked?:boolean, large?:boolean, onChange?:(liked:boolean, likes:number)=>void}} opts
   */
  function likeButton(item, opts) {
    const o = opts || {};
    let liked = !!o.liked;
    let likes = Number.isFinite(o.likes) ? o.likes : 0;

    const btn = document.createElement('button');
    btn.type = 'button';
    btn.className = 'like-btn' + (o.large ? ' is-large' : '');
    btn.setAttribute('aria-label', t('auth.likeAria', { name: item.name }));
    // 文案要分清三种身份。只写「登录后可以点赞」对站长是错的：他已经登录了（以管理员身份），
    // 而点赞要的是普通用户账号，提示语得说清差在哪，否则看起来就是登录状态自己跟自己矛盾。
    btn.title = state.authenticated
      ? t('auth.likeToggleTitle')
      : t(state.isAdmin ? 'auth.likeUserAccountRequired' : 'auth.likeLoginRequired');

    const paint = () => {
      btn.classList.toggle('is-liked', liked);
      btn.classList.toggle('is-guest', !state.authenticated);
      const count = Number.isFinite(Number(likes)) && Number(likes) > 0 ? Math.floor(Number(likes)) : 0;
      btn.textContent = '';
      const iconEl = document.createElement('span');
      iconEl.dataset.icon = liked ? 'heartFilled' : 'heart';
      const numEl = document.createElement('span');
      numEl.className = 'n';
      numEl.textContent = count > 0 ? String(count) : '';
      btn.append(iconEl, numEl);
      if (window.Icons) Icons.inject(btn);
    };
    paint();

    btn.addEventListener('click', async (event) => {
      event.stopPropagation();
      event.preventDefault();

      if (!ensureAuthenticated(
        t(state.isAdmin ? 'auth.likeUserAccountRequired' : 'auth.likeLoginRequired'),
        () => { btn.click(); },
      )) {
        return;
      }

      // 乐观更新：先动 UI，失败再回滚
      const prevLiked = liked, prevLikes = likes;
      liked = !liked;
      likes = Math.max(0, likes + (liked ? 1 : -1));
      paint();

      try {
        const r = await API.toggleLike(item.id);
        liked = r.liked;
        likes = r.likes;
        state.cache.set(item.id, { likes, liked });
        paint();
        if (typeof o.onChange === 'function') o.onChange(liked, likes);
        document.dispatchEvent(new CustomEvent('like:changed', { detail: { id: item.id, liked, likes } }));
        if (state.authenticated) {
          state.likesGiven += liked ? 1 : -1;
          renderChip();
        }
        if (liked) toast(t('auth.likedToast'), 'ok');
      } catch (err) {
        liked = prevLiked; likes = prevLikes; paint();
        if (err.status === 401) openAuth(t('auth.likeLoginRequired'), () => { btn.click(); });
        else toast(authErrorText(err, 'common.failed'), 'err');
      }
    });

    return btn;
  }

  function ensureAuthenticated(reason, afterLogin) {
    if (state.authenticated) return true;
    openAuth(reason, afterLogin);
    return false;
  }

  const Auth = {
    state,
    ready,
    refreshSession,
    /** 分级设置保存成功后由 rating.js 回写，避免界面出现「服务端已改、本地还是旧值」。 */
    setRatingTags(tags) { state.ratingTags = Array.isArray(tags) ? tags.slice() : []; },
    get ratingTags() { return state.ratingTags.slice(); },
    get ratingUnlocked() { return state.ratingUnlocked; },
    get bio() { return state.bio; },
    openAuth,
    closeAuth,
    ensureAuthenticated,
    likeButton,
    get authenticated() { return state.authenticated; },
    get isAdmin() { return state.isAdmin; },
    get reviewPermissions() { return state.reviewPermissions.slice(); },
    get reviewActive() { return state.reviewActive.slice(); },
    get reviewRulesPending() { return state.reviewRulesPending; },
    /** 这个类别现在能不能直接用（＝已授权且已确认规范）。 */
    canReview(kind) { return state.reviewActive.includes(kind); },
    get canBrowse() { return canBrowse(); },
    /**
     * 能不能下载原图。游客可以**查看**原图（图库与主图的「查看原图」都不受限），
     * 但界面不给他下载入口 —— 这是站点的产品取向，不是权限模型：字节既然能显示就能被保存。
     */
    get canDownload() { return canBrowse(); },
    get user() { return state.user; },
    requireLogin(reason, afterLogin) { openAuth(reason, afterLogin); },
  };

  window.Auth = Auth;

  document.addEventListener('DOMContentLoaded', async () => {
    bindAuth();
    try {
      await refreshSession();
    } finally {
      // 网络失败也必须放行应用启动；此时 refreshSession 已把状态落到游客兜底。
      resolveReady();
    }
  });
})();
