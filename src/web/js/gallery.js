/* 图库视图：卡片网格、懒加载、标签筛选、排序、分页、灯箱联动。 */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const t = (key, params) => (window.I18n ? window.I18n.t(key, params) : key);
  const tagText = (name) => (window.I18n ? window.I18n.tagLabel(name) : name);

  let pageLimit = 35;
  let lastTagNeedle = null;

  /** 响应式每页张数：桌面端 5 列 × 7 行 = 35 张；手机窄屏 2 列 × 8 行 = 16 张；平板 3 列 × 6 行 = 18 张。 */
  function preferredPageSize() {
    const w = window.innerWidth || 1280;
    if (w <= 640) return Math.min(pageLimit, 16);
    if (w <= 1080) return Math.min(pageLimit, 18);
    return pageLimit;
  }

  const state = {
    q: '',
    tags: [],          // 包含（AND，精确标签）
    exclude: [],       // 排除（精确标签）
    folder: '',        // 目录筛选（父目录含其下所有子目录）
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
  /** 目录列表（服务端给的是「点进去能看到多少张」，含子目录）。检索时与标签一起列在左侧。 */
  let folderCounts = [];

  /** 卡片缩略图宽度：单档极速 WebP（窄屏 240px / 桌面 320px），点击灯箱自动加载原图全分辨率。 */
  function cardThumbWidth() {
    return (window.innerWidth || 1280) <= 640 ? 240 : 320;
  }

  /** 卡片：单档高压缩 WebP 一次上屏，请求数减半且体积大降，点开灯箱即可查看原始分辨率。 */
  function cardEl(item, onOpen, index) {
    const fig = document.createElement('figure');
    fig.className = 'card';
    // 参考 Pixiv 做法：列表缩略图统一为 1:1 正方形并居中显示，点击进入灯箱才展示原图完整长宽比
    fig.style.aspectRatio = '1 / 1';
    fig.dataset.id = item.id;
    fig.tabIndex = 0;
    fig.setAttribute('role', 'button');
    fig.setAttribute('aria-label', t('gallery.imageAria', { name: item.name, folder: item.folder }));

    const img = UI.thumbImage(item, {
      small: API.imageUrl(item.id, cardThumbWidth()),
      big: null,
      priority: index < 10 ? 'high' : 'low',
    });
    fig.appendChild(img);

    if (!item.visible) {
      const flag = document.createElement('span');
      flag.className = 'card-badge hidden-only';
      flag.textContent = t('gallery.adminOnlyBadge');
      fig.appendChild(flag);
    }

    const open = (event) => {
      if (event) event.preventDefault();
      onOpen(item);
    };
    fig.addEventListener('click', open);
    fig.addEventListener('keydown', (event) => {
      if (event.key === 'Enter' || event.key === ' ') { event.preventDefault(); open(); }
    });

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

  async function loadTags() {
    try {
      tagCounts = await API.tags();
      renderTagList();
    } catch (err) {
      console.error(err);
    }
  }

  async function loadFolders() {
    try {
      folderCounts = await API.folders();
      renderTagList();
    } catch (err) {
      console.error(err);
    }
  }

  /**
   * 左侧筛选栏。默认列标签；一旦搜索框里有词，就同时列出命中的**标签与目录**，
   * 顺序固定为「标签 → 目录」——目录是位置，标签是内容，找内容时先看内容。
   *
   * 三条约束都由服务端保证：列表里只出现真实存在、点进去有图的条目；标签点击是精确匹配；
   * 目录点击进入该目录（父目录含其下所有子目录）。因此每一行的数字与实际结果数一致。
   */
  function renderTagList() {
    const host = $('tagList');
    if (!host) return;
    const needle = ($('searchInput').value || '').trim().toLowerCase();
    const prevScroll = needle === lastTagNeedle ? host.scrollTop : 0;
    lastTagNeedle = needle;
    host.textContent = '';

    const match = (name) => !needle || name.toLowerCase().includes(needle);
    const chips = (list, kind) => {
      list.slice(0, 300).forEach((entry) => {
        const btn = document.createElement('button');
        btn.type = 'button';
        btn.className = 'tag-chip';
        if (kind === 'tag' && state.tags.includes(entry.name)) btn.classList.add('is-active');
        if (kind === 'tag' && state.exclude.includes(entry.name)) btn.classList.add('is-excluded');
        if (kind === 'folder' && state.folder === entry.name) btn.classList.add('is-active');
        btn.title = kind === 'tag'
          ? t('gallery.tagFilterHint')
          : t('gallery.folderFilterHint');
        if (kind === 'folder') {
          const icon = document.createElement('span');
          icon.className = 'tag-kind';
          icon.textContent = '📁';
          btn.appendChild(icon);
        }
        btn.append(document.createTextNode(kind === 'tag' ? tagText(entry.name) : entry.name));
        const n = document.createElement('span');
        n.className = 'n';
        n.textContent = entry.count;
        btn.appendChild(n);

        if (kind === 'tag') {
          btn.addEventListener('click', () => toggleTag(entry.name, false));
          btn.addEventListener('contextmenu', (event) => {
            event.preventDefault();
            toggleTag(entry.name, true);
          });
        } else {
          btn.addEventListener('click', () => toggleFolder(entry.name));
        }
        host.appendChild(btn);
      });
    };
    const heading = (text) => {
      const h = document.createElement('p');
      h.className = 'tag-group';
      h.textContent = text;
      host.appendChild(h);
    };

    const tagHits = tagCounts.filter((t) => match(t.name));
    const folderHits = needle ? folderCounts.filter((f) => match(f.name)) : [];

    if (!tagHits.length && !folderHits.length) {
      const p = document.createElement('p');
      p.className = 'muted';
      p.textContent = t('gallery.emptyFilters');
      host.appendChild(p);
      return;
    }

    if (needle && folderHits.length) heading(t('gallery.tagsGroup'));
    chips(tagHits, 'tag');
    if (needle && folderHits.length) {
      heading(t('gallery.foldersGroup'));
      chips(folderHits, 'folder');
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
    load();
  }

  function renderActiveFilters() {
    const host = $('activeFilters');
    if (!host) return;
    host.textContent = '';

    const addPill = (label, onRemove) => {
      const pill = document.createElement('span');
      pill.className = 'pill';
      pill.append(document.createTextNode(label));
      const btn = document.createElement('button');
      btn.type = 'button';
      btn.textContent = '×';
      btn.setAttribute('aria-label', t('gallery.removeFilter', { filter: label }));
      btn.addEventListener('click', onRemove);
      pill.appendChild(btn);
      host.appendChild(pill);
    };

    state.tags.forEach((tag) => addPill('#' + tagText(tag), () => toggleTag(tag, false)));
    state.exclude.forEach((tag) => addPill(t('gallery.excludeFilter', { tags: tagText(tag) }), () => toggleTag(tag, true)));
    if (state.folder) addPill(t('gallery.folderFilter', { folder: state.folder }), () => toggleFolder(state.folder));
    if (state.q.trim()) addPill(t('gallery.searchFilter', { query: state.q.trim() }), clearSearchTerm);

    const activeCount = state.tags.length + state.exclude.length + (state.folder ? 1 : 0) + (state.q.trim() ? 1 : 0);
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

    const quick = $('browseQuickFilters');
    if (quick) {
      quick.textContent = '';
      quick.classList.toggle('is-hidden', activeCount === 0);
      const addQuick = (text, onRemove) => {
        const pill = document.createElement('span');
        pill.className = 'pill';
        const label = document.createElement('span');
        label.textContent = text;
        const x = document.createElement('button');
        x.type = 'button'; x.textContent = '×'; x.setAttribute('aria-label', t('gallery.removeFilter', { filter: text }));
        x.addEventListener('click', onRemove);
        pill.append(label, x);
        quick.appendChild(pill);
      };
      state.tags.forEach((tag) => addQuick('#' + tagText(tag), () => toggleTag(tag, false)));
      state.exclude.forEach((tag) => addQuick(t('gallery.excludeFilter', { tags: tagText(tag) }), () => toggleTag(tag, true)));
      if (state.folder) addQuick(t('gallery.folderFilter', { folder: state.folder }), () => toggleFolder(state.folder));
      if (state.q.trim()) addQuick(t('gallery.searchFilter', { query: state.q.trim() }), clearSearchTerm);
    }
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
    load();
  }

  function updateSummary(updateTitle = true) {
    const parts = [];
    if (state.tags.length) parts.push(t('gallery.includeFilter', { tags: state.tags.map((tag) => '#' + tagText(tag)).join(' + ') }));
    if (state.exclude.length) parts.push(t('gallery.excludeFilter', { tags: state.exclude.map((tag) => '#' + tagText(tag)).join(t('common.listSeparator')) }));
    if (state.folder) parts.push(t('gallery.folderFilter', { folder: state.folder }));
    if (state.q.trim()) parts.push(t('gallery.searchFilter', { query: state.q.trim() }));
    const text = parts.length ? parts.join(' · ') : t('gallery.allImages');
    $('querySummary').textContent = text;
    $('resultCount').textContent = state.total ? t('gallery.resultCount', { total: state.total }) : '';
    $('shuffleAgain')?.classList.toggle('is-hidden', state.sort !== 'random');
    if (updateTitle) document.title = (parts.length ? text + ' · ' : '') + ($('siteName').textContent || t('gallery.title'));
  }

  async function load() {
    if (state.loading) return;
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
        q: state.q,
        tag: state.tags.join(','),
        exclude: state.exclude.join(','),
        folder: state.folder,
        sort: state.sort,
        page: state.page,
        pageSize: state.pageSize,
        seed: state.seed,
        includeHidden: adminView ? 'true' : '',
        respectRating: adminView ? 'true' : '',
      });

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
      // 图库现在对访客开放，401 不再是「没登录」的常态，而是会话刚好失效；照实报错。
      if (err.status === 401) {
        UI.toast(t('gallery.sessionExpired'), 'err');
      } else {
        UI.toast(err.message || t('gallery.loadFailed'), 'err');
      }
    } finally {
      state.loading = false;
      grid.removeAttribute('aria-busy');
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
      if (!state.loaded) {
        loadTags();
        loadFolders();
        load();
      }
    },

    init() {
      const refreshTagLabels = () => {
        renderTagList();
        renderActiveFilters();
        const view = $('view-browse');
        updateSummary(!!view && !view.classList.contains('is-hidden'));
      };
      window.addEventListener('i18n:changed', refreshTagLabels);
      window.addEventListener('tag-vocab:changed', refreshTagLabels);

      document.addEventListener('user:changed', () => {
        if (!state.items.length) return;
        const grid = $('grid');
        grid.textContent = '';
        state.items.forEach((item, idx) => grid.appendChild(cardEl(item,
          (it) => Lightbox.open(it, state.items, state.items.indexOf(it)), idx)));
        // 身份变了就重取一次：访客看到的是公开档，登录后可能有新的分级图片进来，
        // 退出登录则要退回公开档 —— 两件事都只能由服务端按新身份重新过滤。
        load();
      });

      // 首屏可能是访客：图库现在对所有人开放，直接加载即可（拿到的是公开档）。
      loadTags();
      loadFolders();
      load();

      // 图库被改动之后（审核通过、改标签、改可见性、删除、重新索引、改显示范围）：
      // 正在看图库就立刻重取，否则标脏等下次进入。分级过滤也在服务端按当前标签算，
      // 所以这里重取一次就能拿到「刚被标成 R18 的图已经不见了」这种结果。
      document.addEventListener('library:changed', () => {
        state.loaded = false;
        const view = document.getElementById('view-browse');
        if (view && !view.classList.contains('is-hidden')) {
          renderTagList();
          load();
        }
      });

      $('searchInput').addEventListener('input', UI.debounce((event) => {
        state.q = event.target.value;
        state.page = 1;
        renderTagList();
        renderActiveFilters();
        load();
      }, 320));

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
        state.page = 1;
        state.seed = Date.now();
        $('searchInput').value = '';
        renderTagList();
        renderActiveFilters();
        load();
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
        if (window.UI && UI.syncModalScroll) UI.syncModalScroll();
      };
      const closeSidebar = () => {
        $('sidebar')?.classList.remove('is-open');
        $('sidebarBackdrop')?.classList.add('is-hidden');
        document.body.classList.remove('sidebar-open');
        if (window.UI && UI.syncModalScroll) UI.syncModalScroll();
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

      // 保存过滤条件，返回时保持
      try {
        const saved = JSON.parse(sessionStorage.getItem('filters') || 'null');
        if (saved) {
          Object.assign(state, saved);
          $('searchInput').value = state.q || '';
          $('sortSelect').value = state.sort || 'random';
          renderActiveFilters();
        }
      } catch (_) { /* 忽略 */ }

      window.addEventListener('beforeunload', () => {
        sessionStorage.setItem('filters', JSON.stringify({
          q: state.q, tags: state.tags, exclude: state.exclude, folder: state.folder, sort: state.sort, page: state.page,
        }));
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
      load();
    },

    setPageSize(size) {
      pageLimit = size || 35;
      const target = preferredPageSize();
      if (!target || target === state.pageSize) return;
      state.pageSize = target;
      state.page = 1;
      load();
    },

    preferredPageSize,

    reload() {
      loadTags();
      loadFolders();
      load();
    },
  };

  window.Gallery = Gallery;
})();
