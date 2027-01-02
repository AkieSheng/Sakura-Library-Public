/* 与后端通信的唯一入口。所有状态变更都带 CSRF 头，凭据统一 same-origin。 */
(function () {
  'use strict';

  const t = (key, params) => (window.I18n ? window.I18n.t(key, params) : key);
  const safeSessionGet = (k) => { try { return sessionStorage.getItem(k); } catch (_) { return null; } };
  const safeSessionSet = (k, v) => { try { sessionStorage.setItem(k, v); } catch (_) { /* ignore */ } };
  const safeSessionRemove = (k) => { try { sessionStorage.removeItem(k); } catch (_) { /* ignore */ } };

  let csrf = safeSessionGet('csrf') || '';
  let authenticated = false;

  function setCsrf(token) {
    csrf = token || '';
    if (csrf) safeSessionSet('csrf', csrf);
    else safeSessionRemove('csrf');
  }

  function looksLikeHtml(text, contentType) {
    const ct = String(contentType || '').toLowerCase();
    if (ct.includes('text/html') || ct.includes('application/xhtml')) return true;
    const trimmed = String(text || '').trim();
    if (!trimmed) return false;
    return /^(?:<!doctype|<html|<head|<body|<div|<script|<title|<!--)/i.test(trimmed) ||
      /<\/(?:html|body|div|script|head)>/i.test(trimmed);
  }

  function isCloudflareChallenge(status, contentType, payload, getHeader) {
    if (getHeader('X-Sakura-Challenge-Required') === '1') return true;
    if (status === 403 && payload && typeof payload === 'object' && payload.challengeRequired === true) return true;
    if ((status === 403 || status === 503) && String(getHeader('Cf-Mitigated') || '').toLowerCase() === 'challenge') {
      return true;
    }
    return status === 403 && !String(contentType || '').toLowerCase().includes('application/json') &&
      typeof payload === 'string' &&
      (payload.includes('challenges.cloudflare.com') || payload.includes('Just a moment') || payload.includes('_cf_chl_opt'));
  }

  function isCloudflareWafBlock(status, contentType, payload) {
    return status === 403 && !String(contentType || '').toLowerCase().includes('application/json') &&
      typeof payload === 'string' &&
      (payload.includes('blocked_why_headline') || payload.includes('cf-error-details') ||
        payload.includes('Sorry, you have been blocked') || payload.includes('Attention Required! | Cloudflare'));
  }

  function triggerChallengeReload() {
    const now = Date.now();
    const lastReload = Number(safeSessionGet('sakura_cf_reload_at') || '0');
    const winStart = Number(safeSessionGet('sakura_cf_reload_win') || '0');
    let count = Number(safeSessionGet('sakura_cf_reload_cnt') || '0');
    if (now - winStart > 60000) {
      count = 0;
      safeSessionSet('sakura_cf_reload_win', String(now));
    }
    if (now - lastReload > 10000 && count < 2) {
      safeSessionSet('sakura_cf_reload_at', String(now));
      safeSessionSet('sakura_cf_reload_cnt', String(count + 1));
      if (typeof location !== 'undefined' && typeof location.reload === 'function') location.reload();
    }
  }

  // 将非 JSON / 边缘网关 HTML（Cloudflare WAF 403、地域 451、5xx 错误页）转为简短可读文案，
  // 杜绝把整页 HTML 源码与访客 IP 吐进 Toast 遮蔽全屏。
  function formatHttpError(status, contentType, payload, fallbackKey) {
    if (payload && typeof payload === 'object' && typeof payload.error === 'string' && payload.error.trim()) {
      return payload.error.trim();
    }
    if (status === 451) return t('api.geoBlocked');
    if (isCloudflareWafBlock(status, contentType, payload)) return t('api.blockedByWaf');
    if (status === 429) return t('api.rateLimited');
    if (status >= 502 && status <= 526) return t('api.serviceUnavailable', { status });
    if (typeof payload === 'string') {
      if (looksLikeHtml(payload, contentType)) {
        return status === 403 ? t('api.blockedByWaf') : t(fallbackKey, { status });
      }
      const clean = payload.replace(/\s+/g, ' ').trim();
      if (clean && clean.length <= 160) return clean;
    }
    return t(fallbackKey, { status });
  }

  function dispatchAuthSignals(status, payload) {
    // 管理会话失效只能由服务端明确标记 sessionLost=true，不能仅凭“/api/admin 返回 401”推断。
    // 原因是 401 同时覆盖多种正常场景：会话探测未登录、管理员登录口令错误、修改口令时当前口令错误。
    // 这些场景都不代表“一个已经确认存在的管理员会话刚刚失效”，因此不能触发全站失效提示或清空管理状态。
    // CSRF 失败仍是 403；管理面网络边界仍是 404，两者都不会触发本事件。
    if (status === 401 && payload && payload.sessionLost === true) {
      // 只有前端自己已经确认过“当前存在管理员会话”时，401 才能升级成全局会话失效事件。
      // 服务端只能看到“这一次请求没有有效管理员会话”，它不知道前端之前是否真的登录过。
      // 普通用户/游客若因竞态或误调用碰到受保护的管理接口，也可能拿到 sessionLost；
      // 这时绝不能在全站弹“登录状态已失效”。
      const hadConfirmedAdminSession = authenticated === true;
      setCsrf('');
      authenticated = false;
      if (hadConfirmedAdminSession) {
        document.dispatchEvent(new CustomEvent('admin:session-lost'));
      }
    }

    if (status === 403 && payload && payload.needHumanVerify === true) {
      document.dispatchEvent(new CustomEvent('user:human-verify-required', { detail: payload }));
    }
  }

  async function request(path, options = {}) {
    const opts = Object.assign({ credentials: 'same-origin', cache: 'no-store' }, options);
    opts.headers = Object.assign({}, opts.headers);

    if (opts.body !== undefined && !(opts.body instanceof FormData)) {
      opts.headers['Content-Type'] = 'application/json';
      if (typeof opts.body !== 'string') opts.body = JSON.stringify(opts.body);
    }
    if (csrf) opts.headers['X-CSRF-Token'] = csrf;

    const res = await fetch(path, opts);
    const type = res.headers.get('content-type') || '';
    const getHeader = (name) => res.headers.get(name) || '';
    let payload = null;
    if (type.includes('application/json')) {
      payload = await res.json().catch(() => null);
    } else {
      payload = await res.text().catch(() => '');
    }

    if (!res.ok) {
      // 若源站检测到高危 IP 属性突变或 Cloudflare 质询拦截，平滑刷新以重新触发验证；
      // 10s 冷却 + 60s 内最多自动刷新 2 次，防止边缘/Cookie 异常导致无限闪屏死循环。
      if (isCloudflareChallenge(res.status, type, payload, getHeader)) {
        triggerChallengeReload();
        const challengeErr = new Error((payload && typeof payload === 'object' && payload.error) || t('api.challengeIncomplete'));
        challengeErr.status = res.status;
        challengeErr.payload = payload;
        throw challengeErr;
      }
      const message = formatHttpError(res.status, type, payload, 'api.requestFailedStatus');
      const error = new Error(message);
      error.status = res.status;
      error.payload = payload;
      dispatchAuthSignals(res.status, payload);
      throw error;
    }
    if (path.startsWith('/api/') && res.status !== 204 && !type.includes('application/json') &&
        typeof payload === 'string' && looksLikeHtml(payload, type)) {
      const htmlErr = new Error(t('api.unexpectedResponse'));
      htmlErr.status = res.status;
      throw htmlErr;
    }
    if (path === '/api/visitor/settings') {
      try {
        sessionStorage.removeItem('sakura_cf_reload_cnt');
        sessionStorage.removeItem('sakura_cf_reload_win');
      } catch (_) {}
    }
    return payload;
  }

  const qs = (params) => {
    const sp = new URLSearchParams();
    Object.entries(params || {}).forEach(([k, v]) => {
      if (v === undefined || v === null || v === '') return;
      sp.set(k, v);
    });
    // 前端将 URLSearchParams 为查询值生成的空格占位符 "+" 换成 %20，避免依赖服务端对 "+" 的容忍。
    const s = sp.toString().replace(/\+/g, '%20');
    return s ? `?${s}` : '';
  };

  const supportsWebp = (() => {
    try {
      const c = document.createElement('canvas');
      return !!(c.getContext && c.getContext('2d') && c.toDataURL('image/webp').startsWith('data:image/webp'));
    } catch (_) {
      return true;
    }
  })();
  const thumbExt = supportsWebp ? 'webp' : 'jpg';

  window.API = {
    get csrf() { return csrf; },
    get authenticated() { return authenticated; },
    setCsrf,
    /** 查询串构造，暴露给自动化测试，空格统一编码为 %20。 */
    buildQuery: qs,

    // ---- 访客 ----
    settings: () => request('/api/visitor/settings'),
    tags: (q, params) => request('/api/visitor/tags' + qs(Object.assign({ q }, params))),
    tagVocab: () => request('/api/visitor/tag-vocab'),
    /** 目录列表 + 每个目录能筛出多少张图（左侧检索时与标签一起列出，只列真实存在且有图的）。 */
    folders: () => request('/api/visitor/folders'),
    images: (params) => request('/api/visitor/images' + qs(params)),
    series: (folder) => request('/api/visitor/series' + qs({ folder })),
    random: (params) => request('/api/visitor/random' + qs(params)),
    siteUnlock: (password) => request('/api/visitor/site-unlock', { method: 'POST', body: { password } }),
    siteLock: () => request('/api/visitor/site-lock', { method: 'POST', body: {} }).finally(() => window.SakuraMedia && SakuraMedia.clear()),
    folderUnlock: (folder, password) => request('/api/visitor/folder-unlock', { method: 'POST', body: { folder, password } }),
    folderLock: (folder) => request('/api/visitor/folder-lock', { method: 'POST', body: folder ? { folder } : {} }).finally(() => window.SakuraMedia && SakuraMedia.clear()),
    mediaKey: () => request('/api/visitor/media-key'),

    /** 图片地址：兼容字符串 id 或卡片对象；受限图自动透传短期会话绑定签名（?exp=...&sig=...）。 */
    imageUrl: (itemOrId, width) => {
      const isObj = itemOrId && typeof itemOrId === 'object';
      const id = isObj ? itemOrId.id : itemOrId;
      if (id == null || id === '') return '';
      const base = width
        ? `/img/${encodeURIComponent(id)}/${width}.${thumbExt}`
        : `/img/${encodeURIComponent(id)}`;
      if (!isObj) return base;
      if (Number(itemOrId.mediaExp) > 0 && typeof itemOrId.mediaSig === 'string' && itemOrId.mediaSig) {
        return `${base}?exp=${encodeURIComponent(itemOrId.mediaExp)}&sig=${encodeURIComponent(itemOrId.mediaSig)}`;
      }
      const sample = itemOrId.full || itemOrId.thumb || itemOrId.small || '';
      const qIdx = typeof sample === 'string' ? sample.indexOf('?') : -1;
      if (qIdx >= 0) {
        const sp = new URLSearchParams(sample.slice(qIdx + 1));
        const exp = sp.get('exp');
        const sig = sp.get('sig');
        if (exp && sig) return `${base}?exp=${encodeURIComponent(exp)}&sig=${encodeURIComponent(sig)}`;
      }
      return base;
    },
    // 背景图地址由服务端给（/api/visitor/settings 的 backgroundUrl 与首页引导数据里的
    // background.small / background.large，形如 /bg/{id}/{width}.jpg），前端不自己拼：
    // 这里原先有一个 backgroundUrl(id) 构造函数指向 /api/visitor/background/{id}，
    // 那条路径没有扩展名、边缘不缓存，页面改用 /bg/ 短链之后就没人用了，遂删。

    // ---- 普通用户 ----
    userSession: async () => {
      try { return await request('/api/user/session'); }
      catch (err) {
        if (err && (err.status === 401 || err.status === 403 || err.status === 404)) return { authenticated: false };
        throw err;
      }
    },
    register: (username, password, confirmPassword, email, challengeId) =>
      request('/api/user/register', {
        method: 'POST',
        body: { username, password, confirmPassword, email: email || '', challengeId: challengeId || '' },
      }),
    userLogin: (account, password) =>
      request('/api/user/login', { method: 'POST', body: { account, username: account, password } }),
    userEmailLogin: (email, challengeId) =>
      request('/api/user/login', { method: 'POST', body: { email, challengeId } }),
    emailVerifyStart: (email, purpose) =>
      request('/api/user/email/start', { method: 'POST', body: { email, purpose } }),
    emailVerifyStatus: (challengeId) =>
      request('/api/user/email/status' + qs({ challengeId })),
    emailBind: (email, challengeId) =>
      request('/api/user/email/bind', {
        method: 'POST',
        headers: { 'X-Review-Action': '1' },
        body: { email, challengeId },
      }),
    resetPassword: (email, challengeId, newPassword, confirmPassword) =>
      request('/api/user/reset-password', {
        method: 'POST',
        body: { email, challengeId, newPassword, confirmPassword },
      }),
    userLogout: () => request('/api/user/logout', { method: 'POST' }),
    /** 机房 / 广播 IP 二次自研人机验证（3×3 栅格图像 + PoW） */
    captchaNew: () => request('/api/user/captcha/new', { method: 'POST' }),
    captchaVerify: (challengeId, selected, powNonce) =>
      request('/api/user/captcha/verify', { method: 'POST', body: { challengeId, selected, powNonce } }),
    /** 点赞/取消点赞（切换），携带自定义写操作头防跨站诱导。 */
    toggleLike: (id) => request('/api/user/like', {
      method: 'POST',
      headers: { 'X-Review-Action': '1' },
      body: { id },
    }),
    /** 批量取赞数 + 我赞过哪些 */
    likesOf: (ids) => request('/api/user/likes' + qs({ ids: (ids || []).join(',') })),
    leaderboard: (page, pageSize) => request('/api/user/leaderboard' + qs({ page, pageSize })),
    /** 当前账号的图片投稿 + 标签建议审核进度。 */
    submissions: (limit) => request('/api/user/submissions' + qs({ limit: limit || 100 })),
    /** 浏览历史仅在本机保存 id；这里按当前权限重新取可见卡片。 */
    history: (ids) => request('/api/user/history' + qs({ ids: (ids || []).join(',') })),
    favorites: (page, pageSize) => request('/api/user/favorites' + qs({ page, pageSize })),
    reviewPermission: () => request('/api/user/review-permission'),
    applyReviewPermission: (kinds, reason) => request('/api/user/review-permission', {
      method: 'POST', headers: { 'X-Review-Action': '1' }, body: { kinds, reason },
    }),
    /** 当前生效的审核规范文本与「我确认过没有」。拿到审核权后必须先确认，权限才生效。 */
    reviewRules: () => request('/api/user/review-rules'),
    ackReviewRules: () => request('/api/user/review-rules', { method: 'POST', headers: { 'X-Review-Action': '1' } }),
    /** 直接改标签（拿到 tag 审核权并确认规范之后才允许）；add/remove 是调整量，不是最终全集。 */
    directTags: (imageId, add, remove) => request('/api/user/image-tags', {
      method: 'POST', headers: { 'X-Review-Action': '1' }, body: { imageId, add, remove },
    }),
    // 名字必须带 Own：`api.js` 这个对象字面量里，后面的同名键会**静默覆盖**前面的。
    // 第一版叫 changePassword，正好被下面管理端的 `changePassword`（`/api/admin/password`）覆盖，
    // 于是「改自己的口令」打到了管理端点上，拿到 401 `请先登录`。浏览器检查里断言了目标路径，才抓住它。
    /** 修改自己的用户名（ID）与个人简介：走写操作头，服务端要求用户会话。 */
    changeOwnUsername: (username, bio) => request('/api/user/profile', {
      method: 'POST', headers: { 'X-Review-Action': '1' }, body: { username, bio },
    }),
    /** 修改自己的口令（Key）：需要当前口令 + 两次新口令一致。 */
    changeOwnPassword: (currentPassword, newPassword, confirmPassword) => request('/api/user/password', {
      method: 'POST',
      headers: { 'X-Review-Action': '1' },
      body: { currentPassword, newPassword, confirmPassword },
    }),
    moderation: () => request('/api/user/moderation'),
    moderate: (kind, id, action, tags, folder, reason) => request('/api/user/moderation', {
      method: 'POST', headers: { 'X-Review-Action': '1' }, body: { kind, id, action, tags, folder, reason },
    }),
    /** 社区只展示审核通过的普通用户上传。 */
    community: (page, pageSize) => request('/api/user/community' + qs({ page, pageSize })),

    // ---- 年龄分级显示范围（四个开关；默认档不可关闭）----
    rating: () => request('/api/user/rating'),
    saveRating: (tags) => request('/api/user/rating', {
      method: 'POST', headers: { 'X-Review-Action': '1' }, body: { tags },
    }),
    /** 站长自己那一份显示范围（存在 admin.json 上）。管理会话不是普通账号，用户侧那条路对他 401。 */
    adminRating: () => request('/api/admin/rating'),
    saveAdminRating: (tags) => request('/api/admin/rating', { method: 'POST', body: { tags } }),
    /** 用邀请码解锁限制级内容。解锁只解锁能力，具体看哪几档由上面的开关决定。 */
    unlockRating: (code) => request('/api/user/unlock', {
      method: 'POST', headers: { 'X-Review-Action': '1' }, body: { code },
    }),

    // ---- 用户投稿：标签建议与上传，都要管理员审核后才生效 ----
    suggestTags: (imageId, tags, note) =>
      request('/api/user/tag-suggestion', {
        method: 'POST', headers: { 'X-Review-Action': '1' }, body: { imageId, tags, note },
      }),
    suggestDeletion: (imageId, reason) =>
      request('/api/user/delete-suggestion', { method: 'POST', headers: { 'X-Review-Action': '1' }, body: { imageId, reason } }),

    /** 上传图片：文件名用图片自带的，用户只需要给标签。 */
    uploadImage: (file, tags) => {
      const form = new FormData();
      form.append('file', file, file.name);
      form.append('tags', tags.join(','));
      // 不设 Content-Type：multipart 的 boundary 必须由浏览器自己生成
      return request('/api/user/upload', {
        method: 'POST', headers: { 'X-Review-Action': '1' }, body: form,
      });
    },

    /** 直接上传入库（拿到 upload 审核权并确认规范之后才允许）：多一个目标文件夹。 */
    directUploadImage: (file, tags, folder) => {
      const form = new FormData();
      form.append('file', file, file.name);
      form.append('tags', tags.join(','));
      form.append('folder', folder || '');
      return request('/api/user/direct-upload', { method: 'POST', headers: { 'X-Review-Action': '1' }, body: form });
    },

    // ---- 管理 ----
    async login(username, password) {
      const res = await request('/api/admin/login', { method: 'POST', body: { username, password } });
      setCsrf(res.csrf);
      authenticated = true;
      return res;
    },

    async logout() {
      try { await request('/api/admin/logout', { method: 'POST' }); } catch (_) { /* 忽略 */ }
      setCsrf('');
      authenticated = false;
    },

    async session() {
      try {
        const res = await request('/api/admin/session');
        // 不再把“HTTP 200 就算已登录”当成判据。真正的管理员会话必须由服务端明确返回
        // authenticated:true；这样即使未来端点改成 200 + { authenticated:false }，或者代理层
        // 改写了状态码，也不会把游客误提升为管理员，再触发一串受保护请求和假失效提示。
        if (!res || res.authenticated !== true) {
          setCsrf('');
          authenticated = false;
          return null;
        }
        setCsrf(res.csrf);
        authenticated = true;
        return res;
      } catch (err) {
        setCsrf('');
        authenticated = false;
        if (err && (err.status === 401 || err.status === 403 || err.status === 404)) return null;
        throw err;
      }
    },

    overview: () => request('/api/admin/overview?summary=true'),
    adminTags: () => request('/api/admin/tags'),
    adminTagVocab: () => request('/api/admin/tag-vocab'),
    saveTagVocab: (payload) => request('/api/admin/tag-vocab', { method: 'POST', body: payload }),
    seedTagVocab: () => request('/api/admin/tag-vocab/seed', { method: 'POST', body: {} }),
    deleteTagVocab: (key) => request('/api/admin/tag-vocab/' + encodeURIComponent(key), { method: 'DELETE' }),
    tagCleanupPlan: () => request('/api/admin/tags/cleanup-plan'),
    renameTag: (from, to, removeFrom = false, updateVocab = true) =>
      request('/api/admin/tags/rename', { method: 'POST', body: { from, to, removeFrom, updateVocab } }),
    stripNoTagFolders: (dryRun = true) =>
      request('/api/admin/tags/strip-notag-folders', { method: 'POST', body: { dryRun } }),
    backfillImplies: (dryRun = true) =>
      request('/api/admin/tags/backfill-implies', { method: 'POST', body: { dryRun } }),
    adminFolders: () => request('/api/admin/folders'),

    // ---- 审核：用户提交的图片与标签建议（队列长度也在 overview 的 pending* 里）----
    review: (history) => request('/api/admin/review' + qs({ history: history ? 'true' : '' })),
    /** items: [{ id, tags }]；tags 是管理员改过的最终标签，省略则用提交时的原样。 */
    reviewUploads: (action, items, folder, reason) =>
      request('/api/admin/review/uploads', { method: 'POST', body: { action, items, folder, reason } }),
    reviewSuggestions: (action, items, reason) =>
      request('/api/admin/review/suggestions', { method: 'POST', body: { action, items, reason } }),
    reviewDeletions: (action, ids, reason) =>
      request('/api/admin/review/deletions', { method: 'POST', body: { action, ids, reason } }),
    reviewPermissionDecision: (action, id, reason) =>
      request('/api/admin/review/permissions', { method: 'POST', body: { action, id, reason } }),
    setReviewPermissions: (userId, kinds) =>
      request('/api/admin/review/permissions/set', { method: 'POST', body: { userId, kinds } }),
    /** 审核规范：当前生效文本、站长自定义文本、已授权人数与其中已确认的人数。 */
    adminReviewRules: () => request('/api/admin/review-rules'),

    /** 本机同步：预演只统计差异、同步是把线上数据拉到站点所在的这台机器。两个都只对本机实例有效。 */
    localSyncPreview: () => request('/api/admin/local-sync/preview'),
    localSyncStart: (group, password) => request('/api/admin/local-sync', { method: 'POST', body: { group, password } }),
    localSyncStatus: () => request('/api/admin/local-sync/status'),

    // 单个标签的增删只有「给图片打标签」这一条产品路径，走下面的 batchTags；
    // 这里原先的 createTag / deleteTag 两个封装从来没有调用点，是零验证的暴露面，已删除。
    // 端点本身仍在（见 docs/dev/api.md）：POST /api/admin/tags 目前没有产品消费方。

    batchTags: (ids, add, remove, visible, filter) => {
      const body = { ids, add, remove, visible };
      if (!ids?.length && filter && typeof filter === 'object' && !Array.isArray(filter)) body.filter = filter;
      return request('/api/admin/images/tags', { method: 'POST', body });
    },
    batchTagsPerImage: (items, source = 'manual', note = '') =>
      request('/api/admin/images/tags/batch', { method: 'POST', body: { items, source, note } }),
    tagBatches: () => request('/api/admin/images/tags/batches'),
    rollbackTagBatch: (batchId) =>
      request('/api/admin/images/tags/rollback', { method: 'POST', body: { batchId } }),

    autotagConfig: () => request('/api/admin/autotag/config'),
    saveAutotagConfig: (patch) => request('/api/admin/autotag/config', { method: 'POST', body: patch }),
    autotagQueue: (status = 'all') => request('/api/admin/autotag/queue' + qs({ status })),
    autotagFolders: (params = {}) => request('/api/admin/autotag/folders' + qs(params)),
    autotagEnqueue: (payloadOrIds, options = {}) => Array.isArray(payloadOrIds)
      ? request('/api/admin/autotag/enqueue', { method: 'POST', body: Object.assign({ imageIds: payloadOrIds }, options) })
      : request('/api/admin/autotag/enqueue', { method: 'POST', body: payloadOrIds }),
    autotagDecide: (action, items) =>
      request('/api/admin/autotag/decide', { method: 'POST', body: { action, items } }),
    autotagClear: (statusesOrBody) => {
      const body = Array.isArray(statusesOrBody)
        ? { statuses: statusesOrBody }
        : (statusesOrBody || {});
      return request('/api/admin/autotag/clear', { method: 'POST', body });
    },

    moveImages: (ids, targetFolder, extraTags, filter) => {
      const body = { ids, targetFolder, extraTags };
      if (!ids?.length && filter && typeof filter === 'object' && !Array.isArray(filter)) body.filter = filter;
      return request('/api/admin/images/move', { method: 'POST', body });
    },

    /** 批量添加图片：multipart 上传，folder 指定目标子文件夹，tags 是上传时直接加的标签 */
    uploadImages: (files, folder, overwrite, onProgress, tags) =>
      new Promise((resolve, reject) => {
        const form = new FormData();
        for (const f of files) form.append('files', f, f.name);
        form.append('folder', folder || '');
        form.append('overwrite', overwrite ? 'true' : 'false');
        // 标签一起提交而不是传完再补：服务端在建索引项时就写上，避免「已入库但还没打标签」的中间态
        if (tags) form.append('tags', tags);

        // 用 XHR 而不是 fetch：只有它能报上传进度
        const xhr = new XMLHttpRequest();
        xhr.open('POST', '/api/admin/images/upload');
        xhr.withCredentials = true;
        if (csrf) xhr.setRequestHeader('X-CSRF-Token', csrf);

        xhr.upload.onprogress = (e) => {
          if (onProgress && e.lengthComputable) onProgress(e.loaded / e.total);
        };
        xhr.onload = () => {
          const type = (xhr.getResponseHeader && xhr.getResponseHeader('content-type')) || '';
          const getHeader = (name) => (xhr.getResponseHeader && xhr.getResponseHeader(name)) || '';
          let payload = null;
          try { payload = JSON.parse(xhr.responseText); } catch (_) { payload = xhr.responseText; }
          if (xhr.status >= 200 && xhr.status < 300) {
            if (typeof payload === 'string' && looksLikeHtml(payload, type)) {
              const htmlErr = new Error(t('api.unexpectedResponse'));
              htmlErr.status = xhr.status;
              reject(htmlErr);
              return;
            }
            resolve(payload);
          } else if (isCloudflareChallenge(xhr.status, type, payload, getHeader)) {
            triggerChallengeReload();
            const err = new Error((payload && typeof payload === 'object' && payload.error) || t('api.challengeIncomplete'));
            err.status = xhr.status;
            err.payload = payload;
            reject(err);
          } else {
            const err = new Error(formatHttpError(xhr.status, type, payload, 'api.uploadFailedStatus'));
            err.status = xhr.status;
            err.payload = payload;
            dispatchAuthSignals(xhr.status, payload);
            reject(err);
          }
        };
        xhr.onerror = () => reject(new Error(t('api.uploadNetworkError')));
        xhr.ontimeout = () => reject(new Error(t('api.uploadTimeout')));
        xhr.send(form);
      }),

    /** 批量删除图片（软删除到回收站，可恢复）。传 ids 或磁盘相对路径。 */
    deleteImages: (ids, paths) =>
      request('/api/admin/images/delete', { method: 'POST', body: { ids: ids || [], paths: paths || [] } }),

    trash: () => request('/api/admin/trash'),
    restoreTrash: (names) => request('/api/admin/trash/restore', { method: 'POST', body: { names } }),
    emptyTrash: () => request('/api/admin/trash/empty', { method: 'POST' }),
    trashUrl: (trashName) => '/api/visitor/trash/' + encodeURIComponent(trashName),

    setFolderVisibility: (folder, visible) =>
      request('/api/admin/folders/visibility', { method: 'POST', body: { targetFolder: folder, extraTags: visible ? ['visible'] : [] } }),
    setSeriesFolder: (folder, enabled) =>
      request('/api/admin/folders/series', { method: 'POST', body: { folder, enabled } }),
    setFolderLock: (folder, enabled, password = '', hint = undefined) => {
      const body = { folder, enabled: !!enabled };
      if (password) body.password = password;
      if (typeof hint === 'string') body.hint = hint;
      return request('/api/admin/folders/lock', { method: 'POST', body });
    },
    normalizeFolderNames: (folder, prefix = '', dryRun = true) =>
      request('/api/admin/folders/normalize-names', { method: 'POST', body: { folder, prefix, dryRun } }),
    renameMergeFolder: (from, to, dryRun = true) =>
      request('/api/admin/folders/rename-merge', { method: 'POST', body: { from, to, dryRun } }),
    organizeByWork: (options = {}) =>
      request('/api/admin/folders/organize-by-work', { method: 'POST', body: options }),

    backgrounds: () => request('/api/admin/backgrounds'),
    uploadBackground: (file) => {
      const form = new FormData();
      form.append('file', file);
      return request('/api/admin/backgrounds', { method: 'POST', body: form });
    },
    backgroundFromImage: (id, label) =>
      request('/api/admin/backgrounds/from-image', { method: 'POST', body: { id, label } }),
    deleteBackground: (id) => request('/api/admin/backgrounds/' + encodeURIComponent(id), { method: 'DELETE' }),

    saveSettings: (patch) => request('/api/admin/settings', { method: 'POST', body: patch }),
    changePassword: (currentPassword, newPassword, confirmPassword) =>
      request('/api/admin/password', { method: 'POST', body: { currentPassword, newPassword, confirmPassword } }),

    // ---- 账号管理（站长的止损与兜底工具）----
    /** 邀请码（每天轮换，只有管理端能拿到）。 */
    inviteCode: () => request('/api/admin/invite-code'),
    users: () => request('/api/admin/users'),
    /** 封禁：原因必填，会回显给被封的人。 */
    banUser: (id, reason) => request('/api/admin/users/' + encodeURIComponent(id) + '/ban', { method: 'POST', body: { reason } }),
    unbanUser: (id) => request('/api/admin/users/' + encodeURIComponent(id) + '/unban', { method: 'POST' }),
    /** 重置口令：返回一次性临时口令，只在这一次响应里出现。 */
    resetUserPassword: (id) => request('/api/admin/users/' + encodeURIComponent(id) + '/reset-password', { method: 'POST' }),
    /** 删除账号：服务端要求该账号已封禁满一小时。 */
    deleteUser: (id) => request('/api/admin/users/' + encodeURIComponent(id), { method: 'DELETE' }),

    indexOptions: () => request('/api/admin/index-options'),
    /** 空目录清理。dryRun 为真时只预演，返回将要删掉的目录列表而不动磁盘。 */
    cleanEmptyFolders: (dryRun) => request('/api/admin/folders/clean-empty', { method: 'POST', body: { dryRun: !!dryRun } }),
    saveIndexOptions: (exclude, maxDepth, noTagFolders, seriesFolders) => {
      const body = { exclude, maxDepth };
      if (Array.isArray(noTagFolders)) body.noTagFolders = noTagFolders;
      if (Array.isArray(seriesFolders)) body.seriesFolders = seriesFolders;
      return request('/api/admin/index-options', { method: 'POST', body });
    },

    reindex: (forceFull, folder) =>
      request('/api/admin/reindex' + qs({ forceFull: forceFull ? 'true' : '', folder }), { method: 'POST' }),
    reindexStatus: () => request('/api/admin/reindex/status'),

    /** 移动日志：data\move-log.json */
    moves: (take) => request('/api/admin/moves' + qs({ take })),

    /** 索引对账：磁盘 vs 索引，用来回答「我刚移的那张去哪了 / 有没有丢文件」 */
    reconcile: () => request('/api/admin/reconcile'),
    deleteDiskDuplicates: (paths) =>
      request('/api/admin/reconcile/delete-disk-duplicates', { method: 'POST', body: { paths } }),
    similarScan: (maxDistance = 8) =>
      request('/api/admin/reconcile/similar/scan', { method: 'POST', body: { maxDistance } }),
    similarStatus: () => request('/api/admin/reconcile/similar'),
    similarMerge: (keepId, dropIds) =>
      request('/api/admin/reconcile/similar/merge', { method: 'POST', body: { keepId, dropIds } }),

    /** 管理图库列表（含未公开图片）。folder 由服务端在分页前精确过滤。默认按最新修改排序。 */
    adminImages: async (params) => {
      const q = Object.assign({ sort: 'newest', pageSize: 60, includeHidden: 'true', seed: Date.now() }, params);
      return request('/api/visitor/images' + qs(q));
    },
  };

  // 受限媒体应用层 AES-256-GCM 内存解密与 Blob URL 有界生命周期回收（零第三方依赖）
  const RASTER_MIMES = new Set(['image/jpeg', 'image/png', 'image/webp', 'image/gif', 'image/avif', 'image/bmp']);
  const sanitizeImageMime = (raw) => {
    const clean = String(raw || '').split(';', 1)[0].trim().toLowerCase();
    return RASTER_MIMES.has(clean) ? clean : 'application/octet-stream';
  };
  const b64urlToBytes = (str) => {
    const pad = String(str).replace(/-/g, '+').replace(/_/g, '/');
    const full = pad + '='.repeat((4 - (pad.length % 4)) % 4);
    const bin = atob(full);
    const out = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i += 1) out[i] = bin.charCodeAt(i);
    return out;
  };
  const MAX_BLOB_CACHE = 160;
  let encEpoch = 0;
  let encKeyPromise = null;
  let encKeyFetchedAt = 0;
  let lastViewerKey = '';
  const blobCache = new Map();
  const deferredRevokes = [];
  const inFlight = new Map();

  const isUrlMounted = (url) => {
    if (!url || !document || typeof document.querySelectorAll !== 'function') return false;
    const imgs = document.querySelectorAll('img');
    for (let i = 0; i < imgs.length; i += 1) {
      if (imgs[i].getAttribute('src') === url) return true;
    }
    const amb = document.getElementById('lbAmbient');
    if (amb && amb.style && String(amb.style.backgroundImage || '').includes(url)) return true;
    return false;
  };

  const revokeUrlSafe = (url) => {
    if (url && typeof URL !== 'undefined' && typeof URL.revokeObjectURL === 'function') URL.revokeObjectURL(url);
  };

  const sweepDeferredRevokes = () => {
    for (let i = deferredRevokes.length - 1; i >= 0; i -= 1) {
      if (!isUrlMounted(deferredRevokes[i])) {
        const [u] = deferredRevokes.splice(i, 1);
        revokeUrlSafe(u);
      }
    }
  };

  const touchBlob = (cacheKey, url) => {
    sweepDeferredRevokes();
    if (blobCache.has(cacheKey)) blobCache.delete(cacheKey);
    blobCache.set(cacheKey, url);
    while (blobCache.size > MAX_BLOB_CACHE) {
      const oldestKey = blobCache.keys().next().value;
      const oldestUrl = blobCache.get(oldestKey);
      blobCache.delete(oldestKey);
      if (oldestUrl) {
        if (isUrlMounted(oldestUrl)) deferredRevokes.push(oldestUrl);
        else revokeUrlSafe(oldestUrl);
      }
    }
    return url;
  };

  const getMediaCryptoKey = (myEpoch) => {
    const now = Date.now();
    if (encKeyPromise && now - encKeyFetchedAt < 15 * 60 * 1000) return encKeyPromise;
    encKeyFetchedAt = now;
    const p = window.API.mediaKey().then(async (data) => {
      if (myEpoch !== encEpoch) return null;
      if (!data || !data.enabled || typeof data.key !== 'string' || !data.key) {
        encKeyPromise = null;
        return null;
      }
      return window.crypto.subtle.importKey(
        'raw',
        b64urlToBytes(data.key),
        { name: 'AES-GCM', length: 256 },
        false,
        ['decrypt']
      );
    }).catch(() => {
      if (myEpoch === encEpoch) encKeyPromise = null;
      return null;
    });
    encKeyPromise = p;
    return p;
  };

  const decryptBuffer = async (buf, mimeHint, myEpoch = encEpoch) => {
    const bytes = new Uint8Array(buf);
    if (bytes.byteLength < 32 || bytes[0] !== 0x53 || bytes[1] !== 0x4b || bytes[2] !== 0x47 || bytes[3] !== 0x31) {
      throw new Error('Invalid encrypted media envelope');
    }
    const key = await getMediaCryptoKey(myEpoch);
    if (!key || myEpoch !== encEpoch) throw new Error('Media decryption key unavailable');
    const iv = bytes.subarray(4, 16);
    const ctAndTag = bytes.subarray(16);
    const plain = await window.crypto.subtle.decrypt({ name: 'AES-GCM', iv, tagLength: 128 }, key, ctAndTag);
    return new Blob([plain], { type: sanitizeImageMime(mimeHint) });
  };

  const fetchAndDecryptToBlobUrl = async (url, cacheKey, requireEncrypted) => {
    if (blobCache.has(cacheKey)) return touchBlob(cacheKey, blobCache.get(cacheKey));
    if (inFlight.has(cacheKey)) return inFlight.get(cacheKey);
    const myEpoch = encEpoch;
    const task = (async () => {
      const fetchUrl = url + (url.indexOf('?') >= 0 ? '&' : '?') + 'enc=1';
      const res = await fetch(fetchUrl, {
        credentials: 'same-origin',
        cache: 'no-store',
        headers: { 'X-Sakura-Accept-Enc': '1' },
      });
      if (!res.ok) {
        let msg = 'HTTP ' + res.status;
        if (res.status === 429) {
          const body = await res.json().catch(() => null);
          const retry = res.headers.get('retry-after');
          msg = (body && body.error) || t('api.rateLimited');
          if (retry) msg += ` (${retry}s)`;
        }
        const err = new Error(msg);
        err.status = res.status;
        throw err;
      }
      const encHdr = res.headers.get('x-sakura-enc');
      if (requireEncrypted && encHdr !== 'aes-256-gcm-v1') {
        throw new Error('Expected encrypted media payload');
      }
      const buf = await res.arrayBuffer();
      const blob = encHdr === 'aes-256-gcm-v1'
        ? await decryptBuffer(buf, res.headers.get('x-sakura-mime'), myEpoch)
        : new Blob([buf], { type: sanitizeImageMime(res.headers.get('content-type')) });
      const blobUrl = URL.createObjectURL(blob);
      if (myEpoch !== encEpoch) {
        revokeUrlSafe(blobUrl);
        throw new Error('Media session cleared');
      }
      return touchBlob(cacheKey, blobUrl);
    })().finally(() => {
      if (inFlight.get(cacheKey) === task) inFlight.delete(cacheKey);
    });
    inFlight.set(cacheKey, task);
    return task;
  };

  window.SakuraMedia = {
    supported: () => !!(window.isSecureContext && window.crypto && window.crypto.subtle && typeof URL !== 'undefined' && typeof URL.createObjectURL === 'function'),
    shouldDecrypt: (item) => !!(item && item.mediaEnc === true && window.SakuraMedia.supported()),
    sanitizeImageMime,
    decryptBuffer,
    async resolveUrl(item, width) {
      const base = window.API.imageUrl(item, width);
      if (!base) return '';
      if (!window.SakuraMedia.shouldDecrypt(item)) return base;
      const cacheKey = `${item.id}:${width || 'full'}:${item.mediaExp || 0}`;
      return fetchAndDecryptToBlobUrl(base, cacheKey, true);
    },
    async resolveRawUrl(rawUrl) {
      if (!rawUrl || !window.SakuraMedia.supported()) return rawUrl || '';
      return fetchAndDecryptToBlobUrl(rawUrl, `raw:${rawUrl}`, true);
    },
    async download(item) {
      if (!item) return;
      const url = await window.SakuraMedia.resolveUrl(item);
      if (!url) return;
      const a = document.createElement('a');
      a.href = url;
      a.download = item.name || item.id || 'image';
      document.body.appendChild(a);
      a.click();
      a.remove();
    },
    clear() {
      encEpoch += 1;
      encKeyPromise = null;
      encKeyFetchedAt = 0;
      inFlight.clear();
      for (const u of blobCache.values()) revokeUrlSafe(u);
      blobCache.clear();
      while (deferredRevokes.length) revokeUrlSafe(deferredRevokes.pop());
      if (document && typeof document.dispatchEvent === 'function' && typeof CustomEvent === 'function') {
        document.dispatchEvent(new CustomEvent('sakura:media-cleared'));
      }
    },
  };

  if (document && typeof document.addEventListener === 'function') {
    document.addEventListener('user:changed', (event) => {
      const d = (event && event.detail) || (window.Auth ? {
        authenticated: Auth.authenticated,
        isAdmin: Auth.isAdmin,
        user: Auth.user,
        ratingUnlocked: Auth.ratingUnlocked,
        ratingTags: Auth.ratingTags,
      } : {});
      const rTags = Array.isArray(d.ratingTags) ? d.ratingTags.slice().sort().join(',') : '';
      const key = `${!!d.authenticated}|${!!d.isAdmin}|${d.user?.id || ''}|${!!d.ratingUnlocked}|${rTags}`;
      if (lastViewerKey && lastViewerKey !== key) window.SakuraMedia.clear();
      lastViewerKey = key;
    });
  }
  if (typeof window.addEventListener === 'function') {
    window.addEventListener('pagehide', (event) => {
      if (!event || !event.persisted) window.SakuraMedia.clear();
    });
  }
})();
