/* 排行榜页面：红心 ≥1 才上榜。图片榜 + 用户榜。 */
(function () {
  'use strict';

  const t = (key, params) => I18n.t(key, params);
  const $ = (id) => document.getElementById(id);
  const toast = (m, k) => UI.toast(m, k);

  const state = {
    page: 1,
    pageSize: 16,
    pageCount: 1,
    total: 0,
    items: [],
    loaded: false,
    dirty: false,
    loading: false,
  };
  let lastData;
  let loadPending = false;
  let loadEpoch = 0;

  function renderStats(data) {
    const host = $('rankStats');
    if (!host) return;
    host.textContent = '';
    const add = (value, label) => {
      const d = document.createElement('div');
      const b = document.createElement('b');
      b.textContent = value;
      const s = document.createElement('span');
      s.textContent = label;
      d.append(b, s);
      host.appendChild(d);
    };
    add(data.total, t('rank.rankedImages'));
    add(data.totalLikes, t('rank.totalLikes'));
    add(data.registeredUsers, t('rank.registeredUsers'));
    add(data.authenticated ? data.myLikesGiven : '—', t('rank.myLikesGiven'));
  }

  function renderUsers(users) {
    const host = $('rankUsers');
    if (!host) return;
    host.textContent = '';
    if (!users || !users.length) {
      const li = document.createElement('li');
      li.className = 'empty-row';
      li.textContent = t('rank.usersEmpty');
      host.appendChild(li);
      return;
    }
    users.forEach((u, i) => {
      const li = document.createElement('li');
      if (u.isMe) li.classList.add('is-me');

      const pos = document.createElement('span');
      pos.className = 'pos';
      pos.textContent = i < 3 ? ['🥇', '🥈', '🥉'][i] : String(i + 1);

      const name = document.createElement('span');
      name.className = 'u';
      name.textContent = u.isMe ? t('rank.currentUser', { name: u.username }) : u.username;
      name.title = u.joinedUtc ? t('rank.joinedOn', { date: UI.fmtDate(u.joinedUtc) }) : u.username;

      const n = document.createElement('span');
      n.className = 'n';
      n.textContent = '♥ ' + u.likesGiven;

      li.append(pos, name, n);
      host.appendChild(li);
    });
  }

  function labelCard(fig, item) {
    fig.setAttribute('aria-label', t('rank.imageLikesLabel', { name: item.name, count: item.likes }));
  }

  function renderGrid() {
    const grid = $('rankGrid');
    grid.textContent = '';
    state.items.forEach((item, idx) => {
      const fig = UI.createImageCard(item, {
        width: UI.cardThumbWidth(),
        priority: idx < 8 ? 'high' : 'low',
        ariaLabel: t('rank.imageLikesLabel', { name: item.name, count: item.likes }),
        onOpen: () => Lightbox.open(item, state.items, idx),
      });

      // 名次徽标（左上角）
      const badge = document.createElement('span');
      badge.className = 'card-badge';
      badge.textContent = '#' + ((state.page - 1) * state.pageSize + idx + 1);
      fig.appendChild(badge);

      const body = document.createElement('figcaption');
      body.className = 'card-body';
      const name = document.createElement('span');
      name.className = 'card-name';
      name.textContent = item.name;
      body.appendChild(name);
      if (item.tags && item.tags.length) {
        const tags = document.createElement('span');
        tags.className = 'card-tags';
        item.tags.slice(0, 3).forEach((t) => {
          const chip = document.createElement('span');
          chip.className = 't';
          chip.textContent = t;
          tags.appendChild(chip);
        });
        body.appendChild(tags);
      }
      fig.appendChild(body);

      // 红心同样固定在右下角
      fig.appendChild(window.Auth.likeButton(item, {
        likes: item.likes,
        liked: item.liked,
        onChange: (liked, likes) => {
          item.liked = liked;
          item.likes = likes;
          labelCard(fig, item);
          // 取消到 0 就不该再留在榜上
          if (!liked && likes === 0) load();
          else renderUsers(lastData.users);
        },
      }));

      grid.appendChild(fig);
    });
  }

  function renderLocale() {
    renderStats(lastData);
    renderUsers(lastData.users);
    Array.from($('rankGrid').children).forEach((fig, idx) => labelCard(fig, state.items[idx]));
    $('rankCount').textContent = state.total ? t('rank.countSummary', { count: state.total }) : '';
    UI.renderPager($('rankPager'), {
      page: lastData.page || state.page,
      pageCount: state.pageCount,
      onPage: (page) => { state.page = page; load(); },
    });
  }

  async function load() {
    if (state.loading) {
      loadPending = true;
      return;
    }

    state.loading = true;
    const reqEpoch = ++loadEpoch;
    const grid = $('rankGrid');
    grid.setAttribute('aria-busy', 'true');
    try {
      const data = await API.leaderboard(state.page, state.pageSize);
      if (reqEpoch !== loadEpoch || loadPending) return;
      state.items = data.items || [];
      state.total = data.total || 0;
      state.pageCount = data.pageCount || 1;
      lastData = data;
      state.loaded = true;
      state.dirty = false;

      renderGrid();
      renderLocale();

      const empty = $('rankEmpty');
      if (empty) empty.classList.toggle('is-hidden', state.items.length > 0);
    } catch (err) {
      if (reqEpoch !== loadEpoch) return;
      // 未登录或会话过期：后端返回 401
      if (err.status === 401) {
        state.loaded = false;
        state.dirty = false;
        toast(t('rank.unavailable'), 'err');
      } else {
        toast(err.message || t('rank.loadFailed'), 'err');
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

  const Rank = {
    state,
    load,
    /** 别处点了赞：标记排行榜需要刷新，下次进入时再拉 */
    markDirty() {
      state.dirty = true;
      // 身份变了就作废缓存：访客看的是公开档，登录后可能有新的分级图片上榜
      if (window.Auth && !Auth.canBrowse) state.loaded = false;
    },
    onShow() {
      // 排行榜对访客开放（B-21，范围是公开档），所以进页面不再拦登录
      if (lastData) renderLocale();
      if (!state.loaded || state.dirty) load();
    },
  };

  window.Rank = Rank;

  window.addEventListener('i18n:changed', () => {
    const view = $('view-rank');
    if (lastData && view && !view.classList.contains('is-hidden')) renderLocale();
  });

  // 登录 / 退出后，榜单的可见性与内容都会变：作废缓存与旧 DOM，正在看就立刻重载
  document.addEventListener('user:changed', () => {
    state.loaded = false;
    state.dirty = true;
    state.items = [];
    state.total = 0;
    state.pageCount = 1;
    state.page = 1;
    lastData = undefined;
    loadEpoch += 1;
    for (const id of ['rankGrid', 'rankStats', 'rankUsers', 'rankCount', 'rankPager']) {
      const el = $(id);
      if (el) el.textContent = '';
    }
    const view = document.getElementById('view-rank');
    if (view && !view.classList.contains('is-hidden')) Rank.onShow();
  });

  // 分级设置、管理员改标签/可见性、审核入库都会改变排行榜的可见集合。
  document.addEventListener('library:changed', () => {
    state.dirty = true;
    const view = document.getElementById('view-rank');
    if (view && !view.classList.contains('is-hidden')) load();
  });
})();
