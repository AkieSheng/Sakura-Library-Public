/* 管理后台核心：管理会话、目录、图库与回收站，协调站点设置和投稿审核。 */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const t = (key, params) => (window.I18n ? window.I18n.t(key, params) : key);
  const toast = (m, k) => UI.toast(m, k);

  const state = {
    logged: false,
    page: 1,
    pageSize: 60,
    pageCount: 1,
    total: 0,
    items: [],
    selected: new Set(),
    lastIndex: -1,
    query: '',
    folder: '',
    // 默认排序是「最新修改」：管理面板最常见的动作是核对刚传上来／刚改过的那几张，
    // 以前默认按文件夹排，得先在长列表里找目录再往下翻。其他排序方式在工具栏里照旧可选。
    sort: 'newest',
    overview: null,
    backgrounds: [],
    settings: null,
    scanTimer: null,
    tagCatalog: [],
    inviteCodeText: '',
  };

  const TAG_HISTORY_KEY = 'sakura.admin.recent-tags';

  // ---- 登录 ----

  async function trySession(notifyIfLost = false) {
    const wasLogged = state.logged;
    const session = await API.session();
    if (session) {
      state.logged = true;
      $('adminLock').classList.add('is-hidden');
      $('adminPanel').classList.remove('is-hidden');
      await loadOverview();
      await refreshTagCatalog();
      await loadAdminImages();
      await Admin._site.refreshReviewRules();
      return true;
    }
    // /api/admin/session 的 401 是“会话探测结果”，不是自动等价于“会话刚刚丢失”。
    // 首次打开页面时游客/普通用户本来就没有管理员会话，不能弹失效提示。
    if (notifyIfLost && wasLogged) {
      dropToLogin(t('admin.sessionExpired'));
      return false;
    }
    state.logged = false;
    $('adminLock').classList.remove('is-hidden');
    $('adminPanel').classList.add('is-hidden');
    return false;
  }

  /**
   * 管理会话的进入与退出都是身份变化：让 Auth 按服务端的 /api/user/session 重新算一次。
   * 不做这一步的后果是身份状态停留在页面加载那一刻的快照，管理员登录后被图库门禁挡住
   * （Auth.canBrowse 仍为 false），必须刷新页面才恢复。
   */
  async function syncIdentity() {
    if (window.Auth && Auth.refreshSession) await Auth.refreshSession();
  }

  /** 面板里「装了内容」的容器：退出登录时逐个清空。 */
  const ADMIN_LIST_IDS = [
    'adminGrid', 'adminPager', 'folderTable', 'bgList', 'trashList', 'movesBox', 'scanBox',
    'reconcileBox', 'uploadReportBody', 'reviewUploads', 'reviewSuggestions', 'folderOptions',
    'reviewDeletions', 'reviewPermissions', 'syncLog', 'userTable',
    'tagGovList', 'autotagQueueList', 'tagBatchList', 'tagCleanupList', 'tagGovPager',
  ];

  /** 面板里的输入控件：退出登录时回到空值（滑块与下拉的默认项由 HTML 决定，不动）。 */
  const ADMIN_FIELD_IDS = [
    'adminSearch', 'tagInput', 'moveInput', 'reviewFolder', 'reviewRejectReason', 'setSiteName', 'setSiteNameEn',
    'setTagline', 'setPageSize', 'setExclude', 'userSearch', 'adminUploadFolder', 'adminUploadTags',
    'pwCurrent', 'pwNew', 'pwConfirm', 'moveExtraTags', 'setVersion', 'setAnnouncement', 'setContact',
    'setGuide', 'setTagRules', 'setUploadRules', 'setHeroEnabled',
    'tagGovSearch', 'tagGovMissingOnly', 'tagRenameFrom', 'tagRenameTo',
    'atBatchR18', 'atBatchAI', 'atBatchCoser',
  ];

  /**
   * 退出登录（或会话失效）时清掉面板里渲染过的内容。
   *
   * 只把面板隐藏起来不算退干净：图片列表（其中可能包含「仅管理员可见」的图）、目录表、
   * 站点设置值与审核队列都还留在 DOM 里，谁在浏览器里翻一下页面就能读到。
   * 所以退出时既清可见性，也清内容与内存副本。
   */
  function clearAdminView() {
    if (Admin._autotag && Admin._autotag.stopPoll) Admin._autotag.stopPoll();
    for (const id of ADMIN_LIST_IDS) {
      const el = $(id);
      if (el) el.textContent = '';
    }
    for (const id of ADMIN_FIELD_IDS) {
      const el = $(id);
      if (!el) continue;
      if (el.type === 'checkbox') el.checked = false;
      else el.value = '';
    }

    const texts = {
      adminSummary: '—',
      adminFilterSummary: t('admin.imagesAll'),
      selCount: t('admin.imagesNoneSelected'),
      trashSummary: t('admin.statusNotLoaded'),
      movesBox: t('admin.statusNotLoaded'),
      scanBox: '—',
      reconcileBox: t('admin.reconcileInitial'),
      reviewSummary: t('admin.reviewSummaryInitial'),
      autotagSelectedCount: '',
      adminError: '',
      adminOk: '',
      pwError: '',
      pwOk: '',
      reviewError: '',
      reviewOk: '',
      uploadText: '',
      inviteCodeValue: '—',
      inviteCodeMeta: '',
    };
    for (const [id, text] of Object.entries(texts)) {
      const el = $(id);
      if (el) el.textContent = text;
    }
    for (const id of ['uploadProgress', 'uploadReport', 'pwWarn', 'reviewBadge', 'autotagBadge',
      'tagCleanupBox', 'autotagConfigBox']) {
      const el = $(id);
      if (el) el.classList.add('is-hidden');
    }
    // 「添加图片」弹层也一起关掉：它是能真的写盘的表单，退出登录后不该还留在屏幕上
    closeUploadModal();
    Admin._site.clear();

    // 内存副本也要清：面板再次显示之前，任何渲染路径都不该还能拿到上一段会话的数据
    state.overview = null;
    state.items = [];
    state.total = 0;
    state.page = 1;
    state.pageCount = 1;
    state.trash = [];
    state.selected.clear();
    state.tagCatalog = [];
    const tagQuick = $('tagQuick');
    if (tagQuick) tagQuick.classList.add('is-hidden');
    Admin._review.clear();
    if (Admin._autotag) Admin._autotag.clear();
  }

  /**
   * 管理会话失效之后的收尾：退回登录界面。
   * 留着面板的后果是使用者对着一个点不动的界面，每次操作只得到「请先登录」——
   * 看上去像「没登录也能看到管理界面」，实际是界面在撒谎。
   */
  function dropToLogin(reason) {
    state.logged = false;
    Admin._site.stopScanWatch();
    Admin._site.stopSyncPolling();
    clearAdminView();
    const panel = $('adminPanel');
    const lock = $('adminLock');
    if (panel) panel.classList.add('is-hidden');
    if (lock) lock.classList.remove('is-hidden');
    const err = $('loginError');
    if (err) err.textContent = reason;
    toast(reason, 'err');
  }

  function bindLogin() {
    $('loginForm').addEventListener('submit', async (event) => {
      event.preventDefault();
      const btn = $('loginBtn');
      const err = $('loginError');
      err.textContent = '';
      btn.disabled = true;
      btn.textContent = t('admin.loggingIn');
      try {
        await API.login($('loginUser').value.trim(), $('loginPass').value);
        await syncIdentity();
        $('loginPass').value = '';
        state.logged = true;
        $('adminLock').classList.add('is-hidden');
        $('adminPanel').classList.remove('is-hidden');
        toast(t('admin.loginSuccess'), 'ok');
        await loadOverview();
        await refreshTagCatalog();
        await loadAdminImages();
        await Admin._site.refreshReviewRules();
        Admin._site.startScanWatch();
      } catch (ex) {
        err.textContent = ex.message || t('admin.loginFailed');
      } finally {
        btn.disabled = false;
        btn.textContent = t('auth.loginBtn');
      }
    });

    $('btnLogout').addEventListener('click', async () => {
      Admin._site.stopSyncPolling();
      await API.logout();
      state.logged = false;
      await syncIdentity();
      Admin._site.stopScanWatch();
      clearAdminView();
      await trySession();
      toast(t('admin.loggedOut'));
    });
  }

  // ---- 常用标签 ----

  function recentTags() {
    try {
      const raw = JSON.parse(localStorage.getItem(TAG_HISTORY_KEY) || '[]');
      return Array.isArray(raw) ? raw.filter((x) => typeof x === 'string' && x.trim()).slice(0, 20) : [];
    } catch (_) { return []; }
  }

  function rememberTags(tags) {
    if (!tags || !tags.length) return;
    const next = recentTags();
    for (const tag of tags) {
      const clean = String(tag || '').trim();
      if (!clean) continue;
      const old = next.findIndex((x) => x.toLowerCase() === clean.toLowerCase());
      if (old >= 0) next.splice(old, 1);
      next.unshift(clean);
    }
    try { localStorage.setItem(TAG_HISTORY_KEY, JSON.stringify(next.slice(0, 20))); } catch (_) { /* private mode */ }
    renderTagQuick();
  }

  async function refreshTagCatalog() {
    try {
      const tags = await API.adminTags();
      state.tagCatalog = Array.isArray(tags) ? tags : [];
    } catch (_) {
      state.tagCatalog = [];
    }
  }

  function tagInputFragment(raw) {
    const parts = String(raw || '').split(/[,，]/);
    return (parts[parts.length - 1] || '').trim();
  }

  function putTagIntoInput(tag) {
    const input = $('tagInput');
    if (!input) return;
    const raw = input.value;
    const current = UI.parseTags(raw);
    const index = current.findIndex((name) => name.toLowerCase() === tag.toLowerCase());
    let tags = current;
    if (index !== -1) {
      tags.splice(index, 1);
    } else {
      const fragment = tagInputFragment(raw);
      const known = [...recentTags(), ...state.tagCatalog.map((entry) => entry.name)];
      if (fragment && !known.some((name) => name?.toLowerCase() === fragment.toLowerCase())) {
        tags = UI.parseTags(raw.slice(0, raw.lastIndexOf(fragment)));
      }
      tags.push(tag);
    }
    input.value = tags.join(', ') + (tags.length ? ', ' : '');
    input.focus();
    renderTagQuick();
  }

  function renderTagQuick() {
    const host = $('tagQuick');
    const input = $('tagInput');
    if (!host || !input || document.activeElement !== input) return;
    const needle = tagInputFragment(input.value).toLowerCase();
    const selected = new Set(UI.parseTags(input.value).map((name) => name.toLowerCase()));
    const recent = recentTags();
    const catalog = state.tagCatalog.map((t) => t.name).filter(Boolean);
    const picked = [];
    for (const name of [...recent, ...catalog]) {
      if (needle && !name.toLowerCase().includes(needle)) continue;
      if (picked.some((x) => x.toLowerCase() === name.toLowerCase())) continue;
      picked.push(name);
      if (picked.length >= 16) break;
    }

    host.textContent = '';
    if (!picked.length) { host.classList.add('is-hidden'); return; }
    const label = document.createElement('span');
    label.className = 'tag-quick-label';
    label.textContent = needle ? t('admin.tagQuickMatched') : (recent.length ? t('admin.tagQuickRecent') : t('admin.tagQuickExisting'));
    host.appendChild(label);
    for (const name of picked) {
      const btn = document.createElement('button');
      btn.type = 'button';
      btn.textContent = name;
      const active = selected.has(name.toLowerCase());
      btn.classList.toggle('is-active', active);
      btn.setAttribute('aria-pressed', active ? 'true' : 'false');
      btn.addEventListener('mousedown', (event) => {
        event.preventDefault();
        putTagIntoInput(name);
      });
      host.appendChild(btn);
    }
    host.classList.remove('is-hidden');
  }

  function bindTagQuick() {
    const input = $('tagInput');
    const host = $('tagQuick');
    if (!input || !host) return;
    input.addEventListener('focus', renderTagQuick);
    input.addEventListener('input', renderTagQuick);
    input.addEventListener('blur', () => setTimeout(() => host.classList.add('is-hidden'), 120));
  }

  // ---- 概览 ----

  async function loadOverview() {
    try {
      const data = await API.overview();
      state.overview = data;
      $('adminSummary').textContent = t('admin.overviewSummary', {
        images: data.images,
        tags: data.tags,
        folders: data.folders.length,
        size: UI.fmtSize(data.totalBytes),
        revision: data.revision,
      });
      $('pwWarn').classList.toggle('is-hidden', !data.useInitialPassword);
      renderFolderOptions(data.folders);
      renderFolderTable(data.folders);
    } catch (err) {
      toast(err.message, 'err');
    }
  }

  function renderFolderOptions(folders) {
    const select = $('adminFolderFilter');
    const current = select.value;
    select.textContent = '';
    const all = document.createElement('option');
    all.value = '';
    all.textContent = t('admin.imagesAllFolders');
    select.appendChild(all);

    const datalist = $('folderOptions');
    datalist.textContent = '';

    folders.forEach((f) => {
      const opt = document.createElement('option');
      opt.value = f.name;
      opt.textContent = t('admin.folderOptionCount', { name: f.name, count: f.count });
      select.appendChild(opt);

      const dl = document.createElement('option');
      dl.value = f.name;
      datalist.appendChild(dl);
    });
    select.value = current;

    const quickFolder = $('atQuickFolder');
    if (quickFolder) {
      const currentFolder = quickFolder.value;
      const allFolders = new Option(t('admin.atQuickAllFolders'), '');
      allFolders.dataset.i18n = 'admin.atQuickAllFolders';
      quickFolder.replaceChildren(allFolders, ...folders.map((f) => new Option(f.name, f.name)));
      quickFolder.value = currentFolder;
      if (quickFolder.selectedIndex === -1) quickFolder.selectedIndex = 0;
    }
  }

  /** 目录行右侧的两个操作：设为移动目标、切换访客可见。父目录行在它自己不含图片时不渲染这两个。 */
  function folderRowActions(row, folder) {
    const use = document.createElement('button');
    use.type = 'button';
    use.className = 'btn btn-sm use';
    use.textContent = t('admin.folderUseMoveTarget');
    use.addEventListener('click', () => {
      $('moveInput').value = folder.name;
      toast(t('admin.folderMoveTargetSet', { folder: folder.name }));
    });
    row.appendChild(use);

    const toggle = document.createElement('label');
    toggle.className = 'check';
    const cb = document.createElement('input');
    cb.type = 'checkbox';
    cb.checked = folder.visible;
    cb.addEventListener('change', async () => {
      cb.disabled = true;
      try {
        await API.setFolderVisibility(folder.name, cb.checked);
        toast(t('admin.folderVisibilityUpdated', {
          folder: folder.name,
          visibility: t(cb.checked ? 'admin.folderVisiblePublic' : 'admin.folderVisibleAdminOnly'),
        }), 'ok');
        notifyLibraryChanged('admin');
      } catch (err) {
        cb.checked = !cb.checked;
        toast(err.message, 'err');
      } finally {
        cb.disabled = false;
      }
    });
    toggle.appendChild(cb);
    toggle.append(document.createTextNode(t('admin.folderVisiblePublic')));
    row.appendChild(toggle);
  }

  /**
   * 目录表：两层目录折叠在父目录下，默认不展开 ——
   * 「目录列表里只出现父目录 A，要不要展开 A 由使用者自己决定」（管理单位仍是 A/B 这样的完整路径）。
   * 只有真正含图片的目录才会出现在服务端返回的列表里，所以父目录自己没有直属图片时，
   * 那一行只是分组标题，不带「用作移动目标」与可见性开关。
   */
  function renderFolderTable(folders) {
    const host = $('folderTable');
    host.textContent = '';

    const groups = new Map();
    folders.forEach((f) => {
      const parent = f.name.includes('/') ? f.name.split('/')[0] : f.name;
      if (!groups.has(parent)) groups.set(parent, { parent: null, children: [] });
      const g = groups.get(parent);
      if (f.name === parent) g.parent = f;
      else g.children.push(f);
    });

    // 父目录按名称升序；子目录也升序（与服务端返回顺序无关，保证渲染稳定）
    const ordered = [...groups.entries()].sort((a, b) => a[0].localeCompare(b[0], 'zh-Hans-CN'));
    ordered.forEach(([parentName, g]) => {
      const hasChildren = g.children.length > 0;

      const row = document.createElement('div');
      row.className = 'folder-row' + (hasChildren ? ' has-children' : '');

      const label = document.createElement('span');
      if (hasChildren) {
        const total = g.children.reduce((n, c) => n + c.count, 0) + (g.parent ? g.parent.count : 0);
        label.className = 'folder-name';
        label.appendChild(document.createTextNode(t('admin.folderWithSubdirs', {
          name: parentName,
          count: g.parent ? g.parent.count : total,
          subdirs: g.children.length,
        })));
      } else {
        label.className = 'folder-name';
        label.textContent = t('admin.folderCount', { name: parentName, count: g.parent ? g.parent.count : 0 });
      }
      row.appendChild(label);

      if (hasChildren) {
        const toggle = document.createElement('button');
        toggle.type = 'button';
        toggle.className = 'btn btn-sm folder-expand';
        toggle.setAttribute('aria-expanded', 'false');
        toggle.textContent = t('admin.folderExpand');
        const sub = document.createElement('div');
        sub.className = 'folder-children';
        sub.hidden = true;
        g.children.sort((a, b) => a.name.localeCompare(b.name, 'zh-Hans-CN')).forEach((child) => {
          const crow = document.createElement('div');
          crow.className = 'folder-row child';
          const cname = document.createElement('span');
          cname.className = 'folder-name';
          cname.textContent = t('admin.folderCount', { name: child.name.split('/').slice(1).join('/'), count: child.count });
          crow.appendChild(cname);
          folderRowActions(crow, child);
          sub.appendChild(crow);
        });
        toggle.addEventListener('click', () => {
          const expanded = sub.hidden;
          sub.hidden = !expanded;
          toggle.setAttribute('aria-expanded', expanded ? 'true' : 'false');
          toggle.textContent = t(expanded ? 'admin.folderCollapse' : 'admin.folderExpand');
        });
        // 父目录自己有直属图片时，它同样是一个可移动的目标
        if (g.parent) folderRowActions(row, g.parent);
        row.appendChild(toggle);
        host.appendChild(row);
        host.appendChild(sub);
      } else {
        folderRowActions(row, g.parent);
        host.appendChild(row);
      }
    });
  }

  // ---- 图片网格 ----

  async function loadAdminImages() {
    const grid = $('adminGrid');
    grid.setAttribute('aria-busy', 'true');
    try {
      const data = await API.adminImages({
        q: state.query,
        folder: state.folder,           // 文件夹筛选交给服务端：必须在分页之前过滤
        tag: '',
        exclude: '',
        sort: state.sort,
        page: state.page,
        pageSize: state.pageSize,
        seed: state.seed || (state.seed = Date.now()),
      });

      // 服务端已按 folder 过滤，这里不要再做「只筛当前页」的前端过滤
      const items = data.items || [];

      state.items = items;
      state.total = data.total || 0;
      state.pageCount = data.pageCount || 1;

      grid.textContent = '';
      items.forEach((item, i) => grid.appendChild(adminCard(item, i)));
      UI.renderPager($('adminPager'), {
        page: state.page,
        pageCount: state.pageCount,
        onPage: (page) => {
          state.page = page;
          loadAdminImages();
        },
      });
      updateSelectionUI();
      updateAdminSummary();
    } catch (err) {
      toast(err.message, 'err');
    } finally {
      grid.removeAttribute('aria-busy');
    }
  }

  /** 如实显示当前筛选条件下的总数，避免被误认为筛选失效 */
  function updateAdminSummary() {
    const el = $('adminFilterSummary');
    if (!el) return;
    const parts = [];
    if (state.folder) parts.push(t('admin.filterFolder', { folder: state.folder }));
    if (state.query.trim()) parts.push(t('admin.filterQuery', { query: state.query.trim() }));
    const prefix = parts.length ? parts.join(' + ') + ': ' : t('admin.imagesAllPrefix');
    el.textContent = state.pageCount > 1
      ? t('admin.filterSummaryPaged', {
        prefix,
        total: state.total,
        page: state.page,
        pageCount: state.pageCount,
        shown: state.items.length,
      })
      : t('admin.filterSummary', { prefix, total: state.total });
  }

  function adminCard(item, index) {
    const el = document.createElement('figure');
    el.className = 'acard';
    el.style.aspectRatio = item.aspect || '1 / 1';
    el.dataset.id = item.id;
    el.tabIndex = 0;
    el.setAttribute('role', 'checkbox');
    el.setAttribute('aria-checked', state.selected.has(item.id) ? 'true' : 'false');
    el.setAttribute('aria-label', item.name);

    const img = document.createElement('img');
    img.loading = 'lazy';
    img.decoding = 'async';
    img.alt = item.name;
    img.src = API.imageUrl(item.id, 240);
    el.appendChild(img);

    if (state.selected.has(item.id)) el.classList.add('is-selected');

    const tick = document.createElement('span');
    tick.className = 'tick';
    tick.textContent = state.selected.has(item.id) ? '✓' : '';
    el.appendChild(tick);

    if (!item.visible) {
      const flag = document.createElement('span');
      flag.className = 'hidden-flag';
      flag.textContent = t('admin.adminOnlyFlag');
      el.appendChild(flag);
    }

    const tags = document.createElement('div');
    tags.className = 'acard-tags';
    item.tags.forEach((tagName) => {
      const chip = document.createElement('span');
      chip.className = 't';
      chip.textContent = tagName + ' ×';
      chip.title = t('admin.removeTagChipTitle', { tag: tagName });
      chip.addEventListener('click', async (event) => {
        event.stopPropagation();
        await applyTagChange([item.id], [], [tagName]);
      });
      tags.appendChild(chip);
    });
    el.appendChild(tags);

    const toggleSelect = (event) => {
      if (event.shiftKey && state.lastIndex >= 0) {
        const from = Math.min(state.lastIndex, index);
        const to = Math.max(state.lastIndex, index);
        const shouldSelect = !state.selected.has(item.id);
        for (let i = from; i <= to; i++) {
          const target = state.items[i];
          if (!target) continue;
          if (shouldSelect) state.selected.add(target.id);
          else state.selected.delete(target.id);
        }
      } else if (state.selected.has(item.id)) {
        state.selected.delete(item.id);
      } else {
        state.selected.add(item.id);
      }
      state.lastIndex = index;
      refreshCardStates();
      updateSelectionUI();
    };

    el.addEventListener('click', toggleSelect);
    el.addEventListener('keydown', (event) => {
      if (event.key === 'Enter' || event.key === ' ') { event.preventDefault(); toggleSelect(event); }
    });
    el.addEventListener('dblclick', (event) => {
      event.preventDefault();
      Lightbox.open(item, state.items, index);
    });

    return el;
  }

  function refreshCardStates() {
    document.querySelectorAll('#adminGrid .acard').forEach((el) => {
      const on = state.selected.has(el.dataset.id);
      el.classList.toggle('is-selected', on);
      el.setAttribute('aria-checked', on ? 'true' : 'false');
      const tick = el.querySelector('.tick');
      if (tick) tick.textContent = on ? '✓' : '';
    });
  }

  function updateSelectionUI() {
    const n = state.selected.size;
    $('selCount').textContent = n ? t('admin.selectedCount', { count: n }) : t('admin.imagesNoneSelected');
  }

  // ---- 批量操作 ----

  async function applyTagChange(ids, add, remove, visible) {
    if (!ids.length) { toast(t('admin.selectImagesFirst'), 'err'); return; }
    const err = $('adminError');
    const ok = $('adminOk');
    err.textContent = '';
    ok.textContent = '';
    try {
      const res = await API.batchTags(ids, add, remove, visible);
      ok.textContent = t('admin.tagsUpdatedSummary', { changed: res.changed, requested: res.requested });
      toast(t('admin.tagsUpdatedToast', { changed: res.changed }), 'ok');
      await loadAdminImages();
      await loadOverview();
      notifyLibraryChanged('admin');
      await refreshTagCatalog();
      return true;
    } catch (ex) {
      err.textContent = ex.message;
      return false;
    }
  }

  function bindBatch() {
    // 窄屏下批量操作条默认收起，只留计数与这一颗按钮。展开状态不持久化：
    // 换页、换筛选或重新进面板都回到收起，避免把它当成常驻界面的一部分。
    const selMore = $('selMore');
    if (selMore) {
      selMore.addEventListener('click', () => {
        const bar = $('selectionBar');
        const expanded = bar.classList.toggle('is-expanded');
        selMore.setAttribute('aria-expanded', expanded ? 'true' : 'false');
        selMore.textContent = t(expanded ? 'admin.collapseActions' : 'admin.imagesMoreActions');
      });
    }

    $('selAllPage').addEventListener('click', () => {
      state.items.forEach((i) => state.selected.add(i.id));
      refreshCardStates();
      updateSelectionUI();
    });

    $('selNone').addEventListener('click', () => {
      state.selected.clear();
      refreshCardStates();
      updateSelectionUI();
    });

    $('selAllMatch').addEventListener('click', async () => {
      try {
        // 上限 2000 是接口的 pageSize 上限；文件夹筛选同样由服务端处理
        const data = await API.adminImages({
          q: state.query, folder: state.folder, sort: state.sort, page: 1, pageSize: 2000,
          seed: state.seed || (state.seed = Date.now()),
        });
        const ids = (data.items || []).map((i) => i.id);
        ids.forEach((id) => state.selected.add(id));
        refreshCardStates();
        updateSelectionUI();
        const cap = data.total > ids.length ? t('admin.selectedMatchesCap', { total: data.total, limit: ids.length }) : '';
        toast(t('admin.selectedMatchesToast', { count: ids.length, cap }), 'ok');
      } catch (err) {
        toast(err.message, 'err');
      }
    });

    $('btnAddTag').addEventListener('click', async () => {
      const tags = UI.parseTags($('tagInput').value, { splitSpace: true });
      if (!tags.length) { toast(t('admin.enterTagName'), 'err'); return; }
      const ok = await applyTagChange([...state.selected], tags, []);
      if (!ok) return;
      rememberTags(tags);
      $('tagInput').value = '';
    });

    $('btnRemoveTag').addEventListener('click', async () => {
      const tags = UI.parseTags($('tagInput').value, { splitSpace: true });
      if (!tags.length) { toast(t('admin.enterTagToRemove'), 'err'); return; }
      await applyTagChange([...state.selected], [], tags);
      $('tagInput').value = '';
    });

    $('btnAutotagSelected').addEventListener('click', () => {
      if (!state.selected.size) {
        const key = 'admin.imagesSelectFirst';
        const message = t(key);
        toast(message === key ? t('admin.selectImagesFirst') : message, 'err');
        return;
      }
      if (Admin._autotag) Admin._autotag.enqueueSelected(Array.from(state.selected));
    });

    $('btnMove').addEventListener('click', async () => {
      const target = $('moveInput').value.trim();
      if (!target) { toast(t('admin.enterTargetFolder'), 'err'); return; }
      const ids = [...state.selected];
      if (!ids.length) { toast(t('admin.selectImagesFirst'), 'err'); return; }

      const err = $('adminError');
      const ok = $('adminOk');
      err.textContent = '';
      ok.textContent = '';

      const extra = UI.parseTags($('moveExtraTags').value, { splitSpace: true });
      const label = t('admin.moveConfirm', {
        count: ids.length,
        target,
        extra: extra.length ? t('admin.moveConfirmExtra', { tags: extra.join(t('common.listSeparator')) }) : '',
      });
      if (!confirm(label)) return;

      try {
        const res = await API.moveImages(ids, target, extra);
        ok.textContent = t('admin.moveResultSummary', {
          moved: res.moved,
          failed: res.failed ? t('admin.moveResultFailedPart', { failed: res.failed }) : '',
        });
        if (res.failed) {
          const firstErr = (res.results || []).find((r) => !r.ok);
          err.textContent = firstErr ? t('admin.moveFirstError', { error: firstErr.error }) : '';
        }
        toast(t('admin.moveToast', { moved: res.moved, target }), res.failed ? '' : 'ok');
        state.selected.clear();
        $('moveExtraTags').value = '';
        await loadOverview();
        await loadAdminImages();
        if (extra.length) rememberTags(extra);
        notifyLibraryChanged('admin');
      } catch (ex) {
        err.textContent = ex.message;
      }
    });

    $('adminReload').addEventListener('click', () => { loadAdminImages(); loadOverview(); });
    $('adminSearch').addEventListener('input', UI.debounce((event) => {
      state.query = event.target.value;
      state.page = 1;
      state.seed = Date.now();
      loadAdminImages();
    }, 320));
    $('adminFolderFilter').addEventListener('change', (event) => {
      state.folder = event.target.value;
      state.page = 1;
      loadAdminImages();
    });

    // 搜索框输入文件夹名时同步下拉；清空下拉则同时清掉文件夹限定
    $('adminSearch').addEventListener('change', (event) => {
      const typed = (event.target.value || '').trim();
      if (!typed) return;
      const match = Array.from($('adminFolderFilter').options)
        .map((o) => o.value)
        .find((v) => v && v.toLowerCase() === typed.toLowerCase());
      if (match) {
        $('adminFolderFilter').value = match;
        state.folder = match;
        state.query = '';
        event.target.value = '';
        state.page = 1;
        loadAdminImages();
      }
    });

    $('adminPageSize').addEventListener('change', (event) => {
      state.pageSize = parseInt(event.target.value, 10) || 60;
      state.page = 1;
      loadAdminImages();
    });

    $('adminSort').addEventListener('change', (event) => {
      state.sort = event.target.value;
      state.page = 1;
      state.seed = Date.now();
      loadAdminImages();
    });
  }

  // ---- 批量添加 / 删除图片 ----

  /**
   * 「添加图片」弹层里那两个框的值。它们刻意存在模块自己的状态里，而不是去借「移动」或「批量标签」
   * 的输入框：借输入框出过一次事故（移动时把批量标签框里留着的旧目录名又加回每一张图）。
   * 记住上一次的值只是为了让连续上传同一批图时不用重复输入。
   */
  const uploadState = { folder: '', tags: '' };

  function openUploadModal() {
    const modal = $('adminUploadModal');
    if (!modal) return;
    const file = $('uploadInput');
    if (file) file.value = '';
    if ($('adminUploadFolder')) $('adminUploadFolder').value = uploadState.folder;
    if ($('adminUploadTags')) $('adminUploadTags').value = uploadState.tags;
    renderUploadSummary();
    modal.classList.remove('is-hidden');
    setTimeout(() => { $('uploadInput')?.focus(); }, 60);
  }

  function closeUploadModal() {
    $('adminUploadModal')?.classList.add('is-hidden');
  }

  /** 弹层里那一行"将要发生什么"：文件数、体积、目标文件夹、会加上的标签。 */
  function renderUploadSummary() {
    const host = $('adminUploadSummary');
    if (!host) return;
    const files = Array.from($('uploadInput')?.files || []);
    const folder = ($('adminUploadFolder')?.value || '').trim();
    const tags = ($('adminUploadTags')?.value || '').trim();
    if (!files.length) {
      host.textContent = t('admin.uploadNoFiles');
      return;
    }
    const totalMb = (files.reduce((a, f) => a + f.size, 0) / 1024 / 1024).toFixed(1);
    host.textContent = t('admin.uploadSummary', {
      count: files.length,
      size: totalMb,
      folder: folder || t('admin.rootFolderLabel'),
      tags: tags ? t('admin.uploadSummaryTags', { tags }) : t('admin.uploadSummaryNoTags'),
    });
  }

  function bindBatchUploadAndDelete() {
    $('btnUpload').addEventListener('click', () => openUploadModal());
    $('adminUploadClose')?.addEventListener('click', closeUploadModal);
    $('adminUploadCancel')?.addEventListener('click', closeUploadModal);
    $('adminUploadBackdrop')?.addEventListener('click', closeUploadModal);
    $('uploadInput')?.addEventListener('change', () => renderUploadSummary());
    $('adminUploadTags')?.addEventListener('keydown', (event) => {
      // 回车直接开传：填完标签最自然的动作就是按回车
      if (event.key === 'Enter') { event.preventDefault(); startUpload(); }
    });
    $('adminUploadStart')?.addEventListener('click', () => startUpload());

    async function startUpload() {
      const files = Array.from($('uploadInput')?.files || []);
      if (!files.length) { toast(t('admin.uploadSelectFirst'), 'err'); return; }

      const folder = ($('adminUploadFolder')?.value || '').trim();
      const tags = ($('adminUploadTags')?.value || '').trim();
      uploadState.folder = folder;
      uploadState.tags = tags;

      const totalMb = (files.reduce((a, f) => a + f.size, 0) / 1024 / 1024).toFixed(1);
      if (!confirm(t('admin.uploadConfirm', {
        count: files.length,
        size: totalMb,
        folder: folder || t('admin.rootFolderLabel'),
        tags: tags ? t('admin.uploadConfirmTags', { tags }) : t('admin.uploadConfirmNoTags'),
      }))) return;

      const btn = $('adminUploadStart');
      if (btn) btn.disabled = true;
      const bar = $('uploadBar');
      const wrap = $('uploadProgress');
      const text = $('uploadText');
      wrap.classList.remove('is-hidden');
      bar.style.width = '0%';
      text.textContent = t('admin.uploadPreparing', { count: files.length });

      try {
        const res = await API.uploadImages(files, folder, false, (ratio) => {
          const pct = Math.round(ratio * 100);
          bar.style.width = pct + '%';
          text.textContent = t('admin.uploadProgressPct', { pct });
        }, tags);

        bar.style.width = '100%';
        text.textContent = t('admin.uploadDoneSummary', {
          added: res.added,
          skipped: res.skipped,
          failed: res.failed,
        });
        renderUploadReport(res);

        const msg = t('admin.uploadToast', {
          added: res.added,
          skipped: res.skipped ? t('admin.uploadToastSkipped', { count: res.skipped }) : '',
          failed: res.failed ? t('admin.uploadToastFailed', { count: res.failed }) : '',
          tags: (res.tags && res.tags.length) ? t('admin.uploadToastTags', { tags: res.tags.join(t('common.listSeparator')) }) : '',
        });
        toast(msg, res.failed ? '' : 'ok');

        closeUploadModal();
        await loadOverview();
        await loadAdminImages();
        notifyLibraryChanged('admin');
      } catch (err) {
        text.textContent = t('admin.uploadFailed', { error: err.message });
        toast(err.message, 'err');
      } finally {
        if (btn) btn.disabled = false;
        setTimeout(() => { wrap.classList.add('is-hidden'); }, 4000);
      }
    }

    $('btnDelete').addEventListener('click', async () => {
      const ids = [...state.selected];
      if (!ids.length) { toast(t('admin.deleteSelectFirst'), 'err'); return; }

      if (!confirm(t('admin.deleteConfirm', { count: ids.length }))) return;

      const btn = $('btnDelete');
      const labelEl = btn.querySelector('[data-i18n]') || btn;
      btn.disabled = true;
      labelEl.textContent = t('admin.deleting');
      try {
        const res = await API.deleteImages(ids, []);
        $('adminOk').textContent = t('admin.deleteSummary', {
          deleted: res.deleted,
          failed: res.failed ? t('admin.moveResultFailedPart', { failed: res.failed }) : '',
        });
        $('adminError').textContent = '';
        toast(t('admin.deleteToast', { deleted: res.deleted }), res.failed ? '' : 'ok');
        state.selected.clear();
        await loadOverview();
        await loadAdminImages();
        notifyLibraryChanged('admin');
      } catch (err) {
        $('adminError').textContent = err.message;
        toast(err.message, 'err');
      } finally {
        btn.disabled = false;
        labelEl.textContent = t('admin.imagesDelete');
      }
    });
  }

  function renderUploadReport(res) {
    const box = $('uploadReport');
    const body = $('uploadReportBody');
    const lines = [];
    lines.push(t('admin.uploadReportFolder', { folder: res.folder || t('admin.rootFolderLabel'), seconds: res.seconds }));
    lines.push(t('admin.uploadReportCounts', {
      added: res.added,
      skipped: res.skipped,
      failed: res.failed,
      total: res.total,
    }));
    lines.push('');
    const problems = (res.files || []).filter((f) => !f.ok);
    if (problems.length) {
      lines.push(t('admin.uploadReportFailedHeader', { count: problems.length }));
      problems.slice(0, 40).forEach((f) => lines.push(`  ✗ ${f.name}  —— ${f.error}`));
      if (problems.length > 40) lines.push(t('admin.reconcileMoreUnlisted', { count: problems.length - 40 }));
      lines.push('');
    }
    const okOnes = (res.files || []).filter((f) => f.ok);
    if (okOnes.length) {
      lines.push(t('admin.uploadReportOkHeader', { count: okOnes.length }));
      okOnes.slice(0, 40).forEach((f) => lines.push(`  ✓ ${f.name}${f.savedAs && f.savedAs !== f.name ? '  →  ' + f.savedAs : ''}`));
      if (okOnes.length > 40) lines.push(t('admin.reconcileMoreUnlisted', { count: okOnes.length - 40 }));
    }
    body.textContent = lines.join('\n');
    box.classList.remove('is-hidden');
  }

  // ---- 回收站 ----

  state.trash = [];

  async function loadTrash() {
    const host = $('trashList');
    const summary = $('trashSummary');
    summary.textContent = t('common.loading');
    try {
      const r = await API.trash();
      state.trash = r.entries || [];
      host.textContent = '';

      if (!state.trash.length) {
        summary.textContent = t('admin.trashEmptyState', { dir: r.dir });
        return;
      }

      summary.textContent = t('admin.trashSummaryCount', {
        count: state.trash.length,
        size: UI.fmtSize(r.bytes),
        dir: r.dir,
      });

      state.trash.forEach((e) => {
        const el = document.createElement('figure');
        el.className = 'trash-item';
        el.tabIndex = 0;
        el.dataset.name = e.trashName;

        const img = document.createElement('img');
        img.loading = 'lazy';
        img.alt = e.fileName;
        img.src = API.trashUrl(e.trashName);
        el.appendChild(img);

        const tick = document.createElement('span');
        tick.className = 'tick';
        tick.textContent = '';
        el.appendChild(tick);

        const meta = document.createElement('figcaption');
        meta.className = 'trash-meta';
        const b = document.createElement('b');
        b.textContent = e.fileName;
        b.title = e.fileName;
        const p = document.createElement('span');
        p.textContent = e.originalPath;
        p.title = t('admin.trashOriginalPath', { path: e.originalPath });
        const timeEl = document.createElement('span');
        timeEl.textContent = t('admin.trashDeletedAt', { date: UI.fmtDate(e.deletedUtc), size: UI.fmtSize(e.size) });
        meta.append(b, p, timeEl);
        el.appendChild(meta);

        const toggle = () => {
          const on = el.classList.toggle('is-selected');
          tick.textContent = on ? '✓' : '';
        };
        el.addEventListener('click', toggle);
        el.addEventListener('keydown', (ev) => {
          if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault(); toggle(); }
        });

        host.appendChild(el);
      });
    } catch (err) {
      summary.textContent = t('admin.loadFailedWithError', { error: err.message });
    }
  }

  function selectedTrashNames() {
    return Array.from(document.querySelectorAll('#trashList .trash-item.is-selected')).map((e) => e.dataset.name);
  }

  function bindTrash() {
    $('btnTrashLoad').addEventListener('click', loadTrash);

    $('btnTrashRestore').addEventListener('click', async () => {
      const names = selectedTrashNames();
      if (!names.length) { toast(t('admin.trashSelectToRestore'), 'err'); return; }
      if (!confirm(t('admin.trashRestoreConfirm', { count: names.length }))) return;
      try {
        const r = await API.restoreTrash(names);
        toast(t('admin.trashRestoredToast', {
          restored: r.restored,
          failed: r.failed ? t('admin.moveResultFailedPart', { failed: r.failed }) : '',
        }), r.failed ? '' : 'ok');
        await loadTrash();
        await loadOverview();
        await loadAdminImages();
        notifyLibraryChanged('admin');
      } catch (err) {
        toast(err.message, 'err');
      }
    });

    $('btnTrashEmpty').addEventListener('click', async () => {
      const r0 = await API.trash().catch(() => null);
      const n = r0 ? r0.count : '?';
      if (!confirm(t('admin.trashEmptyConfirm', { count: n }))) return;
      try {
        const r = await API.emptyTrash();
        toast(t('admin.trashEmptiedToast', { count: r.removed, size: UI.fmtSize(r.bytes) }), 'ok');
        await loadTrash();
      } catch (err) {
        toast(err.message, 'err');
      }
    });
  }

  /**
   * 图库内容被改动之后的唯一同步出口：图库、随机主图、排行榜、推荐条都监听它。
   * 之所以不让每个改动点各自去调 Gallery.reload()/Rank.markDirty()，是因为漏掉任何一个
   * 都会留下「管理端改了、访客端还看到旧的」这种不一致。
   */
  function notifyLibraryChanged(reason) {
    document.dispatchEvent(new CustomEvent('library:changed', { detail: { reason: reason || 'admin' } }));
  }

  // ---- 标签页与初始化 ----

  function switchTab(name) {
    document.querySelectorAll('.admin-tabs .atab').forEach((tab) => tab.classList.toggle('is-active', tab.dataset.atab === name));
    document.querySelectorAll('.apanel').forEach((panel) => panel.classList.toggle('is-hidden', panel.dataset.apanel !== name));

    if (name === 'site') {
      loadOverview();
      Admin._site.loadIndexOptions();
      Admin.refreshSettingsForm();
      Admin._site.loadBackgrounds();
    }
    if (name === 'users') { Admin._site.loadInviteCode(); Admin._site.loadUsers(); }
    if (name === 'security' && state.logged) {
      loadTrash();
      Admin._site.loadIndexOptions();
      Admin._site.startSyncPolling();
    }
    if (name === 'review') Admin._review.load();
    if (name === 'autotag' && Admin._autotag) Admin._autotag.load();
  }

  function bindTabs() {
    document.querySelectorAll('.admin-tabs .atab').forEach((tab) => {
      tab.addEventListener('click', () => switchTab(tab.dataset.atab));
    });
  }

  const Admin = {
    state,

    /** 管理模块共用的后台状态与操作。 */
    _core: { state, loadOverview, loadAdminImages, loadTrash, notifyLibraryChanged, switchTab, refreshTagCatalog },

    async init() {
      bindTabs();
      bindLogin();
      bindBatch();
      bindBatchUploadAndDelete();
      bindTrash();
      Admin._site.bind(async () => {
        await API.logout();
        await syncIdentity();
        await trySession();
      });
      Admin._review.bind();
      if (Admin._autotag) Admin._autotag.bind();
      bindTagQuick();

      // 会话失效有两条发现路径：任何管理请求拿到 401（api.js 广播），或使用者切回这个标签页。
      // 后者不能省：会话表在内存里，站点重启后就没了，而面板可能一直开着。
      document.addEventListener('admin:session-lost', () => {
        // 二次保险：只有这个页面已经确认进入过管理员状态，才显示会话失效。
        if (!state.logged) return;
        dropToLogin(t('admin.sessionExpired'));
      });
      window.addEventListener('i18n:changed', () => {
        if (!state.logged) return;
        if (state.overview) {
          $('adminSummary').textContent = t('admin.overviewSummary', {
            images: state.overview.images,
            tags: state.overview.tags,
            folders: state.overview.folders.length,
            size: UI.fmtSize(state.overview.totalBytes),
            revision: state.overview.revision,
          });
          renderFolderOptions(state.overview.folders);
          renderFolderTable(state.overview.folders);
        }
        updateSelectionUI();
        updateAdminSummary();
      });
      document.addEventListener('visibilitychange', () => {
        if (document.visibilityState !== 'visible') return;
        const panel = $('adminPanel');
        if (!panel || panel.classList.contains('is-hidden')) return;
        trySession(true);
      });

      try {
        state.settings = await API.settings();
        Admin._site.fillSiteForm(state.settings);
      } catch (_) { /* 忽略 */ }

      await trySession();
    },

    async onShow() {      // 不只看内存标志：别的标签页可能已登录，或 trySession 还没跑完 —— 每次进入都复查会话。
      if (!state.logged) {
        const ok = await trySession();
        if (!ok) return;
      }
      await loadOverview();
      await loadAdminImages();
      await Admin._review.load();
      if (Admin._autotag) Admin._autotag.refreshBadge();
      Admin._site.startScanWatch();
    },

    async refreshSettingsForm() {
      try {
        state.settings = await API.settings();
        Admin._site.fillSiteForm(state.settings);
      } catch (_) { /* 忽略 */ }
      await Admin._site.refreshReviewRules();
    },
  };

  window.Admin = Admin;
})();
