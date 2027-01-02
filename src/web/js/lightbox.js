/* 全屏沉浸式灯箱：自动原图、匹配背景模糊色、右下角喜欢、左下角三点展开菜单、图片详情弹窗及列表/随机双模式切换。 */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const t = (key, params, fallback = key) => {
    const translated = I18n.t(key, params);
    return translated === key ? fallback : (translated ?? fallback);
  };

  let mode = 'list';
  let seriesFolder = '';
  let items = [];
  let index = 0;
  let currentItem = null;
  let randomNav = null;
  let navBusy = false;
  let lastFocus = null;
  let touchStartX = null;
  let touchStartY = null;
  let zoomed = false;
  let menuOpen = false;
  let detailItem = null;
  // 翻页竞态令牌：每次 render 自增，异步回调只在令牌没变时才动 DOM。
  let renderToken = 0;

  function resetZoom() {
    zoomed = false;
    const img = $('lbImage');
    if (img) img.classList.remove('is-zoomed');
  }

  function setMenuOpen(open) {
    menuOpen = !!open;
    const menu = $('lbMenu');
    const btn = $('lbMenuToggle');
    if (menu) menu.classList.toggle('is-hidden', !menuOpen);
    if (btn) {
      btn.setAttribute('aria-expanded', menuOpen ? 'true' : 'false');
      btn.classList.toggle('is-active', menuOpen);
    }
  }

  function closeMenu() {
    if (menuOpen) setMenuOpen(false);
  }

  /** 计算灯箱内清晰过渡档宽度（铺满全屏视口）。 */
  function lightboxSharpWidth(item) {
    const maxW = Math.max(320, window.innerWidth);
    const maxH = Math.max(320, window.innerHeight);
    let cssW = maxW;
    if (item && item.w > 0 && item.h > 0) {
      cssW = Math.min(maxW, maxH * (item.w / item.h));
    }
    const dpr = Math.min(window.devicePixelRatio || 1, 2);
    const wanted = Math.ceil(cssW * dpr);
    for (const w of [160, 320, 480, 960, 1600]) {
      if (wanted <= w) return w;
    }
    return 1600;
  }

  /** 判断点击坐标是否落在 object-fit:contain 图片实际渲染画面内部（用于区分缩放与点空白关闭）。 */
  function isClickInsideRenderedImage(img, clientX, clientY) {
    const rect = img.getBoundingClientRect();
    const nw = img.naturalWidth || (currentItem && currentItem.w) || 0;
    const nh = img.naturalHeight || (currentItem && currentItem.h) || 0;
    if (!nw || !nh || rect.width <= 0 || rect.height <= 0) return true;
    const boxRatio = rect.width / rect.height;
    const imgRatio = nw / nh;
    let drawW = rect.width;
    let drawH = rect.height;
    if (imgRatio > boxRatio) drawH = rect.width / imgRatio;
    else drawW = rect.height * imgRatio;
    const left = rect.left + (rect.width - drawW) / 2;
    const top = rect.top + (rect.height - drawH) / 2;
    return clientX >= left && clientX <= left + drawW && clientY >= top && clientY <= top + drawH;
  }

  function syncNavButtons() {
    const prevBtn = $('lbPrev');
    const nextBtn = $('lbNext');
    if (!prevBtn || !nextBtn) return;
    if (mode === 'random') {
      prevBtn.disabled = !(randomNav && randomNav.canPrev && randomNav.canPrev());
      nextBtn.disabled = false;
    } else {
      const multi = items.length >= 2;
      prevBtn.disabled = !multi;
      nextBtn.disabled = !multi;
    }
  }

  function syncSeriesInfo() {
    const info = $('lbSeriesInfo');
    if (!info) return;
    const visible = mode === 'series' && items.length > 0;
    info.classList.toggle('is-hidden', !visible);
    info.textContent = visible ? `${seriesFolder} · ${index + 1} / ${items.length}` : '';
  }

  function render(item) {
    if (!item) return;
    currentItem = item;
    resetZoom();
    closeMenu();
    document.dispatchEvent(new CustomEvent('image:viewed', { detail: { id: item.id, name: item.name } }));

    const img = $('lbImage');
    const ambient = $('lbAmbient');
    const token = ++renderToken;

    const cachedW = (window.innerWidth || 1280) <= 640 ? 240 : 320;
    const previewUrl = API.imageUrl(item, cachedW);
    const fullUrl = API.imageUrl(item);
    let fullReady = false;

    const swapImageEl = (nextEl) => {
      const cur = $('lbImage');
      if (!cur || !cur.parentNode) return;
      nextEl.id = cur.id;
      nextEl.className = cur.className;
      nextEl.classList.remove('is-preview');
      nextEl.alt = item.name || '';
      cur.replaceWith(nextEl);
    };

    if (window.SakuraMedia && SakuraMedia.shouldDecrypt(item)) {
      img.classList.add('is-preview');
      img.alt = item.name || '';
      SakuraMedia.resolveUrl(item, cachedW).then((u) => {
        if (token !== renderToken) return;
        if (ambient) ambient.style.backgroundImage = `url("${u}")`;
        const el = $('lbImage');
        if (el && !fullReady) el.src = u;
      }).catch(() => {});
      SakuraMedia.resolveUrl(item).then((u) => {
        if (token !== renderToken) return;
        fullReady = true;
        const el = $('lbImage');
        if (el) {
          el.src = u;
          el.classList.remove('is-preview');
        }
      }).catch((err) => {
        if (token === renderToken) {
          $('lbImage')?.classList.remove('is-preview');
          UI.toast((err && err.status === 429 && err.message) ? err.message : t('hero.originalLoadFailed'), 'err');
        }
      });
    } else {
      // 背景氛围模糊色：复用极小 160px 缩略图，零额外带宽即可匹配当前图片主色调。
      if (ambient) {
        ambient.style.backgroundImage = `url("${API.imageUrl(item, 160)}")`;
      }
      img.classList.add('is-preview');
      img.src = previewUrl;
      img.alt = item.name || '';

      if (!item.size || item.size > 600 * 1024) {
        const sharpW = lightboxSharpWidth(item);
        const sharp = new Image();
        sharp.decoding = 'async';
        sharp.onload = async () => {
          if (token !== renderToken || fullReady) return;
          await sharp.decode().catch(() => {});
          requestAnimationFrame(() => {
            if (token !== renderToken || fullReady) return;
            swapImageEl(sharp);
          });
        };
        sharp.src = API.imageUrl(item, sharpW);
      }

      const full = new Image();
      full.decoding = 'async';
      full.onload = async () => {
        if (token !== renderToken) return;
        fullReady = true;
        await full.decode().catch(() => {});
        requestAnimationFrame(() => {
          if (token !== renderToken) return;
          swapImageEl(full);
        });
      };
      full.onerror = () => {
        if (token === renderToken) {
          $('lbImage')?.classList.remove('is-preview');
          UI.toast(t('hero.originalLoadFailed'), 'err');
        }
      };
      full.src = fullUrl;
    }

    const likeHost = $('lbLike');
    if (likeHost && window.Auth) {
      likeHost.replaceChildren(Auth.likeButton(item, {
        likes: item.likes,
        liked: item.liked,
        onChange: (liked, likes) => {
          item.liked = liked;
          item.likes = likes;
          if (window.App && App.syncHeroLike) App.syncHeroLike(item);
        },
      }));
    }

    syncNavButtons();
    syncSeriesInfo();

    // 列表和合集模式预热相邻两张 160 档缩略图；随机模式由 App.heroPool 负责预热。
    if ((mode === 'list' || mode === 'series') && items.length > 1) {
      [index + 1, index - 1].forEach((i) => {
        const neighbor = items[(i + items.length) % items.length];
        if (!neighbor) return;
        if (window.SakuraMedia && SakuraMedia.shouldDecrypt(neighbor)) {
          SakuraMedia.resolveUrl(neighbor, 160).catch(() => {});
        } else {
          const pre = new Image();
          pre.src = API.imageUrl(neighbor, 160);
        }
      });
    }
  }

  async function show(delta) {
    if (navBusy) return;
    if (mode === 'random') {
      if (!randomNav) return;
      if (delta < 0 && (!randomNav.canPrev || !randomNav.canPrev())) return;
      navBusy = true;
      try {
        const target = delta < 0 ? await randomNav.prev() : await randomNav.next();
        if (target && Lightbox.isOpen) render(target);
        else syncNavButtons();
      } finally {
        navBusy = false;
      }
      return;
    }
    if (items.length < 2) return;
    index = (index + delta + items.length) % items.length;
    render(items[index]);
  }

  function isDetailsOpen() {
    const modal = $('imageDetailModal');
    return !!(modal && !modal.classList.contains('is-hidden'));
  }

  function closeDetails() {
    const modal = $('imageDetailModal');
    if (!modal || modal.classList.contains('is-hidden')) return;
    modal.classList.add('is-hidden');
    detailItem = null;
    UI.syncModalScroll();
  }

  /** 打开图片详情弹层：展示文件信息、喜欢数、画师、出处与标签。 */
  function openDetails(item) {
    const target = item || currentItem;
    if (!target) return;
    detailItem = target;
    closeMenu();

    const body = $('imageDetailBody');
    const tagsEl = $('imageDetailTags');
    const modal = $('imageDetailModal');
    if (!body || !tagsEl || !modal) return;

    const rows = [
      [t('lightbox.detailName'), target.name || '—'],
      [t('lightbox.detailFolder'), target.folder || '—'],
      [t('lightbox.detailResolution'), (target.w && target.h) ? `${target.w} × ${target.h}` : '—'],
      [t('lightbox.detailSize'), UI.fmtSize(target.size)],
      [t('lightbox.detailModified'), UI.fmtDate(target.modifiedUtc)],
      [t('lightbox.detailLikes'), String(target.likes ?? 0)],
    ];
    if (target.artist) rows.push([t('lightbox.detailArtist'), target.artist]);

    body.textContent = '';
    rows.forEach(([label, val]) => {
      const dt = document.createElement('dt');
      dt.textContent = label;
      const dd = document.createElement('dd');
      dd.textContent = val;
      body.appendChild(dt);
      body.appendChild(dd);
    });

    if (/^https?:\/\//i.test(target.sourceUrl || '')) {
      const dt = document.createElement('dt');
      dt.textContent = t('lightbox.detailSource');
      const dd = document.createElement('dd');
      const link = document.createElement('a');
      link.href = target.sourceUrl;
      link.target = '_blank';
      link.rel = 'noopener noreferrer';
      if (target.pixivId) {
        link.textContent = `Pixiv #${target.pixivId}`;
      } else if (target.danbooruId) {
        link.textContent = `Danbooru #${target.danbooruId}`;
      } else {
        link.textContent = t('lightbox.openSource');
      }
      dd.appendChild(link);
      body.append(dt, dd);
    }

    tagsEl.textContent = '';
    const tags = Array.isArray(target.tags) ? target.tags : [];
    const tagLabel = document.createElement('span');
    tagLabel.className = 'image-detail-tags-label';
    tagLabel.textContent = t('lightbox.detailTags');
    tagsEl.appendChild(tagLabel);

    const chipWrap = document.createElement('div');
    chipWrap.className = 'image-detail-chip-wrap';
    if (tags.length) {
      tags.forEach((tag) => {
        const chip = document.createElement('span');
        chip.className = 'image-detail-chip';
        const cat = I18n.tagCategory(tag);
        if (cat) chip.classList.add(`tag-cat-${cat}`);
        chip.textContent = I18n.tagLabel(tag);
        chipWrap.appendChild(chip);
      });
    } else {
      const empty = document.createElement('span');
      empty.className = 'muted';
      empty.textContent = t('lightbox.noTags');
      chipWrap.appendChild(empty);
    }
    tagsEl.appendChild(chipWrap);

    modal.classList.remove('is-hidden');
    UI.syncModalScroll();
  }

  async function copyItemLink(item) {
    if (!item) return;
    if (item.mediaEnc) {
      UI.toast(t('hero.originalLoadFailed'), '');
      return;
    }
    const url = new URL(API.imageUrl(item), location.origin).toString();
    if (await UI.copyText(url)) {
      UI.toast(t('common.copied'), 'ok');
    } else {
      UI.toast(url, '');
    }
  }

  async function adminAddTag(item) {
    if (!item || !window.Auth?.isAdmin) return;
    const previous = item.tags || [];
    const raw = window.prompt(t('lightbox.editTagsPrompt'), previous.join(', '));
    if (raw === null) return;
    const tags = UI.parseTags(raw);
    const add = tags.filter((tag) => !previous.some((old) => old.toLowerCase() === tag.toLowerCase()));
    const remove = previous.filter((old) => !tags.some((tag) => tag.toLowerCase() === old.toLowerCase()));
    if (!add.length && !remove.length) return;
    try {
      await API.batchTags([item.id], add, remove);
      item.tags = tags;
      UI.toast(t('contribute.editSuccess'), 'ok');
      document.dispatchEvent(new CustomEvent('library:changed', { detail: { reason: 'direct-tag' } }));
      if (Lightbox.isOpen && currentItem && currentItem.id === item.id) render(item);
    } catch (err) { UI.toast(err.message || t('contribute.editFailed'), 'err'); }
  }

  async function adminDelete(item) {
    if (!item || !window.Auth?.isAdmin) return;
    if (!window.confirm(t('lightbox.confirmMoveToTrash', { name: item.name }))) return;
    try {
      const result = await API.deleteImages([item.id], []);
      if (result.deleted !== 1) throw new Error(t('lightbox.deleteFailed'));
      if (Lightbox.isOpen) Lightbox.close();
      UI.toast(t('lightbox.movedToTrash'), 'ok');
      document.dispatchEvent(new CustomEvent('library:changed', { detail: { reason: 'direct-delete' } }));
    } catch (err) { UI.toast(err.message || t('lightbox.deleteFailed'), 'err'); }
  }

  function showLightboxContainer() {
    lastFocus = document.activeElement;
    $('lightbox').classList.remove('is-hidden');
    UI.syncModalScroll();
    $('lbClose')?.focus();
  }

  const Lightbox = {
    get isOpen() { return !$('lightbox').classList.contains('is-hidden'); },

    open(item, list, at) {
      mode = 'list';
      seriesFolder = '';
      randomNav = null;
      items = Array.isArray(list) && list.length ? list : [item];
      index = Math.max(0, at === undefined ? items.findIndex((x) => x.id === item.id) : at);
      showLightboxContainer();
      render(items[index]);
    },

    /** 主页随机模式：向左回到上一张随机记录，向右抽取下一张随机图。 */
    openRandom(nav) {
      const item = nav && nav.getCurrent ? nav.getCurrent() : null;
      if (!item) return;
      mode = 'random';
      seriesFolder = '';
      randomNav = nav;
      items = [];
      index = 0;
      showLightboxContainer();
      render(item);
    },

    async openSeries(folder) {
      try {
        const res = await API.series(folder);
        if (!res?.items?.length) {
          UI.toast(t('lightbox.seriesEmpty', {}, '合集暂无可查看图片'), 'err');
          return;
        }
        mode = 'series';
        seriesFolder = res.folder || folder;
        randomNav = null;
        items = res.items;
        index = 0;
        showLightboxContainer();
        render(items[0]);
      } catch (err) {
        UI.toast(err.message || t('lightbox.seriesLoadFailed', {}, '合集加载失败'), 'err');
      }
    },

    close() {
      ++renderToken;
      resetZoom();
      closeMenu();
      closeDetails();
      $('lightbox').classList.add('is-hidden');
      const img = $('lbImage');
      if (img) img.src = '';
      const ambient = $('lbAmbient');
      if (ambient) ambient.style.backgroundImage = '';
      currentItem = null;
      randomNav = null;
      if (mode === 'series') items = [];
      seriesFolder = '';
      syncSeriesInfo();
      UI.syncModalScroll();
      if (lastFocus && lastFocus.focus) lastFocus.focus();
    },

    openDetails,
    closeDetails,
    next() { show(1); },
    prev() { show(-1); },

    init() {
      $('lbClose').addEventListener('click', Lightbox.close);
      $('lbBackdrop').addEventListener('click', () => {
        if (menuOpen) closeMenu();
        else Lightbox.close();
      });
      $('lbNext').addEventListener('click', () => show(1));
      $('lbPrev').addEventListener('click', () => show(-1));

      $('imageDetailClose')?.addEventListener('click', closeDetails);
      $('imageDetailDone')?.addEventListener('click', closeDetails);
      $('imageDetailBackdrop')?.addEventListener('click', closeDetails);
      $('imageDetailCopy')?.addEventListener('click', () => copyItemLink(detailItem || currentItem));
      const refreshDetailLabels = () => {
        if (isDetailsOpen()) openDetails(detailItem);
      };
      window.addEventListener('i18n:changed', refreshDetailLabels);
      window.addEventListener('tag-vocab:changed', refreshDetailLabels);

      document.addEventListener('keydown', (event) => {
        if (event.key === 'Escape') {
          if (isDetailsOpen()) { closeDetails(); return; }
          if (menuOpen) { closeMenu(); return; }
          if (Lightbox.isOpen) { Lightbox.close(); return; }
          return;
        }
        if (!Lightbox.isOpen || isDetailsOpen()) return;
        switch (event.key) {
          case 'ArrowRight': case 'j': show(1); break;
          case 'ArrowLeft': case 'k': show(-1); break;
          default: break;
        }
      });

      const box = $('lightbox');
      box.addEventListener('touchstart', (event) => {
        if (event.target.closest('.lb-corner-left, .lb-corner-right, .lb-close, .lb-nav')) return;
        if (event.touches && event.touches.length > 1) {
          touchStartX = null;
          touchStartY = null;
          return;
        }
        touchStartX = event.changedTouches[0].clientX;
        touchStartY = event.changedTouches[0].clientY;
      }, { passive: true });
      box.addEventListener('touchend', (event) => {
        if (touchStartX === null || touchStartY === null) return;
        const dx = event.changedTouches[0].clientX - touchStartX;
        const dy = event.changedTouches[0].clientY - touchStartY;
        touchStartX = null;
        touchStartY = null;
        if (zoomed || menuOpen) return;
        if (Math.abs(dx) > 55 && Math.abs(dx) > Math.abs(dy) * 1.3) show(dx < 0 ? 1 : -1);
      }, { passive: true });

      const lbStage = $('lbStage');
      if (lbStage) {
        lbStage.addEventListener('click', (event) => {
          const lbImg = $('lbImage');
          if (!lbImg) return;
          event.preventDefault();
          event.stopPropagation();
          if (menuOpen) { closeMenu(); return; }
          if (event.target === lbStage || (!zoomed && !isClickInsideRenderedImage(lbImg, event.clientX, event.clientY))) {
            Lightbox.close();
            return;
          }
          zoomed = !zoomed;
          lbImg.classList.toggle('is-zoomed', zoomed);
        });
      }

      // 左下角可展开三点操作菜单
      const menuBtn = $('lbMenuToggle');
      const menu = $('lbMenu');
      if (menuBtn && menu) {
        menuBtn.addEventListener('click', (event) => {
          event.stopPropagation();
          setMenuOpen(!menuOpen);
        });
        document.addEventListener('click', (event) => {
          if (!menuOpen) return;
          if (menu.contains(event.target) || menuBtn.contains(event.target)) return;
          closeMenu();
        });

        const mkItem = (iconName, label, handler, extraClass = '') => {
          const btn = document.createElement('button');
          btn.type = 'button';
          btn.role = 'menuitem';
          btn.className = 'lb-menu-item' + (extraClass ? ' ' + extraClass : '');
          const ic = document.createElement('span');
          ic.className = 'lb-menu-icon';
          ic.setAttribute('data-icon', iconName);
          const tx = document.createElement('span');
          tx.textContent = label;
          btn.appendChild(ic);
          btn.appendChild(tx);
          btn.addEventListener('click', (event) => {
            event.stopPropagation();
            closeMenu();
            handler();
          });
          menu.appendChild(btn);
          return { btn, tx };
        };

        const detailEntry = mkItem('info', t('lightbox.imageDetails'), () => openDetails(currentItem));

        const downloadEntry = mkItem('download', t('lightbox.download'), () => {
          if (!currentItem) return;
          if (window.SakuraMedia && SakuraMedia.shouldDecrypt(currentItem)) {
            SakuraMedia.download(currentItem).catch((e) => UI.toast(e?.message || t('hero.originalLoadFailed'), 'err'));
            return;
          }
          const a = document.createElement('a');
          a.href = API.imageUrl(currentItem);
          a.download = currentItem.name;
          document.body.appendChild(a);
          a.click();
          a.remove();
        });

        const copyEntry = mkItem('link', t('lightbox.copyLink'), () => copyItemLink(currentItem));

        const tagEntry = mkItem('tag', t('lightbox.suggestTag'), () => {
          if (!currentItem || !window.Contribute) return;
          const target = currentItem;
          Lightbox.close();
          Contribute.openTagEdit(target.id, target.name, target.tags);
        });

        const deleteSuggestEntry = mkItem('flag', t('lightbox.reportDelete'), () => {
          if (!currentItem || !window.Contribute) return;
          const target = currentItem;
          Lightbox.close();
          Contribute.openDeleteSuggest(target.id, target.name);
        });

        const adminTagEntry = mkItem('tag', t('lightbox.adminEditTag'), () => adminAddTag(currentItem));
        const adminDeleteEntry = mkItem('trash', t('lightbox.adminDelete'), () => adminDelete(currentItem), 'is-danger');

        const syncMenuVisibility = () => {
          downloadEntry.btn.classList.toggle('is-hidden', !(window.Auth && Auth.canDownload));
          const isAdmin = !!window.Auth?.isAdmin;
          tagEntry.btn.classList.toggle('is-hidden', isAdmin);
          adminTagEntry.btn.classList.toggle('is-hidden', !isAdmin);
          adminDeleteEntry.btn.classList.toggle('is-hidden', !isAdmin);
          tagEntry.tx.textContent = t(window.Auth?.canReview?.('tag') ? 'lightbox.directTag' : 'lightbox.suggestTag');
        };
        const syncMenuI18n = () => {
          detailEntry.tx.textContent = t('lightbox.imageDetails');
          downloadEntry.tx.textContent = t('lightbox.download');
          copyEntry.tx.textContent = t('lightbox.copyLink');
          deleteSuggestEntry.tx.textContent = t('lightbox.reportDelete');
          adminTagEntry.tx.textContent = t('lightbox.adminEditTag');
          adminDeleteEntry.tx.textContent = t('lightbox.adminDelete');
          syncMenuVisibility();
        };

        if (window.Icons) Icons.inject(menu);
        syncMenuI18n();
        document.addEventListener('user:changed', () => {
          syncMenuVisibility();
          if (Lightbox.isOpen && currentItem && window.Auth) {
            const likeHost = $('lbLike');
            if (likeHost) {
              likeHost.replaceChildren(Auth.likeButton(currentItem, {
                likes: currentItem.likes,
                liked: currentItem.liked,
                onChange: (liked, likes) => {
                  currentItem.liked = liked;
                  currentItem.likes = likes;
                  if (window.App && App.syncHeroLike) App.syncHeroLike(currentItem);
                },
              }));
            }
          }
        });
        window.addEventListener('i18n:changed', syncMenuI18n);
      }
    },
  };

  window.Lightbox = Lightbox;
  Lightbox.adminAddTag = adminAddTag;
  Lightbox.adminDelete = adminDelete;
})();
