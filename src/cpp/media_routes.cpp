#include "handlers.hpp"
#include "autotag_routes.hpp"
#include "image_ops.hpp"
#include "paths.hpp"
#include "route_common.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace fs = std::filesystem;

namespace sakura::api {

static uint32_t fnv1a_31(std::string_view value) {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char byte : value) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    const auto seed = static_cast<uint32_t>(hash & 0x7fffffffULL);
    return seed == 0 ? 1 : seed;
}

static std::string rewrite_html_asset_versions(std::string html, const fs::path& web_root) {
    auto patch_prefix = [&](const std::string& needle) {
        size_t pos = 0;
        const size_t slash_off = needle.find('/');
        while ((pos = html.find(needle, pos)) != std::string::npos) {
            size_t path_start = pos + slash_off;
            size_t quote_end = html.find('"', path_start);
            if (quote_end == std::string::npos) break;
            std::string raw = html.substr(path_start, quote_end - path_start);
            auto qmark = raw.find('?');
            std::string clean = qmark == std::string::npos ? raw : raw.substr(0, qmark);
            std::string ver = "0";
            if (clean.size() > 1 && clean.find("..") == std::string::npos) {
                std::error_code ec;
                auto full = web_root / path_from_utf8(clean.substr(1));
                auto mtime = fs::last_write_time(full, ec);
                if (!ec) {
                    auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                        fs::file_time_type::clock::to_sys(mtime).time_since_epoch()).count();
                    ver = std::to_string(secs);
                }
            }
            std::string replacement = clean + "?v=" + ver;
            html.replace(path_start, quote_end - path_start, replacement);
            pos = path_start + replacement.size();
        }
    };
    patch_prefix("href=\"/css/");
    patch_prefix("src=\"/i18n/");
    patch_prefix("src=\"/js/");
    return html;
}

static std::string load_versioned_html(const fs::path& path, const fs::path& web_root) {
    struct Cache {
        fs::path path;
        fs::path web_root;
        fs::file_time_type mtime{};
        std::chrono::steady_clock::time_point assets_checked{};
        std::string source;
        std::string versioned;
    };
    static std::mutex mutex;
    static Cache cache;
    const std::lock_guard lock(mutex);

    std::error_code ec;
    const auto mtime = fs::last_write_time(path, ec);
    if (ec) return {};
    const auto now = std::chrono::steady_clock::now();
    const bool changed = cache.path != path || cache.web_root != web_root || cache.mtime != mtime;
    if (changed) {
        std::ifstream input(path, std::ios::binary);
        if (!input) return {};
        cache.source.assign(std::istreambuf_iterator<char>(input), {});
    }
    if (changed || now - cache.assets_checked > std::chrono::seconds(2)) {
        cache.versioned = rewrite_html_asset_versions(cache.source, web_root);
        cache.path = path;
        cache.web_root = web_root;
        cache.mtime = mtime;
        cache.assets_checked = now;
    }
    return cache.versioned;
}

static bool parse_width_variant(std::string_view segment, int& width, bool& want_webp) {
    const auto digits = segment.find_first_not_of("0123456789");
    if (digits == 0 || digits > 5) return false;
    const auto ext = segment.substr(digits);
    if (ext != ".jpg" && ext != ".webp") return false;
    width = sakura::util::parse_int(segment.substr(0, digits), 0);
    want_webp = ext == ".webp";
    return true;
}

