/* 社区：只展示“普通用户上传 → 管理员审核通过”的图片。
   社区支持 R18/AI/Coser 等类别；R18 或 Coser 未开启时，预览字节由服务端先做高模糊处理，前端再叠视觉模糊。
   这不是图库的第二份索引：社区来源永远是 review.json 中 approved 的 PendingUpload。 */
(function () {
  'use strict';

  const t = (key, params) => I18n.t(key, params);
  const $ = (id) => document.getElementById(id);
  const state = {
    page: 1,
    pageSize: 16,
    pageCount: 1,
    total: 0,
    contributorCount: 0,
    items: [],
    loading: false,
    dirty: true,
  };
  let textUpdates;
  let loadPending = false;
  let loadEpoch = 0;

  const isVisible = () => {
    const view = $('view-community');
    return !!view && !view.classList.contains('is-hidden');
  };

  function sensitiveName(item) {
    return (item.sensitiveTags || []).join(' / ') || t('community.sensitiveContent');
  }

  function openSensitiveSettings(item) {
    UI.toast(t('community.sensitiveSettingsToast', { name: sensitiveName(item) }), '');
    if (window.Rating) Rating.open();
  }

  function cardEl(item, openable) {
    const fig = document.createElement('figure');
    fig.className = 'card community-card' + (item.blurred ? ' is-sensitive' : '');
    // 参考 Pixiv 做法：社区缩略图同样统一为 1:1 正方形居中展示，点击灯箱查看原图真实比例
    fig.style.aspectRatio = '1 / 1';
    if (item.id) fig.dataset.id = item.id;
    fig.tabIndex = 0;
    fig.setAttribute('role', 'button');

    const img = document.createElement('img');
    img.loading = 'lazy';
    img.decoding = 'async';
    img.alt = item.blurred ? '' : item.name;
    if (!item.blurred && item.mediaEnc && window.SakuraMedia && SakuraMedia.supported()) {
      SakuraMedia.resolveRawUrl(item.previewUrl).then((u) => {
        if (img.isConnected && u) img.src = u;
      }).catch(() => {});
    } else {
      img.src = item.previewUrl;
    }
    fig.appendChild(img);

    const by = document.createElement('span');
    by.className = 'community-by';
    by.textContent = item.username;
    fig.appendChild(by);

    const body = document.createElement('figcaption');
    body.className = 'card-body';
    const name = document.createElement('span');
    name.className = 'card-name';
    name.textContent = item.name;
    body.appendChild(name);
    if (item.tags && item.tags.length) {
      const tags = document.createElement('span');
      tags.className = 'card-tags';
      item.tags.slice(0, 4).forEach((tag) => {
        const chip = document.createElement('span');
        chip.className = 't';
        chip.textContent = tag;
        tags.appendChild(chip);
      });
      body.appendChild(tags);
    }
    fig.appendChild(body);

    if (item.blurred) {
      const cover = document.createElement('div');
      cover.className = 'community-sensitive-cover';
      const panel = document.createElement('div');
      const title = document.createElement('strong');
      const hint = document.createElement('span');
      textUpdates.push(() => {
        const name = sensitiveName(item);
        fig.setAttribute('aria-label', t('community.sensitiveDisabled', { name }));
        img.alt = t('community.blurredPreview');
        title.textContent = name;
        hint.textContent = t('community.sensitiveSettingsHint');
      });
      panel.appendChild(title);
      panel.appendChild(hint);
      cover.appendChild(panel);
      fig.appendChild(cover);
    } else if (window.Auth) {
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

    if (!item.blurred) {
      textUpdates.push(() => {
        const uploader = item.username || t('community.unknownUser');
        fig.setAttribute('aria-label', t('community.cardLabel', { name: item.name, uploader }));
      });
    }

    const open = (event) => {
      if (event) event.preventDefault();
      if (item.blurred) {
        openSensitiveSettings(item);
        return;
      }
      const at = openable.findIndex((x) => x.id === item.id && x.uploadId === item.uploadId);
      if (window.Lightbox) Lightbox.open(item, openable, Math.max(0, at));
    };
    fig.addEventListener('click', open);
    fig.addEventListener('keydown', (event) => {
      if (event.key === 'Enter' || event.key === ' ') {
        event.preventDefault();
        open(event);
      }
    });

    return fig;
  }

  function renderPager(page) {
    UI.renderPager($('communityPager'), {
      page,
      pageCount: state.pageCount,
      onPage: (page) => load(page),
    });
  }

  function renderLocale() {
    textUpdates.forEach((update) => update());
  }

  function render() {
    const host = $('communityFeed');
    const empty = $('communityEmpty');
    // 社区标题不再包含 communityStats 展示节点，因此 render() 不读取或写入投稿者/通过数字幕。
    // total 与 contributorCount 仍保留在 state 中，用于维持分页与 API 契约；显示层精简不应反向破坏服务端协议。
    if (!host) return;
    host.textContent = '';
    const page = state.page;
    textUpdates = [() => renderPager(page)];

    if (empty) empty.classList.toggle('is-hidden', state.items.length !== 0);

    const openable = state.items.filter((x) => !x.blurred);
    const groups = new Map();
    state.items.forEach((item) => {
      const key = item.username || '';
      if (!groups.has(key)) groups.set(key, []);
      groups.get(key).push(item);
    });

    groups.forEach((items, username) => {
      const section = document.createElement('section');
      section.className = 'community-person glass';

      const head = document.createElement('div');
      head.className = 'community-person-head';
      const identity = document.createElement('div');
      identity.className = 'community-person-name';
      const avatar = document.createElement('div');
      avatar.className = 'community-avatar';
      avatar.textContent = (username || '?').trim().slice(0, 1) || '?';
      const text = document.createElement('div');
      const strong = document.createElement('strong');
      const meta = document.createElement('div');
      meta.className = 'muted';
      text.appendChild(strong);
      text.appendChild(meta);
      identity.appendChild(avatar);
      identity.appendChild(text);
      head.appendChild(identity);

      const latest = document.createElement('span');
      latest.className = 'muted';
      textUpdates.push(() => {
        strong.textContent = username || t('community.unknownUser');
        meta.textContent = t('community.pageSubmissions', { count: items.length });
        latest.textContent = items[0].approvedUtc
          ? t('community.latestApproval', { date: UI.fmtDate(items[0].approvedUtc) }) : '';
      });
      head.appendChild(latest);
      section.appendChild(head);

      const grid = document.createElement('div');
      grid.className = 'community-grid';
      items.forEach((item) => grid.appendChild(cardEl(item, openable)));
      section.appendChild(grid);
      host.appendChild(section);
    });

    renderLocale();
  }

  async function load(page) {
    if (Number.isFinite(page)) state.page = Math.max(1, page);
    if (state.loading) {
      loadPending = true;
      return;
    }
    if (!window.Auth || !Auth.canBrowse) {
      if (window.Auth) Auth.requireLogin(t('community.loginRequired'), () => {
        if (window.App) App.showView('community');
      });
      return;
    }

    state.loading = true;
    const reqEpoch = ++loadEpoch;
    // 加载过程不再向已经删除的 communityStats 节点写“正在读取社区…”。
    // 这样 DOM 与脚本保持一一对应，避免维护者误以为统计字幕仍属于社区页面的固定结构。
    try {
      const data = await API.community(state.page, state.pageSize);
      if (reqEpoch !== loadEpoch || loadPending) return;
      state.page = data.page || 1;
      state.pageCount = Math.max(1, data.pageCount || 1);
      state.total = data.total || 0;
      state.contributorCount = data.contributorCount || 0;
      state.items = data.items || [];
      state.dirty = false;
      render();
    } catch (err) {
      if (reqEpoch !== loadEpoch) return;
      if (err.status === 401 && window.Auth) {
        Auth.requireLogin(t('community.loginRequired'), () => App.showView('community'));
      } else {
        UI.toast(err.message || t('community.loadFailed'), 'err');
      }
    } finally {
      state.loading = false;
      if (loadPending) {
        loadPending = false;
        if (window.Auth && Auth.canBrowse) load(state.page);
      }
    }
  }

  function markDirty() {
    state.dirty = true;
    if (isVisible() && window.Auth && Auth.canBrowse) load(state.page);
  }

  function onShow() {
    if (!window.Auth || !Auth.canBrowse) {
      if (window.Auth) Auth.requireLogin(t('community.loginRequired'), () => App.showView('community'));
      return;
    }
    if (textUpdates) renderLocale();
    if (state.dirty || !state.items.length) load(state.page);
  }

  window.addEventListener('i18n:changed', () => {
    if (textUpdates && isVisible()) renderLocale();
  });

  document.addEventListener('DOMContentLoaded', () => {
    const reload = $('communityReload');
    if (reload) reload.addEventListener('click', () => load(state.page));
    document.addEventListener('library:changed', markDirty);
    document.addEventListener('user:changed', () => {
      state.page = 1;
      state.items = [];
      state.total = 0;
      state.pageCount = 1;
      state.dirty = true;
      textUpdates = undefined;
      loadEpoch += 1;
      const feed = $('communityFeed');
      if (feed) feed.textContent = '';
      const pager = $('communityPager');
      if (pager) pager.textContent = '';
      if (!window.Auth || !Auth.canBrowse) {
        $('communityEmpty')?.classList.add('is-hidden');
        loadPending = false;
        return;
      }
      if (isVisible()) load(1);
    });
  });

  window.Community = { onShow, load, markDirty };
})();
