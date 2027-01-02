#include "handlers.hpp"
#include "autotag_routes.hpp"
#include "image_ops.hpp"
#include "paths.hpp"
#include "route_common.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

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
        std::optional<core::ImageItem> item;
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        const bool worker_ok = autotag_worker_authorized(store_, req);
        bool site_locked = false;
        bool folder_locked = false;
        bool folder_allowed = true;
        bool encrypt_restricted = false;
        bool strip_metadata = true;
        std::string sign_key;
        {
            std::shared_lock lk(store_.mutex());
            site_locked = store_.is_site_locked_locked();
            encrypt_restricted = store_.settings_.encrypt_restricted_media;
            strip_metadata = store_.settings_.strip_restricted_metadata;
            sign_key = effective_user_signing_key(store_.admin_);
            if (const auto* found = store_.find_image_locked(id)) {
                item = *found;
                folder_locked = store_.is_folder_locked_locked(found->folder);
                folder_allowed = store_.image_allowed_by_folder_locks_locked(
                    *found, identity.is_admin || worker_ok, identity.unlocked_folders);
            }
        }
        if (worker_ok) unrestricted = true;
        else resolve_rating(identity, unrestricted, allowed);
        resp.set_header("Cache-Control", "private, no-store");
        if (!item || !folder_allowed || (!item->visible && !identity.is_admin && !worker_ok) ||
            !core::image_allowed_by_rating(*item, unrestricted, allowed)) {
            err_json(resp, 404, "图片不存在");
            return true;
        }
        const bool is_restricted = site_locked || folder_locked || !item->visible ||
                                   std::any_of(item->tags.begin(), item->tags.end(), core::is_display_category_tag);
        if (is_restricted && !identity.is_admin && !worker_ok) {
            if (!verify_media_signature(req, identity, item->id, sign_key)) {
                err_json(resp, 404, "图片不存在");
                return true;
            }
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
        const bool is_full_tier = (req_w <= 0 || req_w >= 1600);
        if (is_restricted && !identity.is_admin && !worker_ok) {
            if (!enforce_restricted_media_quota(req, resp, identity, is_full_tier ? "full" : "thumb")) {
                return true;
            }
        }
        bool serving_thumb = false;
        bool thumb_timeout = false;
        if (req_w > 0) {
            resp.file_path = store_.ensure_thumbnail(id, req_w, false, want_webp, &thumb_timeout);
            serving_thumb = !resp.file_path.empty() &&
                            resp.file_path != utf8_path(store_.paths().source_root / path_from_utf8(item->path));
        } else {
            resp.file_path = utf8_path(store_.paths().source_root / path_from_utf8(item->path));
        }
        if (is_restricted && !identity.is_admin && !worker_ok && !is_full_tier && !serving_thumb && !thumb_timeout && !resp.file_path.empty()) {
            // 若缩略图生成失败回退为原图字节，补扣 full 配额避免以 thumb 配额批量绕过。
            if (!enforce_restricted_media_quota(req, resp, identity, "full")) {
                resp.file_path.clear();
                return true;
            }
        }
        if (thumb_timeout) {
            resp.set_header("Retry-After", "2");
            err_json(resp, 503, "缩略图生成繁忙，请稍后重试");
            return true;
        }
        if (resp.file_path.empty()) {
            err_json(resp, 404, "文件已被移除，请重新索引");
            return true;
        }
        const std::string orig_mime = img::mime_for_ext(resp.file_path);
        const bool should_strip = is_restricted && !serving_thumb && strip_metadata && !identity.is_admin && !worker_ok &&
                                  (orig_mime == "image/jpeg" || orig_mime == "image/png" || orig_mime == "image/webp");
        const bool want_enc = is_restricted && encrypt_restricted && !identity.is_admin && !worker_ok &&
            (is_https_request(req) || req.query_param("enc") == "1" || req.header("x-sakura-accept-enc") == "1");
        if (should_strip) {
            const auto fs_path = path_from_utf8(resp.file_path);
            std::error_code ec;
            const auto fsize = fs::file_size(fs_path, ec);
            if (!ec && fsize <= 64ULL * 1024 * 1024) {
                std::ifstream in(fs_path, std::ios::binary);
                std::vector<uint8_t> raw(static_cast<size_t>(fsize));
                if (in && (fsize == 0 || in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(fsize)))) {
                    auto clean = img::strip_image_metadata_bytes(raw, orig_mime, item->orientation);
                    std::vector<uint8_t>().swap(raw);
                    resp.file_path.clear();
                    resp.status = 200;
                    resp.set_header("Cache-Control", "private, no-store");
                    if (req.method == "HEAD") {
                        resp.body.clear();
                        resp.head_content_length = static_cast<int64_t>(want_enc ? (32 + clean.size()) : clean.size());
                        if (want_enc) {
                            resp.content_type = "application/octet-stream";
                            resp.set_header("X-Sakura-Enc", "aes-256-gcm-v1");
                            resp.set_header("X-Sakura-Mime", orig_mime);
                            resp.set_header("Accept-Ranges", "none");
                        } else {
                            resp.content_type = orig_mime;
                            resp.set_header("Accept-Ranges", "none");
                        }
                        return true;
                    }
                    if (want_enc) {
                        const auto enc_key = crypto::sha256_bytes("media-enc-v1|" + sign_key + "|" + media_session_fp(identity));
                        std::string body(4 + 12 + clean.size() + 16, '\0');
                        if (!clean.empty()) std::memcpy(body.data() + 16, clean.data(), clean.size());
                        const size_t clean_len = clean.size();
                        std::vector<uint8_t>().swap(clean);
                        if (!crypto::aes256_gcm_encrypt_inplace(
                                enc_key,
                                reinterpret_cast<uint8_t*>(body.data() + 16), clean_len,
                                reinterpret_cast<uint8_t*>(body.data() + 4),
                                reinterpret_cast<uint8_t*>(body.data() + 16 + clean_len))) {
                            err_json(resp, 500, "加密响应生成失败");
                            return true;
                        }
                        body.replace(0, 4, "SKG1", 4);
                        resp.content_type = "application/octet-stream";
                        resp.body = std::move(body);
                        resp.set_header("X-Sakura-Enc", "aes-256-gcm-v1");
                        resp.set_header("X-Sakura-Mime", orig_mime);
                        resp.set_header("Accept-Ranges", "none");
                        return true;
                    }
                    resp.content_type = orig_mime;
                    if (!clean.empty()) {
                        resp.body.assign(reinterpret_cast<const char*>(clean.data()), clean.size());
                    } else {
                        resp.body.clear();
                    }
                    resp.set_header("Content-Disposition", "inline; filename*=UTF-8''" + sakura::util::url_encode(item->file_name()));
                    resp.set_header("Accept-Ranges", "none");
                    return true;
                }
            }
        }
        if (want_enc) {
            encrypt_media_file_to_response(req, resp, identity, sign_key, resp.file_path, orig_mime);
            return true;
        }
        resp.content_type = orig_mime;
        if (!serving_thumb) {
            resp.set_header("Content-Disposition", "inline; filename*=UTF-8''" + sakura::util::url_encode(item->file_name()));
        }
        if (!is_restricted) {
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
        bool thumb_timeout = false;
        std::string file = store_.ensure_background(bg_id, w, want_webp, &thumb_timeout);
        if (thumb_timeout) {
            resp.set_header("Retry-After", "2");
            err_json(resp, 503, "缩略图生成繁忙，请稍后重试");
            return true;
        }
        if (file.empty()) { resp.text(404, "Not Found"); return true; }
        resp.status = 200;
        resp.content_type = img::mime_for_ext(file);
        resp.file_path = file;
        if (store_.is_site_locked()) {
            resp.set_header("Cache-Control", "private, no-store");
        } else {
            resp.set_header("Cache-Control", "public, max-age=86400");
            const char* edge = legacy_background ? "public, max-age=604800" : "public, max-age=31536000, immutable";
            resp.set_header("CDN-Cache-Control", edge);
            resp.set_header("Cloudflare-CDN-Cache-Control", edge);
        }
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
    // 安全：在拼接文件系统路径前拒绝双斜杠 UNC 路径（如 ///host/share）与驱动器绝对路径，
    // 防止 Windows 下 weakly_canonical 触发外部 SMB 访问或越权探测。
    if (!rel.empty() && (rel.front() == '/' || rel.find(':') != std::string::npos)) {
        resp.text(403, "Forbidden");
        return;
    }
    const auto rel_path = path_from_utf8(rel);
    if (rel_path.is_absolute() || rel_path.has_root_name() || rel_path.has_root_directory()) {
        resp.text(403, "Forbidden");
        return;
    }
    const auto& root = store_.paths().web_root;
    std::error_code ec, ec2;
    const auto full_path = fs::weakly_canonical(root / rel_path, ec);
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
    std::string rel_norm = utf8_path(relative);
    std::replace(rel_norm.begin(), rel_norm.end(), '\\', '/');
    rel_norm = core::to_lower_ascii(std::move(rel_norm));
    const bool is_admin_asset = (rel_norm == "js/admin.js" || rel_norm == "js/admin-site.js" ||
                                 rel_norm == "js/admin-review.js" || rel_norm == "js/admin-autotag.js");
    if (is_admin_asset && !id.is_admin) {
        resp.text(404, "Not Found");
        resp.set_header("Cache-Control", "private, no-store");
        return;
    }
    fs::path full = full_path;
    if (rel_norm == "img/contact-qr.png" && !fs::is_regular_file(full, ec)) {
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
    if (core::to_lower_ascii(utf8_path(full.filename())) == "index.html") {
        const bool site_locked_for_viewer = store_.is_site_locked() && !id.is_admin && !id.site_unlocked;
        auto html = load_versioned_html(full, root);
        // 安全：非管理员会话下不向浏览器暴露管理脚本标签。
        if (!id.is_admin) {
            for (const std::string_view prefix : {"/js/admin.js", "/js/admin-site.js", "/js/admin-review.js", "/js/admin-autotag.js"}) {
                const std::string needle = std::string("<script src=\"") + std::string(prefix);
                size_t pos = 0;
                while ((pos = html.find(needle, pos)) != std::string::npos) {
                    const size_t after = pos + needle.size();
                    const char next_ch = after < html.size() ? html[after] : '\0';
                    if (next_ch != '?' && next_ch != '"' && next_ch != '\'' && next_ch != ' ' && next_ch != '\t') {
                        pos = after;
                        continue;
                    }
                    const size_t end = html.find("</script>", after);
                    if (end == std::string::npos) break;
                    size_t cut = end + 9;
                    if (cut < html.size() && html[cut] == '\r') ++cut;
                    if (cut < html.size() && html[cut] == '\n') ++cut;
                    html.erase(pos, cut - pos);
                }
            }
        }
        std::string head;
        json boot;
        if (site_locked_for_viewer) {
            boot = {{"siteLocked", true}, {"viewer", {{"canBrowse", false}, {"isAdmin", false}}}};
        } else {
            core::QueryParams query;
            query.exclude_series = true;
            query.exclude_locked_folders = true;
            query.bypass_folder_locks = id.is_admin;
            query.unlocked_folders = id.unlocked_folders;
            resolve_rating(id, query.unrestricted_rating, query.allowed_ratings);
            const auto day = core::today_local_date();
            query.seed = fnv1a_31(day);
            query.page_size = 14;
            auto strip = store_.query_images(query, id.user_id)["items"];
            sign_cards_array(strip, id);
            boot = {{"day", day}, {"seed", query.seed}, {"strip", std::move(strip)},
                    {"viewer", {{"canBrowse", !id.user_id.empty() || id.is_admin}, {"isAdmin", id.is_admin}}}};
            thread_local std::mt19937 rng(std::random_device{}());
            query.seed = rng();
            query.page_size = 2;
            auto cards = store_.query_images(query, id.user_id)["items"];
            sign_cards_array(cards, id);
            if (!cards.empty()) {
                boot["hero"] = cards[0];
                if (cards.size() > 1) boot["next"] = cards[1];
                const auto hero_id = cards[0]["id"].get<std::string>();
                if (!cards[0].value("mediaEnc", false) && !hero_id.empty() &&
                    hero_id.find_first_not_of("0123456789abcdefABCDEF-_") == std::string::npos) {
                    std::string preload_href = "/img/" + hero_id + "/160.webp";
                    if (cards[0].contains("mediaExp") && cards[0].contains("mediaSig")) {
                        preload_href += "?exp=" + std::to_string(cards[0]["mediaExp"].get<int64_t>()) +
                                        "&amp;sig=" + cards[0]["mediaSig"].get<std::string>();
                    }
                    head = "<link rel=\"preload\" as=\"image\" fetchpriority=\"high\" href=\"" + preload_href + "\">";
                }
            }
            const auto bg = store_.settings_copy().background_id;
            if (!bg.empty() && bg.find_first_not_of("0123456789abcdefABCDEF-_") == std::string::npos) {
                const auto prefix = "/bg/" + bg + "/";
                boot["background"] = {{"small", prefix + "960.webp"}, {"large", prefix + "1920.webp"}, {"breakpoint", 769}};
                head += "<link rel=\"preload\" as=\"image\" media=\"(max-width:768px)\" href=\"" + prefix + "960.webp\">"
                        "<link rel=\"preload\" as=\"image\" media=\"(min-width:769px)\" href=\"" + prefix + "1920.webp\">";
            }
        }
        constexpr std::string_view marker = R"(<script type="application/json" id="homeBoot">null</script>)";
        if (auto pos = html.find(marker); pos != std::string::npos) {
            auto payload = boot.dump();
            for (size_t i = 0; (i = payload.find('<', i)) != std::string::npos; i += 6)
                payload.replace(i, 1, "\\u003c");
            html.replace(pos, marker.size(), head + R"(<script type="application/json" id="homeBoot">)" + payload + "</script>");
        }
        resp.text(200, html, "text/html; charset=utf-8");
        resp.set_header("Cache-Control", "private, no-store");
    } else if (is_admin_asset) {
        resp.set_header("Cache-Control", "private, no-store");
    } else if (store_.is_site_locked() &&
               !(rel_norm == "favicon.ico" || rel_norm == "img/favicon.svg" ||
                 rel_norm.starts_with("css/") || rel_norm.starts_with("i18n/") || rel_norm.starts_with("js/"))) {
        // 整站上锁时禁止 CDN 公共缓存非门禁壳资源（如 /img/contact-qr.png），防止已解锁访问后向访客泄露。
        resp.set_header("Cache-Control", "private, no-store");
    } else {
        resp.set_header("Cache-Control", "no-cache, must-revalidate");
        resp.set_header("CDN-Cache-Control", "public, max-age=300");
        resp.set_header("Cloudflare-CDN-Cache-Control", "public, max-age=300");
    }
}

} // namespace sakura::api
