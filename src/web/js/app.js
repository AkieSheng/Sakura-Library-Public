/* 应用主控：视图路由、主题、背景、首页随机邂逅、全局快捷键。 */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const t = (key, params) => window.I18n.t(key, params);
  const toast = (m, k) => UI.toast(m, k);

  const app = {
    settings: null,
    hero: null,
    heroSeen: [],
    /** 首页随机浏览历史栈（支持全屏灯箱向左回看上一张、向右进入下一张随机）。 */
    heroHistory: [],
    heroHistoryIdx: -1,
    heroPoolBusy: false,
    /** 预取好的下一批随机图（还没显示）。公网上 /random 要 ~1 秒，见 nextRandom 的说明。 */
    heroPool: [],
    heroPoolFetching: false,
    /** 已经预热过的候选：{ id, width }。同一张同一个宽度不重复预热。 */
    heroWarmed: null,
    /** 换图进行中又点了一次：结束后立刻再换一张，不丢点击。 */
    heroPoolPending: false,
    /** 池子是按哪个标签筛选取的；标签变了就作废重取。 */
    heroPoolTag: null,
    view: 'hero',
  };

  const VIEWS = ['hero', 'browse', 'community', 'rank', 'mine', 'user', 'settings', 'admin'];

  // ---- 首屏引导数据 ----
  // 服务端直出首页时内嵌主图、推荐条与背景档位（src/cpp/media_routes.cpp）并预加载关键资源；
  // 公网实测可避免先等 session → settings → random（改前首张 5.5s、尾张 9.1s），读不到则退回接口拉取。
  const homeBoot = (() => {
    const el = $('homeBoot');
    if (!el) return null;
    try {
      const data = JSON.parse(el.textContent || 'null');
      if (!data) return null;
      // 卡片得是能用的（至少有 id）：字段名对不上时宁可整块丢掉、退回接口那条路，
      // 也好过渲染出一排 /img/undefined/160.jpg（实测踩过一次，服务端序列化命名策略写错时就是这样）。
      const usable = (c) => !!(c && typeof c.id === 'string' && c.id);
      if (!usable(data.hero)) data.hero = null;
      data.strip = (Array.isArray(data.strip) ? data.strip : []).filter(usable);
      return data.siteLocked || data.hero || data.strip.length || data.background ? data : null;
    } catch (_) {
      return null;
    }
  })();

  /**
   * 生成当前访问者的身份指纹：涵盖登录态、管理员态、用户 ID、分级解锁状态及已选分级标签。
   * 仅当指纹实际变化时才作废首页候选池与历史并重拉，避免误用静态首屏 boot 快照导致残留。
   */
  function viewerKey() {
    const a = window.Auth;
    if (!a) return '';
    const tags = Array.isArray(a.ratingTags) ? a.ratingTags.slice().sort().join(',') : '';
    return `${!!a.authenticated}|${!!a.isAdmin}|${a.user?.id || ''}|${!!a.ratingUnlocked}|${tags}`;
  }
  let lastHeroViewerKey = '';

  /** 推荐条的日期键与随机种子：有引导数据就以它为准，接口那条路才需要自己按本地日期算。 */
  function stripDayKey() { return (homeBoot && homeBoot.day) || new Date().toDateString(); }
  function stripSeed() { return homeBoot && homeBoot.seed ? homeBoot.seed : dailySeed(); }

  /** 背景图：两档由服务端给（含断点），这里只按屏幕宽度挑一档，与 preload 的 media 用的是同一个断点。 */
  function applyBackgroundFromBoot() {
    const bg = homeBoot && homeBoot.background;
    if (!bg || !bg.small || !bg.large) return false;
    const narrow = window.innerWidth < (bg.breakpoint || 900);
    applyBackgroundImage(narrow ? bg.small : bg.large);
    return true;
  }

  function applyBackgroundImage(url) {
    const layer = $('bgImage');
    if (!layer) return;
    if (url) {
      layer.style.setProperty('--bg-image', `url("${url}")`);
      document.documentElement.style.setProperty('--bg-image', `url("${url}")`);
    } else {
      layer.style.removeProperty('--bg-image');
      document.documentElement.style.setProperty('--bg-image', 'none');
    }
  }

  // ------------------------------------------------------------ 视图切换

  function openNavDrawer() {
    $('sidebar')?.classList.remove('is-open');
    $('sidebarBackdrop')?.classList.add('is-hidden');
    document.body.classList.remove('sidebar-open');
    $('navDrawer')?.classList.add('is-open');
    $('navDrawerBackdrop')?.classList.remove('is-hidden');
    $('navDrawerToggle')?.setAttribute('aria-expanded', 'true');
    document.body.classList.add('nav-drawer-open');
    UI.syncModalScroll();
  }

  function closeNavDrawer() {
    $('navDrawer')?.classList.remove('is-open');
    $('navDrawerBackdrop')?.classList.add('is-hidden');
    $('navDrawerToggle')?.setAttribute('aria-expanded', 'false');
    document.body.classList.remove('nav-drawer-open');
    UI.syncModalScroll();
  }

  function syncDrawerAccount() {
    const nameEl = $('drawerUserName');
    const subEl = $('drawerUserSub');
    const authenticated = !!(window.Auth && Auth.authenticated && Auth.user);
    const isAdmin = !!(window.Auth && Auth.isAdmin);
    if (authenticated) {
      if (nameEl) nameEl.textContent = Auth.user.username;
      if (subEl) subEl.textContent = Auth.user.email || Auth.bio || t('nav.signedIn');
    } else if (isAdmin) {
      if (nameEl) nameEl.textContent = t('nav.adminBadge');
      if (subEl) subEl.textContent = t('nav.adminBadgeTitle');
    } else {
      if (nameEl) nameEl.textContent = t('nav.guestName');
      if (subEl) subEl.textContent = t('nav.guestHint');
    }
  }

  function syncSettingsControls() {
    const theme = document.documentElement.dataset.theme || 'light';
    const isDark = theme === 'dark';
    $('setThemeLight')?.classList.toggle('is-active', !isDark);
    $('setThemeDark')?.classList.toggle('is-active', isDark);
    $('setThemeLight')?.setAttribute('aria-pressed', String(!isDark));
    $('setThemeDark')?.setAttribute('aria-pressed', String(isDark));
    const drawerThemeText = $('drawerThemeText');
    if (drawerThemeText) {
      drawerThemeText.textContent = t(isDark ? 'settingsPage.modeLight' : 'settingsPage.modeDark');
    }
    const drawerThemeIcon = $('drawerThemeBtn')?.querySelector('[data-icon]');
    if (drawerThemeIcon) {
      drawerThemeIcon.dataset.icon = isDark ? 'sun' : 'moon';
      drawerThemeIcon.dataset.iconDone = '0';
      if (window.Icons) Icons.inject($('drawerThemeBtn'));
    }

    const locale = (window.I18n && I18n.locale) || 'zh-CN';
    const isEn = locale === 'en-US';
    $('setLangZh')?.classList.toggle('is-active', !isEn);
    $('setLangEn')?.classList.toggle('is-active', isEn);
    $('setLangZh')?.setAttribute('aria-pressed', String(!isEn));
    $('setLangEn')?.setAttribute('aria-pressed', String(isEn));
    const drawerLangText = $('drawerLangText');
    if (drawerLangText) drawerLangText.textContent = t(isEn ? 'settingsPage.languageZh' : 'settingsPage.languageEn');

    const seed = document.documentElement.dataset.seed || 'sakura';
    document.querySelectorAll('#settingsSeeds .settings-seed-btn').forEach((btn) => {
      const active = btn.dataset.seed === seed;
      btn.classList.toggle('is-active', active);
      btn.setAttribute('aria-pressed', String(active));
    });
  }

  function bindNavDrawer() {
    $('navDrawerToggle')?.addEventListener('click', (e) => {
      e.stopPropagation();
      if ($('navDrawer')?.classList.contains('is-open')) closeNavDrawer();
      else openNavDrawer();
    });
    $('navDrawerClose')?.addEventListener('click', closeNavDrawer);
    $('navDrawerBackdrop')?.addEventListener('click', closeNavDrawer);
    $('brandHome')?.addEventListener('click', () => showView('hero'));
    $('brandHome')?.addEventListener('keydown', (e) => {
      if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); showView('hero'); }
    });
    $('drawerUserProfile')?.addEventListener('click', () => showView('user'));
    $('drawerUserProfile')?.addEventListener('keydown', (e) => {
      if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); showView('user'); }
    });
    $('btnMobileSiteInfo')?.addEventListener('click', () => $('btnAnnouncement')?.click());
    $('drawerThemeBtn')?.addEventListener('click', () => {
      const next = document.documentElement.dataset.theme === 'dark' ? 'light' : 'dark';
      applyTheme(next);
    });
    $('drawerLangBtn')?.addEventListener('click', () => {
      if (!window.I18n) return;
      const next = I18n.locale === 'en-US' ? 'zh-CN' : 'en-US';
      I18n.setLocale(next);
    });

    // 支持手机端左滑手势关闭左侧主导航抽屉
    const drawer = $('navDrawer');
    if (drawer) {
      let startX = 0;
      let startY = 0;
      drawer.addEventListener('touchstart', (e) => {
        if (!e.touches || !e.touches.length) return;
        startX = e.touches[0].clientX;
        startY = e.touches[0].clientY;
      }, { passive: true });
      drawer.addEventListener('touchend', (e) => {
        if (!e.changedTouches || !e.changedTouches.length) return;
        const dx = e.changedTouches[0].clientX - startX;
        const dy = Math.abs(e.changedTouches[0].clientY - startY);
        if (dx < -55 && dy < 70) closeNavDrawer();
      }, { passive: true });
    }

    // 设置页交互：语言 / 明暗主题 / Monet 主题色 / 站点信息入口
    $('setLangZh')?.addEventListener('click', () => I18n.setLocale('zh-CN'));
    $('setLangEn')?.addEventListener('click', () => I18n.setLocale('en-US'));
    $('setThemeLight')?.addEventListener('click', () => applyTheme('light'));
    $('setThemeDark')?.addEventListener('click', () => applyTheme('dark'));
    document.querySelectorAll('#settingsSeeds .settings-seed-btn').forEach((btn) => {
      btn.addEventListener('click', () => {
        UI.applySeed(btn.dataset.seed);
        syncSettingsControls();
      });
    });
    $('setBtnAnnouncement')?.addEventListener('click', () => $('btnAnnouncement')?.click());
    $('setBtnGuide')?.addEventListener('click', () => $('btnUserGuide')?.click());
    $('setBtnContact')?.addEventListener('click', () => $('btnContact')?.click());
    const incogToggle = $('setIncognitoBrowse');
    if (incogToggle) {
      try { incogToggle.checked = localStorage.getItem('sakura_incognito') === '1'; } catch (_) { /* ignore */ }
      incogToggle.addEventListener('change', () => {
        try {
          if (incogToggle.checked) {
            localStorage.setItem('sakura_incognito', '1');
            sessionStorage.removeItem('filters');
          } else {
            localStorage.removeItem('sakura_incognito');
          }
        } catch (_) { /* ignore */ }
      });
    }
    $('btnClearLocalTraces')?.addEventListener('click', () => {
      try {
        const drop = [];
        for (let i = 0; i < localStorage.length; i += 1) {
          const k = localStorage.key(i);
          if (k && k.startsWith('sakura_history_v1:')) drop.push(k);
        }
        drop.forEach((k) => localStorage.removeItem(k));
        localStorage.removeItem('sakura.admin.recent-tags');
        sessionStorage.removeItem('filters');
      } catch (_) { /* ignore */ }
      if (window.Gallery && Gallery.clearFilters) Gallery.clearFilters();
      else if ($('searchInput')) $('searchInput').value = '';
      if (window.UserHub && UserHub.onTracesCleared) UserHub.onTracesCleared();
      revokeHeroBlob({ clearSrc: true });
      if (window.SakuraMedia && SakuraMedia.clear) SakuraMedia.clear();
      UI.toast(t('settingsPage.clearLocalTracesDone'), 'ok');
    });

    document.addEventListener('sakura:media-cleared', () => revokeHeroBlob({ clearSrc: true }));
    document.addEventListener('user:changed', syncDrawerAccount);
    window.addEventListener('i18n:changed', () => {
      syncSettingsControls();
      syncDrawerAccount();
      renderSiteText();
      syncHeroActionsLabel();
      if (lockedSiteSettings && $('siteLockTitle')) {
        $('siteLockTitle').textContent = (window.I18n && I18n.locale === 'en-US' && lockedSiteSettings.siteNameEn)
          ? lockedSiteSettings.siteNameEn
          : (lockedSiteSettings.siteName || '桜色図書館');
      }
      if (app.hero) {
        localizeHeroDownload(app.hero);
        renderHeroTags(app.hero);
      }
    });
    syncSettingsControls();
    syncDrawerAccount();
  }

  let userNavigated = false;
  let adminScriptsLoading = null;
  let adminInitialized = false;
  let adminInitPromise = null;
  const ADMIN_SCRIPTS = [
    '/js/admin.js',
    '/js/admin-site.js',
    '/js/admin-review.js',
    '/js/admin-autotag.js',
  ];

  let deferredLoginReload = false;
  let deferredLoggedIn = false;
  let lockedSiteSettings = null;

  function runAdminInitOnce() {
    if (adminInitialized) return Promise.resolve();
    if (adminInitPromise) return adminInitPromise;
    if (!window.Admin || !Admin.init) return Promise.resolve();
    adminInitPromise = Promise.resolve(Admin.init())
      .then(() => { adminInitialized = true; })
      .finally(() => { adminInitPromise = null; });
    return adminInitPromise;
  }

  function loadScriptOnce(src) {
    return new Promise((resolve, reject) => {
      if (document.querySelector(`script[src^="${src}"]`)) { resolve(); return; }
      const s = document.createElement('script');
      s.src = src;
      s.onload = () => resolve();
      s.onerror = () => {
        s.remove();
        reject(new Error(`Failed to load ${src}`));
      };
      document.body.appendChild(s);
    });
  }

  function ensureAdminLoaded() {
    if (adminInitialized) return Promise.resolve();
    if (adminScriptsLoading) return adminScriptsLoading;
    adminScriptsLoading = ADMIN_SCRIPTS.reduce((chain, src) => chain.then(() => loadScriptOnce(src)), Promise.resolve())
      .then(async () => {
        if (window.Auth && Auth.refreshSession) await Auth.refreshSession();
        await runAdminInitOnce();
      })
      .finally(() => { adminScriptsLoading = null; });
    return adminScriptsLoading;
  }

  function bindDeferredAdminLogin(onSuccessReload) {
    if (typeof onSuccessReload === 'boolean') deferredLoginReload = onSuccessReload;
    const form = $('loginForm');
    if (!form || form.dataset.deferredBound === '1') return;
    form.dataset.deferredBound = '1';
    form.addEventListener('submit', async (event) => {
      if (window.Admin) return;
      event.preventDefault();
      const btn = $('loginBtn');
      const err = $('loginError');
      if (err) err.textContent = '';
      if (btn) btn.disabled = true;
      try {
        if (!deferredLoggedIn) {
          await API.login($('loginUser').value.trim(), $('loginPass').value);
          deferredLoggedIn = true;
          $('loginPass').value = '';
        }
        if (deferredLoginReload) {
          location.reload();
          return;
        }
        await ensureAdminLoaded();
        if (window.Admin && Admin.onShow && !(Admin.state && Admin.state.logged)) await Admin.onShow();
      } catch (e) {
        if (err) err.textContent = e?.message || t('admin.loginFailed');
      } finally {
        if (btn) btn.disabled = false;
      }
    });
  }

  function showSiteLockScreen(settings) {
    const overlay = $('siteLockOverlay');
    if (!overlay) return;
    if (settings) {
      lockedSiteSettings = settings;
      if ($('siteLockTitle')) $('siteLockTitle').textContent = (window.I18n && I18n.locale === 'en-US' && settings.siteNameEn) ? settings.siteNameEn : (settings.siteName || '桜色図書館');
      if ($('siteLockTagline')) $('siteLockTagline').textContent = settings.tagline || '';
      const hintEl = $('siteLockHint');
      if (hintEl) {
        hintEl.textContent = settings.siteAccessHint || '';
        hintEl.classList.toggle('is-hidden', !settings.siteAccessHint);
      }
    }
    overlay.classList.remove('is-hidden');
    UI.syncModalScroll();
    $('siteLockInput')?.focus();
    const form = $('siteLockForm');
    if (form && !form.dataset.bound) {
      form.dataset.bound = '1';
      form.addEventListener('submit', async (event) => {
        event.preventDefault();
        const err = $('siteLockError');
        const btn = $('siteLockSubmit');
        const input = $('siteLockInput');
        if (err) err.textContent = '';
        if (btn) btn.disabled = true;
        try {
          await API.siteUnlock(input ? input.value : '');
          location.reload();
        } catch (e) {
          if (err) err.textContent = e?.message || t('siteLock.wrongPassword');
          if (input) {
            input.value = '';
            input.focus();
          }
        } finally {
          if (btn) btn.disabled = false;
        }
      });
    }
    const adminLink = $('siteLockAdminLink');
    if (adminLink && !adminLink.dataset.bound) {
      adminLink.dataset.bound = '1';
      adminLink.addEventListener('click', () => {
        overlay.classList.add('is-hidden');
        UI.syncModalScroll();
        showView('admin', { fromInit: false });
        bindDeferredAdminLogin(true);
      });
    }
  }

  function showView(name, opts = {}) {
    if (!VIEWS.includes(name)) name = 'hero';
    if (homeBoot?.siteLocked && lockedSiteSettings?.siteLocked && name !== 'admin') {
      showSiteLockScreen(lockedSiteSettings);
      return;
    }
    if (!opts.fromInit) userNavigated = true;
    app.view = name;
    $('sidebar')?.classList.remove('is-open');
    $('sidebarBackdrop')?.classList.add('is-hidden');
    document.body.classList.remove('sidebar-open');
    UI.syncModalScroll();
    closeNavDrawer();

    VIEWS.forEach((v) => {
      const el = $('view-' + v);
      if (el) el.classList.toggle('is-hidden', v !== name);
    });
    if (name === 'hero' && app.settings && app.settings.heroEnabled === false) {
      $('view-hero')?.classList.add('is-hidden');
    }
    document.querySelectorAll('.tab').forEach((tab) => {
      const active = tab.dataset.view === name;
      tab.classList.toggle('is-active', active);
      tab.setAttribute('aria-selected', active ? 'true' : 'false');
    });

    // 只改 hash，保留 ?theme= 之类的查询参数（截图/分享链接会用到）
    if (location.hash !== '#' + name) {
      const targetUrl = location.search + '#' + name;
      if (opts.fromInit || opts.fromHash) history.replaceState(null, '', targetUrl);
      else history.pushState(null, '', targetUrl);
    }
    document.body.dataset.view = name;
    if (!opts.fromInit) window.scrollTo(0, 0);

    if (name === 'admin') {
      if (window.Admin) Admin.onShow();
      else bindDeferredAdminLogin(!!(homeBoot && homeBoot.siteLocked));
    }
    if (name === 'hero' && window.SiteInfo) SiteInfo.showAnnouncement();
    if (name === 'rank' && window.Rank) Rank.onShow();
    if (name === 'community' && window.Community) Community.onShow();
    if (name === 'browse' && window.Gallery) Gallery.onShow();
    if (name === 'mine' && window.UserHub && UserHub.onShowMine) UserHub.onShowMine(opts.subtab);
    if (name === 'user' && window.UserHub && UserHub.onShowUser) UserHub.onShowUser();
    if (name === 'settings') {
      syncSettingsControls();
      if (window.UserHub && UserHub.onShowSettings) UserHub.onShowSettings();
    }
    // 回到首页时重取一张：顺便让红心的「我赞过没」与当前登录状态对齐。
    // keepHero 只给首屏路由用（见 init 末尾）：那时引导数据已经把主图放上去了，
    // 再走一次这条路径等于把刚显示的那张换掉 —— 多一次接口往返，使用者还会看到图闪一下。
    if (name === 'hero' && !opts.keepHero) nextRandom(false);
  }

  // ------------------------------------------------------------ 主题

  function applyTheme(next, { persist = true } = {}) {
    const theme = next === 'dark' ? 'dark' : 'light';
    document.documentElement.dataset.theme = theme;
    document.querySelector('meta[name="theme-color"]').setAttribute('content', theme === 'dark' ? '#241a24' : '#ffd9e8');
    if (persist) {
      try { localStorage.setItem('theme', theme); } catch (_) {}
      if (new URLSearchParams(location.search).has('theme')) {
        const url = new URL(location.href);
        url.searchParams.delete('theme');
        history.replaceState(null, '', url.pathname + url.search + url.hash);
      }
    }
    syncSettingsControls();
  }

  function initTheme() {
    // 主题的初值已由 index.html 里的首屏脚本定好（避免闪一下），这里只同步图标与按钮行为。
    // 若该脚本因故未执行，再兜一次底。
    const systemTheme = window.matchMedia('(prefers-color-scheme: dark)');
    const fromUrl = (location.search.match(/[?&]theme=(light|dark)/) || [])[1];
    let savedTheme = null;
    try { savedTheme = localStorage.getItem('theme'); } catch (_) {}
    const theme = document.documentElement.dataset.theme || fromUrl || savedTheme
      || (systemTheme.matches ? 'dark' : 'light');
    applyTheme(theme, { persist: false });
    systemTheme.addEventListener?.('change', (e) => {
      let curSaved = null;
      try { curSaved = localStorage.getItem('theme'); } catch (_) {}
      if (!new URLSearchParams(location.search).has('theme') && !curSaved) {
        applyTheme(e.matches ? 'dark' : 'light', { persist: false });
      }
    });
    window.addEventListener('i18n:changed', renderVersion);
  }

  // ------------------------------------------------------------ 版本号

  /**
   * 产品版本的**出厂值**。真正的显示值优先取站点设置里的 `version`（站长可在管理面板改），
   * 这里只是接口拿不到设置时的兜底 —— 版本号是运营信息，不该逼着站长为了改一个数字重新部署。
   *
   * 编号规则：`v0.x` 是测试版，公开部署但接口与数据结构都可能变；升到 `v1.0` 表示对外承诺
   * 兼容性。`-dev` 后缀留给未发布的本地构建，当前没有使用。
   *
   * 改这里时同步根 `README.md` 顶部那一行 —— 那是同一件事面向使用者的表述。
   */
  const APP_VERSION = 'v1.7.0';

  function renderVersion() {
    const version = (app.settings && app.settings.version) || APP_VERSION;
    const text = t('siteInfo.versionPrefix', { version });
    const el = $('appVersion');
    if (el) el.textContent = text;
    const sv = $('settingsVersion');
    if (sv) sv.textContent = text;
  }

  // ------------------------------------------------------------ 站点设置

  function renderSiteText() {
    const s = app.settings;
    if (!s) return;
    const name = s.siteName || t('nav.browse');
    $('siteName').textContent = name;
    $('siteNameEn').textContent = s.siteNameEn || '';
    if ($('drawerSiteName')) $('drawerSiteName').textContent = name;
    if ($('drawerSiteNameEn')) $('drawerSiteNameEn').textContent = s.siteNameEn || '';
    $('heroTagline').textContent = s.tagline || t('hero.defaultTagline');
    document.title = s.siteNameEn ? `${name} · ${s.siteNameEn}` : name;
  }

  async function loadSettings() {
    try {
      const s = await API.settings();
      app.settings = s;

      renderSiteText();

      const root = document.documentElement;
      root.style.setProperty('--bg-blur', (s.backgroundBlur ?? 14) + 'px');
      root.style.setProperty('--bg-dim', (s.backgroundDim ?? 28) + '%');

      // 背景图已经在 applyBackgroundFromBoot 里上好了（引导数据带的地址与这里完全相同），
      // 这里只在「没有引导数据」或「设置里根本没有背景」时兜底，避免两条路给出不同结果。
      if (!homeBoot || !homeBoot.background) applyBackgroundImage(s.backgroundUrl || null);

      if (window.Gallery) Gallery.setPageSize(s.pageSize);
      $('view-hero').classList.toggle('is-hidden', app.view !== 'hero' || !s.heroEnabled);
      // 版本号的显示值来自设置，而设置是异步到的：首屏那次调用用的是出厂值，这里补一次
      renderVersion();
      return s;
    } catch (err) {
      toast(err.message || t('siteInfo.settingsLoadFailed'), 'err');
      return null;
    }
  }

  // ------------------------------------------------------------ 首页随机

  /** 登录状态变化后重建首页红心（赞数与我是否赞过都会变）。 */
  function refreshHeroHeart() {
    // 锚点必须是 hero-frame（贴合图片盒子），hero-figure 会占满整行导致红心漂移
    const frame = $('heroFrame');
    if (!frame || !app.hero) return;
    const old = frame.querySelector('.like-btn');
    if (old) old.remove();
    frame.appendChild(window.Auth.likeButton(app.hero, {
      likes: app.hero.likes,
      liked: app.hero.liked,
      large: true,
      onChange: (liked, likes) => {
        app.hero.liked = liked;
        app.hero.likes = likes;
        if (window.Rank) Rank.markDirty();
      },
    }));
  }

  // ---------------------------------------------------------------- 主图加载进度
  //
  // 为什么需要它：库里有 9 MB 的 PNG，最大的那张是 16372×12084 / 100 MB。慢网下原图要下很久，
  // 期间首页只有一张模糊预览，看起来像「卡死了」。这里用流式读取给出**真实字节进度**
  // （响应带 Content-Length，浏览器能算出百分比），显示成图片正中的环形进度。
  //
  // 两个刻意的取舍：
  //  1. 读到的 chunk 直接丢掉，不攒 Buffer —— 读完后 <img> 用同一个 URL，响应是
  //     `Cache-Control: public, max-age=604800`，直接命中 HTTP 缓存，不会重复下载；
  //     攒 Blob 反而会在内存里多留一份（那张 100 MB 的图会额外吃 100 MB）。
  //  2. **不再设「太快就不显示」的阈值**：实测本机原图 51~189ms 就加载完，
  //     阈值一设，环就永远不出现（这正是「看不到环」的原因）。
  //     改成一开始就显示，并且一旦显示就至少停留 RING_MIN_VISIBLE_MS，
  //     否则 50ms 的闪现等于没有反馈。
  const heroLoad = { ctrl: null, seq: 0 };
  const RING_CIRCUMFERENCE = 276.46;   // 2πr，r=44（与 index.html 里的圆环一致）
  const RING_MIN_VISIBLE_MS = 420;     // 已显示就至少留这么久，避免「闪一下等于没有」
  let ringShownAt = 0;
  let ringHideTimer = null;

  function heroProgressBox() {
    const frame = $('heroFrame');
    if (!frame) return null;
    let box = document.getElementById('heroProgress');
    if (!box) {
      // frame 可能被换图逻辑重建，元素不在时补一个，保证进度反馈永远可用
      box = document.createElement('div');
      box.className = 'hero-progress is-hidden';
      box.id = 'heroProgress';
      box.setAttribute('role', 'progressbar');
      box.dataset.i18nAriaLabel = 'hero.progressLabel';
      box.setAttribute('aria-label', t('hero.progressLabel'));
      box.setAttribute('aria-valuemin', '0');
      box.setAttribute('aria-valuemax', '100');
      box.setAttribute('aria-valuenow', '0');
      box.innerHTML =
        '<svg class="hero-progress-ring" viewBox="0 0 100 100" aria-hidden="true">' +
          '<circle class="hero-progress-track" cx="50" cy="50" r="44"></circle>' +
          '<circle class="hero-progress-arc" cx="50" cy="50" r="44"></circle>' +
        '</svg>' +
        '<div class="hero-progress-label">' +
          '<strong class="hero-progress-pct">0%</strong>' +
          '<span class="hero-progress-bytes"></span>' +
        '</div>';
    }
    if (box.parentNode !== frame) frame.appendChild(box);
    return box;
  }

  function setHeroProgress(received, total) {
    const box = heroProgressBox();
    if (!box) return;
    const arc = box.querySelector('.hero-progress-arc');
    const pctEl = box.querySelector('.hero-progress-pct');
    const bytesEl = box.querySelector('.hero-progress-bytes');
    if (box.classList.contains('is-hidden')) ringShownAt = performance.now();
    clearTimeout(ringHideTimer);
    box.classList.remove('is-hidden', 'is-fading');

    if (!total) {
      // 两个场景都会走到这里：
      //  a) 预览图阶段（没有字节进度可报）
      //  b) 服务端没给 Content-Length（分块传输 / 走代理时可能被吃掉）
      // 都退化成不确定进度（细弧自转），b) 顺带把已下载字节数报出来
      box.classList.add('is-indeterminate');
      pctEl.textContent = '';
      if (received) delete bytesEl.dataset.i18n;
      else bytesEl.dataset.i18n = 'common.loading';
      bytesEl.textContent = received ? UI.fmtSize(received) : t('common.loading');
      return;
    }
    box.classList.remove('is-indeterminate');
    const pct = Math.max(0, Math.min(100, Math.round((received / total) * 100)));
    arc.style.strokeDashoffset = String(RING_CIRCUMFERENCE * (1 - pct / 100));
    pctEl.textContent = pct + '%';
    delete bytesEl.dataset.i18n;
    bytesEl.textContent = `${UI.fmtSize(received)} / ${UI.fmtSize(total)}`;
    box.setAttribute('aria-valuenow', String(pct));
  }

  function hideHeroProgress() {
    const box = document.getElementById('heroProgress');
    if (!box) return;
    const finish = () => {
      box.classList.add('is-hidden');
      box.classList.remove('is-indeterminate', 'is-fading');
      const arc = box.querySelector('.hero-progress-arc');
      if (arc) arc.style.strokeDashoffset = String(RING_CIRCUMFERENCE);
      // 文字也要清掉：否则下次加载刚显示的那一瞬间会闪一下上一次的百分比
      const pctEl = box.querySelector('.hero-progress-pct');
      const bytesEl = box.querySelector('.hero-progress-bytes');
      if (pctEl) pctEl.textContent = '0%';
      if (bytesEl) {
        delete bytesEl.dataset.i18n;
        bytesEl.textContent = '';
      }
      box.setAttribute('aria-valuenow', '0');
      ringShownAt = 0;
    };
    // 已经显示了就至少留够 RING_MIN_VISIBLE_MS，先淡出再真正移除
    const elapsed = ringShownAt ? performance.now() - ringShownAt : Infinity;
    if (elapsed >= RING_MIN_VISIBLE_MS) { finish(); return; }
    box.classList.add('is-fading');
    clearTimeout(ringHideTimer);
    ringHideTimer = setTimeout(finish, RING_MIN_VISIBLE_MS - elapsed);
  }

  /**
   * 流式加载原图并报告进度；加载完成后把原图交给 <img> 并撤掉模糊预览。
   * 换图会 abort 上一次未完成的下载，seq 兜住迟到的回调（避免旧图覆盖新图）。
   */
  function setOriginalButtonLabel(key) {
    const btn = $('heroOriginal');
    if (!btn) return;
    const label = btn.querySelector('.btn-label') || btn;
    label.dataset.i18n = key;
    label.textContent = t(key);
  }

  /** 「查看原图」按钮回到未加载状态。换图与失败都要调它。 */
  function resetOriginalButton() {
    const btn = $('heroOriginal');
    if (!btn) return;
    btn.disabled = false;
    btn.classList.remove('is-done');
    setOriginalButtonLabel('hero.viewOriginal');
  }

  let heroBlobUrl = '';
  function revokeHeroBlob({ clearSrc = false } = {}) {
    if (heroBlobUrl) {
      const deadUrl = heroBlobUrl;
      heroBlobUrl = '';
      if (clearSrc) {
        const img = $('heroFrame')?.querySelector('img');
        if (img && img.getAttribute('src') === deadUrl) img.removeAttribute('src');
      }
      URL.revokeObjectURL(deadUrl);
    }
  }

  /** 按需加载原图：进度环只在这一次出现（主图默认是缩略图，首屏不再有加载条）。 */
  async function showOriginal() {
    const frame = document.querySelector('#heroFrame');
    const img = frame && frame.querySelector('img');
    const item = app.hero;
    if (!item || !img || app.heroOriginal) return;
    const btn = $('heroOriginal');
    if (btn) { btn.disabled = true; setOriginalButtonLabel('hero.loadingOriginal'); }
    const loaded = await loadOriginal(item, img);
    if (loaded) {
      app.heroOriginal = true;
      if (btn) { btn.classList.add('is-done'); setOriginalButtonLabel('hero.alreadyOriginal'); btn.disabled = false; }
    } else if (btn) {
      btn.disabled = false;
      setOriginalButtonLabel('hero.viewOriginal');
    }
  }

  async function loadOriginal(item, img) {
    const url = API.imageUrl(item);
    if (heroLoad.ctrl) heroLoad.ctrl.abort();
    const ctrl = new AbortController();
    heroLoad.ctrl = ctrl;
    const seq = ++heroLoad.seq;
    const alive = () => seq === heroLoad.seq && app.hero && app.hero.id === item.id;

    setHeroProgress(0, 0);

    try {
      // 约束：刻意不走 API.request() 以获取真实字节进度；读取到的分块直接拼成 Blob URL 渲染，
      // 避免受限图（no-store）二次请求消耗双倍配额。
      const wantEnc = !!(window.SakuraMedia && SakuraMedia.shouldDecrypt(item));
      const res = await fetch(url + (wantEnc ? ((url.indexOf('?') >= 0 ? '&' : '?') + 'enc=1') : ''), {
        signal: ctrl.signal,
        credentials: 'same-origin',
        cache: 'no-store',
        headers: wantEnc ? { 'X-Sakura-Accept-Enc': '1' } : {},
      });
      if (!res.ok) {
        if (res.status === 429) {
          const errBody = await res.json().catch(() => null);
          const retry = res.headers.get('retry-after');
          const msg = (errBody && errBody.error) || t('api.rateLimited');
          if (alive()) UI.toast(retry ? `${msg} (${retry}s)` : msg, 'err');
          hideHeroProgress();
          return false;
        }
        throw new Error('HTTP ' + res.status);
      }
      const total = Number(res.headers.get('content-length')) || 0;
      const mime = res.headers.get('content-type') || 'application/octet-stream';
      const chunks = [];
      let received = 0;

      if (res.body && typeof res.body.getReader === 'function') {
        const reader = res.body.getReader();
        for (;;) {
          const chunk = await reader.read();
          if (chunk.done) break;
          if (chunk.value) {
            chunks.push(chunk.value);
            received += chunk.value.byteLength;
          }
          if (!alive()) { reader.cancel().catch(() => {}); return false; }
          setHeroProgress(received, total);
        }
      } else {
        const buf = await res.arrayBuffer();
        chunks.push(buf);
        received = buf.byteLength;
      }

      if (!alive()) return false;
      setHeroProgress(total || received, total || received);

      const encHdr = res.headers.get('x-sakura-enc');
      if (wantEnc && encHdr !== 'aes-256-gcm-v1') throw new Error('Expected encrypted media payload');
      let blob;
      if (encHdr === 'aes-256-gcm-v1' && window.SakuraMedia) {
        const rawBuf = await new Blob(chunks).arrayBuffer();
        blob = await SakuraMedia.decryptBuffer(rawBuf, res.headers.get('x-sakura-mime'));
      } else {
        const safeType = (window.SakuraMedia && SakuraMedia.sanitizeImageMime)
          ? SakuraMedia.sanitizeImageMime(mime)
          : mime;
        blob = new Blob(chunks, { type: safeType });
      }
      if (!alive()) return false;
      const nextBlob = URL.createObjectURL(blob);
      heroLoad.renderSeq = (heroLoad.renderSeq || 0) + 1;
      const ok = await new Promise((resolve) => {
        const target = $('heroFrame')?.querySelector('img') || img;
        target.onload = () => {
          if (!alive()) {
            if (heroBlobUrl === nextBlob) revokeHeroBlob();
            else URL.revokeObjectURL(nextBlob);
            hideHeroProgress();
            resolve(false);
            return;
          }
          target.classList.remove('is-preview');
          hideHeroProgress();
          resolve(true);
        };
        target.onerror = () => {
          if (heroBlobUrl === nextBlob) revokeHeroBlob();
          else URL.revokeObjectURL(nextBlob);
          hideHeroProgress();
          resolve(false);
        };
        revokeHeroBlob();
        heroBlobUrl = nextBlob;
        target.src = nextBlob;
        target.alt = item.name;
      });
      if (!ok && alive()) UI.toast(t('hero.originalLoadFailed'), 'err');
      return ok;
    } catch (err) {
      hideHeroProgress();
      if (err && err.name === 'AbortError') return false;
      if (alive()) UI.toast(t('hero.originalLoadFailed'), 'err');
      return false;
    }
  }

  /** 当前随机图用的标签筛选（图库页选了标签时，随机图也跟着筛）。 */
  function heroTagFilter() {
    return (window.Gallery && Gallery.state.tags.length) ? Gallery.state.tags.join(',') : '';
  }

  /**
   * 主图清晰档的宽度：按图片框的实际像素宽挑档。
   *
   * 原先无论屏幕多宽都取 960。手机上图框只有三百多 CSS px，960 档意味着这台 1 核服务器
   * 要现生成一张明显过大的缩略图、再多传几倍字节，用户看到的就是「模糊预览停很久」。
   * 手机不再往上取，桌面维持 960 —— 不往 1600 加，因为生成更慢、收益看不出。
   */
  function heroSharpWidth() {
    const frame = $('heroFrame');
    const cssW = (frame && frame.clientWidth) || window.innerWidth || 960;
    const need = cssW * Math.min(window.devicePixelRatio || 1, 2);
    if (need <= 360) return 320;
    if (need <= 600) return 480;
    return 960;
  }

  /**
   * 点主图放大：打开灯箱看大图。
   *
   * 绑在 #heroMedia 上而不是 #heroFrame：frame 在换图路径里可能被重建，media 一直存在。
   * 红心按钮是挂在 frame 里的（见 refreshHeroHeart），所以必须把它的点击放过去。
   * 键盘同样可用：frame 可聚焦，Enter / 空格与点击等价。
   */
  function bindHeroZoom() {
    const media = $('heroMedia');
    const frame = $('heroFrame');
    if (!media || media.dataset.zoomBound) return;
    media.dataset.zoomBound = '1';

    if (frame) {
      frame.tabIndex = 0;
      frame.setAttribute('role', 'button');
      frame.dataset.i18nAriaLabel = 'hero.zoomLabel';
      frame.setAttribute('aria-label', t('hero.zoomLabel'));
    }

    const open = () => {
      if (!app.hero || !window.Lightbox) return;
      if (Lightbox.openRandom) {
        Lightbox.openRandom({
          getCurrent: () => app.hero,
          canPrev: () => app.heroHistoryIdx > 0,
          prev: () => stepHeroHistory(-1),
          next: () => stepHeroHistory(1),
        });
      } else {
        Lightbox.open(app.hero, [app.hero], 0);
      }
    };

    media.addEventListener('click', (event) => {
      // 红心、以及任何按钮或链接都在这个区域内，别把它们的点击也当成「放大」
      if (event.target.closest('button, a, .like-btn')) return;
      if (!app.hero) return;
      open();
    });

    media.addEventListener('keydown', (event) => {
      if (event.key !== 'Enter' && event.key !== ' ') return;
      if (event.target.closest('button, a, .like-btn')) return;
      if (!app.hero) return;
      event.preventDefault();
      open();
    });
  }

  /**
   * 主图区与页签的交互接线。**必须在 await Auth.ready 之前调用**：
   * 那一句要等一次 /api/user/session 往返（公网实测 0.6~2.4 秒），接线晚于它就等于
   * 「页面看着已经好了，点『换一张』却毫无反应」—— 站长反馈的「点随机有延迟」有一半出在这里。
   *
   * 这里只做接线，不读身份：唯一依赖身份的是管理按钮与下载入口的可见性，由 syncHeroAdmin
   * 负责，它在身份变化时会被再调一次（user:changed）。
   */
  function syncHeroActionsLabel() {
    const toggle = $('heroActionsToggle');
    if (!toggle) return;
    const key = toggle.getAttribute('aria-expanded') === 'true' ? 'hero.collapseActions' : 'hero.expandActions';
    toggle.setAttribute('aria-label', t(key));
  }

  function bindHeroControls() {
    const heroActions = $('heroActions');
    const heroActionsToggle = $('heroActionsToggle');
    const collapseHeroActions = () => {
      if (!heroActions || !heroActions.classList.contains('is-expanded')) return;
      heroActions.classList.remove('is-expanded');
      if (heroActionsToggle) {
        heroActionsToggle.setAttribute('aria-expanded', 'false');
        syncHeroActionsLabel();
      }
    };
    if (heroActions && heroActionsToggle) {
      heroActionsToggle.addEventListener('click', (event) => {
        event.stopPropagation();
        const expanded = heroActions.classList.toggle('is-expanded');
        heroActionsToggle.setAttribute('aria-expanded', expanded ? 'true' : 'false');
        syncHeroActionsLabel();
      });
      document.addEventListener('click', (event) => {
        if (!heroActions.classList.contains('is-expanded')) return;
        if (heroActions.contains(event.target)) return;
        collapseHeroActions();
      });
    }

    syncHeroActionsLabel();
    $('heroNext').addEventListener('click', () => {
      collapseHeroActions();
      nextRandom(true, null, { scrollMobile: true });
    });
    const originalBtn = $('heroOriginal');
    if (originalBtn) originalBtn.addEventListener('click', () => showOriginal());
    // 「看大图」按钮当初被移除，理由是「主图本身就是原图，再开灯箱只会多一步」。
    // 现在主图默认是 960 缩略图（见 nextRandom 里的说明），那条理由不再成立：
    // 能放大看重新有了意义。这里做成**点图片本身**打开灯箱，不新增按钮，
    // DOM 里依旧没有 #heroOpen（scripts/checks/hero-original.js 断言它不存在）。
    bindHeroZoom();
    $('heroDetails')?.addEventListener('click', () => {
      collapseHeroActions();
      if (app.hero && window.Lightbox && Lightbox.openDetails) Lightbox.openDetails(app.hero);
    });
    $('heroMore').addEventListener('click', () => showView('browse'));
    $('btnHeroAdminTag')?.addEventListener('click', () => {
      collapseHeroActions();
      window.Lightbox?.adminAddTag(app.hero);
    });
    $('btnHeroAdminDelete')?.addEventListener('click', () => {
      collapseHeroActions();
      window.Lightbox?.adminDelete(app.hero);
    });

    document.addEventListener('user:changed', syncHeroAdmin);
    syncHeroAdmin();
  }

  /** 管理按钮与下载入口的可见性：只依赖身份，所以在接线之外单独一处，身份变化时重判。 */
  function syncHeroAdmin() {
    $('btnHeroAdminTag')?.classList.toggle('is-hidden', !window.Auth?.isAdmin);
    $('btnHeroAdminDelete')?.classList.toggle('is-hidden', !window.Auth?.isAdmin);
    // 下载入口只给已登录的人：游客可以「查看原图」，但主图区不摆下载按钮。
    $('heroDownload')?.classList.toggle('is-hidden', !(window.Auth && Auth.canDownload));
    // 「建议 tag」与「编辑 tag」是同一件事的两条路：拿到 tag 审核权（且确认过规范）的人走直接那条，
    // 其余人只能提建议。两个按钮按身份二选一，避免同时摆出两个语义完全不同的「改标签」。
    // 站长另有自己的 btnHeroAdminTag，所以这里把管理员排除掉，免得出现两个「编辑 tag」。
    const canDirectTag = !!(window.Auth?.canReview?.('tag')) && !window.Auth?.isAdmin;
    $('btnTagSuggest')?.classList.toggle('is-hidden', canDirectTag);
    $('btnDirectTag')?.classList.toggle('is-hidden', !canDirectTag);
  }

  /** 页签切换同样要立刻可用（切到图库/排行榜不该等身份探测）。 */
  function bindViewTabs() {
    document.querySelectorAll('.tab').forEach((tab) => {
      tab.addEventListener('click', () => showView(tab.dataset.view));
    });
  }

  /**
   * 取一张候选，并把它 160 档的极小图预热进浏览器缓存（池子里第一张就是下一次要显示的）。
   *
   * 清晰档的预热在 warmHeroCandidate 里（连 160 一起），那里解释了为什么两者都要。
   */
  async function fetchHeroCandidate() {
    const seen = app.heroSeen.slice(-40).concat(app.heroPool.map((i) => i.id)).join(',');
    const data = await API.random({ seen, tag: heroTagFilter() });
    const item = data && data.image;
    if (!item) return null;
    if (app.heroPool.length === 0) warmHeroCandidate(item);
    return item;
  }

  /**
   * 为「下一张」预热：160 档占位图 + 清晰档。
   *
   * 为什么要连清晰档一起预热：只预热 160 的话，点「换一张」先看到的是虚化图，清晰图还要再等一个
   * 请求 —— 现象就是「点了半天才真的换过来」。站长明确要求主图优先、其余次要，所以这里把下一次
   * 要显示的清晰档也提前取好（宽度与真正上屏时用的是同一个 heroSharpWidth()，否则预热白做）。
   *
   * 为什么不会拖慢当前这张：服务端的缩略图闸门是先进先出，而当前主图的清晰档请求总是先发出，
   * 预热的这张排在它之后；网络上两者并行，不互相等。同一张图只预热一次。
   */
  function warmHeroCandidate(item) {
    if (!item || !item.id) return;
    const width = heroSharpWidth();
    if (app.heroWarmed && app.heroWarmed.id === item.id && app.heroWarmed.width === width) return;
    app.heroWarmed = { id: item.id, width };
    if (window.SakuraMedia && SakuraMedia.shouldDecrypt(item)) {
      SakuraMedia.resolveUrl(item, width).catch(() => {});
      return;
    }
    const placeholder = new Image();
    placeholder.src = API.imageUrl(item, 160);
    const sharp = new Image();
    sharp.fetchPriority = 'low';   // 让位给当前正在显示的那张
    sharp.src = API.imageUrl(item, width);
  }

  /**
   * 把预取池补到 2 张。空闲时调用，失败静默 —— 池子空了下一次点击会退回「同步取一张」，
   * 那条路径仍然可用，只是慢一点。
   */
  async function ensureHeroPool() {
    const tag = heroTagFilter();
    // 标签变了才作废池子。注意 `null` 是「还没记过标签」而不是「标签是空」：
    // 首屏的候选是服务端引导数据播种的（见 init），此时 heroPoolTag 还是 null，
    // 若按「null !== '' 就是变了」处理，播种进去的那张会被立刻清掉 —— 表现就是
    // 第一次点「换一张」仍然要等一次接口（本机 20ms 的往返掩盖了它，线上 1 秒才暴露）。
    if (app.heroPoolTag === null) app.heroPoolTag = tag;
    else if (app.heroPoolTag !== tag) { app.heroPool = []; app.heroPoolTag = tag; }
    if (app.heroPoolFetching || app.heroPool.length >= 2) return;
    app.heroPoolFetching = true;
    try {
      while (app.heroPool.length < 2) {
        const item = await fetchHeroCandidate();
        if (!item || app.heroPool.some((i) => i.id === item.id)) break;
        app.heroPool.push(item);
      }
      // 池子里第一张就是「下一次点击要显示的那张」：把它的 160 与清晰档都备好。
      // 只备这一张 —— 两张都备等于多下两份清晰档，慢网下反而拖了正在看的那张。
      // warmHeroCandidate 按 (id, width) 去重，所以重复调用不会重复下载。
      if (app.heroPool.length) warmHeroCandidate(app.heroPool[0]);
    } catch (err) {
      /* 预取失败不影响点击：nextRandom 会自己再取一次 */
      console.warn('[app] hero prefetch failed:', err);
    } finally {
      app.heroPoolFetching = false;
    }
  }

  /** 手机端每次手动「换一张」后自动将视口平滑对齐到图片区顶端，免去重复手动调整滚动位置。 */
  function scrollHeroIntoView() {
    if ((window.innerWidth || 1280) > 640) return;
    const stage = $('heroMedia') || document.querySelector('.hero-stage');
    if (!stage) return;
    const bar = document.querySelector('header.topbar');
    const topOffset = (bar ? bar.getBoundingClientRect().height : 56) + 8;
    const targetY = Math.max(0, window.scrollY + stage.getBoundingClientRect().top - topOffset);
    window.scrollTo({ top: targetY, behavior: 'smooth' });
  }

  function localizeHeroDownload(item) {
    const dl = $('heroDownload');
    if (dl) dl.title = t('hero.downloadTitle', {
      name: item.name,
      width: item.w,
      height: item.h,
      size: UI.fmtSize(item.size),
    });
  }

  /** 将指定图片渲染到首页主图区（随机抽取与灯箱回看历史共用）。 */
  function renderHeroItem(item, opts = {}) {
    const media = $('heroMedia');
    if (!media || !item) return;

    app.hero = item;
    let fig = media.querySelector('.hero-figure');
    if (!fig) {
      fig = document.createElement('div');
      fig.className = 'hero-figure';
      fig.id = 'heroFigure';
      media.appendChild(fig);
    }
    let frame = fig.querySelector('.hero-frame');
    if (!frame) {
      frame = document.createElement('div');
      frame.className = 'hero-frame';
      frame.id = 'heroFrame';
      const ph = fig.querySelector('.hero-placeholder');
      if (ph) frame.appendChild(ph);
      fig.appendChild(frame);
    }
    let img = frame.querySelector('img');
    if (!img) {
      img = document.createElement('img');
      img.alt = '';
      img.style.cursor = 'zoom-in';
      img.dataset.i18nTitle = 'hero.originalHint';
      img.title = t('hero.originalHint');
      frame.insertBefore(img, frame.firstChild);
    }
    $('heroPlaceholder').classList.add('is-hidden');

    revokeHeroBlob();
    img.classList.remove('is-cover');
    img.classList.add('is-preview');
    img.decoding = 'async';
    img.loading = 'eager';
    img.fetchPriority = 'high';
    const sharpW = heroSharpWidth();
    heroLoad.renderSeq = (heroLoad.renderSeq || 0) + 1;
    const renderSeq = heroLoad.renderSeq;
    if (window.SakuraMedia && SakuraMedia.shouldDecrypt(item)) {
      let sharpReady = false;
      SakuraMedia.resolveUrl(item, 160).then((u) => {
        if (!sharpReady && !app.heroOriginal && heroLoad.renderSeq === renderSeq && app.hero && app.hero.id === item.id && img.isConnected) img.src = u;
      }).catch(() => {});
      SakuraMedia.resolveUrl(item, sharpW).then((u) => {
        if (!app.heroOriginal && heroLoad.renderSeq === renderSeq && app.hero && app.hero.id === item.id && img.isConnected) {
          sharpReady = true;
          img.src = u;
          img.classList.remove('is-preview');
        }
      }).catch(() => {
        if (heroLoad.renderSeq === renderSeq && app.hero && app.hero.id === item.id) img.classList.remove('is-preview');
      });
    } else {
      img.src = API.imageUrl(item, 160);
      const sharp = new Image();
      sharp.fetchPriority = 'high';
      sharp.onload = () => {
        if (!app.heroOriginal && heroLoad.renderSeq === renderSeq && app.hero && app.hero.id === item.id) {
          // 直接替换节点复用已解码响应，避免受限图（no-store）二次请求消耗双倍配额。
          sharp.alt = img.alt;
          sharp.decoding = 'async';
          sharp.loading = 'eager';
          sharp.style.cursor = 'zoom-in';
          sharp.dataset.i18nTitle = 'hero.originalHint';
          sharp.title = t('hero.originalHint');
          if (img.parentNode) img.replaceWith(sharp);
          if (app.heroPool.length) warmHeroCandidate(app.heroPool[0]);
        }
      };
      sharp.onerror = () => {
        if (!app.heroOriginal && heroLoad.renderSeq === renderSeq && app.hero && app.hero.id === item.id) img.classList.remove('is-preview');
      };
      sharp.src = API.imageUrl(item, sharpW);
    }

    app.heroOriginal = false;
    resetOriginalButton();

    const ratio = (item.w > 0 && item.h > 0) ? `${item.w} / ${item.h}` : '';
    if (ratio) media.style.aspectRatio = ratio;
    else media.style.removeProperty('aspect-ratio');

    if (opts.scrollMobile) {
      requestAnimationFrame(scrollHeroIntoView);
    }

    document.dispatchEvent(new CustomEvent('hero:changed', { detail: { id: item.id, name: item.name } }));

    const dl = $('heroDownload');
    if (dl) {
      dl.href = API.imageUrl(item);
      dl.setAttribute('download', item.name);
      dl.onclick = (event) => {
        if (window.SakuraMedia && SakuraMedia.shouldDecrypt(item)) {
          event.preventDefault();
          SakuraMedia.download(item).catch((e) => UI.toast(e?.message || t('hero.originalLoadFailed'), 'err'));
        }
      };
      localizeHeroDownload(item);
    }

    refreshHeroHeart();

    const title = $('heroTitle');
    delete title.dataset.i18n;
    title.textContent = item.name;
    $('heroMeta').textContent = '';

    const metaParts = [
      item.folder,
      `${item.w}×${item.h}`,
      UI.fmtSize(item.size),
      UI.fmtDate(item.modifiedUtc),
    ];
    metaParts.forEach((text) => {
      const span = document.createElement('span');
      span.textContent = text;
      $('heroMeta').appendChild(span);
    });

    renderHeroTags(item);
  }

  function renderHeroTags(item) {
    const tags = $('heroTags');
    tags.textContent = '';
    (item.tags || []).forEach((tag) => {
      const chip = document.createElement('span');
      chip.className = 'tag-chip';
      chip.textContent = I18n.tagLabel(tag);
      tags.appendChild(chip);
    });
  }

  /** 将当前随机图记入历史栈（用于灯箱内向左回看上一张、向右继续随机）。 */
  function recordHeroHistory(item) {
    if (!item || !item.id) return;
    if (app.heroHistoryIdx >= 0 && app.heroHistory[app.heroHistoryIdx]?.id === item.id) return;
    if (app.heroHistoryIdx < app.heroHistory.length - 1) {
      app.heroHistory = app.heroHistory.slice(0, app.heroHistoryIdx + 1);
    }
    app.heroHistory.push(item);
    if (app.heroHistory.length > 80) app.heroHistory.shift();
    app.heroHistoryIdx = app.heroHistory.length - 1;
  }

  /** 灯箱在主页随机模式下的左右切换：左回看上一张历史，右前进或抽取下一张新随机图。 */
  async function stepHeroHistory(delta) {
    if (heroLoad.ctrl) { heroLoad.ctrl.abort(); heroLoad.ctrl = null; }
    hideHeroProgress();
    if (delta < 0) {
      if (app.heroHistoryIdx <= 0) return null;
      app.heroHistoryIdx -= 1;
      const prevItem = app.heroHistory[app.heroHistoryIdx];
      if (prevItem) renderHeroItem(prevItem, { scrollMobile: false });
      return prevItem || null;
    }
    if (app.heroHistoryIdx < app.heroHistory.length - 1) {
      app.heroHistoryIdx += 1;
      const nextExisting = app.heroHistory[app.heroHistoryIdx];
      if (nextExisting) renderHeroItem(nextExisting, { scrollMobile: false });
      return nextExisting || null;
    }
    let item = app.heroPool.shift() || null;
    if (!item) {
      try { item = await fetchHeroCandidate(); } catch (_) { item = null; }
    }
    if (!item) return null;
    app.heroSeen.push(item.id);
    recordHeroHistory(item);
    renderHeroItem(item, { scrollMobile: false });
    ensureHeroPool();
    return item;
  }

  /**
   * @param advance 是否把这张记进「最近看过」的列表（点「换一张」为真，登录状态变化引起的重取为假）
   * @param preset  指定要显示的那张。首屏用引导数据里的主图直接上屏，此时池子里装的是「下一张」，
   *                不能靠 shift 取（那会把下一张当成主图显示，而主图的 160 档才是 preload 过的那张）。
   */
  async function nextRandom(advance = true, preset = null, opts = {}) {
    if (app.heroPoolBusy) { app.heroPoolPending = true; return; }
    app.heroPoolBusy = true;
    const media = $('heroMedia');
    let current;
    try {
      if (heroLoad.ctrl) { heroLoad.ctrl.abort(); heroLoad.ctrl = null; }
      hideHeroProgress();
      current = media.querySelector('img');
      let item = preset || app.heroPool.shift() || null;
      if (!item) {
        if (current) current.classList.add('is-preview');
        item = await fetchHeroCandidate();
      }
      if (!item) {
        hideHeroProgress();
        if (current) current.classList.remove('is-preview');
        $('heroPlaceholder').classList.remove('is-hidden');
        const title = $('heroTitle');
        title.dataset.i18n = 'hero.noImage';
        title.textContent = t('hero.noImage');
        return;
      }
      if (advance) app.heroSeen.push(item.id);
      recordHeroHistory(item);
      renderHeroItem(item, { scrollMobile: !!opts.scrollMobile });
      ensureHeroPool();
    } catch (err) {
      current?.classList.remove('is-preview');
      toast(err.message || t('hero.loadFailed'), 'err');
    } finally {
      app.heroPoolBusy = false;
      if (app.heroPoolPending) { app.heroPoolPending = false; nextRandom(true, null, opts); }
    }
  }

  /**
   * 每日推荐：不随主图刷新。
   * 种子取本地日期（同日恒定）；只渲染一次，换主图不会重渲染。
   * 仅在跨天、或登录/退出（可见范围变化）时重建。
   */
  let stripRenderedFor = null;

  /**
   * 等主图的清晰档上屏之后再渲染推荐条（最多等 2.5 秒）。
   *
   * 为什么必须等：推荐条是 14 张图，而线上是 1 核、缩略图按需生成且同一时刻只解码一张，
   * 带宽也只有几 MB 每秒。它与主图抢的是同一条链路 + 同一道先进先出的闸门，包括**下一张**的
   * 预热（点「换一张」能不能立刻看到图，全靠它）。站长明确要求主图优先、每日推荐次要，
   * 所以这里把推荐条排到主图清晰档上屏之后；主图很快时它几乎立刻跟上，
   * 主图很慢时也不会无限等 —— 2.5 秒是兜底（推荐条在首屏之下，晚一点出现没有代价）。
   */
  function renderStripAfterHero() {
    let done = false;
    const fire = () => { if (!done) { done = true; renderStrip(); } };
    const startedAt = Date.now();
    const watch = () => {
      if (done) return;
      const img = $('heroMedia') && $('heroMedia').querySelector('img');
      // 清晰档上屏的标志：img 不再带 is-preview（nextRandom 在清晰档 onload 时摘掉它）
      if (img && !img.classList.contains('is-preview')) { fire(); return; }
      if (Date.now() - startedAt > 2500) { fire(); return; }
      setTimeout(watch, 200);
    };
    setTimeout(watch, 200);
  }

  function dailySeed() {
    const d = new Date();
    const key = `${d.getFullYear()}-${d.getMonth() + 1}-${d.getDate()}`;
    // 简单字符串散列，保证同一天恒定、不同天不同
    let h = 2166136261 >>> 0;
    for (let i = 0; i < key.length; i++) {
      h ^= key.charCodeAt(i);
      h = Math.imul(h, 16777619) >>> 0;
    }
    return h;
  }

  /**
   * 每日推荐条。
   *
   * 优先用服务端嵌在首页里的那一份（boot.strip）：它一天一换、按当前身份分档，而且那 14 张的
   * 160 档已经在 HTML 的 preload 里排队下载了 —— 于是这里可以**同步**渲染，不必等任何接口。
   * 只有身份变了、图库被改动、或压根没有引导数据（旧缓存/静态打开）时才回到接口那条路。
   */
  async function renderStrip(force = false) {
    const dayKey = stripDayKey();
    if (!force && stripRenderedFor === dayKey) return;   // 今天已经渲染过，换图不再动它

    // 每日推荐用的是图库列表接口，而图库对访客开放（B-21，范围是公开档），所以访客也能看到这一条。
    // 与其静默留白，不如明确提示，否则「推荐条是空的」会被当成 bug。
    const bootItems = !force && homeBoot && Array.isArray(homeBoot.strip) && homeBoot.strip.length
      ? homeBoot.strip
      : null;

    stripRenderedFor = dayKey;

    if (bootItems) {
      renderStripItems(bootItems);
      return;
    }

    try {
      const data = await API.images({ sort: 'random', pageSize: 14, seed: stripSeed() });
      renderStripItems(data.items || []);
    } catch (err) {
      stripRenderedFor = null;   // 失败就允许下次重试
      console.warn('[app] daily strip load failed:', err);
    }
  }

  function renderStripItems(items) {
    const host = $('heroStrip');
    const gate = $('heroStripGate');
    host.textContent = '';
    if (gate) gate.classList.add('is-hidden');
    items.forEach((item) => {
      const el = document.createElement('div');
      el.className = 'mini';
      el.tabIndex = 0;
      el.setAttribute('role', 'button');
      el.setAttribute('aria-label', item.name);
      // 每日推荐条走单档 240px 高压缩 WebP，一次加载即清晰，点击放大查看原图
      const img = UI.thumbImage(item, {
        small: API.imageUrl(item, 240),
        width: 240,
        big: null,
        alt: item.name,
      });
      el.appendChild(img);
      const open = () => Lightbox.open(item, items, items.indexOf(item));
      el.addEventListener('click', open);
      el.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); open(); } });
      host.appendChild(el);
    });
    if (!host.children.length && gate) gate.classList.remove('is-hidden');
  }

  // ------------------------------------------------------------ 快捷键

  function initHotkeys() {
    document.addEventListener('keydown', (event) => {
      if (window.Lightbox && Lightbox.isOpen) return;
      if ($('siteLockOverlay') && !$('siteLockOverlay').classList.contains('is-hidden')) return;
      const tag = (event.target.tagName || '').toLowerCase();
      if (['input', 'textarea', 'select'].includes(tag) || event.target.isContentEditable) return;
      if (event.ctrlKey || event.metaKey || event.altKey) return;

      switch (event.key.toLowerCase()) {
        case 'r':
          event.preventDefault();
          if (app.view !== 'hero') showView('hero');
          else nextRandom(true, null, { scrollMobile: true });
          break;
        case ' ':
          if (app.view === 'hero') { event.preventDefault(); nextRandom(true, null, { scrollMobile: true }); }
          break;
        case 'g':
          event.preventDefault();
          showView('browse');
          break;
        case 'h':
          event.preventDefault();
          showView('hero');
          break;
        case 'escape':
          $('sidebar')?.classList.remove('is-open');
          $('sidebarBackdrop')?.classList.add('is-hidden');
          document.body.classList.remove('sidebar-open');
          UI.syncModalScroll();
          closeNavDrawer();
          break;
        default:
          break;
      }
    });
  }

  // ------------------------------------------------------------ 首屏高度
  // CSS 的 --hero-offset = 顶栏高 + main 上内边距。
  // 顶栏高度会变（登录后多出用户条、窄屏 tabs 换行），所以实测后写进 CSS 变量，
  // 并用 ResizeObserver 跟随；写死会让首屏溢出。计入的只有顶栏本身：
  // 主图上方那一栏在 .hero-stage 里面，是从首屏里划分出去的，不改变首屏总高度。
  function syncHeroOffset() {
    const bar = document.querySelector('.topbar');
    const main = $('main');
    if (!bar || !main) return;
    const offset = bar.getBoundingClientRect().height
      + parseFloat(getComputedStyle(main).paddingTop || '0');
    if (!Number.isFinite(offset) || offset <= 0) return;
    document.documentElement.style.setProperty('--hero-offset', Math.round(offset) + 'px');
  }

  function initHeroOffset() {
    syncHeroOffset();
    const bar = document.querySelector('.topbar');
    if (bar && window.ResizeObserver) {
      new ResizeObserver(syncHeroOffset).observe(bar);
    }
    window.addEventListener('resize', syncHeroOffset);
    // 字体加载完之后顶栏高度可能再变一点点
    if (document.fonts && document.fonts.ready) document.fonts.ready.then(syncHeroOffset).catch(() => {});
  }

  // ------------------------------------------------------------ 启动

  async function loadTagVocab() {
    try {
      const result = await API.tagVocab();
      I18n.setTagVocab(result.entries);
      if (app.hero) renderHeroTags(app.hero);
      window.dispatchEvent(new Event('tag-vocab:changed'));
    } catch (err) {
      console.warn('Failed to load tag vocabulary', err);
    }
  }

  const App = {
    showView,
    closeNavDrawer,
    nextRandom,
    loadSettings,
    syncHeroLike(item) {
      if (!app.hero || !item || app.hero.id !== item.id) return;
      app.hero.liked = item.liked;
      app.hero.likes = item.likes;
      refreshHeroHeart();
    },

    // 当前随机图的只读视图。别的模块（例如投稿弹层）要知道「现在这张是哪一张」时读它。
    // 不能写 App.hero = ...：那是给导出对象加一个固定值，一开始就是 null，换图后永远拿不到新对象。
    get hero() { return app.hero; },
    get heroOriginal() { return app.heroOriginal === true; },
    // 站点公开设置，与 hero 同理：加载完才有内容，赋值会在启动时固化一个空对象。
    get settings() { return app.settings; },
    // 出厂默认版本号（UI 渲染时优先使用服务端公开设置的 version）。
    get version() { return APP_VERSION; },
    /** 按当前顶栏高度重算首屏偏移。 */
    syncHeroOffset,

    async init() {
      initTheme();
      initHotkeys();
      initHeroOffset();
      renderVersion();

      // 顺序：交互接线必须在 await Auth.ready（公网实测 0.6~2.4s）之前注册；主图渲染先于推荐条，避免次要缩略图抢占带宽与解码闸门。
      bindHeroControls();
      bindViewTabs();
      bindNavDrawer();

      if (homeBoot && homeBoot.siteLocked) {
        const s = await API.settings().catch(() => null);
        if (s && s.siteLocked) {
          const onAdminHash = () => (location.hash || '').replace('#', '') === 'admin';
          if (onAdminHash()) {
            lockedSiteSettings = s;
            showView('admin', { fromInit: true });
            bindDeferredAdminLogin(true);
          } else {
            showSiteLockScreen(s);
          }
          window.addEventListener('hashchange', () => {
            if (onAdminHash()) {
              $('siteLockOverlay')?.classList.add('is-hidden');
              UI.syncModalScroll();
              showView('admin', { fromHash: true });
              bindDeferredAdminLogin(true);
            } else {
              showSiteLockScreen(s);
            }
          });
          return;
        }
      }

      if (window.Gallery) Gallery.init();
      if (window.Lightbox) Lightbox.init();
      loadTagVocab();

      window.addEventListener('hashchange', () => {
        const nextHash = (location.hash || '').replace('#', '');
        const target = VIEWS.includes(nextHash) ? nextHash : 'hero';
        if (target !== app.view) showView(target, { fromHash: true });
      });

      const initialHash = (location.hash || '').replace('#', '');
      const PUBLIC_EARLY_VIEWS = ['browse', 'rank', 'settings'];
      if (PUBLIC_EARLY_VIEWS.includes(initialHash)) {
        showView(initialHash, { fromInit: true, keepHero: true });
      }

      applyBackgroundFromBoot();
      if (app.view === 'hero' && homeBoot && homeBoot.hero && (!app.settings || app.settings.heroEnabled !== false)) {
        app.heroPool = homeBoot.next ? [homeBoot.next] : [];
        await nextRandom(true, homeBoot.hero);
      }
      renderStripAfterHero();

      if (window.Auth && Auth.ready) await Auth.ready;
      lastHeroViewerKey = viewerKey();
      if (homeBoot?.viewer && window.Auth &&
        (homeBoot.viewer.canBrowse !== !!Auth.canBrowse || homeBoot.viewer.isAdmin !== !!Auth.isAdmin)) {
        app.heroPool = [];
        app.heroHistory = [];
        app.heroHistoryIdx = -1;
        revokeHeroBlob({ clearSrc: true });
        if (app.hero) nextRandom(false);
        renderStrip(true);
      }
      if (window.SiteInfo) SiteInfo.init();

      document.addEventListener('user:changed', () => {
        const nextKey = viewerKey();
        if (lastHeroViewerKey && nextKey === lastHeroViewerKey) return;
        lastHeroViewerKey = nextKey;
        app.heroPool = [];
        app.heroHistory = [];
        app.heroHistoryIdx = -1;
        revokeHeroBlob();
        if (app.hero) nextRandom(false);
        renderStrip(true);
      });

      document.addEventListener('library:changed', () => {
        loadTagVocab();
        app.heroPool = [];
        app.heroHistory = [];
        app.heroHistoryIdx = -1;
        if (app.hero) nextRandom(false);
        renderStrip(true);
      });

      await loadSettings();
      if (window.Admin) runAdminInitOnce().catch(() => {});
      else bindDeferredAdminLogin(false);

      let lastUnhandledAt = 0;
      window.addEventListener('unhandledrejection', (event) => {
        const reason = event?.reason;
        if (!reason || reason.name === 'AbortError' || reason.status === 401) return;
        const now = Date.now();
        if (now - lastUnhandledAt < 3000) return;
        lastUnhandledAt = now;
        const msg = reason.message || String(reason);
        if (msg) toast(msg, 'err');
      });

      if (!userNavigated) {
        const hash = (location.hash || '').replace('#', '');
        showView(VIEWS.includes(hash) ? hash : 'hero', { fromInit: true, keepHero: true });
      }
      if (app.view === 'hero' && !app.hero && (!app.settings || app.settings.heroEnabled !== false)) await nextRandom(true);
    },
  };

  window.App = App;
  window.addEventListener('DOMContentLoaded', () => App.init());
  window.addEventListener('pagehide', (event) => {
    if (!event || !event.persisted) revokeHeroBlob();
  });

  // 不再在 pagehide 时主动清除 cf_clearance：浏览器刷新/重载时异步 keepalive 请求会与
  // 新页面的 Cloudflare 验证发生竞态，把刚签发的新 cf_clearance 删掉导致无限反复验证。
  // 边缘验证有效期由 Cloudflare WAF Challenge Passage 周期与源站 IP 突变检测共同控制。

  // 前端加载标记：用于排查“修改后页面没有生效”时浏览器是否加载了当前源码。
  // 静态资源使用 no-cache + ETag，正常刷新会重新校验；控制台只描述当前已启用能力，方便多人维护时核对实际加载内容。
  console.info('[sakura] frontend loaded · 社区 + 浏览历史 + 我的投稿审核进度 + R18/AI/Coser 社区分类与服务端模糊预览 · 主图进度环最短 ' + RING_MIN_VISIBLE_MS + 'ms');
})();