bool Router::handle_media(const http::Request& req, http::Response& resp, const Identity& identity) {
    if (req.method != "GET" && req.method != "HEAD") return false;

    // /img/{id}、/img/{id}/{w}.jpg 与兼容别名 /api/visitor/image/{id}
    const bool img_short = req.path.rfind("/img/", 0) == 0;
    const bool img_alias = req.path.rfind("/api/visitor/image/", 0) == 0 && !req.path.ends_with("/info");
    if (img_short || img_alias) {
        std::string rest = req.path.substr(img_short ? 5 : 19);
        auto slash = rest.find('/');
        if (img_short && slash == std::string::npos && rest.find('.') != std::string::npos) return false;
        if (img_alias && slash != std::string::npos) return false;
        const auto id = rest.substr(0, slash);
        auto item = store_.find_image(id);
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        const bool worker_ok = autotag_worker_authorized(store_, req);
        if (worker_ok) unrestricted = true;
        else resolve_rating(identity, unrestricted, allowed);
        resp.set_header("Cache-Control", "private, no-store");
        if (!item || (!item->visible && !identity.is_admin && !worker_ok) ||
            !core::image_allowed_by_rating(*item, unrestricted, allowed)) {
            err_json(resp, 404, "图片不存在");
            return true;
        }
        int req_w = 0;
        bool want_webp = false;
        if (slash == std::string::npos) {
            std::string wq = req.query_param("w");
            if (wq.empty()) wq = req.query_param("width");
            req_w = sakura::util::parse_int(wq, 0);
            want_webp = core::to_lower_ascii(req.query_param("fmt")) == "webp";
        } else if (!parse_width_variant(std::string_view(rest).substr(slash + 1), req_w, want_webp)) {
            resp.text(404, "Not Found");
            return true;
        }
        bool serving_thumb = false;
        if (req_w > 0) {
            resp.file_path = store_.ensure_thumbnail(id, req_w, false, want_webp);
            serving_thumb = !resp.file_path.empty() &&
                            resp.file_path != utf8_path(store_.paths().source_root / path_from_utf8(item->path));
        } else {
            resp.file_path = utf8_path(store_.paths().source_root / path_from_utf8(item->path));
        }
        if (resp.file_path.empty()) {
            err_json(resp, 404, "文件已被移除，请重新索引");
            return true;
        }
        resp.content_type = img::mime_for_ext(resp.file_path);
        if (!serving_thumb) {
            resp.set_header("Content-Disposition", "inline; filename*=UTF-8''" + sakura::util::url_encode(item->file_name()));
        }
        if (item->visible && std::none_of(item->tags.begin(), item->tags.end(), core::is_display_category_tag)) {
            resp.set_header("Cache-Control", serving_thumb ? "public, max-age=86400" : "public, max-age=604800");
            resp.set_header("CDN-Cache-Control", "public, max-age=31536000, immutable");
            resp.set_header("Cloudflare-CDN-Cache-Control", "public, max-age=31536000, immutable");
        }
        return true;
    }

    // /bg/{id}/{w}.(jpg|webp) 与 /api/visitor/background/{id}
    const bool legacy_background = req.path.starts_with("/api/visitor/background/");
    if (legacy_background || req.path.starts_with("/bg/")) {
        std::string rest = req.path.substr(legacy_background ? sizeof("/api/visitor/background/") - 1 : 4);
        auto slash = rest.find('/');
        std::string bg_id = (slash == std::string::npos) ? rest : rest.substr(0, slash);
        if (bg_id.empty() ||
            bg_id.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-") != std::string::npos) {
            resp.text(404, "Not Found");
            return true;
        }
        int w = 1920;
        bool want_webp = false;
        if (slash != std::string::npos &&
            !parse_width_variant(std::string_view(rest).substr(slash + 1), w, want_webp)) {
            resp.text(404, "Not Found");
            return true;
        }
        std::string file = store_.ensure_background(bg_id, w, want_webp);
        if (file.empty()) { resp.text(404, "Not Found"); return true; }
        resp.status = 200;
        resp.content_type = img::mime_for_ext(file);
        resp.file_path = file;
        resp.set_header("Cache-Control", "public, max-age=86400");
        const char* edge = legacy_background ? "public, max-age=604800" : "public, max-age=31536000, immutable";
        resp.set_header("CDN-Cache-Control", edge);
        resp.set_header("Cloudflare-CDN-Cache-Control", edge);
        return true;
    }

    if (req.path.starts_with("/api/visitor/trash/") || req.path.starts_with("/api/visitor/review-preview/")) {
        resp.set_header("Cache-Control", "private, no-store");
        if (!identity.is_admin) {
            resp.text(404, "Not Found");
            return true;
        }
    }
    // /api/visitor/trash/{name}
    if (req.path.rfind("/api/visitor/trash/", 0) == 0) {
        std::string name = sanitize_filename(req.path.substr(19));
        if (!img::is_supported_image_ext(name)) { resp.text(404, "Not Found"); return true; }
        fs::path p = store_.paths().trash_dir / path_from_utf8(name);
        std::error_code ec;
        if (!fs::is_regular_file(p, ec)) { resp.text(404, "Not Found"); return true; }
        resp.status = 200;
        resp.content_type = img::mime_for_ext(utf8_path(p));
        resp.set_header("Content-Disposition", "inline");
        resp.file_path = utf8_path(p);
        return true;
    }

    // /api/visitor/review-preview/{id}
    if (req.path.rfind("/api/visitor/review-preview/", 0) == 0) {
        std::string rid = req.path.substr(28);
        std::string tfile;
        {
            std::shared_lock lk(store_.mutex());
            for (const auto& u : store_.uploads_) {
                if (u.id == rid) { tfile = u.temp_file; break; }
            }
        }
        if (tfile.empty()) { resp.text(404, "Not Found"); return true; }
        fs::path p = store_.pending_upload_path(tfile);
        std::error_code ec;
        if (p.empty() || !fs::is_regular_file(p, ec) || !img::is_supported_image_ext(utf8_path(p))) {
            resp.text(404, "Not Found");
            return true;
        }
        resp.status = 200;
        resp.content_type = img::mime_for_ext(utf8_path(p));
        resp.set_header("Content-Disposition", "inline");
        resp.file_path = utf8_path(p);
        return true;
    }

    return false;
}

