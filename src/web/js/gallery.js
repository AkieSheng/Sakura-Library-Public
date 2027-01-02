/* 图库视图：卡片网格、懒加载、标签筛选、排序、分页、灯箱联动。 */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const t = (key, params, fallback = key) => {
    const text = I18n.t(key, params);
    return !text || text === key ? fallback : text;
  };
  const tagText = (name) => I18n.tagLabel(name);

  let pageLimit = 35;
  let lastTagNeedle = null;
  const expandedFolders = new Set();
  const collapsedGroups = new Set();

  /** 响应式每页张数：桌面端 5 列 × 7 行 = 35 张；手机窄屏 2 列 × 8 行 = 16 张；平板 3 列 × 6 行 = 18 张。 */
  function preferredPageSize() {
    const w = window.innerWidth || 1280;
    if (w <= 640) return Math.min(pageLimit, 16);
    if (w <= 1080) return Math.min(pageLimit, 18);
    return pageLimit;
  }

  function safeLocalGet(key) {
    try { return localStorage.getItem(key); } catch (_) { return null; }
  }

  function safeLocalSet(key, value) {
    try { localStorage.setItem(key, value); } catch (_) { /* ignore */ }
  }

  const state = {
    q: '',
    tags: [],          // 包含（精确标签）
    exclude: [],       // 排除（精确标签）
    folder: '',        // 目录筛选（父目录含其下所有子目录）
    orientation: '',
    minRes: '',
    likedOnly: false,
    tagMode: 'and',
    sidebarMode: safeLocalGet('sakura_sidebar_mode') === 'folders' ? 'folders' : 'tags',
    tagSort: safeLocalGet('sakura_tag_sort') === 'name' ? 'name' : 'count',
    sort: 'random',
    page: 1,
    pageSize: preferredPageSize(),
    seed: Date.now(),
    total: 0,
    pageCount: 1,
    items: [],
    loading: false,
  };

  let tagCounts = [];
  let tagRequest = 0;
  let folderRequest = 0;
  let pendingLikedOnly = false;
  let loadPending = false;
  /** 目录列表（服务端给的是「点进去能看到多少张」，含子目录）。检索时与标签一起列在左侧。 */
  let folderCounts = [];

  /** 卡片：单档高压缩 WebP 一次上屏，请求数减半且体积大降，点开灯箱即可查看原始分辨率。 */
  function cardEl(item, onOpen, index) {
    const isSeries = item.seriesCount > 1 && item.seriesFolder;
    const fig = UI.createImageCard(item, {
      withDatasetId: true,
      ariaLabel: t('gallery.imageAria', { name: item.name, folder: item.folder }),
      width: UI.cardThumbWidth(),
      priority: index < 10 ? 'high' : 'low',
      onOpen: () => {
        if (isSeries) Lightbox.openSeries(item.seriesFolder);
        else onOpen(item);
      },
    });

    if (isSeries) {
      fig.classList.add('is-series');
      const badge = document.createElement('span');
      badge.className = 'card-badge series-badge';
      badge.textContent = t('gallery.seriesBadge', { count: item.seriesCount }, `${item.seriesCount}P`);
      fig.appendChild(badge);
    }

    if (!item.visible) {
      const flag = document.createElement('span');
      flag.className = 'card-badge hidden-only';
      flag.textContent = t('gallery.adminOnlyBadge');
      fig.appendChild(flag);
    }

    // 红心：固定在缩略图右下角。游客点它会被引导登录。
    fig.appendChild(Auth.likeButton(item, {
      likes: item.likes,
      liked: item.liked,
      onChange: (liked, likes) => {
        item.liked = liked;
        item.likes = likes;
        // 排行榜按赞数排序，赞数一变就该重新拉
        if (window.Rank) Rank.markDirty();
      },
    }));

    if (window.Auth?.isAdmin) {
      const tools = document.createElement('div');
      tools.className = 'card-admin-tools';
      for (const [label, action] of [[t('gallery.editTags'), 'tag'], [t('common.delete'), 'delete']]) {
        const btn = document.createElement('button');
        btn.type = 'button'; btn.textContent = label;
        btn.setAttribute('aria-label', t('gallery.imageActionAria', { action: label, name: item.name }));
        btn.addEventListener('click', (event) => {
          event.stopPropagation();
          if (action === 'tag') Lightbox.adminAddTag(item);
          else Lightbox.adminDelete(item);
        });
        tools.appendChild(btn);
      }
      fig.appendChild(tools);
    }

    return fig;
  }

  // ---- 数据加载 ----

  function imageFilters() {
    return {
      q: state.q,
      tag: state.tags.join(','),
      exclude: state.exclude.join(','),
      folder: state.folder,
      orientation: state.orientation,
      minRes: state.minRes,
      likedOnly: state.likedOnly ? 'true' : '',
      tagMode: state.tagMode === 'or' ? 'or' : '',
    };
  }

  async function loadTags() {
    const request = ++tagRequest;
    const { q, ...filters } = imageFilters();
    const facetParams = { ...filters, imgQ: q };
    try {
      const counts = await (Object.values(facetParams).some(Boolean)
        ? API.tags('', {
          ...facetParams,
          includeHidden: window.Auth?.isAdmin ? 'true' : '',
          respectRating: window.Auth?.isAdmin ? 'true' : '',
        })
        : API.tags());
      if (request !== tagRequest) return;
      tagCounts = counts;
      renderTagList();
    } catch (err) {
      console.error(err);
    }
  }

  async function loadFolders() {
    const reqId = ++folderRequest;
    try {
      const next = await API.folders();
      if (reqId !== folderRequest) return;
      folderCounts = next;
      if (state.folder) {
        const cur = state.folder.toLowerCase();
        const blocked = folderCounts.some((entry) => {
          if (!entry.locked || entry.unlocked) return false;
          const key = String(entry.name || '').toLowerCase();
          return cur === key || cur.startsWith(key + '/');
        });
        if (blocked) {
          state.folder = '';
          state.page = 1;
          renderActiveFilters();
          load();
        }
      }
      renderTagList();
    } catch (err) {
      if (reqId === folderRequest) console.error(err);
    }
  }

  function appendCount(btn, count) {
    const label = document.createElement('span');
    label.className = 'n';
    label.textContent = count;
    btn.appendChild(label);
  }

  function tagCategory(entry) {
    return entry.category || I18n.tagCategory(entry.name);
  }

  function tagChip(entry) {
    const item = document.createElement('div');
    item.className = 'tag-chip-item';
    item.style.display = 'inline-flex';
    const btn = document.createElement('button');
    btn.type = 'button';
    btn.className = 'tag-chip';
    const category = tagCategory(entry);
    if (category) btn.classList.add(`tag-cat-${category}`);
    const included = state.tags.includes(entry.name);
    const excluded = state.exclude.includes(entry.name);
    btn.classList.toggle('is-active', included);
    btn.classList.toggle('is-excluded', excluded);
    btn.setAttribute('aria-pressed', String(included));
    btn.title = t('gallery.tagFilterHint', undefined, '点击包含标签，右键排除');
    btn.textContent = tagText(entry.name);
    appendCount(btn, entry.count);
    btn.addEventListener('click', () => toggleTag(entry.name, false));
    btn.addEventListener('contextmenu', (event) => {
      event.preventDefault();
      toggleTag(entry.name, true);
    });

    const exclude = document.createElement('button');
    exclude.type = 'button';
    exclude.className = 'tag-chip tag-exclude-btn';
    exclude.title = t('gallery.excludeTagHint', { tag: tagText(entry.name) }, `排除标签 ${tagText(entry.name)}`);
    exclude.setAttribute('aria-label', exclude.title);
    exclude.setAttribute('aria-pressed', String(excluded));
    exclude.textContent = '−';
    exclude.addEventListener('click', () => toggleTag(entry.name, true));
    item.append(btn, exclude);
    return item;
  }

  let pendingUnlockFolder = null;
  let lastUnlockTrigger = null;

  function openFolderUnlockModal(entry) {
    const modal = $('folderUnlockModal');
    if (!modal) return;
    pendingUnlockFolder = entry;
    lastUnlockTrigger = document.activeElement instanceof HTMLElement ? document.activeElement : null;
    $('folderUnlockTitle').textContent = t('folderLock.titleWithName', { folder: entry.name }, `解锁目录「${entry.name}」`);
    const hintEl = $('folderUnlockHint');
    if (hintEl) {
      hintEl.textContent = entry.hint || '';
      hintEl.classList.toggle('is-hidden', !entry.hint);
    }
    $('folderUnlockInput').value = '';
    $('folderUnlockError').textContent = '';
    modal.classList.remove('is-hidden');
    UI.syncModalScroll();
    $('folderUnlockInput').focus();
  }

  function closeFolderUnlockModal() {
    $('folderUnlockModal')?.classList.add('is-hidden');
    pendingUnlockFolder = null;
    UI.syncModalScroll();
    if (lastUnlockTrigger && lastUnlockTrigger.isConnected) lastUnlockTrigger.focus();
    lastUnlockTrigger = null;
  }

  function bindFolderUnlockModal() {
    const form = $('folderUnlockForm');
    if (!form || form.dataset.bound) return;
    form.dataset.bound = '1';
    $('folderUnlockClose')?.addEventListener('click', closeFolderUnlockModal);
    $('folderUnlockCancel')?.addEventListener('click', closeFolderUnlockModal);
    $('folderUnlockBackdrop')?.addEventListener('click', closeFolderUnlockModal);
    form.addEventListener('submit', async (event) => {
      event.preventDefault();
      if (!pendingUnlockFolder) return;
      const btn = $('folderUnlockSubmit');
      const err = $('folderUnlockError');
      const input = $('folderUnlockInput');
      err.textContent = '';
      btn.disabled = true;
      try {
        const folderName = pendingUnlockFolder.name;
        await API.folderUnlock(folderName, input.value);
        closeFolderUnlockModal();
        UI.toast(t('folderLock.unlockedToast', { folder: folderName }, `已解锁目录「${folderName}」`), 'ok');
        await loadFolders();
        toggleFolder(folderName);
      } catch (e) {
        err.textContent = e?.message || t('folderLock.wrongPassword', undefined, '目录访问密码不正确');
        if (input) {
          input.value = '';
          input.focus();
        }
      } finally {
        btn.disabled = false;
      }
    });
  }

  function renderFolderTree(host, needle) {
    const roots = new Map();
    for (const entry of folderCounts) {
      const root = entry.name.split('/', 1)[0];
      if (!roots.has(root)) roots.set(root, { entry: null, children: [] });
      const group = roots.get(root);
      if (entry.name === root) group.entry = entry;
      else group.children.push(entry);
    }

    const matches = (entry) => entry.name.toLowerCase().includes(needle);
    const folderRow = (entry, label, child = false) => {
      const row = document.createElement('div');
      row.className = child ? 'folder-tree-row folder-tree-child' : 'folder-tree-row';
      row.style.flexBasis = '100%';
      if (child) row.style.paddingInlineStart = '1.5em';
      const btn = document.createElement('button');
      btn.type = 'button';
      btn.className = 'tag-chip folder-chip';
      const isLocked = !!entry.locked && !entry.unlocked;
      const isUnlockedVault = !!entry.locked && !!entry.unlocked;
      if (isLocked) btn.classList.add('is-vault-locked');
      const active = state.folder === entry.name;
      btn.classList.toggle('is-active', active);
      btn.setAttribute('aria-pressed', String(active));
      btn.title = isLocked
        ? t('folderLock.clickToUnlock', undefined, '点击输入密码解锁')
        : t('gallery.folderFilterHint', undefined, '按目录筛选');
      const icon = document.createElement('span');
      icon.className = 'tag-kind';
      icon.textContent = isLocked ? '🔒' : (isUnlockedVault ? '🔓' : (entry.isSeries ? '📚' : '📁'));
      if (isLocked) icon.title = t('folderLock.badgeLocked', undefined, '已加密');
      else if (isUnlockedVault) icon.title = t('folderLock.badgeUnlocked', undefined, '已解锁');
      else if (entry.isSeries) icon.title = t('gallery.seriesFolder', undefined, '合集');
      btn.appendChild(icon);
      const at = needle ? label.toLowerCase().indexOf(needle) : -1;
      if (at >= 0) {
        const highlight = document.createElement('mark');
        highlight.textContent = label.slice(at, at + needle.length);
        btn.append(label.slice(0, at), highlight, label.slice(at + needle.length));
      } else {
        btn.append(label);
      }
      if (!isLocked) appendCount(btn, entry.count);
      btn.addEventListener('click', () => {
        if (isLocked) openFolderUnlockModal(entry);
        else toggleFolder(entry.name);
      });
      row.appendChild(btn);
      if (isUnlockedVault && !(window.Auth && Auth.isAdmin)) {
        const relock = document.createElement('button');
        relock.type = 'button';
        relock.className = 'tag-chip folder-relock-btn';
        relock.textContent = t('folderLock.relock', undefined, '上锁');
        relock.title = t('folderLock.relockHint', { folder: entry.name }, `重新锁定 ${entry.name}`);
        relock.setAttribute('aria-label', relock.title);
        relock.addEventListener('click', async (event) => {
          event.stopPropagation();
          if (relock.disabled) return;
          relock.disabled = true;
          try {
            await API.folderLock(entry.name);
            if (state.folder === entry.name || state.folder.startsWith(entry.name + '/')) {
              state.folder = '';
              state.page = 1;
              renderActiveFilters();
            }
            UI.toast(t('folderLock.relockedToast', { folder: entry.name }, `已重新锁定「${entry.name}」`), 'ok');
            await Promise.all([loadFolders(), loadTags(), load()]);
          } catch (err) {
            UI.toast(err.message, 'err');
          } finally {
            if (relock.isConnected) relock.disabled = false;
          }
        });
        row.appendChild(relock);
      }
      return row;
    };

    for (const [name, group] of roots) {
      const children = group.children.filter(matches);
      if (!group.entry || (!matches(group.entry) && !children.length)) continue;
      const row = folderRow(group.entry, name);
      const expanded = !!needle || expandedFolders.has(name);
      if (children.length) {
        const toggle = document.createElement('button');
        toggle.type = 'button';
        toggle.className = 'tag-chip folder-tree-toggle';
        toggle.textContent = expanded ? '▾' : '▸';
        toggle.title = expanded
          ? t('gallery.collapseFolder', { folder: name }, `收起 ${name}`)
          : t('gallery.expandFolder', { folder: name }, `展开 ${name}`);
        toggle.setAttribute('aria-label', toggle.title);
        toggle.setAttribute('aria-expanded', String(expanded));
        toggle.disabled = !!needle;
        toggle.addEventListener('click', () => {
          if (expanded) expandedFolders.delete(name);
          else expandedFolders.add(name);
          renderTagList();
        });
        row.prepend(toggle);
      }
      host.appendChild(row);
      if (expanded) {
        for (const child of children) host.appendChild(folderRow(child, child.name.slice(name.length + 1), true));
      }
    }
  }

  function renderTagList() {
    const host = $('tagList');
    if (!host) return;
    const needle = ($('searchInput').value || '').trim().toLowerCase();
    const prevScroll = needle === lastTagNeedle ? host.scrollTop : 0;
    lastTagNeedle = needle;
    host.textContent = '';

    const renderGroup = (key, label, entries) => {
      if (!entries.length) return;
      const heading = document.createElement('div');
      heading.className = 'tag-group';
      const toggle = document.createElement('button');
      const collapsed = collapsedGroups.has(key);
      toggle.type = 'button';
      toggle.className = 'tag-chip tag-group-toggle';
      toggle.textContent = `${collapsed ? '▸' : '▾'} ${label}`;
      toggle.setAttribute('aria-expanded', String(!collapsed));
      toggle.addEventListener('click', () => {
        if (collapsed) collapsedGroups.delete(key);
        else collapsedGroups.add(key);
        renderTagList();
      });
      heading.appendChild(toggle);
      host.appendChild(heading);
      if (!collapsed) for (const entry of entries) host.appendChild(tagChip(entry));
    };

    if (state.sidebarMode === 'tags') {
      const tags = tagCounts.filter((entry) => I18n.tagMatches(entry.name, needle));
      tags.sort((a, b) => (state.tagSort === 'count' ? b.count - a.count : 0) || a.name.localeCompare(b.name));
      const groups = {
        work: [],
        character: [],
        artist: [],
        meta: [],
        rating: [],
        other: [],
      };
      for (const entry of tags) {
        const category = tagCategory(entry);
        (Object.hasOwn(groups, category) ? groups[category] : groups.other).push(entry);
      }
      const hasWork = state.tags.some((name) => {
        const entry = tagCounts.find((tag) => tag.name === name);
        return tagCategory(entry || { name }) === 'work';
      });
      if (hasWork) {
        renderGroup('related', t('gallery.relatedCharacters', undefined, '相关角色'),
          groups.character.filter((entry) => entry.count > 0).slice(0, 24));
      }
      const labels = {
        work: t('gallery.tagGroupWork', undefined, '作品'),
        character: t('gallery.tagGroupCharacter', undefined, '角色'),
        artist: t('gallery.tagGroupArtist', undefined, '画师'),
        meta: t('gallery.tagGroupMeta', undefined, '元信息'),
        rating: t('gallery.tagGroupRating', undefined, '分级'),
        other: t('gallery.tagGroupOther', undefined, '其他'),
      };
      for (const [key, entries] of Object.entries(groups)) renderGroup(key, labels[key], entries);
    }

    if (state.sidebarMode === 'folders') {
      renderFolderTree(host, needle);
    } else if (needle && folderCounts.some((entry) => entry.name.toLowerCase().includes(needle))) {
      const heading = document.createElement('p');
      heading.className = 'tag-group';
      heading.textContent = t('gallery.foldersGroup', undefined, '目录');
      host.appendChild(heading);
      renderFolderTree(host, needle);
    }
    if (!host.children.length) {
      const p = document.createElement('p');
      p.className = 'muted';
      p.textContent = t('gallery.emptyFilters', undefined, '没有匹配的筛选项');
      host.appendChild(p);
    }
    host.scrollTop = prevScroll;
  }

  /** 只看某个目录：再点一次同一个目录就取消。父目录包含其下所有子目录（服务端判据）。 */
  function toggleFolder(name) {
    state.folder = state.folder === name ? '' : name;
    state.page = 1;
    state.seed = Date.now();
    renderTagList();
    renderActiveFilters();
    loadTags();
    load();
  }

  function toggleTag(name, asExclude) {
    const intoList = asExclude ? state.exclude : state.tags;
    const otherList = asExclude ? state.tags : state.exclude;
    const idxOther = otherList.indexOf(name);
    if (idxOther >= 0) otherList.splice(idxOther, 1);

    const idx = intoList.indexOf(name);
    if (idx >= 0) intoList.splice(idx, 1);
    else intoList.push(name);

    state.page = 1;
    state.seed = Date.now();
    renderTagList();
    renderActiveFilters();
    loadTags();
    load();
  }

  function tagModeLabel() {
    return state.tagMode === 'or'
      ? t('gallery.tagModeOr', undefined, '匹配任一标签')
      : t('gallery.tagModeAnd', undefined, '匹配全部标签');
  }

  function syncAdvancedFilterControls() {
    const orientation = $('orientationSelect');
    const minRes = $('minResSelect');
    const likedOnly = $('likedOnlyToggle');
    const tagMode = $('tagModeToggle');
    if (orientation) orientation.value = state.orientation;
    if (minRes) minRes.value = state.minRes;
    if (likedOnly) likedOnly.checked = state.likedOnly;
    if (tagMode) {
      const isOr = state.tagMode === 'or';
      tagMode.textContent = tagModeLabel();
      tagMode.setAttribute('aria-pressed', String(isOr));
      tagMode.classList.toggle('is-active', isOr);
    }
  }

  function applyAdvancedFilters() {
    state.page = 1;
    state.seed = Date.now();
    syncAdvancedFilterControls();
    renderActiveFilters();
    loadTags();
    load();
  }

  function renderActiveFilters() {
    const host = $('activeFilters');
    if (!host) return;
    const quick = $('browseQuickFilters');
    for (const container of [host, quick]) {
      if (!container) continue;
      container.textContent = '';
      const addPill = (text, onRemove, tag = '') => {
        const pill = document.createElement('span');
        pill.className = 'pill';
        const cat = tag && I18n.tagCategory(tag);
        if (cat) pill.classList.add(`tag-cat-${cat}`);
        const label = document.createElement('span');
        label.textContent = text;
        const btn = document.createElement('button');
        btn.type = 'button';
        btn.textContent = '×';
        btn.setAttribute('aria-label', t('gallery.removeFilter', { filter: text }));
        btn.addEventListener('click', onRemove);
        pill.append(label, btn);
        container.appendChild(pill);
      };
      state.tags.forEach((tag) => addPill('#' + tagText(tag), () => toggleTag(tag, false), tag));
      state.exclude.forEach((tag) => addPill(t('gallery.excludeFilter', { tags: tagText(tag) }), () => toggleTag(tag, true), tag));
      if (state.folder) addPill(t('gallery.folderFilter', { folder: state.folder }), () => toggleFolder(state.folder));
      if (state.q.trim()) addPill(t('gallery.searchFilter', { query: state.q.trim() }), clearSearchTerm);
      if (state.orientation) {
        const label = $('orientationSelect')?.selectedOptions[0]?.textContent.trim() || state.orientation;
        addPill(t('gallery.orientationFilter', { orientation: label }, `方向：${label}`), () => {
          state.orientation = '';
          applyAdvancedFilters();
        });
      }
      if (state.minRes) {
        const label = $('minResSelect')?.selectedOptions[0]?.textContent.trim() || state.minRes.toUpperCase();
        addPill(t('gallery.minResFilter', { res: label }, `最低分辨率：${label}`), () => {
          state.minRes = '';
          applyAdvancedFilters();
        });
      }
      if (state.likedOnly) {
        addPill(t('gallery.likedOnly', undefined, '仅看已收藏'), () => {
          state.likedOnly = false;
          applyAdvancedFilters();
        });
      }
      if (state.tagMode === 'or') {
        addPill(tagModeLabel(), () => {
          state.tagMode = 'and';
          applyAdvancedFilters();
        });
      }
    }

    const activeCount = state.tags.length + state.exclude.length
      + [state.folder, state.q.trim(), state.orientation, state.minRes, state.likedOnly, state.tagMode === 'or'].filter(Boolean).length;
    const openBtn = $('sidebarOpen');
    if (openBtn) {
      let badge = openBtn.querySelector('.filter-badge');
      if (activeCount > 0) {
        if (!badge) {
          badge = document.createElement('span');
          badge.className = 'filter-badge';
          openBtn.appendChild(badge);
        }
        badge.textContent = String(activeCount);
      } else if (badge) {
        badge.remove();
      }
    }

    quick?.classList.toggle('is-hidden', activeCount === 0);
  }

  /**
   * 清掉搜索词。状态、输入框、左侧筛选栏与结果列表必须一起更新 ——
   * 只清状态和列表会让筛选栏留着一个已失效的 pill，看起来像取消没生效。
   */
  function clearSearchTerm() {
    const input = $('searchInput');
    if (input) input.value = '';
    state.q = '';
    state.page = 1;
    renderActiveFilters();
    loadTags();
    load();
  }

  function updateSummary(updateTitle = true) {
    const parts = [];
    if (state.tags.length) parts.push(t('gallery.includeFilter', { tags: state.tags.map((tag) => '#' + tagText(tag)).join(' + ') }));
    if (state.exclude.length) parts.push(t('gallery.excludeFilter', { tags: state.exclude.map((tag) => '#' + tagText(tag)).join(t('common.listSeparator')) }));
    if (state.folder) parts.push(t('gallery.folderFilter', { folder: state.folder }));
    if (state.q.trim()) parts.push(t('gallery.searchFilter', { query: state.q.trim() }));
    if (state.orientation) {
      const label = $('orientationSelect')?.selectedOptions?.[0]?.textContent.trim() || state.orientation;
      parts.push(t('gallery.orientationFilter', { orientation: label }, `方向：${label}`));
    }
    if (state.minRes) {
      const label = $('minResSelect')?.selectedOptions?.[0]?.textContent.trim() || state.minRes.toUpperCase();
      parts.push(t('gallery.minResFilter', { res: label }, `最低分辨率：${label}`));
    }
    if (state.likedOnly) parts.push(t('gallery.likedOnly', undefined, '仅看已收藏'));
    const text = parts.length ? parts.join(' · ') : t('gallery.allImages');
    $('querySummary').textContent = text;
    $('resultCount').textContent = state.total ? t('gallery.resultCount', { total: state.total }) : '';
    $('shuffleAgain')?.classList.toggle('is-hidden', state.sort !== 'random');
    if (updateTitle) document.title = (parts.length ? text + ' · ' : '') + ($('siteName').textContent || t('gallery.title'));
  }

  async function load() {
    if (state.loading) {
      loadPending = true;
      return;
    }
    state.loading = true;
    const grid = $('grid');
    grid.setAttribute('aria-busy', 'true');
    if (!grid.children.length) {
      const frag = document.createDocumentFragment();
      for (let i = 0; i < 12; i += 1) {
        const sk = document.createElement('div');
        sk.className = 'card card-skeleton';
        frag.appendChild(sk);
      }
      grid.appendChild(frag);
    }

    try {
      // 图库对访客开放（B-21）：公开档的图库、标签与目录是给陌生人的入口，所以这里不再有
      // 登录门禁，拿到什么由服务端按身份过滤（访客＝公开档）。点赞、收藏、上传、建议 tag
      // 这些写操作仍然要登录，各自的调用点会引导登录。
      // 管理会话能把「仅管理员可见」的图一起取回来（卡片上带「仅管理员」角标）。
      // 服务端只对管理员认这个参数，普通用户与访客传了也不生效，所以这里按身份决定传不传。
      const adminView = !!(window.Auth && Auth.isAdmin);

      const data = await API.images({
        ...imageFilters(),
        collapseSeries: state.folder ? '' : 'true',
        sort: state.sort,
        page: state.page,
        pageSize: state.pageSize,
        seed: state.seed,
        includeHidden: adminView ? 'true' : '',
        respectRating: adminView ? 'true' : '',
      });

      if (loadPending) return;
      state.items = data.items || [];
      state.total = data.total || 0;
      state.pageCount = data.pageCount || 1;

      grid.textContent = '';
      state.items.forEach((item, idx) => grid.appendChild(cardEl(item, (it) => Lightbox.open(it, state.items, idx), idx)));

      $('empty').classList.toggle('is-hidden', state.items.length > 0);
      const emptyP = $('empty').querySelector('p');
      if (emptyP) emptyP.textContent = t('gallery.empty');
      renderPager();
      updateSummary();
      state.loaded = true;
    } catch (err) {
      if (loadPending) return;
      // 首次加载或空列表请求失败时清掉骨架占位，避免界面停留在无限加载骨架。
      if (!state.items.length) {
        grid.textContent = '';
        $('empty')?.classList.remove('is-hidden');
      }
      // 图库现在对访客开放，401 不再是「没登录」的常态，而是会话刚好失效；照实报错。
      if (err.status === 401) {
        UI.toast(t('gallery.sessionExpired'), 'err');
      } else {
        UI.toast(err.message || t('gallery.loadFailed'), 'err');
      }
    } finally {
      state.loading = false;
      grid.removeAttribute('aria-busy');
      if (loadPending) {
        loadPending = false;
        load();
      }
    }
  }

  function renderPager() {
    UI.renderPager($('pager'), {
      page: state.page,
      pageCount: state.pageCount,
      onPage: (page) => { state.page = page; load(); scrollToTop(); },
    });
  }

  function scrollToTop() {
    const head = document.querySelector('.content-head');
    if (head) head.scrollIntoView({ behavior: 'smooth', block: 'start' });
  }

  // ---- 对外接口 ----

  const Gallery = {
    state,

    /** 切到图库视图时调用。访客也能看（公开档），所以这里只负责首次加载。 */
    onShow() {
      if (pendingLikedOnly && window.Auth?.authenticated) {
        state.likedOnly = true;
        pendingLikedOnly = false;
        syncAdvancedFilterControls();
        renderActiveFilters();
      }
      if (!state.loaded) {
        loadTags();
        loadFolders();
        load();
      }
    },

    init() {
      const refreshTagLabels = () => {
        syncAdvancedFilterControls();
        renderTagList();
        renderActiveFilters();
        const view = $('view-browse');
        updateSummary(!!view && !view.classList.contains('is-hidden'));
      };
      window.addEventListener('i18n:changed', refreshTagLabels);
      window.addEventListener('tag-vocab:changed', refreshTagLabels);

      document.addEventListener('user:changed', () => {
        if (pendingLikedOnly && window.Auth?.authenticated) {
          state.likedOnly = true;
          pendingLikedOnly = false;
          syncAdvancedFilterControls();
          renderActiveFilters();
        } else if (!window.Auth?.authenticated) {
          pendingLikedOnly = false;
          if (state.likedOnly) {
            state.likedOnly = false;
            const likedToggle = $('likedOnlyToggle');
            if (likedToggle) likedToggle.checked = false;
            renderActiveFilters();
          }
        }
        const view = document.getElementById('view-browse');
        const visible = !!view && !view.classList.contains('is-hidden');
        if (!state.items.length && !state.loaded && !state.loading && !visible) return;
        if (state.items.length) {
          const grid = $('grid');
          grid.textContent = '';
          state.items.forEach((item, idx) => grid.appendChild(cardEl(item,
            (it) => Lightbox.open(it, state.items, state.items.indexOf(it)), idx)));
        }
        // 身份变了就重取一次：访客看到的是公开档，登录后可能有新的分级图片进来，
        // 退出登录则要退回公开档 —— 两件事都只能由服务端按新身份重新过滤。
        loadTags();
        loadFolders();
        load();
      });

      // 图库被改动之后（审核通过、改标签、改可见性、删除、重新索引、改显示范围）：
      // 正在看图库就立刻重取，否则标脏等下次进入。分级过滤也在服务端按当前标签算，
      // 所以这里重取一次就能拿到「刚被标成 R18 的图已经不见了」这种结果。
      document.addEventListener('library:changed', () => {
        state.loaded = false;
        const view = document.getElementById('view-browse');
        if (view && !view.classList.contains('is-hidden')) {
          loadTags();
          loadFolders();
          load();
        }
      });

      const searchInput = $('searchInput');
      UI.bindTagAutocomplete(searchInput, {
        hashMode: true,
        getExtraTags: () => tagCounts.map((t) => t.name),
        onPick: (key) => {
          const excluded = state.exclude.indexOf(key);
          if (excluded >= 0) state.exclude.splice(excluded, 1);
          if (!state.tags.includes(key)) state.tags.push(key);
          state.q = searchInput.value;
          state.page = 1;
          state.seed = Date.now();
          renderTagList();
          renderActiveFilters();
          loadTags();
          load();
        },
      });

      searchInput.addEventListener('input', UI.debounce((event) => {
        renderTagList();
        const value = event.target.value;
        if (/(?:^|\s)#[^\s,，#]*$/.test(value) || state.q === value) return;
        state.q = value;
        state.page = 1;
        renderActiveFilters();
        loadTags();
        load();
      }, 320));

      const sidebarTabs = { tags: $('sidebarTabTags'), folders: $('sidebarTabFolders') };
      const tagSortSelect = $('tagSortSelect');
      const tagSortParent = tagSortSelect?.parentElement;
      // 直接放在共享容器里的下拉框只隐藏自身。
      const tagSortWrapper = tagSortParent?.querySelectorAll('button, input, select, textarea').length === 1
        ? tagSortParent : null;
      const syncSidebarMode = () => {
        for (const [mode, tab] of Object.entries(sidebarTabs)) {
          const active = mode === state.sidebarMode;
          tab?.classList.toggle('is-active', active);
          tab?.setAttribute('aria-selected', String(active));
        }
        const showTagSort = state.sidebarMode === 'tags';
        tagSortSelect?.classList.toggle('is-hidden', !showTagSort);
        tagSortWrapper?.classList.toggle('is-hidden', !showTagSort);
      };
      for (const [mode, tab] of Object.entries(sidebarTabs)) {
        tab?.addEventListener('click', () => {
          state.sidebarMode = mode;
          safeLocalSet('sakura_sidebar_mode', mode);
          syncSidebarMode();
          renderTagList();
        });
      }
      syncSidebarMode();
      if (tagSortSelect) tagSortSelect.value = state.tagSort;
      tagSortSelect?.addEventListener('change', (event) => {
        state.tagSort = event.target.value === 'name' ? 'name' : 'count';
        safeLocalSet('sakura_tag_sort', state.tagSort);
        renderTagList();
      });

      $('orientationSelect')?.addEventListener('change', (event) => {
        state.orientation = event.target.value;
        applyAdvancedFilters();
      });
      $('minResSelect')?.addEventListener('change', (event) => {
        state.minRes = event.target.value;
        applyAdvancedFilters();
      });
      $('tagModeToggle')?.addEventListener('click', () => {
        state.tagMode = state.tagMode === 'and' ? 'or' : 'and';
        applyAdvancedFilters();
      });
      $('likedOnlyToggle')?.addEventListener('change', (event) => {
        const toggle = event.target;
        if (toggle.checked && !window.Auth?.user) {
          UI.toast(t('auth.loginRequired', undefined, '请先登录'), 'err');
          toggle.checked = false;
          return;
        }
        state.likedOnly = toggle.checked;
        applyAdvancedFilters();
      });

      $('sortSelect').addEventListener('change', (event) => {
        state.sort = event.target.value;
        state.page = 1;
        state.seed = Date.now();
        load();
      });

      $('clearFilters').addEventListener('click', () => {
        state.tags = [];
        state.exclude = [];
        state.folder = '';
        state.q = '';
        state.orientation = '';
        state.minRes = '';
        state.likedOnly = false;
        state.tagMode = 'and';
        $('searchInput').value = '';
        renderTagList();
        applyAdvancedFilters();
      });

      $('shuffleAgain').addEventListener('click', () => {
        state.seed = Date.now();
        state.page = 1;
        load();
      });

      const openSidebar = () => {
        if (window.App && App.closeNavDrawer) App.closeNavDrawer();
        $('sidebar')?.classList.add('is-open');
        $('sidebarBackdrop')?.classList.remove('is-hidden');
        document.body.classList.add('sidebar-open');
        UI.syncModalScroll();
      };
      const closeSidebar = () => {
        $('sidebar')?.classList.remove('is-open');
        $('sidebarBackdrop')?.classList.add('is-hidden');
        document.body.classList.remove('sidebar-open');
        UI.syncModalScroll();
      };

      // 移动端底部筛选抽屉支持从顶部把手向下轻滑关闭
      const sidebarEl = $('sidebar');
      if (sidebarEl) {
        let touchY = 0;
        let canSwipeClose = false;
        sidebarEl.addEventListener('touchstart', (e) => {
          if (!e.touches || !e.touches.length) return;
          canSwipeClose = window.innerWidth <= 900 && !!e.target.closest('.sidebar-handle, .sidebar-head');
          touchY = e.touches[0].clientY;
        }, { passive: true });
        sidebarEl.addEventListener('touchend', (e) => {
          if (!canSwipeClose || !e.changedTouches || !e.changedTouches.length) return;
          if (e.changedTouches[0].clientY - touchY > 70) closeSidebar();
          canSwipeClose = false;
        }, { passive: true });
      }

      $('sidebarOpen').addEventListener('click', (event) => {
        event.stopPropagation();
        if ($('sidebar')?.classList.contains('is-open')) closeSidebar();
        else openSidebar();
      });
      $('sidebarClose').addEventListener('click', closeSidebar);
      $('sidebarDone')?.addEventListener('click', closeSidebar);
      $('sidebarBackdrop')?.addEventListener('click', closeSidebar);
      document.addEventListener('click', (event) => {
        const sidebar = $('sidebar');
        if (!sidebar || !sidebar.classList.contains('is-open')) return;
        if (sidebar.contains(event.target) || event.target.closest('#sidebarOpen')) return;
        closeSidebar();
      });

      window.addEventListener('resize', UI.debounce(() => {
        const nextSize = preferredPageSize();
        if (nextSize !== state.pageSize) {
          state.pageSize = nextSize;
          state.page = 1;
          load();
        }
      }, 220));

      // 保存过滤条件，返回时保持（规整类型，避免陈旧/损坏状态导致界面与请求不一致）
      const incognitoInit = (() => { try { return localStorage.getItem('sakura_incognito') === '1'; } catch (_) { return false; } })();
      try {
        const saved = incognitoInit ? null : JSON.parse(sessionStorage.getItem('filters') || 'null');
        if (saved && typeof saved === 'object') {
          state.q = typeof saved.q === 'string' ? saved.q : '';
          state.tags = Array.isArray(saved.tags) ? saved.tags.filter((x) => typeof x === 'string' && x) : [];
          state.exclude = Array.isArray(saved.exclude) ? saved.exclude.filter((x) => typeof x === 'string' && x) : [];
          state.folder = typeof saved.folder === 'string' ? saved.folder : '';
          state.sort = typeof saved.sort === 'string' && saved.sort ? saved.sort : 'random';
          state.page = Number.isInteger(saved.page) && saved.page > 0 ? saved.page : 1;
          state.orientation = ['landscape', 'portrait', 'square'].includes(saved.orientation) ? saved.orientation : '';
          state.minRes = ['2k', '4k'].includes(saved.minRes) ? saved.minRes : '';
          state.tagMode = saved.tagMode === 'or' ? 'or' : 'and';
          if (saved.likedOnly) {
            if (window.Auth && Auth.authenticated) {
              state.likedOnly = true;
              pendingLikedOnly = false;
            } else {
              state.likedOnly = false;
              pendingLikedOnly = true;
            }
          }
          $('searchInput').value = state.q;
          $('sortSelect').value = state.sort;
        }
      } catch (_) { /* 忽略损坏的筛选缓存 */ }
      syncAdvancedFilterControls();
      renderActiveFilters();
      bindFolderUnlockModal();

      // 延迟至首次切入图库视图（Gallery.onShow）时发起请求，避免首页首屏浪费 3 次请求并保留登录后恢复 likedOnly 的机会。

      window.addEventListener('beforeunload', () => {
        try {
          if (localStorage.getItem('sakura_incognito') === '1') {
            sessionStorage.removeItem('filters');
            return;
          }
        } catch (_) { /* ignore */ }
        try {
          sessionStorage.setItem('filters', JSON.stringify({
            q: state.q, tags: state.tags, exclude: state.exclude, folder: state.folder, sort: state.sort, page: state.page,
            orientation: state.orientation, minRes: state.minRes, likedOnly: state.likedOnly || pendingLikedOnly, tagMode: state.tagMode,
          }));
        } catch (_) { /* ignore */ }
      });
    },

    /** 用某个标签切到图库视图并筛选 */
    filterByTag(tag) {
      state.tags = tag ? [tag] : [];
      state.exclude = [];
      state.folder = '';
      state.page = 1;
      state.seed = Date.now();
      renderTagList();
      renderActiveFilters();
      loadTags();
      load();
    },

    setPageSize(size) {
      pageLimit = size || 35;
      const target = preferredPageSize();
      if (!target || target === state.pageSize) return;
      state.pageSize = target;
      // 首屏 settings 返回前尚未完成首次加载时，保留恢复出的 page 并只同步目标分页大小，避免无意义二次重载。
      if (!state.loaded) return;
      state.page = 1;
      load();
    },

    preferredPageSize,

    reload() {
      loadTags();
      loadFolders();
      load();
    },

    clearFilters() {
      state.q = '';
      state.tags = [];
      state.exclude = [];
      state.folder = '';
      state.orientation = '';
      state.minRes = '';
      state.likedOnly = false;
      pendingLikedOnly = false;
      state.tagMode = 'and';
      state.page = 1;
      if ($('searchInput')) $('searchInput').value = '';
      syncAdvancedFilterControls();
      renderTagList();
      renderActiveFilters();
      try { sessionStorage.removeItem('filters'); } catch (_) { /* ignore */ }
      if (state.loaded) { loadTags(); load(); }
    },
  };

  window.Gallery = Gallery;
})();
