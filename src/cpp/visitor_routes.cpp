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
        ok_json(resp, {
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
            {"emailAuthEnabled", env_enabled("SAKURA_REQUIRE_EMAIL_VERIFY", false)},
            {"verifyEmailAddress", env_str("SAKURA_VERIFY_EMAIL", "verify@akie.dpdns.org")},
            {"allowedEmailDomains", json::array({"qq.com", "foxmail.com", "163.com", "126.com", "yeah.net",
                                                 "gmail.com", "googlemail.com", "outlook.com", "hotmail.com",
                                                 "live.com", "msn.com"})},
        });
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
            if (qp.include_hidden && req.query_param("respectRating") != "true") qp.unrestricted_rating = true;
            else resolve_rating(id, qp.unrestricted_rating, qp.allowed_ratings);
            ok_json(resp, store_.list_tags_for_query(qp, id.user_id, req.query_param("q"), 400));
            return true;
        }
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        ok_json(resp, store_.list_tags(id.is_admin, unrestricted, allowed, req.query_param("q"), false, 400));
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
        ok_json(resp, store_.list_folders(id.is_admin, unrestricted, allowed));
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
        ok_json(resp, store_.query_images(qp, id.user_id));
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
            if (filter.exclude_series && store_.is_series_folder_locked(im.folder)) continue;
            if (!core::matches_query(im, filter)) continue;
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
            image_json = store_.image_to_card_locked(*chosen[seed % chosen.size()], uptr);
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
            if (im.folder == folder && (im.visible || id.is_admin) && core::image_allowed_by_rating(im, unrestricted, allowed)) {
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
        json items = json::array();
        const auto count = std::min<size_t>(matched.size(), 500);
        for (size_t i = 0; i < count; ++i) {
            items.push_back(store_.image_to_card_locked(*matched[i], user));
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
        if ((!im.visible && !id.is_admin) || !core::image_allowed_by_rating(im, unrestricted, allowed)) {
            err_json(resp, 404, "图片不存在");
            return true;
        }
        const core::UserAccount* uptr = store_.find_user_locked(id.user_id);
        ok_json(resp, store_.image_to_card_locked(im, uptr));
        return true;
    }

    return false;
}

} // namespace sakura::api
