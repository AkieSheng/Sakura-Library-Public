/* 首页公告、使用说明与作者联系方式。设置内容只作为纯文本展示。

   站点公告多一道「读完才放行」的闸：正文划到最底部之后才开始 3 秒倒计时，倒计时走完
   底部那颗「♥开始探索♥」才可点。它是站长要求的 —— 公告里写着站点规则与邀请码怎么领，
   一眼不看直接关掉等于没写。另外两个入口（使用说明 / 联系我们）是随手翻阅的参考页，
   不设倒计时，按钮就叫「知道了」。

   这张弹层没有 ✕ 与背景点击关闭：公告的出口就是那颗底部按钮（见 index.html 的注释）。 */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const t = (key, params) => (window.I18n ? window.I18n.t(key, params) : key);
  let announcementShown = false;
  let currentKind = '';
  // 自动弹出的公告被关掉后，本机不再为同一份公告自动弹第二次；站长改了公告文本就是新的一份，
  // 会重新弹。手动点「站点公告」按钮任何时候都能看，不受这个记忆影响。
  const SEEN_KEY = 'announcementSeen';
  let autoAnnouncementHash = null;
  let lastFocus = null;

  /** 公告倒计时秒数。规范确认窗是 5 秒，公告短一些 —— 站长给的是 3 秒。 */
  const ANNOUNCE_WAIT_SECONDS = 3;

  let gateTimer = null;
  let gateRaf = 0;
  let gateScrollHandler = null;
  /** 这一份闸门的倒计时已经起过没有。滚动事件与 requestAnimationFrame 可能各触发一次。 */
  let gateCounting = false;
  /** 当前打开的这份是不是公告（决定按钮文案与是否需要读到底）。 */
  let gateActive = false;

  /** 公告文本的短指纹：用来判断「这份公告看过没有」，不必也不该存正文。 */
  function fingerprint(text) {
    let hash = 5381;
    for (let i = 0; i < text.length; i += 1) hash = ((hash << 5) + hash + text.charCodeAt(i)) | 0;
    return String(hash);
  }

  function seenHash() {
    try { return localStorage.getItem(SEEN_KEY) || ''; } catch (_) { return ''; }
  }

  function rememberSeen(hash) {
    try { localStorage.setItem(SEEN_KEY, hash); } catch (_) { /* 隐私模式下写不进去，退化为每次都弹 */ }
  }

  /** 内容是否已经看到底（2px 容差：滚动位置是小数，按精确相等判会让人「明明到底却点不动」）。 */
  function atBottom(el) {
    return el.scrollHeight - el.scrollTop - el.clientHeight <= 2;
  }

  function clearGate() {
    if (gateTimer) { clearInterval(gateTimer); gateTimer = null; }
    if (gateRaf) { cancelAnimationFrame(gateRaf); gateRaf = 0; }
    const body = $('siteInfoBody');
    if (body && gateScrollHandler) { body.removeEventListener('scroll', gateScrollHandler); gateScrollHandler = null; }
    gateCounting = false;
    gateActive = false;
  }

  /** 公告的阅读闸门：读到底 → 3 秒倒计时 → 按钮可点。内容一屏装得下时直接进倒计时。 */
  function armAnnouncementGate() {
    const body = $('siteInfoBody');
    const done = $('siteInfoDone');
    const hint = $('siteInfoGateHint');
    if (!body || !done) return;
    clearGate();
    gateActive = true;

    const startCountdown = () => {
      // 只认第一次。滚动事件与下面那个 requestAnimationFrame 可能各触发一次（先划到底、
      // 同一帧里那次 rAF 才跑），重复进入会留下第二个 interval，而多出来的那个谁也不再持有它 ——
      // `clearGate()` 只清得掉 gateTimer 指向的那一个，于是它稍后仍会把按钮改写成「开始探索」，
      // 而那颗按钮是公告 / 使用说明 / 联系我们三页共用的：这就是「打开使用说明却是开始探索」。
      if (gateCounting || !gateActive) return;
      gateCounting = true;
      if (gateScrollHandler) { body.removeEventListener('scroll', gateScrollHandler); gateScrollHandler = null; }
      if (hint) hint.textContent = '';
      let left = ANNOUNCE_WAIT_SECONDS;
      done.disabled = true;
      done.classList.add('is-waiting');
      done.textContent = t('siteInfo.exploreCountdown', { seconds: left });
      const myTimer = setInterval(() => {
        if (!gateActive || gateTimer !== myTimer || currentKind !== 'announcement') {
          clearInterval(myTimer);
          return;
        }
        left -= 1;
        if (left > 0) {
          done.textContent = t('siteInfo.exploreCountdown', { seconds: left });
          return;
        }
        clearInterval(myTimer);
        gateTimer = null;
        done.disabled = false;
        done.classList.remove('is-waiting');
        done.textContent = t('siteInfo.exploreBtn');
      }, 1000);
      gateTimer = myTimer;
    };

    done.disabled = true;
    done.classList.add('is-waiting');
    done.textContent = t('siteInfo.exploreBtn');
    if (hint) { hint.textContent = t('siteInfo.scrollToBottomHint'); hint.classList.remove('is-hidden'); }
    gateScrollHandler = () => { if (atBottom(body)) startCountdown(); };
    body.addEventListener('scroll', gateScrollHandler, { passive: true });
    gateRaf = requestAnimationFrame(() => {
      gateRaf = 0;
      if (!gateActive) return;
      if (atBottom(body)) startCountdown();
    });
  }

  function close() {
    if (autoAnnouncementHash !== null) {
      rememberSeen(autoAnnouncementHash);
      autoAnnouncementHash = null;
    }
    clearGate();
    $('siteInfoModal').classList.add('is-hidden');
    UI.syncModalScroll();
    if (lastFocus?.focus) lastFocus.focus();
  }

  function renderBody(body, kind, content) {
    body.textContent = content;
    const isGuide = kind === 'guide';
    body.classList.toggle('is-guide', isGuide);
    if (!isGuide) return;
    const frag = document.createDocumentFragment();
    const lines = String(content || '').split('\n');
    for (const raw of lines) {
      const trimmed = raw.trim();
      if (!trimmed) continue;
      if (/^(?:【.+】|\[.+\])$/.test(trimmed)) {
        const h = document.createElement('div');
        h.className = 'guide-section';
        h.textContent = trimmed.slice(1, -1);
        frag.appendChild(h);
        continue;
      }
      const m = /^( *)(?:「([^」]+)」：|"([^"]+)":\s*)(.*)$/.exec(raw);
      if (m) {
        const row = document.createElement('div');
        row.className = 'guide-row' + (m[1].length >= 2 ? ' is-sub' : '');
        const key = document.createElement('span');
        key.className = 'guide-key';
        key.textContent = m[2] || m[3];
        const desc = document.createElement('span');
        desc.className = 'guide-desc';
        desc.textContent = m[4];
        row.appendChild(key);
        row.appendChild(desc);
        frag.appendChild(row);
        continue;
      }
      const p = document.createElement('p');
      p.className = 'guide-plain';
      p.textContent = trimmed;
      frag.appendChild(p);
    }
    body.textContent = '';
    body.appendChild(frag);
  }

  function open(kind, title, content, options) {
    lastFocus = document.activeElement;
    currentKind = kind;
    $('siteInfoTitle').textContent = title;
    renderBody($('siteInfoBody'), kind, content);
    $('siteInfoBody').scrollTop = 0;
    $('siteInfoQr')?.classList.toggle('is-hidden', kind !== 'contact');
    $('siteInfoMeta')?.classList.toggle('is-hidden', kind !== 'announcement');
    $('siteInfoModal').classList.remove('is-hidden');
    document.body.style.overflow = 'hidden';

    const isAnnouncement = kind === 'announcement';
    const done = $('siteInfoDone');
    const hint = $('siteInfoGateHint');
    if (isAnnouncement && !(options && options.noGate)) {
      armAnnouncementGate();
    } else {
      clearGate();
      if (hint) { hint.textContent = ''; hint.classList.add('is-hidden'); }
      done.disabled = false;
      done.classList.remove('is-waiting');
      done.textContent = t('common.gotIt');
      done.focus();
    }
  }

  function defaultGuide() {
    return t('siteInfo.defaultGuide');
  }

  function guideText() {
    const custom = (window.App?.settings?.guide || '').trim();
    return custom || defaultGuide();
  }

  function openAnnouncement() {
    const content = window.App?.settings?.announcement?.trim();
    open('announcement', t('siteInfo.announcementTitle'), content || t('siteInfo.noAnnouncement'));
  }

  let wasAuthenticated = null;

  async function primeAuthState() {
    if (window.Auth && Auth.ready) { try { await Auth.ready; } catch (_) { /* 读取失败按未登录处理 */ } }
    wasAuthenticated = !!(window.Auth && Auth.authenticated);
  }

  const SiteInfo = {
    init() {
      $('btnAnnouncement').addEventListener('click', openAnnouncement);
      $('btnUserGuide').addEventListener('click', () => open('guide', t('siteInfo.guideTitle'), guideText()));
      $('btnContact').addEventListener('click', () => {
        const content = window.App?.settings?.contact?.trim();
        open('contact', t('siteInfo.contactTitle'), content || t('siteInfo.defaultContact'));
      });
      $('siteInfoDone').addEventListener('click', () => {
        if (gateActive && $('siteInfoDone').disabled) return;
        close();
      });
      $('siteInfoBackdrop').addEventListener('click', () => { if (!gateActive) close(); });
      document.addEventListener('keydown', (event) => {
        if (event.key === 'Escape' && !gateActive && !$('siteInfoModal').classList.contains('is-hidden')) close();
      });

      primeAuthState();
      document.addEventListener('user:changed', () => {
        const now = !!(window.Auth && Auth.authenticated);
        const justSignedIn = wasAuthenticated === false && now;
        wasAuthenticated = now;
        if (justSignedIn) SiteInfo.showAnnouncement({ force: true });
      });
    },
    showAnnouncement(options) {
      if (announcementShown && !(options && options.force)) return;
      const content = window.App?.settings?.announcement?.trim();
      if (!content) return;
      const hash = fingerprint(content);
      if (!(options && options.force) && seenHash() === hash) { announcementShown = true; return; }
      announcementShown = true;
      autoAnnouncementHash = hash;
      open('announcement', t('siteInfo.announcementTitle'), content);
    },
    close,
    defaultGuide,
  };

  window.SiteInfo = SiteInfo;
})();
