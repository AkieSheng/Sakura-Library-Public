/* 管理后台站点模块：背景、站点设置、安全与索引、本机同步、账号和邀请码。 */
(function () {
  'use strict';

  const Admin = window.Admin;
  const { state, loadOverview, loadAdminImages, notifyLibraryChanged } = Admin._core;
  const $ = (id) => document.getElementById(id);
  const t = (key, params) => (window.I18n ? window.I18n.t(key, params) : key);
  const toast = (m, k) => UI.toast(m, k);

  // ---- 背景 ----

  async function loadBackgrounds() {
    try {
      state.backgrounds = await API.backgrounds();
      const settings = state.settings || (state.settings = await API.settings());
      renderBackgrounds(settings);
    } catch (err) {
      toast(err.message, 'err');
    }
  }

  function renderBackgrounds(settings) {
    const preview = $('bgPreview');
    if (settings.backgroundUrl) {
      preview.style.backgroundImage = `url("${settings.backgroundUrl}")`;
      preview.textContent = '';
      preview.style.filter = `blur(${Math.min(6, settings.backgroundBlur / 3)}px)`;
    } else {
      preview.style.backgroundImage = 'none';
      preview.textContent = t('admin.bgNone');
      preview.style.filter = 'none';
    }

    const host = $('bgList');
    host.textContent = '';
    if (!state.backgrounds.length) {
      const p = document.createElement('p');
      p.className = 'muted';
      p.textContent = t('admin.bgEmpty');
      host.appendChild(p);
      return;
    }

    state.backgrounds.forEach((bg) => {
      const item = document.createElement('div');
      item.className = 'bg-item' + (bg.current ? ' is-current' : '');

      const img = document.createElement('img');
      img.src = bg.url;
      img.alt = bg.label || bg.fileName;
      img.loading = 'lazy';
      img.title = t('admin.bgClickToUse');
      img.addEventListener('click', async () => {
        await saveSettings({ backgroundId: bg.id });
      });
      item.appendChild(img);

      const meta = document.createElement('div');
      meta.className = 'bg-meta';
      const label = document.createElement('span');
      label.textContent = bg.label || bg.fileName;
      label.title = bg.label || bg.fileName;
      meta.appendChild(label);

      const del = document.createElement('button');
      del.className = 'link';
      del.type = 'button';
      del.textContent = t('common.delete');
      del.addEventListener('click', async (event) => {
        event.stopPropagation();
        if (!confirm(t('admin.bgConfirmDelete'))) return;
        try {
          await API.deleteBackground(bg.id);
          toast(t('admin.bgDeleted'), 'ok');
          await loadBackgrounds();
          if (window.App) await App.loadSettings();
        } catch (err) { toast(err.message, 'err'); }
      });
      meta.appendChild(del);
      item.appendChild(meta);
      host.appendChild(item);
    });
  }

  async function saveSettings(patch) {
    try {
      const res = await API.saveSettings(patch);
      state.settings = await API.settings();
      renderBackgrounds(state.settings);
      if (window.App) await App.loadSettings();
      toast(t('admin.saved'), 'ok');
      return res;
    } catch (err) {
      toast(err.message, 'err');
      return null;
    }
  }

  function bindBackground() {
    $('bgUpload').addEventListener('change', async (event) => {
      const file = event.target.files && event.target.files[0];
      if (!file) return;
      if (file.size > 24 * 1024 * 1024) { toast(t('admin.bgFileTooLarge'), 'err'); return; }
      toast(t('common.uploading'));
      try {
        await API.uploadBackground(file);
        toast(t('admin.bgUploaded'), 'ok');
        await loadBackgrounds();
        if (window.App) await App.loadSettings();
      } catch (err) {
        toast(err.message, 'err');
      } finally {
        event.target.value = '';
      }
    });

    $('btnPickFromLibrary').addEventListener('click', async () => {
      const keyword = prompt(t('admin.bgPickPrompt'));
      if (keyword === null) return;
      try {
        const data = keyword.trim()
          ? await API.images({ q: keyword.trim(), sort: 'random', pageSize: 24, seed: Date.now() })
          : await API.random({});
        const list = data.items || (data.image ? [data.image] : []);
        if (!list.length) { toast(t('admin.bgPickNoMatch'), 'err'); return; }

        const shown = list.slice(0, 6);
        const names = shown.map((it, i) => t('admin.bgPickItem', { index: i + 1, name: it.name, folder: it.folder })).join('\n');
        const answer = prompt(t('admin.bgPickChoice', { count: list.length, list: names }), '1');
        if (answer === null) return;
        const pick = Math.max(1, Math.min(shown.length, parseInt(answer, 10) || 1));
        const chosen = shown[pick - 1];

        toast(t('admin.bgGenerating'));
        await API.backgroundFromImage(chosen.id, t('admin.bgLibraryLabel', { name: chosen.name }));
        toast(t('admin.bgSetSuccess'), 'ok');
        await loadBackgrounds();
        if (window.App) await App.loadSettings();
      } catch (err) {
        toast(err.message, 'err');
      }
    });

    $('btnClearBackground').addEventListener('click', async () => {
      await saveSettings({ clearBackground: 'true' });
    });

    const blur = $('bgBlur');
    const dim = $('bgDim');
    const sync = () => {
      $('bgBlurOut').textContent = blur.value;
      $('bgDimOut').textContent = dim.value;
      document.documentElement.style.setProperty('--bg-blur', blur.value + 'px');
      document.documentElement.style.setProperty('--bg-dim', dim.value + '%');
    };
    const persist = UI.debounce(() => saveSettings({ backgroundBlur: +blur.value, backgroundDim: +dim.value }), 450);
    blur.addEventListener('input', () => { sync(); persist(); });
    dim.addEventListener('input', () => { sync(); persist(); });
  }

  // ---- 站点与安全 ----

  /**
   * 审核规范：文本来自管理端专用端点（`/api/admin/review-rules`）。
   *
   * 框里回填的是**当前生效的全文**（站长写过的就是他那份，没写过就是出厂文本）——
   * 与「使用说明」那一块同一个口径。原先是回填 `tagCustom`（自定义值），于是没自定义过时
   * 框子是空的：站长看到「这两块是空的」，既不知道当前生效的是什么，也无从判断该不该动
   * （站长报的「内容填充应当默认显示为当前值，不是历史值也不是空着」）。
   * 出厂文本记在 reviewRulesFactory 里，保存时用它判「这还等于出厂文本吗」，等于就存空串，
   * 回到「跟着出厂文本走」的状态 —— 这样既看得见当前值，也不会因为「点了保存没动过」把出厂文本冻住。
   */
  const reviewRulesFactory = { tag: '', upload: '' };

  async function refreshReviewRules() {
    try {
      const rules = await API.adminReviewRules();
      reviewRulesFactory.tag = rules.tag || '';
      reviewRulesFactory.upload = rules.upload || '';
      const tagCustom = (rules.tagCustom || '').trim();
      const uploadCustom = (rules.uploadCustom || '').trim();
      $('setTagRules').value = tagCustom || reviewRulesFactory.tag;
      $('setUploadRules').value = uploadCustom || reviewRulesFactory.upload;
      $('reviewRulesState').textContent = t('admin.reviewRulesState', {
        hash: rules.hash,
        granted: rules.granted,
        acknowledged: rules.acknowledged,
        min: rules.minLength,
        max: rules.maxLength,
      });
    } catch (_) { /* 忽略：面板其余部分照常可用 */ }
  }

  function fillSiteForm(settings) {
    $('setSiteName').value = settings.siteName || '';
    $('setSiteNameEn').value = settings.siteNameEn || '';
    $('setTagline').value = settings.tagline || '';
    // 版本号显示在「站点公告」弹层底部，写成「站点版本：vX.Y」。留空时服务端回落到出厂值。
    $('setVersion').value = settings.version || '';
    $('setAnnouncement').value = settings.announcement || '';
    $('setContact').value = settings.contact || '';
    // 使用说明预填「当前生效的全文」：站长改过就是他那一份，否则是前端内置的那一份
    // （内置文本住在前端，界面改了清单要跟着改，两处各存一份必然漂移）。
    if ($('setGuide')) {
      $('setGuide').value = (settings.guide || '').trim()
        || ((window.SiteInfo && SiteInfo.defaultGuide) ? SiteInfo.defaultGuide() : '');
    }
    $('setPageSize').value = settings.pageSize || 48;
    $('setHeroEnabled').checked = !!settings.heroEnabled;
    $('bgBlur').value = settings.backgroundBlur;
    $('bgDim').value = settings.backgroundDim;
    $('bgBlurOut').textContent = settings.backgroundBlur;
    $('bgDimOut').textContent = settings.backgroundDim;
  }

  function bindSite(onPasswordChanged) {
    $('btnSavePublicInfo').addEventListener('click', async () => {
      await saveSettings({
        announcement: $('setAnnouncement').value,
        contact: $('setContact').value,
      });
    });
    // 站长自己的显示范围：复用用户中心那张面板，但走管理端点（他的范围存在 admin.json 上）。
    // 弹层比管理面板的层级高，所以打开它不需要先关掉面板；关掉之后面板还在原处。
    $('btnAdminRating')?.addEventListener('click', () => {
      if (window.Rating) Rating.open();
      else toast(t('admin.ratingNotReady'), 'err');
    });

    // 使用说明：输入框里放的是**当前生效的全文**（站长改过就是他的那份，否则是内置那份），
    // 保存时与服务端无关地判一次「这还等于内置文本吗」—— 等于就存空串，回到「跟着界面走」的状态。
    // 这样站长既能直接在上面改，也不会因为「点了保存但没动过」把内置文本冻成自定义。
    const guideText = () => (window.SiteInfo && SiteInfo.defaultGuide ? SiteInfo.defaultGuide() : '');
    $('btnGuideDefault').addEventListener('click', () => { $('setGuide').value = guideText(); });
    $('btnGuideClear').addEventListener('click', () => { $('setGuide').value = ''; });
    $('btnSaveGuide').addEventListener('click', async () => {
      const value = $('setGuide').value.replace(/\r\n/g, '\n').trim();
      await saveSettings({ guide: value === guideText().trim() ? '' : value });
      await Admin.refreshSettingsForm();
    });

    $('btnSaveReviewRules').addEventListener('click', async () => {
      // 与「使用说明」同一套判据：框里等于出厂文本就存空串（回到跟着出厂文本走），
      // 否则存站长改过的那一份。出厂文本是上一次 refreshReviewRules 读回来的当前生效值。
      const tag = $('setTagRules').value.replace(/\r\n/g, '\n').trim();
      const upload = $('setUploadRules').value.replace(/\r\n/g, '\n').trim();
      await saveSettings({
        tagRules: tag === reviewRulesFactory.tag.trim() ? '' : tag,
        uploadRules: upload === reviewRulesFactory.upload.trim() ? '' : upload,
      });
      // 保存之后重新读一次：确认人数会因为文本版本变化而归零，界面要立刻反映出来
      await refreshReviewRules();
    });
    $('btnSaveSite').addEventListener('click', async () => {
      await saveSettings({
        siteName: $('setSiteName').value,
        siteNameEn: $('setSiteNameEn').value,
        tagline: $('setTagline').value,
        version: $('setVersion').value,
        pageSize: +$('setPageSize').value || 48,
        heroEnabled: $('setHeroEnabled').checked,
      });
    });

    $('btnCleanEmpty').addEventListener('click', async () => {
      try {
        // 先预演再确认：删目录不可撤销，所以接口默认也是 dryRun
        const preview = await API.cleanEmptyFolders(true);
        const n = preview.removedFolders.length;
        if (!n) { toast(t('admin.cleanEmptyNone'), 'ok'); return; }

        const sample = preview.removedFolders.slice(0, 8).map((f) => '  ' + f).join('\n');
        const more = n > 8 ? t('admin.cleanEmptyMore', { count: n - 8 }) : '';
        const junk = preview.removedJunkFiles.length ? t('admin.cleanEmptyJunk', { count: preview.removedJunkFiles.length }) : '';
        const prot = preview.protectedFolders.length ? t('admin.cleanEmptyProtected', { count: preview.protectedFolders.length }) : '';
        if (!confirm(t('admin.cleanEmptyConfirm', { count: n, sample, more, junk, protected: prot }))) return;

        const r = await API.cleanEmptyFolders(false);
        toast(t('admin.cleanEmptyDone', { count: r.removedFolders.length }), 'ok');
        if (r.failed.length) toast(t('admin.cleanEmptyFailed', { count: r.failed.length }), 'err');
        await loadIndexOptions();
        await loadOverview();
      } catch (err) {
        toast(err.message, 'err');
      }
    });

    $('btnSaveIndexOptions').addEventListener('click', async () => {
      const exclude = $('setExclude').value.split(/\r?\n/).map((s) => s.trim()).filter(Boolean);
      try {
        await API.saveIndexOptions(exclude, 6);
        toast(t('admin.indexOptionsSaved'), 'ok');
      } catch (err) {
        toast(err.message, 'err');
      }
    });

    loadIndexOptions();

    $('pwForm').addEventListener('submit', async (event) => {
      event.preventDefault();
      const err = $('pwError');
      const ok = $('pwOk');
      err.textContent = '';
      ok.textContent = '';
      try {
        await API.changePassword($('pwCurrent').value, $('pwNew').value, $('pwConfirm').value);
        ok.textContent = t('admin.passwordUpdated');
        $('pwCurrent').value = $('pwNew').value = $('pwConfirm').value = '';
        toast(t('admin.passwordUpdatedToast'), 'ok');
        setTimeout(onPasswordChanged, 1200);
      } catch (ex) {
        err.textContent = ex.message;
      }
    });

    $('btnReindex').addEventListener('click', () => runReindex());
    $('btnReindex2').addEventListener('click', () => runReindex());
    $('btnReconcile').addEventListener('click', () => runReconcile());
    $('btnMoves').addEventListener('click', () => loadMoves());
    $('detailsBackground')?.addEventListener('toggle', (e) => { if (e.target.open && state.logged) loadBackgrounds(); });
    $('detailsScan')?.addEventListener('toggle', (e) => { if (e.target.open && state.logged) startScanWatch(); });
    $('detailsReconcile')?.addEventListener('toggle', (e) => { if (e.target.open && state.logged) runReconcile(); });
    $('detailsMoves')?.addEventListener('toggle', (e) => { if (e.target.open && state.logged) loadMoves(); });
  }

  /** 索引对账：回答「我移的那张还在不在 / 有没有丢文件」 */
  async function runReconcile() {
    const box = $('reconcileBox');
    box.textContent = t('admin.reconciling');
    try {
      const r = await API.reconcile();
      const lines = [];
      lines.push(t('admin.reconcileCounts', { indexed: r.indexedCount, disk: r.diskCount }));
      lines.push(t('admin.reconcileMissingCount', { count: r.missingOnDiskCount }));
      lines.push(t('admin.reconcileUnindexedCount', { count: r.notIndexedCount }));
      lines.push(r.healthy ? t('admin.reconcileHealthy') : t('admin.reconcileMismatch'));
      lines.push(t('admin.reconcileHintLine', { hint: r.hint }));
      lines.push('');
      if (r.missingOnDiskCount > 0) {
        lines.push(t('admin.reconcileMissingHeader'));
        r.missingOnDisk.slice(0, 20).forEach((p) => lines.push('  - ' + p));
        lines.push('');
      }
      if (r.notIndexedCount > 0) {
        lines.push(t('admin.reconcileExtraHeader'));
        (r.duplicates || []).slice(0, 25).forEach((d) => {
          lines.push(`  + ${d.diskPath}`);
          lines.push(`      ${d.reason}${d.sameContentAs ? t('admin.reconcileSameAs', { path: d.sameContentAs }) : ''}`);
        });
        if ((r.duplicates || []).length < r.notIndexedCount) {
          lines.push(t('admin.reconcileMoreUnlisted', { count: r.notIndexedCount - (r.duplicates || []).length }));
        }
      }
      box.textContent = lines.join('\n');
      toast(r.healthy ? t('admin.reconcileHealthyToast') : t('admin.reconcileMismatchToast'), r.healthy ? 'ok' : '');
    } catch (err) {
      box.textContent = t('admin.reconcileFailed', { error: err.message });
      toast(err.message, 'err');
    }
  }

  /** 移动日志：谁被移到哪去了 */
  async function loadMoves() {
    const box = $('movesBox');
    box.textContent = t('common.loading');
    try {
      const r = await API.moves(60);
      if (!r.total) {
        box.textContent = t('admin.movesEmpty');
        return;
      }
      const lines = [
        t('admin.movesFileLine', { file: r.file }),
        t('admin.movesCountLine', { total: r.total, shown: r.entries.length }),
        '',
      ];
      const locale = window.I18n ? window.I18n.locale : 'zh-CN';
      r.entries.forEach((e) => {
        const ts = new Date(e.atUtc).toLocaleString(locale);
        lines.push(`[${ts}] ${e.fileName}${e.renamed ? t('admin.movesRenamed') : ''}`);
        lines.push(`    ${e.from}`);
        lines.push(` -> ${e.to}`);
        lines.push(t('admin.movesTagsLine', {
          before: (e.tagsBefore || []).join(','),
          after: (e.tagsAfter || []).join(','),
        }));
        if (e.error) lines.push(t('admin.movesErrorLine', { error: e.error }));
        lines.push('');
      });
      box.textContent = lines.join('\n');
    } catch (err) {
      box.textContent = t('admin.loadFailedWithError', { error: err.message });
    }
  }

  async function loadIndexOptions() {
    try {
      const data = await API.indexOptions();
      $('setExclude').value = (data.exclude || []).join('\n');
    } catch (_) { /* 未登录时忽略 */ }
  }

  async function runReindex(forceFull) {
    try {
      await API.reindex(forceFull === true);
      toast(t('admin.reindexStarted'));
      startScanWatch();
    } catch (err) {
      toast(err.message, 'err');
    }
  }

  function startScanWatch() {
    stopScanWatch();
    const tick = async () => {
      try {
        const status = await API.reindexStatus();
        const box = $('scanBox');
        box.textContent =
          t('admin.scanPhaseLine', {
            state: status.running ? t('admin.scanRunning') : t('admin.scanIdle'),
            phase: status.phase,
          }) + '\n' +
          t('admin.scanProgressLine', {
            current: status.current,
            total: status.total,
            detail: status.detail ? ' · ' + status.detail : '',
          }) + '\n' +
          (status.last
            ? t('admin.scanLastLine', {
              total: status.last.total,
              added: status.last.added,
              removed: status.last.removed,
              duplicates: status.last.duplicates,
              skipped: status.last.skippedFolders,
              seconds: status.last.seconds.toFixed(1),
            }) + '\n'
            : '') +
          (status.log || []).slice(-4).join('\n');

        if (!status.running && state.scanWasRunning) {
          state.scanWasRunning = false;
          await loadOverview();
          await loadAdminImages();
          notifyLibraryChanged('admin');
          toast(t('admin.reindexDone'), 'ok');
        }
        state.scanWasRunning = status.running;
      } catch (_) { /* 未登录时忽略 */ }
    };
    tick();
    state.scanTimer = setInterval(tick, 1500);
  }

  function stopScanWatch() {
    if (state.scanTimer) clearInterval(state.scanTimer);
    state.scanTimer = null;
  }

  // ---- 本机同步 ----

  /*
    两个按钮：把线上图库完整同步到本机、把站点设置同步到本机。
    真正干活的在服务端之外 —— scripts/local-sync.ps1 会先停掉本机站点、跑 pull-live.mjs、
    再把站点拉回来。所以点了之后这个页面会断开几秒到几小时（图库那一份要搬原图），
    面板只能轮询日志看进展，而日志在服务端读回来。
    轮询间隔 3 秒：同步以分钟计，不需要更快；而站点重启期间请求会失败，失败就静默等下一轮。
  */
  const syncState = { timer: null };

  function renderSync(status) {
    const log = $('syncLog');
    const hint = $('syncHint');
    if (log) {
      if (status.lines && status.lines.length) {
        log.classList.remove('is-hidden');
        log.textContent = status.lines.join('\n');
        log.scrollTop = log.scrollHeight;
      } else {
        log.classList.add('is-hidden');
        log.textContent = '';
      }
    }
    if (!hint) return;
    if (status.running) {
      hint.textContent = t('admin.syncRunningHint', { pid: status.pid || '—' });
      return;
    }
    if (status.finished) {
      hint.textContent = status.exitCode === 0
        ? t('admin.syncFinishedOk')
        : t('admin.syncFinishedFail', { code: status.exitCode, path: status.logPath });
      return;
    }
    if (status.never) {
      hint.textContent = t('admin.syncNeverHint');
      return;
    }
    hint.textContent = t('admin.syncInterruptedHint');
  }

  async function pollSyncStatus() {
    const timer = syncState.timer;
    try {
      const status = await API.localSyncStatus();
      if (timer !== syncState.timer) return;
      renderSync(status);
      if (!status.running) stopSyncPolling();
    } catch (err) {
      if (timer !== syncState.timer) return;
      if (err && (err.status === 401 || err.status === 403 || err.status === 404)) {
        stopSyncPolling();
        return;
      }
      // 本机站点重启期间的请求失败留到下一轮重试。
    }
  }

  function isLoopbackHost() {
    const h = (window.location && window.location.hostname || '').toLowerCase();
    return h === '127.0.0.1' || h === 'localhost' || h === '::1' || h === '[::1]';
  }

  function startSyncPolling() {
    if (!state.logged || !isLoopbackHost() || syncState.timer) return;
    syncState.timer = setInterval(pollSyncStatus, 3000);
    pollSyncStatus();
  }

  function stopSyncPolling() {
    if (!syncState.timer) return;
    clearInterval(syncState.timer);
    syncState.timer = null;
  }

  async function startSync(group, label) {
    const hint = $('syncHint');
    // 图库那份要经公网边缘搬原图，pull-live 用它登录线上站点取分级与隐藏图片。
    // 这里问一次口令：面板是管理会话，站点是普通用户会话，两者不通用。
    let password = '';
    if (group === 'gallery') {
      password = window.prompt(t('admin.syncPasswordPrompt', { label }), '') ?? '';
    }
    if (hint) hint.textContent = t('admin.syncStarting');
    try {
      await API.localSyncStart(group, password);
      startSyncPolling();
    } catch (err) {
      if (hint) hint.textContent = err.message || t('admin.syncStartFailed');
    }
  }

  function bindLocalSync() {
    const card = $('localSyncCard');
    if (card) card.classList.toggle('is-hidden', !isLoopbackHost());
    const preview = $('btnSyncPreview');
    if (preview) {
      preview.addEventListener('click', async () => {
        const hint = $('syncHint');
        if (hint) hint.textContent = t('admin.syncPreviewing');
        try {
          const data = await API.localSyncPreview();
          const log = $('syncLog');
          if (log) {
            log.classList.remove('is-hidden');
            log.textContent = (data.output || []).join('\n');
          }
          if (hint) hint.textContent = t('admin.syncPreviewDone');
        } catch (err) {
          if (hint) hint.textContent = err.message || t('admin.syncPreviewFailed');
        }
      });
    }
    const settings = $('btnSyncSettings');
    if (settings) settings.addEventListener('click', () => startSync('settings', t('admin.syncLabelSettings')));
    const gallery = $('btnSyncGallery');
    if (gallery) gallery.addEventListener('click', () => startSync('gallery', t('admin.syncLabelGallery')));
  }

  // ---- 账号管理 ----
  //
  // 两件事在同一个面板里，因为它们属于同一条链路：邀请码决定谁能看限制级内容，
  // 账号列表决定谁还在站点上。站长的日常动作就是"把码发出去"和"处理某个人"。

  /** 账号列表的本地副本与筛选词；服务端的 maxBanReasonLength 等常量也一并记下来。 */
  const userState = { rows: [], filter: '', meta: null, loaded: false };

  /** 邀请码：每天轮换，只有管理端能拿到。每次都重新取，不在前端缓存"今天已经取过"——
   *  跨零点时缓存会让站长把昨天的码发出去。 */
  async function loadInviteCode() {
    try {
      const data = await API.inviteCode();
      if (!state.logged) return;
      state.inviteCodeText = (data.code || '').trim();
      const box = $('inviteCodeValue');
      if (box) box.textContent = state.inviteCodeText || '—';
      const meta = $('inviteCodeMeta');
      if (meta) {
        meta.textContent = data.day
          ? t('admin.inviteCodeMeta', { day: data.day, note: data.note || '' })
          : (data.note || '');
      }
    } catch (err) {
      toast(err.message, 'err');
    }
  }

  async function loadUsers() {
    try {
      const data = await API.users();
      userState.rows = data.users || [];
      userState.meta = data;
      userState.loaded = true;
      renderUsers();
    } catch (err) {
      toast(err.message, 'err');
    }
  }

  /** 账号表按用户名/简介筛选后渲染。每个操作按钮自己带上要用的 id，事件用委托绑定一次。 */
  function renderUsers() {
    const host = $('userTable');
    if (!host) return;
    host.textContent = '';

    const word = userState.filter.trim().toLowerCase();
    const rows = userState.rows.filter((u) =>
      !word || (u.username || '').toLowerCase().includes(word) || (u.bio || '').toLowerCase().includes(word));

    const count = $('userCount');
    if (count) {
      const banned = userState.rows.filter((u) => u.banned).length;
      count.textContent = word
        ? t('admin.accountsSummaryFiltered', { total: userState.rows.length, banned, shown: rows.length })
        : t('admin.accountsSummary', { total: userState.rows.length, banned });
    }

    if (!rows.length) {
      const empty = document.createElement('p');
      empty.className = 'muted';
      empty.textContent = userState.rows.length ? t('admin.accountsNoMatch') : t('admin.accountsEmpty');
      host.appendChild(empty);
      return;
    }

    for (const u of rows) {
      const row = document.createElement('div');
      row.className = 'user-row' + (u.banned ? ' is-banned' : '');

      const main = document.createElement('div');
      main.className = 'user-main';
      const name = document.createElement('strong');
      name.textContent = u.username;
      main.appendChild(name);
      if (u.banned) {
        const badge = document.createElement('span');
        badge.className = 'user-badge';
        badge.textContent = t('admin.userBadgeBanned');
        main.appendChild(badge);
      }
      if (u.ratingUnlocked) {
        const badge = document.createElement('span');
        badge.className = 'user-badge user-badge-ok';
        badge.textContent = t('admin.userBadgeUnlocked');
        main.appendChild(badge);
      }
      const emailStatus = u.email
        ? `${u.email} (${t(u.emailVerified ? 'admin.emailVerified' : 'admin.emailUnverified')})`
        : t('admin.emailUnbound');
      const facts = document.createElement('p');
      facts.className = 'muted';
      facts.textContent = [
        t('admin.emailLabel', { status: emailStatus }),
        t('admin.userFactBio', { bio: u.bio || t('admin.userFactEmpty') }),
        t('admin.userFactCreated', { date: UI.fmtDate(u.createdUtc) }),
        t('admin.userFactLastLogin', { date: UI.fmtDate(u.lastLoginUtc) }),
        t('admin.userFactLikes', { count: u.likesGiven }),
        u.reviewPermissions && u.reviewPermissions.length
          ? t(u.rulesAcked ? 'admin.userFactReviewAcked' : 'admin.userFactReviewPending', { perms: u.reviewPermissions.join('/') })
          : null,
        u.passwordResetUtc ? t('admin.userFactPwReset', { date: UI.fmtDate(u.passwordResetUtc) }) : null,
        u.banned ? t('admin.userFactBanned', { date: UI.fmtDate(u.bannedUtc), reason: u.banReason || t('admin.userFactNoReason') }) : null,
      ].filter(Boolean).join(' · ');
      main.appendChild(facts);

      const actions = document.createElement('div');
      actions.className = 'user-actions';
      actions.appendChild(userButton(
        t(u.banned ? 'admin.userActionUnban' : 'admin.userActionBan'),
        u.banned ? 'unban' : 'ban',
        u.id,
        u.banned ? 'btn' : 'btn btn-danger',
      ));
      actions.appendChild(userButton(t('admin.userActionResetPw'), 'reset', u.id, 'btn'));
      actions.appendChild(userButton(t('admin.userActionDelete'), 'delete', u.id, 'btn btn-danger'));

      row.appendChild(main);
      row.appendChild(actions);
      host.appendChild(row);
    }
  }

  function userButton(text, action, id, className) {
    const btn = document.createElement('button');
    btn.type = 'button';
    btn.className = className || 'btn';
    btn.textContent = text;
    btn.dataset.action = action;
    btn.dataset.id = id;
    return btn;
  }

  async function onUserAction(event) {
    const btn = event.target.closest('button[data-action]');
    if (!btn) return;
    const id = btn.dataset.id;
    const row = userState.rows.find((u) => u.id === id);
    const who = row ? row.username : id;
    const error = $('userAdminError');
    const okBox = $('userAdminOk');
    if (error) error.textContent = '';
    if (okBox) okBox.textContent = '';

    try {
      if (btn.dataset.action === 'ban') {
        const reason = prompt(t('admin.userBanPrompt', { name: who }), '');
        if (reason === null) return;
        if (!reason.trim()) { if (error) error.textContent = t('admin.userBanReasonRequired'); return; }
        if (!confirm(t('admin.userBanConfirm', { name: who }))) return;
        await API.banUser(id, reason.trim());
        if (okBox) okBox.textContent = t('admin.userBannedOk', { name: who });
      } else if (btn.dataset.action === 'unban') {
        if (!confirm(t('admin.userUnbanConfirm', { name: who }))) return;
        await API.unbanUser(id);
        if (okBox) okBox.textContent = t('admin.userUnbannedOk', { name: who });
      } else if (btn.dataset.action === 'reset') {
        if (!confirm(t('admin.userResetConfirm', { name: who }))) return;
        const res = await API.resetUserPassword(id);
        if (okBox) okBox.textContent = t('admin.userResetOk', { password: res.tempPassword });
      } else if (btn.dataset.action === 'delete') {
        if (!confirm(t('admin.userDeleteConfirm1', { name: who }))) return;
        if (!confirm(t('admin.userDeleteConfirm2', { name: who }))) return;
        await API.deleteUser(id);
        if (okBox) okBox.textContent = t('admin.userDeletedOk', { name: who });
      }
      await loadUsers();
    } catch (err) {
      if (error) error.textContent = err.message || t('admin.actionFailed');
    }
  }

  function bindUsers() {
    const copy = $('btnCopyInviteCode');
    if (copy) {
      copy.addEventListener('click', async () => {
        const code = state.inviteCodeText;
        if (!code) { toast(t('admin.inviteCodeUnavailable'), 'err'); return; }
        if (await UI.copyText(code)) {
          toast(t('admin.inviteCodeCopied'), 'ok');
          return;
        }
        const el = $('inviteCodeValue');
        const range = document.createRange();
        range.selectNodeContents(el);
        const selection = window.getSelection();
        selection.removeAllRanges();
        selection.addRange(range);
        toast(t('admin.inviteCodeCopyHint'), '');
      });
    }
    const reload = $('btnReloadUsers');
    if (reload) reload.addEventListener('click', () => { loadInviteCode(); loadUsers(); });
    const search = $('userSearch');
    if (search) {
      search.addEventListener('input', () => { userState.filter = search.value; renderUsers(); });
    }
    const host = $('userTable');
    if (host) host.addEventListener('click', onUserAction);
  }

  /** 管理后台核心在初始化、切换页签和退出会话时调用。 */
  Admin._site = {
    bind(onPasswordChanged) {
      bindBackground();
      bindSite(onPasswordChanged);
      bindUsers();
      bindLocalSync();
    },

    clear() {
      const bg = $('bgPreview');
      if (bg) bg.style.backgroundImage = '';
      state.settings = null;
      state.inviteCodeText = '';
    },

    loadBackgrounds,
    fillSiteForm,
    refreshReviewRules,
    loadIndexOptions,
    startScanWatch,
    stopScanWatch,
    runReconcile,
    loadMoves,
    startSyncPolling,
    stopSyncPolling,
    loadInviteCode,
    loadUsers,
  };
})();
