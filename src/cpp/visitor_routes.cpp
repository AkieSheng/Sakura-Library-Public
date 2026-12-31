#include "handlers.hpp"
#include "route_common.hpp"

#include <cstdlib>
#include <random>
#include <shared_mutex>
#include <unordered_set>
#include <vector>

namespace sakura::api {

bool Router::handle_visitor(const http::Request& req, http::Response& resp, const Identity& id) {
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
        qp.q = req.query_param("q");
        qp.include_tags = core::split_tags(req.query_param("tag"));
        qp.exclude_tags = core::split_tags(req.query_param("exclude"));
        qp.folder = req.query_param("folder");
        qp.sort = req.query_param("sort", "random");
        qp.seed = sakura::util::parse_u64(req.query_param("seed"), 1);
        qp.page = sakura::util::parse_int(req.query_param("page"), 1);
        qp.page_size = sakura::util::parse_int(req.query_param("pageSize"), 35);
        if (id.is_admin) qp.max_page_size = 2000;
        qp.include_hidden = (id.is_admin && req.query_param("includeHidden") == "true");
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
        std::unordered_set<std::string> seen;
        for (const auto& s : core::split_tags(req.query_param("seen"))) seen.insert(s);
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        std::shared_lock lk(store_.mutex());
        const core::UserAccount* uptr = nullptr;
        for (const auto& u : store_.users_) {
            if (u.id == id.user_id) { uptr = &u; break; }
        }
        std::vector<const core::ImageItem*> pool, fallback;
        for (const auto& im : store_.images_) {
            if (!core::matches_query(im, filter)) continue;
            if (!store_.image_allowed_by_rating_locked(im, unrestricted, allowed)) continue;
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
        if ((!im.visible && !id.is_admin) || !store_.image_allowed_by_rating_locked(im, unrestricted, allowed)) {
            err_json(resp, 404, "图片不存在");
            return true;
        }
        const core::UserAccount* uptr = nullptr;
        if (!id.user_id.empty()) {
            for (const auto& u : store_.users_) { if (u.id == id.user_id) { uptr = &u; break; } }
        }
        ok_json(resp, store_.image_to_card_locked(im, uptr));
        return true;
    }

    return false;
}

} // namespace sakura::api
