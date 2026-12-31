/* 用户投稿：给随机图提标签建议、上传图片。两者都要管理员审核后才生效，
   所以提交成功只是「进队列」，界面必须明确说出这一点，不能让人以为已经改好了。

   拿到审核权并且确认过规范的用户走另一条路（`/api/user/image-tags` 与 `/api/user/direct-upload`）：
   改标签、传图片都立刻生效、不进队列。两条路的入口是同一个按钮，按 `Auth.canReview(kind)`
   决定提交到哪一条，因此文案必须跟着切 —— 否则用户看到的是「等审核」，实际却已经生效了。 */
(function () {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const t = (key, params) => I18n.t(key, params);
  const toast = (m, k) => UI.toast(m, k);

  let pendingImageId = null;
  let pendingDeleteId = null;
  /** 直接编辑 tag 时，这张图打开弹层那一刻的标签；提交时用它算出增删量。 */
  let directTagPrevious = [];

  function requireUser(reason) {
    if (window.Auth && Auth.authenticated) return true;
    const hint = Auth && Auth.isAdmin
      ? t('userCenter.adminOnlyHint')
      : reason;
    if (window.Auth) Auth.requireLogin(hint, null);
    return false;
  }

  /** 是不是「能直接用」的那一档：已授权 + 已确认规范。判据在服务端，这里读会话里的投影。 */
  function canDirect(kind) { return !!(window.Auth && Auth.canReview && Auth.canReview(kind)); }

  // ------------------------------------------------------------ 直接编辑 tag

  function openDirectTag(imageId, imageName, currentTags) {
    if (!requireUser(t('contribute.loginRequiredTag'))) return;
    pendingImageId = imageId;
    directTagPrevious = Array.isArray(currentTags) ? currentTags.slice() : [];
    $('directTagImage').textContent = imageName || imageId;
    $('directTagInput').value = directTagPrevious.join(', ');
    $('directTagHint').textContent = '';
    $('directTagRules').textContent = t('contribute.editRatingHint');
    $('directTagModal').classList.remove('is-hidden');
    UI.syncModalScroll();
    $('directTagInput').focus();
  }

  function closeDirectTag() {
    $('directTagModal').classList.add('is-hidden');
    UI.syncModalScroll();
    pendingImageId = null;
    directTagPrevious = [];
  }

  async function submitDirectTag() {
    if (!pendingImageId) { closeDirectTag(); return; }
    const tags = UI.parseTags($('directTagInput').value);
    const lower = (s) => s.toLowerCase();
    // 与灯箱里管理员的编辑 tag 同一套算法：界面上给的是最终标签，提交的是增删量
    const add = tags.filter((tag) => !directTagPrevious.some((old) => lower(old) === lower(tag)));
    const remove = directTagPrevious.filter((old) => !tags.some((tag) => lower(tag) === lower(old)));
    if (!add.length && !remove.length) { closeDirectTag(); return; }

    const btn = $('directTagSubmit');
    btn.disabled = true;
    try {
      const res = await API.directTags(pendingImageId, add, remove);
      closeDirectTag();
      toast(t(res.changed ? 'contribute.editSuccess' : 'contribute.editUnchanged'), 'ok');
      document.dispatchEvent(new CustomEvent('library:changed', { detail: { reason: 'direct-tag' } }));
    } catch (err) {
      $('directTagHint').textContent = err.message || t('contribute.editFailed');
      toast(err.message || t('contribute.editFailed'), 'err');
    } finally { btn.disabled = false; }
  }

  // ------------------------------------------------------------ 标签建议

  function openTagSuggest(imageId, imageName) {
    if (!requireUser(t('contribute.loginRequiredSuggest'))) return;
    pendingImageId = imageId;
    const nameEl = $('tagSuggestImage');
    if (nameEl) nameEl.textContent = imageName || imageId;
    const input = $('tagSuggestInput');
    if (input) input.value = '';
    const note = $('tagSuggestNote');
    if (note) note.value = '';
    const modal = $('tagSuggestModal');
    if (modal) modal.classList.remove('is-hidden');
    UI.syncModalScroll();
    if (input) input.focus();
  }

  /** 建议 / 直接改 两个入口的合流：拿到 tag 审核权就走直接那条路。 */
  function openTagEdit(imageId, imageName, currentTags) {
    if (canDirect('tag')) openDirectTag(imageId, imageName, currentTags);
    else openTagSuggest(imageId, imageName);
  }

  function closeTagSuggest() {
    const modal = $('tagSuggestModal');
    if (modal) modal.classList.add('is-hidden');
    UI.syncModalScroll();
    pendingImageId = null;
  }

  async function submitTagSuggest() {
    const tags = UI.parseTags($('tagSuggestInput')?.value, { splitSpace: true, max: 10 });
    if (tags.length === 0) { toast(t('contribute.tagsRequired'), 'err'); return; }
    if (!pendingImageId) { closeTagSuggest(); return; }

    const btn = $('tagSuggestSubmit');
    if (btn) btn.disabled = true;
    try {
      await API.suggestTags(pendingImageId, tags, $('tagSuggestNote') ? $('tagSuggestNote').value : '');
      closeTagSuggest();
      // 说清楚「已进队列」而不是「已生效」：审核通过前这张图的标签不会变
      toast(t('contribute.suggestPending'), 'ok');
      document.dispatchEvent(new CustomEvent('submission:changed', { detail: { kind: 'tag-suggestion' } }));
    } catch (err) {
      toast(err.message || t('contribute.suggestFailed'), 'err');
    } finally {
      if (btn) btn.disabled = false;
    }
  }

  function openDeleteSuggest(imageId, imageName) {
    if (!requireUser(t('contribute.loginRequiredDelete'))) return;
    pendingDeleteId = imageId;
    $('deleteSuggestImage').textContent = imageName || imageId;
    $('deleteSuggestReason').value = '';
    $('deleteSuggestModal').classList.remove('is-hidden');
    UI.syncModalScroll();
    $('deleteSuggestReason').focus();
  }

  function closeDeleteSuggest() {
    $('deleteSuggestModal').classList.add('is-hidden');
    UI.syncModalScroll();
    pendingDeleteId = null;
  }

  async function submitDeleteSuggest() {
    const reason = $('deleteSuggestReason').value.trim();
    if (reason.length < 5) { toast(t('contribute.reportReasonMin', { min: 5 }), 'err'); return; }
    const btn = $('deleteSuggestSubmit');
    btn.disabled = true;
    try {
      await API.suggestDeletion(pendingDeleteId, reason);
      closeDeleteSuggest();
      toast(t('contribute.reportPending'), 'ok');
      document.dispatchEvent(new CustomEvent('submission:changed', { detail: { kind: 'delete-suggestion' } }));
    } catch (err) { toast(err.message || t('contribute.reportFailed'), 'err'); }
    finally { btn.disabled = false; }
  }

  // ------------------------------------------------------------ 上传图片

  /** 弹层按身份切一次文案与文件夹输入框：有上传审核权的人直接入库，没有的人进待审队列。 */
  function syncUploadMode() {
    const direct = canDirect('upload');
    $('uploadFolderField')?.classList.toggle('is-hidden', !direct);
    const intro = $('uploadIntro');
    if (intro) {
      intro.textContent = t(direct ? 'contribute.directUploadHint' : 'contribute.uploadReviewHint');
    }
    const submit = $('uploadSubmit');
    if (submit) submit.textContent = t(direct ? 'contribute.directUploadBtn' : 'contribute.uploadBtn');
    return direct;
  }

  function openUpload() {
    if (!requireUser(t('contribute.loginRequiredUpload'))) return;
    const file = $('uploadFile');
    if (file) file.value = '';
    if ($('uploadTags')) $('uploadTags').value = '';
    if ($('uploadFolder')) $('uploadFolder').value = '';
    if ($('uploadHint')) $('uploadHint').textContent = '';
    syncUploadMode();
    const modal = $('uploadModal');
    if (modal) modal.classList.remove('is-hidden');
    UI.syncModalScroll();
  }

  function closeUpload() {
    const modal = $('uploadModal');
    if (modal) modal.classList.add('is-hidden');
    UI.syncModalScroll();
  }

  async function submitUpload() {
    const input = $('uploadFile');
    const file = input && input.files && input.files[0];
    if (!file) { toast(t('contribute.uploadFileRequired'), 'err'); return; }

    // 超限的文件在开始上传之前就拒绝。服务端仍会独立判一次（它是唯一判定处），这里提前拦
    // 只为了一件事：否则用户要传完几十兆、等到连接被服务端提前关掉，才看到一句「上传失败」。
    const limit = App.settings && App.settings.maxUploadBytes;
    if (limit && file.size > limit) {
      toast(t('contribute.uploadTooLarge', {
        limit: Math.round(limit / 1024 / 1024),
        size: (file.size / 1024 / 1024).toFixed(1),
      }), 'err');
      return;
    }

    const tags = UI.parseTags($('uploadTags')?.value, { splitSpace: true, max: 10 });
    if (tags.length === 0) { toast(t('contribute.tagsRequired'), 'err'); return; }

    const direct = canDirect('upload');
    const btn = $('uploadSubmit');
    const hint = $('uploadHint');
    if (btn) btn.disabled = true;
    if (hint) hint.textContent = t('common.uploading');
    try {
      const res = direct
        ? await API.directUploadImage(file, tags, $('uploadFolder') ? $('uploadFolder').value : '')
        : await API.uploadImage(file, tags);
      if (direct) {
        if (hint) hint.textContent = t('contribute.directUploadResult', { name: res.image.fileName, folder: res.image.folder });
        closeUpload();
        toast(t('contribute.directUploadSuccess'), 'ok');
        document.dispatchEvent(new CustomEvent('library:changed', { detail: { reason: 'direct-upload' } }));
      } else {
        // 图片名用图片自带的：把服务端最终用的名字回显出来，用户才知道传上去叫什么
        if (hint) hint.textContent = t('contribute.uploadResult', { name: res.upload ? res.upload.fileName : file.name });
        closeUpload();
        toast(t('contribute.uploadPending'), 'ok');
      }
      document.dispatchEvent(new CustomEvent('submission:changed', { detail: { kind: 'upload' } }));
    } catch (err) {
      if (hint) hint.textContent = '';
      toast(err.message || t('contribute.uploadFailed'), 'err');
    } finally {
      if (btn) btn.disabled = false;
    }
  }

  document.addEventListener('DOMContentLoaded', () => {
    for (const id of ['tagSuggestInput', 'directTagInput', 'uploadTags']) {
      const input = $(id);
      if (input) UI.bindTagAutocomplete(input, { splitSpace: id !== 'directTagInput' });
    }

    const tagHint = $('tagSuggestHint');
    if (tagHint) tagHint.textContent = t('contribute.tagExamples');
    const upHint = $('uploadTagHint');
    if (upHint) upHint.textContent = t('contribute.tagExamples');

    const suggestBtn = $('btnTagSuggest');
    if (suggestBtn) {
      suggestBtn.addEventListener('click', () => {
        const hero = window.App && App.hero;
        if (!hero) { toast(t('hero.noImage'), 'err'); return; }
        openTagSuggest(hero.id, hero.name);
      });
    }

    // 主图区的「编辑 tag」：只有拿到 tag 审核权（并确认过规范）时才显示。
    // 它和「建议 tag」打的是两个端点，语义差一整道审核，所以宁可两个按钮并存、按身份显示一个。
    $('btnDirectTag')?.addEventListener('click', () => {
      const hero = window.App && App.hero;
      if (!hero) { toast(t('hero.noImage'), 'err'); return; }
      openDirectTag(hero.id, hero.name, hero.tags || []);
    });

    const upBtn = $('btnUserUpload');
    if (upBtn) upBtn.addEventListener('click', () => {
      if (window.App && App.closeNavDrawer) App.closeNavDrawer();
      openUpload();
    });
    $('btnDeleteSuggest')?.addEventListener('click', () => {
      const hero = window.App && App.hero;
      if (hero) openDeleteSuggest(hero.id, hero.name);
    });

    const el = (id, fn) => { const n = $(id); if (n) n.addEventListener('click', fn); };
    el('tagSuggestCancel', closeTagSuggest);
    el('tagSuggestClose', closeTagSuggest);
    el('tagSuggestBackdrop', closeTagSuggest);
    el('tagSuggestSubmit', submitTagSuggest);
    el('directTagCancel', closeDirectTag);
    el('directTagClose', closeDirectTag);
    el('directTagBackdrop', closeDirectTag);
    el('directTagSubmit', submitDirectTag);
    el('deleteSuggestCancel', closeDeleteSuggest);
    el('deleteSuggestClose', closeDeleteSuggest);
    el('deleteSuggestBackdrop', closeDeleteSuggest);
    el('deleteSuggestSubmit', submitDeleteSuggest);
    el('uploadCancel', closeUpload);
    el('uploadClose', closeUpload);
    el('uploadBackdrop', closeUpload);
    el('uploadSubmit', submitUpload);

    // 随机图换了之后，标签建议针对的是新的那张：弹层开着就跟着换目标，避免「看着 A 提交到 B」
    document.addEventListener('hero:changed', (e) => {
      const modal = $('tagSuggestModal');
      if (!modal || modal.classList.contains('is-hidden')) return;
      if (e.detail && e.detail.id) {
        pendingImageId = e.detail.id;
        const nameEl = $('tagSuggestImage');
        if (nameEl) nameEl.textContent = e.detail.name || e.detail.id;
      }
    });

    // 身份变化时上传弹层的文案与文件夹输入框要跟着切；弹层开着的时候也要切，不然会留旧的
    document.addEventListener('user:changed', () => {
      if ($('uploadModal') && !$('uploadModal').classList.contains('is-hidden')) syncUploadMode();
    });
  });

  window.Contribute = {
    openTagSuggest,
    openDirectTag,
    /** 建议 / 直接改 的合流入口：按当前权限选一条路。 */
    openTagEdit,
    openDeleteSuggest,
    openUpload,
  };
})();
