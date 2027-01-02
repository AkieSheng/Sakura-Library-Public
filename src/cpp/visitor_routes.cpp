#include "handlers.hpp"
#include "route_common.hpp"

#include <algorithm>
#include <cstdlib>
#include <random>
#include <shared_mutex>
#include <unordered_set>
#include <vector>

namespace sakura::api {

bool Router::handle_visitor(const http::Request& req, http::Response& resp, const Identity& id) {
    const auto apply_visitor_filters = [](const http::Request& req, core::QueryParams& qp) {
        qp.q = req.query_param("q");
        qp.include_tags = core::split_tags(req.query_param("tag"));
        qp.exclude_tags = core::split_tags(req.query_param("exclude"));
        qp.folder = req.query_param("folder");
        const auto orientation = req.query_param("orientation");
        if (orientation == "landscape" || orientation == "portrait" || orientation == "square") {
            qp.orientation = orientation;
        }
        const auto min_res = req.query_param("minRes");
        if (min_res == "2k" || min_res == "4k") qp.min_res = min_res;
        // 保留匿名访客的收藏筛选，由 Store 返回空集合。
        qp.liked_only = req.query_param("likedOnly") == "true";
        qp.tag_mode = req.query_param("tagMode") == "or" ? "or" : "and";
    };

    if (req.path == "/api/visitor/settings" && req.method == "GET") {
        auto s = store_.settings_copy();
        auto a = store_.admin_copy();
        json out = {
            {"siteName", s.site_name},
            {"siteNameEn", s.site_name_en},
            {"tagline", s.tagline},
            {"announcement", s.announcement},
            {"contact", s.contact},
            {"version", s.version},
            {"guide", s.guide},
            {"backgroundUrl", nullable_str(s.background_id.empty() ? "" : "/bg/" + s.background_id + "/1920.webp")},
            {"backgroundBlur", s.background_blur},
            {"backgroundDim", s.background_dim},
            {"pageSize", s.page_size},
            {"showFilenames", s.show_filenames},
            {"heroEnabled", s.hero_enabled},
            {"allowVideo", s.allow_video},
            {"adminConfigured", a.initial_password.empty()},
            {"maxUploadBytes", 64 * 1024 * 1024},
            {"siteLocked", false},
            {"siteAccessMode", s.site_access_mode},
            {"hideFromSearch", s.hide_from_search},
            {"encryptRestrictedMedia", s.encrypt_restricted_media},
            {"stripRestrictedMetadata", s.strip_restricted_metadata},
            {"emailAuthEnabled", env_enabled("SAKURA_REQUIRE_EMAIL_VERIFY", false)},
            {"verifyEmailAddress", env_str("SAKURA_VERIFY_EMAIL", "verify@akie.dpdns.org")},
            {"allowedEmailDomains", json::array({"qq.com", "foxmail.com", "163.com", "126.com", "yeah.net",
                                                 "gmail.com", "googlemail.com", "outlook.com", "hotmail.com",
                                                 "live.com", "msn.com"})},
        };
        if (id.is_admin) {
            out["siteAccessHint"] = s.site_access_hint;
            out["siteAccessConfigured"] = !s.site_access_password_hash.empty();
        }
        ok_json(resp, std::move(out));
        return true;
    }

    if (req.path == "/api/visitor/media-key" && req.method == "GET") {
        const std::string fp = media_session_fp(id);
        if (fp.empty() || id.is_admin) {
            err_json(resp, 404, "Not found");
            return true;
        }
        bool enc_enabled = false;
        std::string sign_key;
        {
            std::shared_lock lk(store_.mutex());
            enc_enabled = store_.settings_.encrypt_restricted_media;
            sign_key = effective_user_signing_key(store_.admin_);
        }
        if (!enc_enabled) {
            ok_json(resp, {{"enabled", false}});
            return true;
        }
        const auto key = crypto::sha256_bytes("media-enc-v1|" + sign_key + "|" + fp);
        ok_json(resp, {
            {"enabled", true},
            {"alg", "AES-256-GCM"},
            {"key", crypto::base64url_encode(std::string(reinterpret_cast<const char*>(key.data()), key.size()))},
            {"ttl", 1800},
        });
        return true;
    }

    if (req.path == "/api/visitor/site-unlock" && req.method == "POST") {
        auto body = parse_json_body(req);
        const std::string password = body.value("password", "");
        std::string hash, salt, ver, sign_key;
        int iters = 210000;
        bool locked = false;
        {
            std::shared_lock lk(store_.mutex());
            locked = store_.is_site_locked_locked();
            hash = store_.settings_.site_access_password_hash;
            salt = store_.settings_.site_access_salt;
            iters = store_.settings_.site_access_iterations;
            ver = store_.settings_.site_access_version;
            sign_key = effective_user_signing_key(store_.admin_);
        }
        if (!locked) { ok_json(resp, {{"ok", true}, {"locked", false}}); return true; }
        if (password.empty() || !crypto::verify_password(password, hash, salt, iters)) {
            err_json(resp, 401, "访问口令不正确");
            return true;
        }
        const std::string sid = !id.unlock_sid.empty() ? id.unlock_sid : crypto::random_hex(8);
        const json payload = {{"role", "site_unlock"}, {"ver", ver}, {"sid", sid}, {"exp", unix_now() + 7 * 86400}};
        const std::string tok = crypto::sign_token(sign_key, payload.dump());
        resp.add_header("Set-Cookie", make_cookie("sakura_site_unlock", tok, 7 * 86400, is_https_request(req)));
        json out = {{"ok", true}, {"unlocked", true}};
        if (should_echo_native_token(req, "")) out["siteUnlockToken"] = tok;
        ok_json(resp, std::move(out));
        return true;
    }

    if (req.path == "/api/visitor/site-lock" && req.method == "POST") {
        resp.add_header("Set-Cookie", make_cookie("sakura_site_unlock", "", 0, is_https_request(req)));
        json out = {{"ok", true}};
        if (should_echo_native_token(req, "sakura_site_unlock")) out["siteUnlockToken"] = "";
        ok_json(resp, std::move(out));
        return true;
    }

    if (req.path == "/api/visitor/folder-unlock" && req.method == "POST") {
        auto body = parse_json_body(req);
        std::string folder = util::trim(body.value("folder", ""));
        std::replace(folder.begin(), folder.end(), '\\', '/');
        while (!folder.empty() && folder.front() == '/') folder.erase(folder.begin());
        while (!folder.empty() && folder.back() == '/') folder.pop_back();
        const std::string password = body.value("password", "");
        if (folder.empty()) { err_json(resp, 400, "缺少目录名"); return true; }

        std::string target_name, target_key, hash, salt, ver, sign_key;
        int iters = 210000;
        std::unordered_map<std::string, std::string> valid_versions;
        {
            std::shared_lock lk(store_.mutex());
            const auto* lock = store_.find_folder_lock_locked(folder);
            if (!lock) { err_json(resp, 404, "该目录未设置访问密码"); return true; }
            target_name = lock->folder;
            target_key = core::to_lower_ascii(lock->folder);
            // 若存在更浅层祖先目录锁且未解锁，统一返回 404 避免探测隐藏子目录结构。
            if (!id.is_admin) {
                for (const auto& other : store_.folder_locks_) {
                    const auto okey = core::to_lower_ascii(other.folder);
                    if (target_key.size() > okey.size() && target_key.starts_with(okey) &&
                        target_key[okey.size()] == '/' && !id.unlocked_folders.contains(okey)) {
                        err_json(resp, 404, "该目录未设置访问密码");
                        return true;
                    }
                }
            }
            hash = lock->password_hash;
            salt = lock->salt;
            iters = lock->iterations;
            ver = lock->version;
            sign_key = effective_user_signing_key(store_.admin_);
            for (const auto& entry : store_.folder_locks_) {
                valid_versions[core::to_lower_ascii(entry.folder)] = entry.version;
            }
        }
        if (password.empty() || !crypto::verify_password(password, hash, salt, iters)) {
            err_json(resp, 401, "目录访问密码不正确");
            return true;
        }
        std::vector<std::pair<std::string, std::string>> kept;
        kept.reserve(32);
        for (const auto& unlocked : id.unlocked_folder_order) {
            if (unlocked == target_key) continue;
            if (auto vit = valid_versions.find(unlocked); vit != valid_versions.end()) {
                kept.emplace_back(unlocked, vit->second);
            }
        }
        if (kept.size() >= 32) {
            kept.erase(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(kept.size() - 31));
        }
        kept.emplace_back(target_key, ver);
        json locks_arr = json::array();
        for (const auto& [lkey, lver] : kept) {
            locks_arr.push_back(json::array({crypto::sha256_hex(lkey).substr(0, 16), lver}));
        }
        const std::string sid = !id.unlock_sid.empty() ? id.unlock_sid : crypto::random_hex(8);
        const json payload = {{"role", "vault"}, {"sid", sid}, {"exp", unix_now() + 7 * 86400}, {"locks", std::move(locks_arr)}};
        const std::string tok = crypto::sign_token(sign_key, payload.dump());
        resp.add_header("Set-Cookie", make_cookie("sakura_vault", tok, 7 * 86400, is_https_request(req)));
        json out = {{"ok", true}, {"folder", target_name}, {"unlocked", true}};
        if (should_echo_native_token(req, "sakura_vault")) out["vaultToken"] = tok;
        ok_json(resp, std::move(out));
        return true;
    }

    if (req.path == "/api/visitor/folder-lock" && req.method == "POST") {
        auto body = parse_json_body(req);
        std::string folder = util::trim(body.value("folder", ""));
        std::replace(folder.begin(), folder.end(), '\\', '/');
        while (!folder.empty() && folder.front() == '/') folder.erase(folder.begin());
        while (!folder.empty() && folder.back() == '/') folder.pop_back();
        if (folder.empty()) {
            resp.add_header("Set-Cookie", make_cookie("sakura_vault", "", 0, is_https_request(req)));
            json out = {{"ok", true}};
            if (should_echo_native_token(req, "sakura_vault")) out["vaultToken"] = "";
            ok_json(resp, std::move(out));
            return true;
        }
        const std::string drop_key = core::to_lower_ascii(folder);
        std::string sign_key;
        std::unordered_map<std::string, std::string> valid_versions;
        {
            std::shared_lock lk(store_.mutex());
            sign_key = effective_user_signing_key(store_.admin_);
            for (const auto& entry : store_.folder_locks_) {
                valid_versions[core::to_lower_ascii(entry.folder)] = entry.version;
            }
        }
        json locks_arr = json::array();
        for (const auto& lkey : id.unlocked_folder_order) {
            if (lkey == drop_key) continue;
            if (auto vit = valid_versions.find(lkey); vit != valid_versions.end() && locks_arr.size() < 32) {
                locks_arr.push_back(json::array({crypto::sha256_hex(lkey).substr(0, 16), vit->second}));
            }
        }
        std::string next_tok;
        if (locks_arr.empty()) {
            resp.add_header("Set-Cookie", make_cookie("sakura_vault", "", 0, is_https_request(req)));
        } else {
            const std::string sid = !id.unlock_sid.empty() ? id.unlock_sid : crypto::random_hex(8);
            const json payload = {{"role", "vault"}, {"sid", sid}, {"exp", unix_now() + 7 * 86400}, {"locks", std::move(locks_arr)}};
            next_tok = crypto::sign_token(sign_key, payload.dump());
            resp.add_header("Set-Cookie", make_cookie("sakura_vault", next_tok, 7 * 86400, is_https_request(req)));
        }
        json out = {{"ok", true}, {"folder", folder}};
        if (should_echo_native_token(req, "sakura_vault")) out["vaultToken"] = next_tok;
        ok_json(resp, std::move(out));
        return true;
    }

    if (req.path == "/api/visitor/tags" && req.method == "GET") {
        if (req.query.contains("imgQ") || req.query.contains("tag") || req.query.contains("exclude") ||
            req.query.contains("folder") || req.query.contains("orientation") || req.query.contains("minRes") ||
            req.query_param("likedOnly") == "true" || req.query.contains("tagMode")) {
            core::QueryParams qp;
            apply_visitor_filters(req, qp);
            qp.q = req.query_param("imgQ");
            qp.include_hidden = id.is_admin && req.query_param("includeHidden") == "true";
            qp.bypass_folder_locks = id.is_admin;
            qp.unlocked_folders = id.unlocked_folders;
            if (qp.include_hidden && req.query_param("respectRating") != "true") qp.unrestricted_rating = true;
            else resolve_rating(id, qp.unrestricted_rating, qp.allowed_ratings);
            ok_json(resp, store_.list_tags_for_query(qp, id.user_id, req.query_param("q"), 400));
            return true;
        }
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        ok_json(resp, store_.list_tags(id.is_admin, unrestricted, allowed, req.query_param("q"), false, 400, id.is_admin, id.unlocked_folders));
        return true;
    }

    if (req.path == "/api/visitor/tag-vocab" && req.method == "GET") {
        std::shared_lock lk(store_.mutex());
        ok_json(resp, store_.tag_vocab_locked(false));
        return true;
    }

    if (req.path == "/api/visitor/folders" && req.method == "GET") {
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        ok_json(resp, store_.list_folders(id.is_admin, unrestricted, allowed, id.is_admin, id.unlocked_folders));
        return true;
    }

    // 离开或关闭标签页时由前端触发，清除 cf_clearance 以便下次重新进入过一次 Cloudflare 开屏人机验证
    if (req.path == "/api/visitor/clearance-reset" && req.method == "POST") {
        clear_cf_clearance_cookies(req, resp);
        resp.status = 204;
        resp.body.clear();
        resp.set_header("Cache-Control", "no-store");
        return true;
    }

    if (req.path == "/api/visitor/images" && req.method == "GET") {
        core::QueryParams qp;
        apply_visitor_filters(req, qp);
        qp.collapse_series = req.query_param("collapseSeries") == "true";
        qp.sort = req.query_param("sort", "random");
        qp.seed = sakura::util::parse_u64(req.query_param("seed"), 1);
        qp.page = sakura::util::parse_int(req.query_param("page"), 1);
        qp.page_size = sakura::util::parse_int(req.query_param("pageSize"), 35);
        if (id.is_admin) qp.max_page_size = 2000;
        qp.bypass_folder_locks = id.is_admin;
        qp.unlocked_folders = id.unlocked_folders;
        qp.include_hidden = (id.is_admin && req.query_param("includeHidden") == "true");
        if (qp.include_hidden) {
            qp.only_untagged = req.query_param("untagged") == "true";
            qp.no_source = req.query_param("noSource") == "true";
            const auto visibility = req.query_param("visibility");
            if (visibility == "hidden" || visibility == "public") qp.visibility_filter = visibility;
            const auto rating_scope = req.query_param("ratingScope");
            if (rating_scope == "all_ages" || rating_scope == "R18" || rating_scope == "AI" || rating_scope == "Coser") {
                qp.rating_scope = rating_scope;
            }
        }
        if (qp.include_hidden && req.query_param("respectRating") != "true") qp.unrestricted_rating = true;
        else resolve_rating(id, qp.unrestricted_rating, qp.allowed_ratings);
        json out = store_.query_images(qp, id.user_id);
        sign_cards_array(out["items"], id);
        ok_json(resp, out);
        return true;
    }

    if (req.path == "/api/visitor/random" && req.method == "GET") {
        core::QueryParams filter;
        filter.q = req.query_param("q");
        filter.include_tags = core::split_tags(req.query_param("tag"));
        filter.exclude_tags = core::split_tags(req.query_param("exclude"));
        filter.folder = req.query_param("folder");
        filter.exclude_series = true;
        std::unordered_set<std::string> seen;
        for (const auto& s : core::split_tags(req.query_param("seen"))) seen.insert(s);
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        std::shared_lock lk(store_.mutex());
        const core::UserAccount* uptr = store_.find_user_locked(id.user_id);
        std::vector<const core::ImageItem*> pool, fallback;
        for (const auto& im : store_.images_) {
            if (!im.visible) continue;
            if (filter.exclude_series && store_.is_series_folder_locked(im.folder)) continue;
            if (store_.is_folder_locked_locked(im.folder)) continue;
            if (!core::matches_query(im, filter)) continue;
            if (!filter.folder.empty() && !store_.folder_locks_.empty()) {
                const auto fkey = core::to_lower_ascii(filter.folder);
                const auto matches_path = [&](const std::string& folder) {
                    const auto cur = core::to_lower_ascii(folder);
                    return cur == fkey || (cur.size() > fkey.size() && cur.starts_with(fkey) && cur[fkey.size()] == '/');
                };
                const bool primary_hit = matches_path(im.folder);
                const bool visible_extra_hit = std::any_of(im.extra_folders.begin(), im.extra_folders.end(), [&](const auto& ef) {
                    return matches_path(ef) && store_.is_folder_allowed_for_viewer_locked(ef, false, id.unlocked_folders);
                });
                if (!primary_hit && !visible_extra_hit) continue;
            }
            if (!core::image_allowed_by_rating(im, unrestricted, allowed)) continue;
            fallback.push_back(&im);
            if (!seen.count(im.id)) pool.push_back(&im);
        }
        auto& chosen = pool.empty() ? fallback : pool;
        json image_json = nullptr;
        uint64_t seed = static_cast<uint64_t>(unix_now());
        if (!chosen.empty()) {
            thread_local std::mt19937_64 rng(std::random_device{}());
            const auto explicit_seed = req.query_param("seed");
            seed = explicit_seed.empty() ? rng() : std::strtoull(explicit_seed.c_str(), nullptr, 10);
            image_json = store_.image_to_card_locked(*chosen[seed % chosen.size()], uptr, false, id.unlocked_folders);
            sign_card_urls_locked(image_json, id, store_.is_site_locked_locked(), effective_user_signing_key(store_.admin_));
        }
        ok_json(resp, {
            {"image", image_json},
            {"total", fallback.size()},
            {"seed", seed},
            {"authenticated", uptr != nullptr},
        });
        return true;
    }

    if (req.path == "/api/visitor/series" && req.method == "GET") {
        const auto folder = util::trim(req.query_param("folder"));
        if (folder.empty() || folder.find("..") != std::string::npos || folder.find('\\') != std::string::npos) {
            err_json(resp, 400, "合集目录无效");
            return true;
        }

        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        std::shared_lock lk(store_.mutex());
        std::vector<const core::ImageItem*> matched;
        for (const auto& im : store_.images_) {
            if (im.folder == folder && (im.visible || id.is_admin) &&
                store_.image_allowed_by_folder_locks_locked(im, id.is_admin, id.unlocked_folders) &&
                core::image_allowed_by_rating(im, unrestricted, allowed)) {
                matched.push_back(&im);
            }
        }
        if (matched.empty()) {
            err_json(resp, 404, "合集不存在或暂无可查看图片");
            return true;
        }

        std::sort(matched.begin(), matched.end(), [](const auto* a, const auto* b) {
            const auto name_a = a->file_name();
            const auto name_b = b->file_name();
            return name_a == name_b ? a->id < b->id : core::natural_less(name_a, name_b);
        });
        const core::UserAccount* user = store_.find_user_locked(id.user_id);
        const bool site_locked = store_.is_site_locked_locked();
        const std::string sign_key = effective_user_signing_key(store_.admin_);
        json items = json::array();
        const auto count = std::min<size_t>(matched.size(), 500);
        for (size_t i = 0; i < count; ++i) {
            json card = store_.image_to_card_locked(*matched[i], user, id.is_admin, id.unlocked_folders);
            sign_card_urls_locked(card, id, site_locked, sign_key);
            items.push_back(std::move(card));
        }
        ok_json(resp, {{"folder", folder}, {"total", matched.size()}, {"items", std::move(items)}});
        return true;
    }

    // /api/visitor/image/{id}/info
    if (req.path.rfind("/api/visitor/image/", 0) == 0 && req.path.size() > 24 &&
        req.path.substr(req.path.size() - 5) == "/info") {
        std::string iid = req.path.substr(19, req.path.size() - 24);
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        std::shared_lock lk(store_.mutex());
        auto it = store_.id_to_idx_.find(iid);
        if (it == store_.id_to_idx_.end()) { err_json(resp, 404, "图片不存在"); return true; }
        const auto& im = store_.images_[it->second];
        if ((!im.visible && !id.is_admin) ||
            !store_.image_allowed_by_folder_locks_locked(im, id.is_admin, id.unlocked_folders) ||
            !core::image_allowed_by_rating(im, unrestricted, allowed)) {
            err_json(resp, 404, "图片不存在");
            return true;
        }
        const bool site_locked = store_.is_site_locked_locked();
        const bool is_restricted = site_locked || !im.visible ||
                                   store_.is_folder_locked_locked(im.folder) ||
                                   std::any_of(im.tags.begin(), im.tags.end(), core::is_display_category_tag);
        const std::string sign_key = effective_user_signing_key(store_.admin_);
        const core::UserAccount* uptr = store_.find_user_locked(id.user_id);
        json card = store_.image_to_card_locked(im, uptr, id.is_admin, id.unlocked_folders);
        lk.unlock();
        if (is_restricted && !id.is_admin && !enforce_restricted_media_quota(req, resp, id, "info")) {
            return true;
        }
        if (is_restricted && !id.is_admin) {
            std::shared_lock lk2(store_.mutex());
            sign_card_urls_locked(card, id, store_.is_site_locked_locked(), effective_user_signing_key(store_.admin_));
        }
        ok_json(resp, card);
        return true;
    }

    return false;
}

} // namespace sakura::api
