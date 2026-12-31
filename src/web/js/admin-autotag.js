(function () {
  'use strict';
  const { Admin, API, I18n, UI } = window;
  const { loadOverview, notifyLibraryChanged, switchTab } = Admin._core;
  const $ = (id) => document.getElementById(id); const t = (k, p) => I18n.t(k, p);
  const initialState = () => ({ sub: 'queue', vocab: [], govPage: 1, editingKey: '', cleanup: [], batches: [], queue: [], counts: {}, workerOnline: false, queueWriting: false });
  const state = initialState(); let pollTimer = null, queueRequest = 0;
  let cardControls = [];
  const drafts = new Map(); // taskId -> { text: string, ratings: Set<string>, picked: boolean }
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
  async function loadConfig() {
    try {
      const cfg = await API.autotagConfig(); $('cfgWd14Url').value = cfg.wd14Url || '';
      const status = (set) => t(set ? 'admin.autotagConfigured' : 'admin.autotagNotConfigured');
      $('autotagConfigHint').textContent = t('admin.autotagConfigStatus', { saucenao: status(cfg.hasSaucenaoKey), pixiv: status(cfg.hasPixivCookie) });
    } catch (err) { showMsg('', err.message); }
  }
  async function saveConfig() {
    try {
      await API.saveAutotagConfig({ saucenaoApiKey: $('cfgSaucenaoKey').value.trim(), pixivCookie: $('cfgPixivCookie').value.trim(), wd14Url: $('cfgWd14Url').value.trim() });
      $('cfgSaucenaoKey').value = $('cfgPixivCookie').value = ''; await loadConfig();
    } catch (err) { showMsg('', err.message); }
  }
  async function quickStart() {
    const folder = $('atQuickFolder').value, onlyUntagged = $('atQuickUntagged').checked;
    const inc = $('atQuickIncludeRestricted').checked, limit = Number($('atQuickLimit').value || 20);
    try {
      const { queued, skipped } = await API.autotagEnqueue({ folder, onlyUntagged, limit, skipHidden: !inc, skipRating: !inc });
      UI.toast(t('admin.autotagEnqueued', { queued, skipped }));
      if (queued) { $('autotagStatusFilter').value = 'all'; await loadQueue(); }
    } catch (err) { showMsg('', err.message); }
  }
  async function enqueueSelected(ids) {
    try {
      const { queued, skipped } = await API.autotagEnqueue(ids, { skipHidden: false, skipRating: false });
      UI.toast(t('admin.autotagEnqueued', { queued, skipped }));
      switchTab('autotag'); switchSub('queue');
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
    } catch (err) { if (!silent && request === queueRequest) showMsg('', err.message); }
  }
  function clear() {
    stopPoll(); ++queueRequest; Object.assign(state, initialState()); showMsg();
    drafts.clear();
    lastQueueSig = '';
    cardControls = [];
    for (const check of batchChecks()) check.checked = false;
    updateSelectedCount();
  }
  function load() {
    if (state.sub === 'queue') return loadQueue();
    tabs[state.sub][1](); return refreshBadge();
  }
  function renderQueue() {
    const taskIds = new Set(state.queue.map((item) => item.id));
    for (const id of drafts.keys()) if (!taskIds.has(id)) drafts.delete(id);
    cardControls = [];
    const list = $('autotagQueueList');
    list.replaceChildren();
    if (!state.queue.length) list.append(el('p', 'muted', t('admin.autotagQueueEmpty')));
    const link = (label, url) => {
      const anchor = el('a', '', label);
      anchor.href = url; anchor.target = '_blank'; anchor.rel = 'noopener noreferrer';
      return anchor;
    };
    for (const item of state.queue) {
      const { image, status, engine, similarity, sourceUrl, suggestedVocab = [] } = item;
      const card = el('div', 'autotag-card glass'), body = el('div', 'autotag-body');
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
        const checks = ['R18', 'AI', 'Coser'].map((rating) => {
          const isRec = recommended.has(rating);
          const label = el('label', isRec ? 'is-recommended' : '');
          const check = el('input');
          check.type = 'checkbox'; check.value = rating;
          check.checked = draft ? draft.ratings.has(rating) : isRec;
          label.append(check, rating); ratings.append(label);
          return check;
        });
        const saveDraft = () => drafts.set(item.id, {
          text: input.value,
          ratings: new Set(checks.filter((c) => c.checked).map((c) => c.value)),
          picked: pick.checked,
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
        cardControls.push({ item, input, checks, pick, card, saveDraft });
        const decide = (action) => govAction(async () => {
          if (state.queueWriting) return;
          state.queueWriting = true;
          try {
            const entries = action === 'apply' ? [{ id: item.id, addTags: UI.parseTags(input.value),
              ratingTags: checks.filter((check) => check.checked).map((check) => check.value), vocabUpserts: suggestedVocab || [] }] : [{ id: item.id }];
            await API.autotagDecide(action, entries);
            drafts.delete(item.id);
            lastQueueSig = '';
            showMsg(t('admin.saved')); notifyLibraryChanged('autotag'); await Promise.all([loadQueue(), loadOverview()]);
          } finally { state.queueWriting = false; }
        });
        const actions = el('div', 'autotag-actions');
        actions.append(btn('admin.autotagApply', decide('apply'), 'btn-primary'),
          btn('admin.autotagReject', decide('reject'), 'btn-danger'));
        body.append(input, ratings, actions);
      }
      if (status === 'failed') {
        const actions = el('div', 'autotag-actions');
        if (image) {
          actions.append(btn('admin.autotagRetry', govAction(async () => {
            await API.autotagEnqueue([image.id], { skipHidden: false, skipRating: false });
            await loadQueue();
          }), 'btn-primary'));
        }
        actions.append(btn('admin.autotagDismiss', govAction(async () => {
          await API.autotagClear({ taskIds: [item.id] });
          await loadQueue();
        }), 'btn-danger'));
        body.append(actions);
      }
      card.append(body); list.append(card);
    }
    updateSelectedCount();
  }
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
      categorySelect.setAttribute('aria-label', t('admin.tagGovCategoryLabel'));
      for (const value of ['work', 'character', 'meta', 'rating']) {
        const option = el('option', '', categoryText(value)); option.value = value; categorySelect.append(option);
      }
      categorySelect.value = category;
      edit.append(zh, en, categorySelect, aliases, btn('admin.tagGovSave', govAction(async () => {
        await API.saveTagVocab({ key: entry.key, zh: zh.value.trim(), en: en.value.trim(),
          category: categorySelect.value, aliases: aliases.value.split(/[,\uFF0C]/).map((value) => value.trim()).filter(Boolean) });
        state.editingKey = ''; await loadVocab(); notifyLibraryChanged('autotag');
      })), btn('admin.tagGovCancel', () => { state.editingKey = ''; renderVocab(); }));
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
  function bindGovAndBatches() {
    const filter = () => { state.govPage = 1; renderVocab(); };
    $('tagGovSearch').oninput = $('tagGovMissingOnly').onchange = filter;
    $('btnTagGovReload').onclick = loadVocab;
    $('btnTagVocabSeed').onclick = govAction(async () => {
      const { imported, total } = await API.seedTagVocab();
      UI.toast(t('admin.tagVocabSeeded', { imported, total })); await loadVocab(); notifyLibraryChanged('autotag');
    });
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
  }
  function bind() {
    for (const [name, [suffix]] of Object.entries(tabs)) $('atSub' + suffix).onclick = () => switchSub(name);
    $('btnAutotagConfigToggle').onclick = () => { if (!$('autotagConfigBox').classList.toggle('is-hidden')) loadConfig(); };
    $('btnSaveAutotagConfig').onclick = saveConfig; $('btnAtQuickStart').onclick = quickStart;
    $('autotagStatusFilter').onchange = $('btnAutotagReload').onclick = () => loadQueue();
    $('btnAutotagClear').onclick = async () => {
      try {
        const { removed = 0 } = await API.autotagClear();
        UI.toast(t('admin.autotagCleared', { removed }));
        await loadQueue();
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
        if (!targets.length) return;
        const batchRatings = selectedBatchRatings();
        for (const ctrl of targets) {
          const ratings = [...new Set([...ctrl.checks.filter((c) => c.checked).map((c) => c.value), ...batchRatings])];
          entries.push({ id: ctrl.item.id, addTags: UI.parseTags(ctrl.input.value),
            ratingTags: ratings, vocabUpserts: ctrl.item.suggestedVocab || [] });
        }
      } else {
        const picked = cardControls.filter((c) => c.pick.checked);
        const targets = picked.length ? picked : cardControls;
        for (const { item } of targets) entries.push({ id: item.id });
        if (!entries.length || !window.confirm(t('admin.autotagRejectAllConfirm', { count: entries.length }))) return;
      }
      state.queueWriting = true;
      try {
        await API.autotagDecide(action, entries);
        for (const { id } of entries) drafts.delete(id);
        lastQueueSig = '';
        if (action === 'apply') {
          for (const check of batchChecks()) check.checked = false;
        }
        showMsg(t('admin.saved')); notifyLibraryChanged('autotag'); await Promise.all([loadQueue(), loadOverview()]);
      } finally { state.queueWriting = false; }
    });
    $('btnAutotagApplyAll').onclick = decideAll('apply');
    $('btnAutotagRejectAll').onclick = decideAll('reject');
    window.addEventListener('i18n:changed', () => {
      updateWorkerState(state.workerOnline); renderQueue();
      if (state.vocab.length) renderVocab();
      if (state.batches.length) renderBatches();
    });
  }
  Admin._autotag = { refreshBadge, loadQueue, enqueueSelected, clear, load, bind, switchSub, stopPoll };
})();