void Router::handle_static(const http::Request& req, http::Response& resp, const Identity& id) {
    if (req.method != "GET" && req.method != "HEAD") {
        resp.text(405, "Method Not Allowed");
        return;
    }
    std::string rel = req.path;
    if (rel.empty() || rel == "/") rel = "/index.html";
    if (rel.find("..") != std::string::npos || rel.find('\0') != std::string::npos || rel.find('\\') != std::string::npos) {
        resp.text(403, "Forbidden");
        return;
    }
    if (rel.front() == '/') rel.erase(0, 1);
    const auto& root = store_.paths().web_root;
    std::error_code ec, ec2;
    const auto full_path = fs::weakly_canonical(root / path_from_utf8(rel), ec);
    const auto root_canon = fs::weakly_canonical(root, ec2);
    if (ec2) {
        resp.text(403, "Forbidden");
        return;
    }
    if (ec) {
        resp.text(404, "Not Found");
        return;
    }
    const auto relative = full_path.lexically_relative(root_canon);
    if (relative.empty() || *relative.begin() == "..") {
        resp.text(403, "Forbidden");
        return;
    }
    fs::path full = full_path;
    if (rel == "img/contact-qr.png" && !fs::is_regular_file(full, ec)) {
        for (const char* ext : {".png", ".jpg", ".jpeg", ".webp", ".gif", ".svg"}) {
            fs::path cand = root / "img" / (std::string("contact-qr") + ext);
            if (fs::is_regular_file(cand, ec)) { full = cand; break; }
        }
    }
    if (!fs::is_regular_file(full, ec)) {
        // SPA 路径兜底到 index.html
        if (rel.find('.') == std::string::npos) {
            full = store_.paths().web_root / "index.html";
        } else {
            resp.text(404, "Not Found");
            return;
        }
    }
    resp.status = 200;
    resp.content_type = img::mime_for_ext(utf8_path(full));
    resp.file_path = utf8_path(full);
    if (full.filename() == "index.html") {
        core::QueryParams query;
        query.exclude_series = true;
        resolve_rating(id, query.unrestricted_rating, query.allowed_ratings);
        const auto day = core::today_local_date();
        query.seed = fnv1a_31(day);
        query.page_size = 14;
        auto strip = store_.query_images(query, id.user_id)["items"];
        json boot = {{"day", day}, {"seed", query.seed}, {"strip", std::move(strip)},
                     {"viewer", {{"canBrowse", !id.user_id.empty() || id.is_admin}, {"isAdmin", id.is_admin}}}};
        thread_local std::mt19937 rng(std::random_device{}());
        query.seed = rng();
        query.page_size = 2;
        auto cards = store_.query_images(query, id.user_id)["items"];
        std::string head;
        if (!cards.empty()) {
            boot["hero"] = cards[0];
            if (cards.size() > 1) boot["next"] = cards[1];
            head = "<link rel=\"preload\" as=\"image\" fetchpriority=\"high\" href=\"/img/" +
                   cards[0]["id"].get<std::string>() + "/160.webp\">";
        }
        const auto bg = store_.settings_copy().background_id;
        if (!bg.empty() && bg.find_first_not_of("0123456789abcdefABCDEF-_") == std::string::npos) {
            const auto prefix = "/bg/" + bg + "/";
            boot["background"] = {{"small", prefix + "960.webp"}, {"large", prefix + "1920.webp"}, {"breakpoint", 769}};
            head += "<link rel=\"preload\" as=\"image\" media=\"(max-width:768px)\" href=\"" + prefix + "960.webp\">"
                    "<link rel=\"preload\" as=\"image\" media=\"(min-width:769px)\" href=\"" + prefix + "1920.webp\">";
        }
        auto html = load_versioned_html(full, root);
        constexpr std::string_view marker = R"(<script type="application/json" id="homeBoot">null</script>)";
        if (auto pos = html.find(marker); pos != std::string::npos) {
            auto payload = boot.dump();
            for (size_t i = 0; (i = payload.find('<', i)) != std::string::npos; i += 6)
                payload.replace(i, 1, "\\u003c");
            html.replace(pos, marker.size(), head + R"(<script type="application/json" id="homeBoot">)" + payload + "</script>");
        }
        resp.text(200, html, "text/html; charset=utf-8");
        resp.set_header("Cache-Control", "private, no-store");
    } else {
        resp.set_header("Cache-Control", "no-cache, must-revalidate");
        resp.set_header("CDN-Cache-Control", "public, max-age=300");
        resp.set_header("Cloudflare-CDN-Cache-Control", "public, max-age=300");
    }
}

} // namespace sakura::api
