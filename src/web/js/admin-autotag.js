// 管理面板自动打标工作台：溯源配置、目录进度、审阅队列、双语词典、批量整理与批次撤销。
(function () {
  'use strict';
  const { Admin, API, I18n, UI } = window;
  const { loadOverview, notifyLibraryChanged, switchTab } = Admin._core;
  const $ = (id) => document.getElementById(id); const t = (k, p) => I18n.t(k, p);
  const initialState = () => ({
    sub: 'queue', vocab: [], govPage: 1, editingKey: '', cleanup: [], batches: [],
    queue: [], counts: {}, workerOnline: false, queueWriting: false, queuePage: 1, focusIdx: -1, orgPlan: null,
    folderStats: null, showAllFolders: false,
  });
  const state = initialState(); let pollTimer = null, queueRequest = 0, orgRequest = 0;
  let folderStatsRequest = 0;
  let cardControls = [];
  const drafts = new Map(); // taskId -> { text, ratings, picked, moveEnabled?, targetFolder?, rawVocab? }
  let lastQueueSig = '';
  const queueSignature = (items) => items.map((it) => `${it.id}:${it.status}:${it.updatedUtc || ''}`).join('|');
  const ratingOf = (tag) => {
    const low = String(tag ?? '').trim().toLowerCase();
    if (low === 'r18') return 'R18';
    if (low === 'ai') return 'AI';
    if (low === 'coser' || low === 'cos') return 'Coser';
    return '';
  };
  const batchChecks = () => ['atBatchR18', 'atBatchAI', 'atBatchCoser'].map((id) => $(id)).filter(Boolean);
  const selectedBatchRatings = () => batchChecks().filter((c) => c.checked).map((c) => c.value);
  function updateSelectedCount() {
    const count = cardControls.filter((ctrl) => ctrl.pick.checked).length;
    const node = $('autotagSelectedCount');
    if (node) node.textContent = count ? t('admin.autotagSelectedCount', { count }) : '';
  }
  function el(tag, cls, text) { const node = document.createElement(tag); if (cls) node.className = cls;
    if (text != null) node.textContent = text; return node;
  }
  function btn(key, onClick, cls) { const node = el('button', 'btn btn-sm' + (cls ? ' ' + cls : ''), t(key)); node.type = 'button'; node.addEventListener('click', onClick); return node; }
  function showMsg(ok = '', err = '') { $('autotagOk').textContent = ok; $('autotagError').textContent = err; }
  function showDecisionResult(res) {
    if (res?.moveErrors?.length) {
      const count = res.moveErrors.length;
      const { error } = res.moveErrors[0];
      showMsg('', t('admin.autotagMoveErrors', { count, error }));
    } else if (res?.processed != null || res?.appliedCount != null || res?.moved != null) {
      const { processed = 0, appliedCount = 0, moved = 0 } = res;
      showMsg(t('admin.autotagDecisionSummary', { processed, applied: appliedCount, moved }));
    } else showMsg(t('admin.saved'));
  }
  function stopPoll() { clearInterval(pollTimer); pollTimer = null; }
  function syncPoll() {
    if ((state.counts.queued || 0) + (state.counts.running || 0) > 0 && !$('adminPanel').classList.contains('is-hidden')) {
      if (pollTimer === null) pollTimer = setInterval(() => loadQueue(false, true), 2000);
    } else stopPoll();
  }
  function updateWorkerState(online) {
    state.workerOnline = !!online;
    const node = $('autotagWorkerState'); node.classList.toggle('is-online', state.workerOnline);
    node.textContent = t(state.workerOnline ? 'admin.autotagWorkerOnline' : 'admin.autotagWorkerOffline');
  }
  function updateBadge(counts) {
    const ready = counts.ready || 0, badge = $('autotagBadge');
    badge.textContent = ready; badge.classList.toggle('is-hidden', !ready);
  }
  const tabs = { queue: ['Queue', loadQueue], gov: ['Gov', loadVocab], batches: ['Batches', loadBatches] };
  function switchSub(name) {
    state.sub = name;
    for (const [key, [suffix]] of Object.entries(tabs)) {
      $('atSub' + suffix).classList.toggle('is-active', key === name);
      $('atPane' + suffix).classList.toggle('is-hidden', key !== name);
    }
    return tabs[name][1]();
  }
  // ---- 溯源配置 ----
  async function loadConfig() {
    try {
      const cfg = await API.autotagConfig(); $('cfgWd14Url').value = cfg.wd14Url || '';
      const autoApply = $('cfgAutoApplyHighConf');
      if (autoApply) autoApply.checked = !!cfg.autoApplyHighConf;
      const status = (set) => t(set ? 'admin.autotagConfigured' : 'admin.autotagNotConfigured');
      $('autotagConfigHint').textContent = t('admin.autotagConfigStatus', { saucenao: status(cfg.hasSaucenaoKey), pixiv: status(cfg.hasPixivCookie) });
    } catch (err) { showMsg('', err.message); }
  }
  async function saveConfig() {
    try {
      await API.saveAutotagConfig({
        saucenaoApiKey: $('cfgSaucenaoKey').value.trim(),
        pixivCookie: $('cfgPixivCookie').value.trim(),
        wd14Url: $('cfgWd14Url').value.trim(),
        autoApplyHighConf: !!$('cfgAutoApplyHighConf')?.checked,
      });
      $('cfgSaucenaoKey').value = $('cfgPixivCookie').value = ''; await loadConfig();
    } catch (err) { showMsg('', err.message); }
  }
  // ---- 目录统计与进度 ----
  function folderStatsByName() {
    return new Map((state.folderStats?.folders || []).map((stat) => [stat.name, stat]));
  }
  function syncFolderSelect() {
    const select = $('atQuickFolder');
    if (!select || !state.folderStats) return;
    const byName = folderStatsByName();
    for (const option of Array.from(select.options)) {
      const name = option.value;
      if (!name) {
        const pending = state.folderStats.totalPending || 0, total = state.folderStats.totalImages || 0;
        option.textContent = t('admin.atQuickAllFoldersCount', { pending, total });
      } else if (byName.has(name)) {
        const stat = byName.get(name);
        const pending = stat.pending || 0, total = stat.total || 0;
        option.textContent = t('admin.atQuickFolderCount', { name, pending, total });
      }
    }
  }
  function renderFolderStats() {
    const box = $('atFolderStats'), summary = $('atFolderStatsSummary');
    const list = $('atFolderStatsList'), toggle = $('btnAtFolderStatsToggle');
    if (!box || !list) return;
    if (!state.folderStats) {
      box.classList.add('is-hidden');
      list.replaceChildren();
      if (summary) summary.textContent = '';
      return;
    }
    box.classList.remove('is-hidden');
    if (toggle) {
      toggle.textContent = t(state.showAllFolders ? 'admin.atFolderStatsPendingOnly' : 'admin.atFolderStatsShowAll');
    }

    const select = $('atQuickFolder'), selectedFolder = select?.value;
    if (summary) {
      const { totalPending: pending = 0, totalImages: total = 0 } = state.folderStats;
      summary.textContent = t('admin.atFolderStatsTotal', { pending, total });
      const stat = selectedFolder && folderStatsByName().get(selectedFolder);
      if (stat) {
        const { name, pending, total, inQueue = 0, ready = 0 } = stat;
        summary.textContent += ' · ' + t('admin.atFolderStatsSelected', { name, pending, total, inQueue, ready });
      }
    }

    const folders = [...(state.folderStats.folders || [])]
      .sort((a, b) => b.pending - a.pending || b.total - a.total || a.name.localeCompare(b.name))
      .filter((f) => state.showAllFolders || f.pending > 0 || f.inQueue > 0 || f.ready > 0);
    list.replaceChildren();
    if (!folders.length) {
      list.append(el('span', 'muted', t('admin.atFolderStatsEmpty')));
    }
    for (const f of folders) {
      const chip = el('button', 'autotag-folder-chip');
      chip.type = 'button';
      const active = selectedFolder === f.name;
      chip.classList.toggle('is-active', active);
      chip.setAttribute('aria-pressed', active ? 'true' : 'false');
      chip.append(el('span', 'autotag-folder-name', f.name), el('span', 'autotag-folder-count', `${f.pending}/${f.total}`));
      const inQueue = f.inQueue || 0, ready = f.ready || 0;
      chip.title = t('admin.atFolderStatsChipTitle', { name: f.name, pending: f.pending, total: f.total, inQueue, ready });
      chip.addEventListener('click', () => {
        select.value = active ? '' : f.name;
        renderFolderStats();
      });
      list.append(chip);
    }
  }
  async function loadFolderStats() {
    const request = ++folderStatsRequest;
    const onlyUntagged = !!$('atQuickUntagged')?.checked;
    const inc = !!$('atQuickIncludeRestricted')?.checked;
    const mode = $('atQuickMode')?.value || 'full';
    try {
      const stats = await API.autotagFolders({ onlyUntagged, skipHidden: !inc, skipRating: !inc, mode });
      if (request !== folderStatsRequest) return;
      state.folderStats = stats;
      syncFolderSelect();
      renderFolderStats();
    } catch (err) {
      // 刷新失败时保留上次统计；仅 401 静默。
      if (err?.status !== 401) console.warn('[autotag] folder stats refresh failed:', err);
    }
  }
  async function quickStart() {
    const folder = $('atQuickFolder').value, onlyUntagged = $('atQuickUntagged').checked;
    const inc = $('atQuickIncludeRestricted').checked;
    const rawLimit = $('atQuickLimit').value;
    const limit = rawLimit === '' ? 50 : Number(rawLimit);
    const mode = $('atQuickMode')?.value || 'full';
    try {
      const { queued, skipped } = await API.autotagEnqueue({ folder, onlyUntagged, limit, skipHidden: !inc, skipRating: !inc, mode });
      UI.toast(t('admin.autotagEnqueued', { queued, skipped }));
      if (queued) {
        $('autotagStatusFilter').value = 'all';
        await Promise.all([loadQueue(), loadFolderStats()]);
      }
    } catch (err) { showMsg('', err.message); }
  }
  // ---- 入队与审阅队列 ----
  function enqueueSelected(ids) {
    return enqueueForReview(ids, { skipHidden: false, skipRating: false });
  }
  function enqueueFilter(filter, limit = 200) {
    return enqueueForReview({ filter, limit, skipHidden: false, skipRating: false });
  }
  async function enqueueForReview(payload, options) {
    try {
      const { queued, skipped } = await API.autotagEnqueue(payload, options);
      UI.toast(t('admin.autotagEnqueued', { queued, skipped }));
      switchTab('autotag'); switchSub('queue');
      state.queuePage = 1; state.focusIdx = -1;
      $('autotagStatusFilter').value = 'all'; await loadQueue();
    } catch (err) { showMsg('', err.message); }
  }
  function refreshBadge() { return loadQueue(true); }
  async function loadQueue(silent = false, fromPoll = false) {
    const request = ++queueRequest;
    try {
      const { queue, items, counts = {}, workerOnline } = await API.autotagQueue($('autotagStatusFilter').value || 'all');
      if (request !== queueRequest) return;
      if (!silent) state.queue = queue || items || [];
      const sig = queueSignature(state.queue);
      state.counts = counts;
      updateWorkerState(workerOnline); updateBadge(counts);
      syncPoll();
      if (silent) return;
      $('autotagQueueSummary').textContent = t('admin.autotagQueueSummary', {
        ...counts,
        total: (counts.ready || 0) + (counts.queued || 0) + (counts.running || 0) +
          (counts.unmatched || 0) + (counts.failed || 0) + (counts.applied || 0) + (counts.rejected || 0),
      });
      if (fromPoll && sig === lastQueueSig) return;
      lastQueueSig = sig;
      renderQueue();
      if (fromPoll) loadFolderStats();
    } catch (err) { if (!silent && request === queueRequest) showMsg('', err.message); }
  }
  function clear() {
    stopPoll(); ++queueRequest; ++orgRequest; ++folderStatsRequest; Object.assign(state, initialState()); showMsg();
    drafts.clear();
    lastQueueSig = '';
    cardControls = [];
    for (const check of batchChecks()) check.checked = false;
    for (const [id, value] of [
      ['autotagEngineFilter', ''], ['autotagMinSim', '0'], ['atOrgSource', ''], ['atQuickMode', 'full'],
    ]) {
      const input = $(id);
      if (input) input.value = value;
    }
    const autoApply = $('cfgAutoApplyHighConf');
    if (autoApply) autoApply.checked = false;
    updateSelectedCount();
    renderOrgPlan();
    renderFolderStats();
  }
  function load() {
    if (state.sub === 'queue') return Promise.all([loadQueue(), loadFolderStats()]);
    tabs[state.sub][1](); return refreshBadge();
  }
  function renderQueue() {
    const taskIds = new Set(state.queue.map((item) => item.id));
    for (const id of drafts.keys()) if (!taskIds.has(id)) drafts.delete(id);
    cardControls = [];
    const list = $('autotagQueueList'), pager = $('autotagPager');
    list.replaceChildren();
    pager?.replaceChildren();
    const engineFilter = ($('autotagEngineFilter')?.value || '').toLowerCase();
    const minSim = Number($('autotagMinSim')?.value || 0);
    const matches = state.queue.filter((item) => (!engineFilter || (item.engine || '').toLowerCase() === engineFilter) &&
      (item.similarity || 0) >= minSim);
    const pageSize = Number($('autotagPageSize')?.value) || 50;
    const pageCount = Math.max(1, Math.ceil(matches.length / pageSize));
    const page = state.queuePage = Math.max(1, Math.min(state.queuePage, pageCount));
    const items = matches.slice((page - 1) * pageSize, page * pageSize);
    const folders = Array.from($('atQuickFolder')?.options || []).filter((o) => o.value).map((o) => o.value);
    state.focusIdx = Math.min(state.focusIdx, items.length - 1);
    if (!items.length) list.append(el('p', 'muted', t('admin.autotagQueueEmpty')));
    else if (pager) {
      const go = (offset) => { state.queuePage += offset; state.focusIdx = -1; renderQueue(); };
      const prev = btn('admin.tagGovPrev', () => go(-1)), next = btn('admin.tagGovNext', () => go(1));
      prev.disabled = page === 1; next.disabled = page === pageCount;
      pager.append(prev, el('span', '', `${page} / ${pageCount}`), next);
    }
    const link = (label, url) => {
      const anchor = el('a', '', label);
      anchor.href = url; anchor.target = '_blank'; anchor.rel = 'noopener noreferrer';
      return anchor;
    };
    for (const [index, item] of items.entries()) {
      const { image, status, engine, similarity, sourceUrl, suggestedVocab = [] } = item;
      const card = el('div', 'autotag-card glass'), body = el('div', 'autotag-body');
      card.classList.toggle('is-focused', index === state.focusIdx);
      const filename = image?.name || image?.fileName || item.imageId;
      const folder = image?.folder || item.folder;
      if (image) {
        const thumb = el('img', 'autotag-thumb');
        thumb.loading = 'lazy'; thumb.alt = ''; thumb.src = API.imageUrl(image.id, 480);
        thumb.decoding = 'async';
        thumb.tabIndex = 0;
        thumb.setAttribute('role', 'link');
        thumb.title = t('admin.reviewOpenPreview');
        const preview = () => window.open(API.imageUrl(image.id), '_blank', 'noopener');
        thumb.addEventListener('click', preview);
        thumb.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); preview(); } });
        thumb.onerror = () => thumb.classList.add('is-broken');
        card.append(thumb);
      } else card.append(el('p', 'muted', t('admin.autotagImageGone')));
      const head = el('div');
      head.append(el('strong', '', [filename, folder].filter(Boolean).join(' / ')));
      for (const badge of [status, engine, similarity]) {
        if (badge != null && badge !== '') head.append(el('span', 'atab-badge', badge));
      }
      body.append(head);
      if (image?.tags?.length) body.append(el('p', 'muted', image.tags.map((tag) => I18n.tagLabel(tag)).join(', ')));
      const links = el('div');
      if (/^https?:\/\//i.test(sourceUrl)) links.append(link(t('admin.autotagSource'), sourceUrl));
      if (status === 'unmatched') links.append(' ', link('IQDB', 'https://iqdb.org/'), ' ', link('Ascii2D', 'https://ascii2d.net/'));
      if (links.childElementCount) body.append(links);
      const editable = status === 'ready' || status === 'unmatched';
      const pillButtons = [];
      if (suggestedVocab?.length) {
        const pills = el('div', 'autotag-pills');
        for (const v of suggestedVocab) {
          const missing = !v.zh || !v.en;
          const interactive = editable && !ratingOf(v.key);
          const pill = el(interactive ? 'button' : 'span', 'autotag-pill', `${v.zh || v.key} / ${v.en || '\u2014'}${missing ? ' (?)' : ''}`);
          if (interactive) {
            pill.type = 'button';
            pillButtons.push({ pill, key: v.key });
          }
          if (missing) pill.title = t('admin.autotagNeedsTrans');
          pills.append(pill);
        }
        body.append(pills);
      }
      for (const message of [item.error, item.note]) if (message) body.append(el('p', 'muted', message));
      if (editable) {
        const recommended = new Set([].concat(item.ratingSuggestion || [], item.suggestedTags || []).map(ratingOf).filter(Boolean));
        const coreTags = (item.suggestedTags || []).filter((tag) => !ratingOf(tag));
        const draft = drafts.get(item.id);
        const pick = el('input', 'autotag-pick');
        pick.type = 'checkbox';
        pick.checked = draft ? draft.picked : status === 'ready';
        card.classList.toggle('is-picked', pick.checked);
        pick.title = t('admin.autotagPickCard');
        pick.setAttribute('aria-label', pick.title);
        head.prepend(pick);
        const input = el('input'), ratings = el('div', 'autotag-ratings');
        input.type = 'text'; input.value = draft ? draft.text : coreTags.join(', ');
        input.placeholder = t('admin.autotagTagInputPlaceholder');
        const checks = ['R18', 'AI', 'Coser'].map((rating) => {
          const isRec = recommended.has(rating);
          const label = el('label', isRec ? 'is-recommended' : '');
          const check = el('input');
          check.type = 'checkbox'; check.value = rating;
          check.checked = draft ? draft.ratings.has(rating) : isRec;
          label.append(check, rating); ratings.append(label);
          return check;
        });
        let moveEnabled, targetFolder, rawVocab = draft?.rawVocab || [];
        const saveDraft = () => drafts.set(item.id, {
          text: input.value,
          ratings: new Set(checks.filter((c) => c.checked).map((c) => c.value)),
          picked: pick.checked,
          moveEnabled: moveEnabled?.checked,
          targetFolder: targetFolder?.value,
          rawVocab,
        });
        const pickChanged = () => {
          card.classList.toggle('is-picked', pick.checked);
          updateSelectedCount();
          saveDraft();
        };
        pick.addEventListener('change', pickChanged);
        const saveEdit = () => {
          if (status === 'unmatched') {
            pick.checked = true;
            pickChanged();
          } else saveDraft();
        };
        const syncPills = () => {
          const selected = new Set(UI.parseTags(input.value).map((tag) => tag.toLowerCase()));
          for (const { pill, key } of pillButtons) {
            const has = selected.has(key.toLowerCase());
            pill.classList.toggle('is-selected', has);
            pill.setAttribute('aria-pressed', has ? 'true' : 'false');
          }
        };
        const tagsChanged = () => { syncPills(); saveEdit(); };
        for (const { pill, key } of pillButtons) {
          pill.addEventListener('click', () => {
            const tags = UI.parseTags(input.value);
            const index = tags.findIndex((tag) => tag.toLowerCase() === key.toLowerCase());
            if (index === -1) tags.push(key);
            else tags.splice(index, 1);
            input.value = tags.join(', ');
            tagsChanged();
          });
        }
        input.addEventListener('input', tagsChanged);
        for (const check of checks) check.addEventListener('change', saveEdit);
        syncPills();
        const tagField = el('div', 'autotag-tag-field');
        tagField.append(input);
        body.append(tagField, ratings);
        UI.bindTagAutocomplete?.(input);
        if (image) {
          const moveRow = el('div', 'autotag-move-row'), label = el('label');
          const moveText = t('admin.autotagMoveOnApply');
          moveEnabled = el('input');
          moveEnabled.type = 'checkbox';
          moveEnabled.checked = draft ? !!draft.moveEnabled : false;
          targetFolder = el('input');
          targetFolder.type = 'text';
          targetFolder.value = draft?.targetFolder ?? (item.suggestedFolder || '');
          targetFolder.placeholder = t('admin.autotagTargetFolderPlaceholder');
          targetFolder.setAttribute('list', 'folderOptions');
          targetFolder.setAttribute('aria-label', moveText);

          const select = el('select', 'autotag-folder-select');
          select.setAttribute('aria-label', moveText);
          const placeholder = el('option', '', t('admin.autotagChooseFolder'));
          placeholder.value = '';
          select.append(placeholder);
          for (const folder of folders) {
            const option = el('option', '', folder);
            option.value = folder;
            select.append(option);
          }
          const syncFolderSelect = () => {
            select.value = folders.includes(targetFolder.value) ? targetFolder.value : '';
          };
          syncFolderSelect();
          select.addEventListener('change', () => {
            targetFolder.value = select.value;
            moveEnabled.checked = !!select.value;
            saveEdit();
          });
          targetFolder.addEventListener('input', () => {
            moveEnabled.checked = !!targetFolder.value.trim();
            syncFolderSelect();
            saveEdit();
          });
          moveEnabled.addEventListener('change', () => {
            if (moveEnabled.checked) saveEdit();
            else saveDraft();
          });
          label.append(moveEnabled, moveText);
          moveRow.append(label, targetFolder, select);
          UI.enhanceSelect?.(select);
          body.append(moveRow);
        }
        if ((status === 'unmatched' || !suggestedVocab?.length) && item.rawTags?.length) {
          const rawRow = el('div', 'autotag-raw-row'), category = el('select');
          category.setAttribute('aria-label', t('admin.tagGovCategoryLabel'));
          for (const value of ['work', 'character', 'artist', 'meta']) {
            const option = el('option', '', t('admin.tagGovCategory.' + value));
            option.value = value;
            category.append(option);
          }
          category.value = 'character';
          rawRow.append(category);
          UI.enhanceSelect?.(category);
          for (const tag of item.rawTags.slice(0, 12)) {
            const pill = el('button', 'btn btn-sm autotag-raw-pill', tag);
            pill.type = 'button';
            pill.addEventListener('click', () => {
              const lower = tag.toLowerCase(), tags = UI.parseTags(input.value);
              if (!tags.some((value) => value.toLowerCase() === lower)) tags.push(tag);
              input.value = tags.join(', ');
              const hasHan = /\p{Script=Han}/u.test(tag);
              rawVocab = [...rawVocab.filter((entry) => entry.key.toLowerCase() !== lower), {
                key: tag, zh: hasHan ? tag : '',
                en: /[a-z]/i.test(tag) && !hasHan ? tag : '', category: category.value,
              }];
              tagsChanged();
            });
            rawRow.append(pill);
          }
          body.append(rawRow);
        }
        const applyEntry = (batchRatings = []) => {
          const ratingTags = [...new Set([...checks.filter((check) => check.checked).map((check) => check.value), ...batchRatings])];
          const vocab = new Map((suggestedVocab || []).map((entry) => [entry.key.toLowerCase(), entry]));
          for (const entry of rawVocab) vocab.set(entry.key.toLowerCase(), entry);
          const entry = { id: item.id, addTags: UI.parseTags(input.value), ratingTags, vocabUpserts: [...vocab.values()] };
          if (item.artist) entry.artist = item.artist;
          const folder = targetFolder?.value.trim();
          if (moveEnabled?.checked && folder) entry.targetFolder = folder;
          return entry;
        };
        const decide = (action) => govAction(async () => {
          if (state.queueWriting) return;
          state.queueWriting = true;
          try {
            const entries = action === 'apply' ? [applyEntry()] : [{ id: item.id }];
            const res = await API.autotagDecide(action, entries);
            drafts.delete(item.id);
            lastQueueSig = '';
            showDecisionResult(res); notifyLibraryChanged('autotag');
            await Promise.all([loadQueue(), loadOverview(), loadFolderStats()]);
          } finally { state.queueWriting = false; }
        });
        const actions = el('div', 'autotag-actions');
        const apply = decide('apply'), reject = decide('reject');
        actions.append(btn('admin.autotagApply', apply, 'btn-primary'),
          btn('admin.autotagReject', reject, 'btn-danger'));
        cardControls.push({ item, pick, card, saveDraft, applyEntry, apply, reject, pickChanged });
        body.append(actions);
      }
      if (status === 'failed') {
        const actions = el('div', 'autotag-actions');
        if (image) {
          actions.append(btn('admin.autotagRetry', govAction(async () => {
            await API.autotagEnqueue([image.id], { skipHidden: false, skipRating: false });
            await Promise.all([loadQueue(), loadFolderStats()]);
          }), 'btn-primary'));
        }
        actions.append(btn('admin.autotagDismiss', govAction(async () => {
          await API.autotagClear({ taskIds: [item.id] });
          await Promise.all([loadQueue(), loadFolderStats()]);
        }), 'btn-danger'));
        body.append(actions);
      }
      card.append(body); list.append(card);
    }
    updateSelectedCount();
  }
  // ---- 双语词典与标签清理 ----
  function govAction(action) {
    return async () => { try { await action(); } catch (err) { showMsg('', err.message); } };
  }
  async function loadVocab() {
    try {
      const res = await API.adminTagVocab(); state.vocab = res.entries || [];
      renderVocab();
    } catch (err) { showMsg('', err.message); }
  }
  function renderVocab() {
    const search = $('tagGovSearch').value.trim().toLowerCase(), missingOnly = $('tagGovMissingOnly').checked;
    const isMissing = ({ zh, en }) => !zh || !en;
    const matches = state.vocab.filter((entry) => (!missingOnly || isMissing(entry)) &&
      [entry.key, entry.zh, entry.en, ...(entry.aliases || [])].some((value) => String(value ?? '').toLowerCase().includes(search)));
    $('tagGovSummary').textContent = t('admin.tagGovSummary', {
      shown: matches.length, total: state.vocab.length, missing: state.vocab.filter(isMissing).length,
    });
    const pageSize = 30, pageCount = Math.max(1, Math.ceil(matches.length / pageSize));
    const page = state.govPage = Math.max(1, Math.min(state.govPage, pageCount));
    const list = $('tagGovList'), pager = $('tagGovPager');
    const categoryText = (category) => t('admin.tagGovCategory.' + category);
    list.replaceChildren();
    for (const entry of matches.slice((page - 1) * pageSize, page * pageSize)) {
      const category = entry.category || 'meta';
      const row = el('div', 'tag-gov-row');
      const actions = el('div', 'tag-gov-actions');
      actions.append(btn('admin.tagGovEdit', () => { state.editingKey = entry.key; renderVocab(); }),
        btn('admin.tagGovMerge', () => { $('tagRenameFrom').value = entry.key; $('tagRenameTo').focus(); }));
      row.append(el('span', 'tag-gov-key', entry.key),
        el('span', 'tag-gov-count', String(entry.count ?? 0)),
        el('span', 'tag-gov-cell', entry.zh || '—'),
        el('span', 'tag-gov-cell', entry.en || '—'),
        el('span', 'tag-gov-cell', categoryText(category)), actions);
      list.append(row);
      if (state.editingKey !== entry.key) continue;
      const edit = el('div', 'tag-gov-edit'), categorySelect = el('select');
      const field = (key, value) => {
        const input = el('input'); input.placeholder = t(key); input.setAttribute('aria-label', t(key)); input.value = value || ''; return input;
      };
      const zh = field('admin.tagGovZh', entry.zh), en = field('admin.tagGovEn', entry.en);
      const aliases = field('admin.tagGovAliases', (entry.aliases || []).join(', '));
      const implies = field('admin.tagGovImplies', (entry.implies || []).join(', '));
      categorySelect.setAttribute('aria-label', t('admin.tagGovCategoryLabel'));
      for (const value of ['work', 'character', 'artist', 'meta', 'rating']) {
        const option = el('option', '', categoryText(value)); option.value = value; categorySelect.append(option);
      }
      categorySelect.value = category;
      edit.append(zh, en, categorySelect, aliases, implies, btn('admin.tagGovSave', govAction(async () => {
        await API.saveTagVocab({
          key: entry.key,
          zh: zh.value.trim(),
          en: en.value.trim(),
          category: categorySelect.value,
          aliases: aliases.value.split(/[,\uFF0C]/).map((value) => value.trim()).filter(Boolean),
          implies: implies.value.split(/[,\uFF0C]/).map((value) => value.trim()).filter(Boolean),
        });
        state.editingKey = ''; await loadVocab(); notifyLibraryChanged('autotag');
      })), btn('admin.tagGovCancel', () => { state.editingKey = ''; renderVocab(); }));
      UI.enhanceSelect?.(categorySelect);
      list.append(edit);
    }
    const go = (offset) => { state.govPage += offset; renderVocab(); };
    const prev = btn('admin.tagGovPrev', () => go(-1)), next = btn('admin.tagGovNext', () => go(1));
    prev.disabled = page === 1; next.disabled = page === pageCount;
    pager.replaceChildren(prev, el('span', '', `${page} / ${pageCount}`), next);
  }
  async function loadCleanup() {
    const res = await API.tagCleanupPlan(); state.cleanup = res.suggestions || [];
    const list = $('tagCleanupList'); list.replaceChildren();
    $('tagCleanupBox').classList.toggle('is-hidden', !state.cleanup.length);
    if (!state.cleanup.length) { UI.toast(t('admin.tagCleanupNone')); return; }
    for (const { from, to, action, count } of state.cleanup) {
      const row = el('div', '', `${from} -> ${to || t('admin.tagCleanupRemove')} (${count})`);
      row.append(btn('admin.tagCleanupExecute', govAction(async () => {
        await API.renameTag(from, to, action === 'remove', true);
        try { await Promise.all([loadVocab(), loadCleanup()]); } finally { notifyLibraryChanged('autotag'); }
      })));
      list.append(row);
    }
  }
  // ---- 批次历史与目录整理 ----
  async function loadBatches() {
    try {
      const res = await API.tagBatches(); state.batches = res.batches || [];
      renderBatches();
    } catch (err) { showMsg('', err.message); }
  }
  function renderBatches() {
    const list = $('tagBatchList'); list.replaceChildren();
    for (const batch of state.batches) {
      const batchId = batch.batchId || batch.id, shortId = String(batchId).slice(0, 8);
      const rolledBack = batch.rolledBack || batch.rolledBackAt || batch.status === 'rolled_back';
      const status = t(rolledBack ? 'admin.tagBatchRolledBack' : 'admin.tagBatchActive');
      const row = el('div', '', [shortId, UI.fmtDate(batch.createdUtc || batch.createdAt), batch.source, batch.changedCount, status].join(' · '));
      if (!rolledBack) row.append(btn('admin.tagBatchRollback', govAction(async () => {
        if (!window.confirm(t('admin.tagBatchRollbackConfirm', { id: shortId }))) return;
        await API.rollbackTagBatch(batchId); await loadBatches(); notifyLibraryChanged('autotag');
      })));
      list.append(row);
    }
  }
  function renderOrgPlan() {
    const box = $('atOrgPreviewBox'), execute = $('btnOrgExecute');
    const plan = state.orgPlan;
    if (execute) {
      execute.disabled = !plan;
      execute.classList.toggle('is-hidden', !plan);
    }
    if (!box) return;
    box.replaceChildren();
    box.classList.toggle('is-hidden', !plan);
    if (!plan) return;
    const { plannedCount: count, multiWorkCount: multi, unmatchedCount: unmatched, groups, unmatchedSample } = plan;
    box.append(el('p', '', t('admin.orgPreviewSummary', { count, multi, unmatched })));
    for (const { targetFolder, count } of groups || []) box.append(el('div', '', `${targetFolder} (${count})`));
    if (unmatchedSample?.length) {
      const names = unmatchedSample.map(({ name }) => name).join(', ');
      box.append(el('p', 'muted', t('admin.orgUnmatchedSample', { names })));
    }
  }
  // ---- 事件绑定 ----
  function bindGovAndBatches() {
    const filter = () => { state.govPage = 1; renderVocab(); };
    $('tagGovSearch').oninput = $('tagGovMissingOnly').onchange = filter;
    $('btnTagGovReload').onclick = loadVocab;
    $('btnTagVocabSeed').onclick = govAction(async () => {
      const { imported, total } = await API.seedTagVocab();
      UI.toast(t('admin.tagVocabSeeded', { imported, total })); await loadVocab(); notifyLibraryChanged('autotag');
    });
    $('btnBackfillImplies')?.addEventListener('click', govAction(async () => {
      const r = await API.backfillImplies(true);
      if (r.affectedImages === 0) return UI.toast(t('admin.backfillImpliesNone'), 'ok');
      if (!window.confirm(t('admin.backfillImpliesConfirm', {
        images: r.affectedImages,
        count: r.addedCount,
      }))) return;
      const res = await API.backfillImplies(false);
      UI.toast(t('admin.backfillImpliesDone', { images: res.changed, count: res.addedCount }), 'ok');
      await loadVocab();
      notifyLibraryChanged('autotag');
    }));
    $('btnTagCleanupPlan').onclick = govAction(loadCleanup);
    const rename = (remove) => govAction(async () => {
      const from = $('tagRenameFrom').value.trim(), to = remove ? '' : $('tagRenameTo').value.trim();
      if (!from || (!remove && (!to || from === to))) return;
      if (!window.confirm(t(remove ? 'admin.tagDeleteAllConfirm' : 'admin.tagRenameConfirm', { from, to }))) return;
      await API.renameTag(from, to, remove, true); await loadVocab(); notifyLibraryChanged('autotag');
    });
    $('btnTagRename').onclick = rename(false);
    $('btnTagDeleteAll').onclick = rename(true);
    $('btnTagBatchesReload').onclick = loadBatches;
    const orgSource = $('atOrgSource'), preview = $('btnOrgPreview'), execute = $('btnOrgExecute');
    orgSource?.addEventListener('change', () => {
      ++orgRequest;
      state.orgPlan = null;
      renderOrgPlan();
    });
    preview?.addEventListener('click', govAction(async () => {
      const sourceFolder = orgSource?.value || '', request = ++orgRequest;
      preview.disabled = true;
      state.orgPlan = null;
      renderOrgPlan();
      try {
        const plan = await API.organizeByWork({ sourceFolder, dryRun: true });
        if (request !== orgRequest) return;
        state.orgPlan = { ...plan, sourceFolder };
        renderOrgPlan();
      } finally { preview.disabled = false; }
    }));
    execute?.addEventListener('click', govAction(async () => {
      if (execute.disabled || !state.orgPlan) return;
      const { sourceFolder, plannedCount: count, multiWorkCount: multi, unmatchedCount: unmatched } = state.orgPlan;
      if (!window.confirm(t('admin.orgConfirm', { count, multi, unmatched }))) return;
      execute.disabled = true;
      if (preview) preview.disabled = true;
      try {
        const { moved, extraIndexed, failed, skipped } = await API.organizeByWork({ sourceFolder, dryRun: false });
        UI.toast(t('admin.orgDone', { moved, extraIndexed, failed, skipped }), failed ? 'err' : 'ok');
        state.orgPlan = null;
        renderOrgPlan();
        notifyLibraryChanged('autotag');
        await Promise.all([loadOverview(), loadVocab()]);
      } finally {
        if (preview) preview.disabled = false;
        renderOrgPlan();
      }
    }));
    renderOrgPlan();
  }
  function onQueueKeydown(event) {
    const pane = $('atPaneQueue');
    if ($('adminPanel').classList.contains('is-hidden') || pane.classList.contains('is-hidden') ||
        pane.closest?.('.is-hidden') || event.altKey || event.ctrlKey || event.metaKey ||
        /^(INPUT|TEXTAREA|SELECT)$/.test(event.target?.tagName) || event.target?.isContentEditable) return;
    const cards = $('autotagQueueList').children;
    const key = event.key;
    if (key === 'j' || key === 'ArrowDown' || key === 'k' || key === 'ArrowUp') {
      if (!cards[0]?.classList.contains('autotag-card')) return;
      event.preventDefault();
      const next = key === 'j' || key === 'ArrowDown';
      const old = state.focusIdx;
      const index = old < 0 ? (next ? 0 : cards.length - 1) : Math.max(0, Math.min(old + (next ? 1 : -1), cards.length - 1));
      cards[old]?.classList.remove('is-focused');
      state.focusIdx = index;
      cards[index].classList.add('is-focused');
      cards[index].scrollIntoView({ block: 'nearest' });
      return;
    }
    const ctrl = cardControls.find(({ card }) => card === cards[state.focusIdx]);
    if (!ctrl || !['a', 'r', 'x'].includes(key)) return;
    event.preventDefault();
    if (key === 'a') ctrl.apply();
    if (key === 'r') ctrl.reject();
    if (key === 'x') {
      ctrl.pick.checked = !ctrl.pick.checked;
      ctrl.pickChanged();
    }
  }
  function bind() {
    for (const [name, [suffix]] of Object.entries(tabs)) $('atSub' + suffix).onclick = () => switchSub(name);
    $('btnAutotagConfigToggle').onclick = () => { if (!$('autotagConfigBox').classList.toggle('is-hidden')) loadConfig(); };
    $('btnSaveAutotagConfig').onclick = saveConfig; $('btnAtQuickStart').onclick = quickStart;
    $('btnAutotagReload').onclick = () => Promise.all([loadQueue(), loadFolderStats()]);
    for (const id of ['atQuickUntagged', 'atQuickIncludeRestricted', 'atQuickMode']) {
      $(id)?.addEventListener('change', loadFolderStats);
    }
    $('atQuickFolder')?.addEventListener('change', renderFolderStats);
    $('btnAtFolderStatsToggle')?.addEventListener('click', () => {
      state.showAllFolders = !state.showAllFolders;
      renderFolderStats();
    });
    $('autotagStatusFilter').onchange = () => {
      state.queuePage = 1; state.focusIdx = -1;
      return loadQueue();
    };
    for (const id of ['autotagEngineFilter', 'autotagMinSim', 'autotagPageSize']) {
      $(id)?.addEventListener('change', () => {
        state.queuePage = 1; state.focusIdx = -1;
        renderQueue();
      });
    }
    document.addEventListener?.('keydown', onQueueKeydown);
    $('btnAutotagClear').onclick = async () => {
      try {
        const { removed = 0 } = await API.autotagClear();
        UI.toast(t('admin.autotagCleared', { removed }));
        await Promise.all([loadQueue(), loadFolderStats()]);
      } catch (err) { showMsg('', err.message); }
    };
    bindGovAndBatches();
    $('btnAutotagSelectAll').onclick = () => {
      for (const c of cardControls) {
        c.pick.checked = true;
        c.card.classList.toggle('is-picked', true);
        c.saveDraft();
      }
      updateSelectedCount();
    };
    $('btnAutotagSelectNone').onclick = () => {
      for (const c of cardControls) {
        c.pick.checked = false;
        c.card.classList.toggle('is-picked', false);
        c.saveDraft();
      }
      updateSelectedCount();
    };
    const decideAll = (action) => govAction(async () => {
      if (state.queueWriting) return;
      const entries = [];
      if (action === 'apply') {
        const targets = cardControls.filter((c) => c.pick.checked);
        if (!targets.length) {
          UI.toast(t('admin.autotagSelectCardsFirst'));
          return;
        }
        const batchRatings = selectedBatchRatings();
        for (const ctrl of targets) entries.push(ctrl.applyEntry(batchRatings));
      } else {
        const picked = cardControls.filter((c) => c.pick.checked);
        const targets = picked.length ? picked : cardControls;
        for (const { item } of targets) entries.push({ id: item.id });
        if (!entries.length || !window.confirm(t('admin.autotagRejectAllConfirm', { count: entries.length }))) return;
      }
      state.queueWriting = true;
      try {
        const res = await API.autotagDecide(action, entries);
        for (const { id } of entries) drafts.delete(id);
        lastQueueSig = '';
        if (action === 'apply') {
          for (const check of batchChecks()) check.checked = false;
        }
        showDecisionResult(res); notifyLibraryChanged('autotag');
        await Promise.all([loadQueue(), loadOverview(), loadFolderStats()]);
      } finally { state.queueWriting = false; }
    });
    $('btnAutotagApplyAll').onclick = decideAll('apply');
    $('btnAutotagRejectAll').onclick = decideAll('reject');
    window.addEventListener('i18n:changed', () => {
      updateWorkerState(state.workerOnline); renderQueue();
      syncFolderSelect(); renderFolderStats();
      if (state.orgPlan) renderOrgPlan();
      if (state.vocab.length) renderVocab();
      if (state.batches.length) renderBatches();
    });
  }
  Admin._autotag = { refreshBadge, loadQueue, loadFolderStats, syncFolderSelect, enqueueSelected, enqueueFilter, clear, load, bind, switchSub, stopPoll };
})();
