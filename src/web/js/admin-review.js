/* 管理面板审核模块：管理上传、标签建议、下架和审核权申请四类队列及裁决。 */
(function () {
  'use strict';

  const Admin = window.Admin;
  const { loadOverview, notifyLibraryChanged } = Admin._core;
  const $ = (id) => document.getElementById(id);
  const t = (key, params) => I18n.t(key, params);
  // 约束：这是服务端约定的实际目录名，切换语言时仍使用同一目录。
  const defaultUploadFolder = '新增上传';

  /** 待审队列的本地副本。任何裁决之后都必须重新拉一次，不做局部猜测。 */
  const reviewState = { uploads: [], suggestions: [], deletions: [], permissions: [], history: false, loading: false };

  function reviewRow(kind, item) {
    const row = document.createElement('div');
    row.className = 'review-row glass';
    row.dataset.id = item.id;
    row.dataset.kind = kind;
    if (item.status && item.status !== 'pending') row.classList.add('is-done');

    const pick = document.createElement('input');
    pick.type = 'checkbox';
    pick.dataset.reviewPick = '1';
    if (item.status !== 'pending') pick.disabled = true;
    row.appendChild(pick);

    const thumbSrc = kind === 'upload'
      ? (item.fileExists ? item.previewUrl : '')
      : (item.image ? item.image.thumb : '');
    if (thumbSrc) {
      const img = document.createElement('img');
      img.className = 'review-thumb';
      img.src = thumbSrc;
      img.alt = '';
      img.loading = 'lazy';
      // 点缩略图看大图：审核要看清楚内容才能判断标签对不对，新标签页最省事也不打断审核节奏
      img.title = t('admin.reviewOpenPreview');
      img.tabIndex = 0;
      img.setAttribute('role', 'link');
      const preview = () => window.open(thumbSrc, '_blank', 'noopener');
      img.addEventListener('click', preview);
      img.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); preview(); } });
      row.appendChild(img);
    } else {
      const ph = document.createElement('div');
      ph.className = 'review-thumb';
      ph.title = kind === 'upload' ? t('admin.reviewUploadFileMissing') : t('userCenter.imageRemoved');
      row.appendChild(ph);
    }

    const main = document.createElement('div');
    main.className = 'review-main';

    const meta = document.createElement('p');
    meta.className = 'review-meta';
    const submitted = { username: item.username, date: UI.fmtDate(item.createdUtc) };
    meta.textContent = kind === 'permission'
      ? t('admin.reviewPermissionMeta', {
          ...submitted,
          permissions: item.kinds.map((type) => t(type === 'upload' ? 'review.uploadPermission' : 'review.tagPermission')).join(t('common.listSeparator')),
        }) + (item.userExists === false ? ` · ${t('admin.reviewUserMissing')}` : '')
      : kind === 'deletion'
      ? t('admin.reviewDeletionMeta', { ...submitted, name: item.image?.name || t('userCenter.imageRemoved') })
      : kind === 'upload'
      ? t('admin.reviewUploadMeta', { ...submitted, fileName: item.fileName, width: item.width, height: item.height, size: UI.fmtSize(item.size) })
        + (item.status === 'approved' ? ` · ${t('admin.reviewApprovedIntoFolder', { folder: item.targetFolder })}` : '')
        + (item.status === 'rejected' ? ` · ${reviewRejectedText(item.rejectReason)}` : '')
      : (item.image
          ? t('admin.reviewSuggestionMeta', { ...submitted, name: item.image.name, folder: item.image.folder })
            + (item.alreadyPresent && item.alreadyPresent.length ? ` · ${t('admin.reviewExistingTags', { tags: item.alreadyPresent.join(t('common.listSeparator')) })}` : '')
          : t('admin.reviewImageMissing', { id: item.imageId }));
    main.appendChild(meta);

    if (kind === 'deletion' || kind === 'permission') {
      const reason = document.createElement('p');
      reason.className = 'review-meta';
      reason.textContent = t('admin.reviewApplicationReason', { reason: item.reason });
      main.appendChild(reason);
    }

    if (kind === 'suggestion' && item.image) {
      const cur = document.createElement('p');
      cur.className = 'review-meta';
      cur.textContent = t('admin.reviewCurrentTags', { tags: (item.image.tags || []).join(t('common.listSeparator')) });
      main.appendChild(cur);
    }

    if (item.status === 'rejected' && item.rejectReason) {
      const reason = document.createElement('p');
      reason.className = 'review-meta submission-reason';
      reason.textContent = t('userCenter.rejectionReason', { reason: item.rejectReason });
      main.appendChild(reason);
    }

    const tagsWrap = document.createElement('div');
    tagsWrap.className = 'review-tags';
    const tagsInput = document.createElement('input');
    tagsInput.type = 'text';
    tagsInput.dataset.reviewTags = '1';
    tagsInput.value = (item.tags || []).join(', ');
    tagsInput.placeholder = t('admin.reviewFinalTagsPlaceholder');
    tagsInput.disabled = item.status !== 'pending';
    tagsWrap.appendChild(tagsInput);
    if (kind !== 'deletion' && kind !== 'permission') main.appendChild(tagsWrap);

    // 改完标签直接回车＝通过这一条。审核的实际动作大多是「看一眼、顺手改个标签、通过」，
    // 让手不用离开键盘。拒绝不绑快捷键：它必须写理由，绑了反而容易误触。
    if (item.status === 'pending' && kind !== 'deletion' && kind !== 'permission') {
      tagsInput.addEventListener('keydown', (event) => {
        if (event.key !== 'Enter') return;
        event.preventDefault();
        reviewAct(kind, 'approve', [row]);
      });
    }

    if (item.status === 'pending') {
      const actions = document.createElement('div');
      actions.className = 'review-actions';
      const ok = document.createElement('button');
      ok.className = 'btn btn-sm btn-primary';
      ok.textContent = kind === 'upload' ? t('admin.reviewApproveUpload') : kind === 'deletion' ? t('admin.reviewApproveDeletion')
        : kind === 'permission' ? t('admin.reviewGrantPermission') : t('admin.reviewAcceptTags');
      if ((kind === 'deletion' && item.gone) || (kind === 'permission' && item.userExists === false)) ok.disabled = true;
      ok.addEventListener('click', () => reviewAct(kind, 'approve', [row]));
      const no = document.createElement('button');
      no.className = 'btn btn-sm btn-danger';
      no.textContent = t('review.rejectBtn');
      no.addEventListener('click', () => reviewAct(kind, 'reject', [row]));
      actions.appendChild(ok);
      actions.appendChild(no);
      main.appendChild(actions);
    }

    if (kind === 'permission' && item.status === 'approved' && item.currentPermissions?.length) {
      const revoke = document.createElement('button');
      revoke.type = 'button'; revoke.className = 'btn btn-sm btn-danger';
      revoke.textContent = t('admin.reviewRevokePermissions');
      revoke.addEventListener('click', async () => {
        if (!window.confirm(t('admin.reviewConfirmRevoke', { username: item.username }))) return;
        try {
          await API.setReviewPermissions(item.userId, []);
          UI.toast(t('admin.reviewRevokeSuccess'), 'ok');
          await loadReview();
        } catch (err) { UI.toast(err.message || t('admin.reviewRevokeFailed'), 'err'); }
      });
      main.appendChild(revoke);
    }

    row.appendChild(main);
    return row;
  }

  function renderReview() {
    const uploadsHost = $('reviewUploads');
    const sugHost = $('reviewSuggestions');
    const delHost = $('reviewDeletions');
    const permHost = $('reviewPermissions');
    if (!uploadsHost || !sugHost || !delHost || !permHost) return;

    uploadsHost.textContent = '';
    sugHost.textContent = '';
    delHost.textContent = '';
    permHost.textContent = '';

    const rows = reviewState.uploads;
    if (!rows.length) {
      const p = document.createElement('p');
      p.className = 'review-empty';
      p.textContent = reviewState.history ? t('admin.reviewNoRecords') : t('admin.reviewNoUploads');
      uploadsHost.appendChild(p);
    } else {
      rows.forEach((u) => uploadsHost.appendChild(reviewRow('upload', u)));
    }

    const sugs = reviewState.suggestions;
    if (!sugs.length) {
      const p = document.createElement('p');
      p.className = 'review-empty';
      p.textContent = reviewState.history ? t('admin.reviewNoRecords') : t('admin.reviewNoSuggestions');
      sugHost.appendChild(p);
    } else {
      sugs.forEach((s) => sugHost.appendChild(reviewRow('suggestion', s)));
    }

    if (!reviewState.deletions.length) {
      const p = document.createElement('p');
      p.className = 'review-empty';
      p.textContent = reviewState.history ? t('admin.reviewNoRecords') : t('admin.reviewNoDeletions');
      delHost.appendChild(p);
    } else reviewState.deletions.forEach((d) => delHost.appendChild(reviewRow('deletion', d)));

    if (!reviewState.permissions.length) permHost.textContent = t('admin.reviewNoPermissions');
    else reviewState.permissions.forEach((p) => permHost.appendChild(reviewRow('permission', p)));

    renderReviewCounts();
  }

  /**
   * 只更新计数：总摘要、四个分组的数字、页签角标。
   *
   * 单独成一件事，是因为「处理完一条就地标记」这条路径不能调用 renderReview ——
   * 那会重建整张列表，把使用者还没提交的那几行标签输入一起清掉。
   */
  function renderReviewCounts() {
    const pendingOf = (list) => list.filter((x) => x.status === 'pending').length;
    const u = pendingOf(reviewState.uploads);
    const s = pendingOf(reviewState.suggestions);
    const d = pendingOf(reviewState.deletions);
    const p = pendingOf(reviewState.permissions);

    const set = (id, n) => { const el = $(id); if (el) el.textContent = String(n); };
    set('reviewUploadsCount', u);
    set('reviewSuggestionsCount', s);
    set('reviewDeletionsCount', d);
    set('reviewPermissionsCount', p);

    const summary = $('reviewSummary');
    if (summary) {
      const pending = t('admin.reviewPendingSummary', { uploads: u, suggestions: s, deletions: d, permissions: p });
      summary.textContent = reviewState.history ? t('admin.reviewSummaryWithHistory', {
        pending,
        total: reviewState.uploads.length + reviewState.suggestions.length + reviewState.deletions.length + reviewState.permissions.length,
      }) : pending;
    }
    renderReviewBadge(u + s + d + p);
  }

  function renderReviewBadge(count) {
    const badge = $('reviewBadge');
    if (!badge) return;
    badge.textContent = String(count);
    badge.classList.toggle('is-hidden', !count);
  }

  /**
   * 队列加载的世代号。`reviewState.loading` 只挡得住「同时发两个请求」，挡不住这个竞态：
   * 一次刷新已经在路上（比如刚点进审核页签），使用者此时裁决了一条，那份**旧**响应随后落地，
   * 把刚处理好的行又画回成待审、并抹掉就地标记。实测就是这样：接口确认标签已入库、角标也减了，
   * 界面上那一行却还是「采纳标签 / 拒绝」两个按钮。
   * 规则：任何裁决都让在途的响应作废（序号对不上就丢掉），界面上以使用者刚做的操作为准；
   * 要收敛到服务端事实时，由使用者自己点「刷新队列」。
   */
  let reviewSeq = 0;

  async function loadReview() {
    if (reviewState.loading) return;
    reviewState.loading = true;
    const seq = (reviewSeq += 1);
    try {
      const data = await API.review(reviewState.history);
      if (seq !== reviewSeq) return;   // 期间发生过裁决：这份快照已经过期，不能拿它重画
      reviewState.uploads = data.uploads || [];
      reviewState.suggestions = data.suggestions || [];
      reviewState.deletions = data.deletions || [];
      reviewState.permissions = data.permissions || [];
      renderReviewBadge((data.pendingUploads || 0) + (data.pendingSuggestions || 0) + (data.pendingDeletions || 0) + (data.pendingPermissions || 0));
      renderReview();
    } catch (err) {
      if (seq !== reviewSeq) return;
      const box = $('reviewError');
      if (box) box.textContent = err.message || t('admin.reviewLoadFailed');
    } finally {
      reviewState.loading = false;
    }
  }

  /** 批量裁决：给了 rows 就只处理这些，没给就处理当前列表里所有待审项。 */
  async function reviewAct(kind, action, rows, batchReason) {
    const host = kind === 'upload' ? 'reviewUploads' : kind === 'deletion' ? 'reviewDeletions'
      : kind === 'permission' ? 'reviewPermissions' : 'reviewSuggestions';
    const list = rows || Array.from(document.querySelectorAll(`#${host} .review-row`))
      .filter((r) => !r.classList.contains('is-done'));
    if (!list.length) return 0;

    const errBox = $('reviewError');
    const okBox = $('reviewOk');
    if (errBox) errBox.textContent = '';
    if (okBox) okBox.textContent = '';

    const folderInput = $('reviewFolder');
    const reasonInput = $('reviewRejectReason');

    // 拒绝是给投稿者看的结论，没有理由的一句「拒绝」等于没说：先要求填理由，再二次确认。
    // 顺序不能反 —— 先确认再发现没填理由，等于让使用者确认了一次又要重来。
    let rejectReason = '';
    if (action === 'reject') {
      rejectReason = batchReason ?? (reasonInput ? reasonInput.value.trim() : '');
      if (!rejectReason) {
        if (errBox) errBox.textContent = t('admin.reviewRejectReasonRequired');
        if (reasonInput) reasonInput.focus();
        return 0;
      }
      if (!window.confirm(t('admin.reviewConfirmReject', { count: list.length, reason: rejectReason }))) return 0;
    }
    if (kind === 'deletion' && action === 'approve' && !window.confirm(t('admin.reviewConfirmMoveToTrash', { count: list.length }))) return 0;

    const pickTags = (row) => {
      const input = row.querySelector('input[data-review-tags]');
      return UI.parseTags(input ? input.value : '', { splitSpace: true });
    };

    // 决定开始动了：在途的队列快照一律作废，否则它落地后会把这次裁决的结果盖回去
    reviewSeq += 1;

    // 逐条发：每条可以有各自的标签与目标目录，批量只是把同样的动作重复一遍。
    // 逐条也能让「某一条失败」不影响其它条（服务端按条返回错误）。
    let done = 0;
    const succeeded = [];
    const problems = [];
    for (const row of list) {
      const tags = pickTags(row);
      try {
        if (kind === 'upload') {
          const folder = (folderInput && folderInput.value.trim()) || defaultUploadFolder;
          const res = await API.reviewUploads(action, [{ id: row.dataset.id, tags }], folder, rejectReason);
          if (res.errors && res.errors.length) problems.push(res.errors[0].error || t('common.failed'));
          else { done += 1; succeeded.push(row); }
        } else if (kind === 'permission') {
          await API.reviewPermissionDecision(action, row.dataset.id, rejectReason);
          done += 1; succeeded.push(row);
        } else if (kind === 'deletion') {
          const res = await API.reviewDeletions(action, [row.dataset.id], rejectReason);
          if (res.errors && res.errors.length) problems.push(res.errors[0].error || t('common.failed'));
          else { done += 1; succeeded.push(row); }
        } else {
          const res = await API.reviewSuggestions(action, [{ id: row.dataset.id, tags }], rejectReason);
          if (res.errors && res.errors.length) problems.push(res.errors[0].error || t('common.failed'));
          else { done += 1; succeeded.push(row); }
        }
      } catch (err) {
        problems.push(err.message || t('common.requestFailed'));
      }
    }

    if (problems.length && errBox) errBox.textContent = problems.join(' · ');
    if (done && okBox) okBox.textContent = t(action === 'approve' ? 'admin.reviewApprovedCount' : 'admin.reviewRejectedCount', { count: done });
    if (action === 'reject' && done && reasonInput && batchReason === undefined) reasonInput.value = '';

    // 就地标记处理过的行，不整表重渲染：使用者常常一次改好几行的标签，
    // 重渲染会把还没提交的那几行输入一起清掉（站长反馈过这个）。
    for (const row of succeeded) {
      markReviewRowDone(row, kind, action, rejectReason, folderInput);
      const item = (reviewState[`${kind}s`] || []).find((x) => x.id === row.dataset.id);
      if (item) item.status = action === 'approve' ? 'approved' : 'rejected';
    }
    renderReviewCounts();

    // 概览的计数会变（入库、加标签），但它不碰审核列表，所以只刷它这一块
    await loadOverview();
    if (action === 'approve' && kind !== 'permission') notifyLibraryChanged(kind === 'upload' ? 'review-upload' : kind === 'deletion' ? 'review-delete' : 'review-tags');
    return done;
  }

  function reviewRejectedText(reason) {
    return reason ? t('admin.reviewRejectedWithReason', { reason }) : t('userCenter.statusRejected');
  }

  /** 把一行就地标成已处理：禁用输入、把按钮换成结果文字。不重建整行，避免清掉别处的输入。 */
  function markReviewRowDone(row, kind, action, reason, folderInput) {
    row.classList.add('is-done');
    const pick = row.querySelector('input[data-review-pick]');
    if (pick) { pick.checked = false; pick.disabled = true; }
    const tags = row.querySelector('input[data-review-tags]');
    if (tags) tags.disabled = true;
    const actions = row.querySelector('.review-actions');
    if (actions) {
      const result = document.createElement('p');
      result.className = 'review-meta ' + (action === 'approve' ? 'review-result-ok' : 'submission-reason');
      result.textContent = action === 'approve'
        ? (kind === 'upload' ? t('admin.reviewApprovedIntoFolder', { folder: (folderInput && folderInput.value.trim()) || defaultUploadFolder }) : t('userCenter.statusApproved'))
        : reviewRejectedText(reason);
      actions.replaceWith(result);
    }
  }

  function bindReview() {
    const reload = $('reviewReload');
    if (reload) reload.addEventListener('click', () => loadReview());

    const history = $('reviewHistory');
    if (history) history.addEventListener('change', () => {
      reviewState.history = history.checked;
      loadReview();
    });

    // 每个分组一个「全选待审 / 取消选择」，省得一条条点复选框
    for (const [btnId, hostId] of [['reviewUploadsSelect', 'reviewUploads'], ['reviewSuggestionsSelect', 'reviewSuggestions'],
      ['reviewDeletionsSelect', 'reviewDeletions'], ['reviewPermissionsSelect', 'reviewPermissions']]) {
      const btn = $(btnId);
      if (!btn) continue;
      btn.addEventListener('click', () => {
        const boxes = Array.from(document.querySelectorAll(`#${hostId} .review-row`))
          .map((r) => r.querySelector('input[data-review-pick]'))
          .filter((b) => b && !b.disabled);
        const selectAll = boxes.some((b) => !b.checked);
        boxes.forEach((b) => { b.checked = selectAll; });
        btn.textContent = selectAll ? t('admin.imagesClearSelection') : t('admin.reviewSelectAll');
      });
    }
    // 手动改过勾选之后，把按钮文案拉回与当前状态一致
    document.addEventListener('change', (event) => {
      const box = event.target;
      if (!box || !box.dataset || box.dataset.reviewPick !== '1') return;
      const host = box.closest('.review-list');
      const map = { reviewUploads: 'reviewUploadsSelect', reviewSuggestions: 'reviewSuggestionsSelect', reviewDeletions: 'reviewDeletionsSelect', reviewPermissions: 'reviewPermissionsSelect' };
      const btn = host && map[host.id] ? $(map[host.id]) : null;
      if (!btn) return;
      const boxes = Array.from(host.querySelectorAll('input[data-review-pick]')).filter((b) => !b.disabled);
      btn.textContent = boxes.length && boxes.every((b) => b.checked) ? t('admin.imagesClearSelection') : t('admin.reviewSelectAll');
    });

    const approveAll = $('reviewApproveAll');
    if (approveAll) approveAll.addEventListener('click', async () => {
      const picked = pickedReviewRows();
      const anyPicked = Object.values(picked).some((rows) => rows.length > 0);
      for (const [kind, rows] of Object.entries(picked)) {
        if (anyPicked && !rows.length) continue;
        await reviewAct(kind, 'approve', rows.length ? rows : null);
      }
    });

    const rejectAll = $('reviewRejectAll');
    if (rejectAll) rejectAll.addEventListener('click', async () => {
      const reasonInput = $('reviewRejectReason');
      const reason = reasonInput ? reasonInput.value.trim() : '';
      const picked = pickedReviewRows();
      const anyPicked = Object.values(picked).some((rows) => rows.length > 0);
      let rejected = 0;
      for (const [kind, rows] of Object.entries(picked)) {
        if (anyPicked && !rows.length) continue;
        rejected += await reviewAct(kind, 'reject', rows.length ? rows : null, reason);
      }
      if (rejected && reasonInput && reasonInput.value.trim() === reason) reasonInput.value = '';
    });
  }

  /** 勾选了的行；全页一条都没勾时才由调用方退化为「处理全部待审」，否则仅处理已勾分类。 */
  function pickedReviewRows() {
    const pick = (hostId) => Array.from(document.querySelectorAll(`#${hostId} .review-row`))
      .filter((r) => {
        const box = r.querySelector('input[data-review-pick]');
        return box && box.checked && !box.disabled;
      });
    return {
      upload: pick('reviewUploads'),
      suggestion: pick('reviewSuggestions'),
      deletion: pick('reviewDeletions'),
      permission: pick('reviewPermissions'),
    };
  }

  /** 管理面板核心负责绑定、加载队列和清除会话中的队列副本。 */
  Admin._review = {
    bind: bindReview,
    load: loadReview,
    clear() {
      reviewState.uploads = [];
      reviewState.suggestions = [];
      reviewState.deletions = [];
      reviewState.permissions = [];
    },
  };
})();
